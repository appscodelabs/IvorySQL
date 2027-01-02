/*-------------------------------------------------------------------------
 *
 * conversion_functions.c
 *	  Oracle's conversions with a result for errors, and functions that
 *	  depend on the bytes of a value
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  contrib/ivorysql_ora/src/builtin_functions/conversion_functions.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>
#include <math.h>

#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_type.h"
#include "catalog/pg_collation.h"
#include "common/cryptohash.h"
#include "common/hashfn.h"
#include "common/sha1.h"
#include "common/sha2.h"
#include "common/md5.h"
#include "fmgr.h"
#include "mb/pg_wchar.h"
#include "nodes/miscnodes.h"
#include "nodes/value.h"
#include "parser/parse_func.h"
#include "port/pg_bswap.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datetime.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/ora_errnum.h"
#include "utils/ora_timestamptz.h"
#include "utils/resowner.h"
#include "utils/timestamp.h"
#include "utils/typcache.h"
#include "varatt.h"

#include "../include/ivorysql_ora.h"

PG_FUNCTION_INFO_V1(ora_validate_conversion);
PG_FUNCTION_INFO_V1(ora_standard_hash_text);
PG_FUNCTION_INFO_V1(ora_standard_hash_number);
PG_FUNCTION_INFO_V1(ora_standard_hash_date);
PG_FUNCTION_INFO_V1(ora_soundex);
PG_FUNCTION_INFO_V1(ora_length2);
PG_FUNCTION_INFO_V1(ora_bin_to_num);
PG_FUNCTION_INFO_V1(ora_sys_guid_raw);
PG_FUNCTION_INFO_V1(ora_cast_from_number);
PG_FUNCTION_INFO_V1(ora_cast_to_number);
PG_FUNCTION_INFO_V1(ora_dump);
PG_FUNCTION_INFO_V1(ora_hash);

/* Oracle stores the mantissa of a NUMBER in up to 20 bytes */
#define ORA_NUMBER_DIGITS	20

/*
 * Find a conversion function such as sys.to_number with nargs arguments of
 * type text.
 */
static Oid
conversion_function(char *name, int nargs)
{
	Oid			argtypes[3] = {TEXTOID, TEXTOID, TEXTOID};

	return LookupFuncName(list_make2(makeString("sys"), makeString(name)),
						  nargs, argtypes, false);
}

static Datum
call_conversion(Oid funcid, int nargs, const Datum *args, bool *isnull)
{
	FmgrInfo	flinfo;
	LOCAL_FCINFO(fcinfo, 3);
	Datum		result;

	fmgr_info(funcid, &flinfo);
	InitFunctionCallInfoData(*fcinfo, &flinfo, nargs, DEFAULT_COLLATION_OID,
							 NULL, NULL);
	for (int i = 0; i < nargs; i++)
	{
		fcinfo->args[i].value = args[i];
		fcinfo->args[i].isnull = false;
	}
	result = FunctionCallInvoke(fcinfo);
	*isnull = fcinfo->isnull;
	return result;
}

/*
 * Call the function in a subtransaction, as PL/iSQL does for a block with an
 * exception handler.  Returns false if the value can't be converted.  Other
 * errors, also a wrong format, are not caught.
 */
static bool
try_conversion(Oid funcid, int nargs, const Datum *args,
			   Datum *result, bool *isnull)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	volatile bool success = true;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcontext);

	PG_TRY();
	{
		*result = call_conversion(funcid, nargs, args, isnull);
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;
	}
	PG_CATCH();
	{
		ErrorData  *edata;
		const char *text;
		int			errnum;

		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();

		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;

		errnum = ora_message_errnum(edata->message, &text);
		if (ERRCODE_TO_CATEGORY(edata->sqlerrcode) != ERRCODE_DATA_EXCEPTION ||
			errnum == 1481 || errnum == 1821 || errnum == 12702)
			ReThrowError(edata);
		FreeErrorData(edata);
		success = false;
	}
	PG_END_TRY();

	return success;
}

/*
 * TO_NUMBER(value DEFAULT default ON CONVERSION ERROR [, format [, nlsparam]])
 * and the same for other functions.  The arguments are in this order.
 */
static Datum
convert_or_default(FunctionCallInfo fcinfo, char *name)
{
	Datum		args[3];
	int			nargs = PG_NARGS() - 1;
	Oid			funcid;
	Datum		result;
	bool		isnull = false;

	for (int i = 0; i < PG_NARGS(); i++)
	{
		if (i != 1 && PG_ARGISNULL(i))
			PG_RETURN_NULL();
	}

	args[0] = PG_GETARG_DATUM(0);
	for (int i = 1; i < nargs; i++)
		args[i] = PG_GETARG_DATUM(i + 1);

	funcid = conversion_function(name, nargs);
	if (!try_conversion(funcid, nargs, args, &result, &isnull))
	{
		if (PG_ARGISNULL(1))
			PG_RETURN_NULL();
		args[0] = PG_GETARG_DATUM(1);
		result = call_conversion(funcid, nargs, args, &isnull);
	}

	if (isnull)
		PG_RETURN_NULL();
	PG_RETURN_DATUM(result);
}

#define CONVERT_OR_DEFAULT(name) \
PG_FUNCTION_INFO_V1(ora_##name##_or_default); \
Datum \
ora_##name##_or_default(PG_FUNCTION_ARGS) \
{ \
	return convert_or_default(fcinfo, #name); \
}

CONVERT_OR_DEFAULT(to_number)
CONVERT_OR_DEFAULT(to_binary_float)
CONVERT_OR_DEFAULT(to_binary_double)
CONVERT_OR_DEFAULT(to_date)
CONVERT_OR_DEFAULT(to_timestamp)
CONVERT_OR_DEFAULT(to_timestamp_tz)
CONVERT_OR_DEFAULT(to_dsinterval)
CONVERT_OR_DEFAULT(to_yminterval)

/*
 * ora_validate_conversion(function, value [, format [, nlsparam]])
 *
 * VALIDATE_CONVERSION returns 1 if the value can be converted or is NULL,
 * otherwise 0.
 */
Datum
ora_validate_conversion(PG_FUNCTION_ARGS)
{
	Datum		args[3];
	int			nargs = PG_NARGS() - 1;
	Oid			funcid;
	Datum		result;
	bool		isnull;

	for (int i = 1; i < PG_NARGS(); i++)
	{
		if (PG_ARGISNULL(i))
			PG_RETURN_INT32(1);
		args[i - 1] = PG_GETARG_DATUM(i);
	}

	funcid = conversion_function(text_to_cstring(PG_GETARG_TEXT_PP(0)), nargs);
	PG_RETURN_INT32(try_conversion(funcid, nargs, args, &result, &isnull) ? 1 : 0);
}

/*
 * STANDARD_HASH for the bytes of a value
 */
static bytea *
standard_hash(const uint8 *data, size_t len, text *method)
{
	static const struct
	{
		const char *name;
		pg_cryptohash_type type;
		int			len;
	}			methods[] = {
		{"SHA1", PG_SHA1, SHA1_DIGEST_LENGTH},
		{"SHA256", PG_SHA256, PG_SHA256_DIGEST_LENGTH},
		{"SHA384", PG_SHA384, PG_SHA384_DIGEST_LENGTH},
		{"SHA512", PG_SHA512, PG_SHA512_DIGEST_LENGTH},
		{"MD5", PG_MD5, MD5_DIGEST_LENGTH}
	};
	char	   *name = text_to_cstring(method);

	for (int i = 0; i < lengthof(methods); i++)
	{
		if (pg_strcasecmp(name, methods[i].name) == 0)
		{
			bytea	   *result = palloc(VARHDRSZ + methods[i].len);
			pg_cryptohash_ctx *ctx = pg_cryptohash_create(methods[i].type);

			if (pg_cryptohash_init(ctx) < 0 ||
				pg_cryptohash_update(ctx, data, len) < 0 ||
				pg_cryptohash_final(ctx, (uint8 *) VARDATA(result),
									methods[i].len) < 0)
				elog(ERROR, "could not compute %s hash: %s", methods[i].name,
					 pg_cryptohash_error(ctx));
			pg_cryptohash_free(ctx);
			SET_VARSIZE(result, VARHDRSZ + methods[i].len);
			return result;
		}
	}

	ereport(ERROR,
			(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
			 errmsg("unrecognized hash method \"%s\"", name),
			 errhint("The methods are SHA1, SHA256, SHA384, SHA512 and MD5.")));
}

/* for text and RAW, which are both varlena */
Datum
ora_standard_hash_text(PG_FUNCTION_ARGS)
{
	struct varlena *value = PG_GETARG_VARLENA_PP(0);

	PG_RETURN_BYTEA_P(standard_hash((uint8 *) VARDATA_ANY(value),
									VARSIZE_ANY_EXHDR(value),
									PG_GETARG_TEXT_PP(1)));
}

/*
 * Write a NUMBER as Oracle stores it: a byte for the sign and the exponent,
 * and a byte for each base-100 digit.  Returns the number of bytes.
 */
static int
encode_number(Numeric num, uint8 *bytes)
{
	char	   *str = numeric_normalize(num);
	bool		negative = (*str == '-');
	char	   *point;
	int			int_len;
	int			frac_len;
	int			exponent;
	int			len = 0;
	StringInfoData digits;
	char	   *p;
	char	   *end;

	if (negative)
		str++;
	if (!isdigit((unsigned char) *str))
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("the value \"%s\" has no representation as an Oracle NUMBER", str)));
	if (strcmp(str, "0") == 0)
	{
		bytes[0] = 0x80;
		return 1;
	}

	/* decimal digits without the point, in pairs as seen from the point */
	point = strchr(str, '.');
	int_len = point ? point - str : strlen(str);
	frac_len = point ? strlen(point + 1) : 0;
	initStringInfo(&digits);
	if (int_len % 2 != 0)
		appendStringInfoChar(&digits, '0');
	appendBinaryStringInfo(&digits, str, int_len);
	if (point)
		appendStringInfoString(&digits, point + 1);
	if (frac_len % 2 != 0)
		appendStringInfoChar(&digits, '0');

	exponent = (int_len + 1) / 2;
	p = digits.data;
	end = p + digits.len;
	while (p < end && p[0] == '0' && p[1] == '0')
	{
		p += 2;
		exponent--;
	}
	while (end > p && end[-1] == '0' && end[-2] == '0')
		end -= 2;

	if ((end - p) / 2 > ORA_NUMBER_DIGITS || exponent > 63 || exponent < -64)
		ereport(ERROR,
				(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
				 errmsg("the value \"%s\" has no representation as an Oracle NUMBER", str)));

	bytes[len++] = negative ? 63 - exponent : 192 + exponent;
	for (; p < end; p += 2)
	{
		int			digit = (p[0] - '0') * 10 + (p[1] - '0');

		bytes[len++] = negative ? 101 - digit : digit + 1;
	}
	if (negative && len <= ORA_NUMBER_DIGITS)
		bytes[len++] = 102;
	return len;
}

Datum
ora_standard_hash_number(PG_FUNCTION_ARGS)
{
	uint8		bytes[ORA_NUMBER_DIGITS + 2];
	int			len = encode_number(PG_GETARG_NUMERIC(0), bytes);

	PG_RETURN_BYTEA_P(standard_hash(bytes, len, PG_GETARG_TEXT_PP(1)));
}

/* UTL_RAW.CAST_FROM_NUMBER */
Datum
ora_cast_from_number(PG_FUNCTION_ARGS)
{
	bytea	   *result = palloc(VARHDRSZ + ORA_NUMBER_DIGITS + 2);
	int			len = encode_number(PG_GETARG_NUMERIC(0),
									(uint8 *) VARDATA(result));

	SET_VARSIZE(result, VARHDRSZ + len);
	PG_RETURN_BYTEA_P(result);
}

/* UTL_RAW.CAST_TO_NUMBER, the reverse of encode_number() */
Datum
ora_cast_to_number(PG_FUNCTION_ARGS)
{
	bytea	   *arg = PG_GETARG_BYTEA_PP(0);
	const uint8 *bytes = (const uint8 *) VARDATA_ANY(arg);
	int			len = VARSIZE_ANY_EXHDR(arg);
	bool		negative;
	int			exponent;
	StringInfoData str;

	if (len == 1 && bytes[0] == 0x80)
		PG_RETURN_NUMERIC(int64_to_numeric(0));

	negative = (len > 0 && bytes[0] < 0x80);
	if (negative && len > 1 && bytes[len - 1] == 102)
		len--;
	if (len < 2 || len > ORA_NUMBER_DIGITS + 1)
		goto invalid;

	exponent = negative ? 63 - bytes[0] : bytes[0] - 192;
	initStringInfo(&str);
	appendStringInfoString(&str, negative ? "-0." : "0.");
	for (int i = 1; i < len; i++)
	{
		int			digit = negative ? 101 - bytes[i] : bytes[i] - 1;

		if (digit < 0 || digit > 99)
			goto invalid;
		appendStringInfo(&str, "%02d", digit);
	}
	appendStringInfo(&str, "e%d", exponent * 2);

	return DirectFunctionCall1(numeric_trim_scale,
							   DirectFunctionCall3(numeric_in,
												   CStringGetDatum(str.data),
												   ObjectIdGetDatum(InvalidOid),
												   Int32GetDatum(-1)));

invalid:
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
			 errmsg("ORA-06502: PL/SQL: numeric or value error: invalid representation of a NUMBER")));
}

/*
 * SYS_GUID: 16 bytes that are unique.  They are random, whereas Oracle mostly
 * derives them from the host and a sequence number.
 */
Datum
ora_sys_guid_raw(PG_FUNCTION_ARGS)
{
	bytea	   *result = palloc(VARHDRSZ + 16);

	SET_VARSIZE(result, VARHDRSZ + 16);
	if (!pg_strong_random(VARDATA(result), 16))
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("could not generate random values")));
	PG_RETURN_BYTEA_P(result);
}

static void
store_be32(uint8 *bytes, uint32 value)
{
	value = pg_hton32(value);
	memcpy(bytes, &value, sizeof(value));
}

/*
 * Write a date or timestamp as Oracle stores it: seven bytes for the fields, and
 * four for the nanoseconds if there are any, or if they are asked for.  Returns
 * the number of bytes.
 */
static int
encode_timestamp(Timestamp value, bool always_fraction, uint8 *bytes)
{
	struct pg_tm tm;
	fsec_t		fsec;
	int			year;

	if (TIMESTAMP_NOT_FINITE(value) ||
		timestamp2tm(value, NULL, &tm, &fsec, NULL, NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));

	/* there is no year 0 */
	year = tm.tm_year > 0 ? tm.tm_year : tm.tm_year - 1;
	bytes[0] = year / 100 + 100;
	bytes[1] = year % 100 + 100;
	bytes[2] = tm.tm_mon;
	bytes[3] = tm.tm_mday;
	bytes[4] = tm.tm_hour + 1;
	bytes[5] = tm.tm_min + 1;
	bytes[6] = tm.tm_sec + 1;
	if (fsec == 0 && !always_fraction)
		return 7;
	store_be32(bytes + 7, fsec * 1000);
	return 11;
}

/*
 * For DATE and TIMESTAMP, which have 7 bytes in Oracle.  Four more have the
 * nanoseconds if there is a fraction of a second.
 */
Datum
ora_standard_hash_date(PG_FUNCTION_ARGS)
{
	uint8		bytes[11];
	int			len = encode_timestamp(PG_GETARG_TIMESTAMP(0), false, bytes);

	PG_RETURN_BYTEA_P(standard_hash(bytes, len, PG_GETARG_TEXT_PP(1)));
}

/* Write a floating-point number so that the bytes sort as the numbers do */
static int
encode_float(uint64 bits, int len, bool isnan, uint8 *bytes)
{
	uint64		sign = UINT64CONST(1) << (len * 8 - 1);

	if (isnan)
		bits = len == 4 ? UINT64CONST(0x7FC00000) : UINT64CONST(0x7FF8000000000000);
	else if (bits == sign)
		bits = 0;				/* there is no negative zero */
	bits = (bits & sign) ? ~bits : bits | sign;
	for (int i = 0; i < len; i++)
		bytes[i] = bits >> (8 * (len - 1 - i));
	return len;
}

/* Intervals: every field has an offset, so that it is never negative */
static int
encode_interval(const Interval *value, bool year_to_month, uint8 *bytes)
{
	int64		time = value->time;

	if (INTERVAL_NOT_FINITE(value))
		ereport(ERROR,
				(errcode(ERRCODE_INTERVAL_FIELD_OVERFLOW),
				 errmsg("interval out of range")));

	if (year_to_month)
	{
		store_be32(bytes, (uint32) (value->month / MONTHS_PER_YEAR) + 0x80000000U);
		bytes[4] = value->month % MONTHS_PER_YEAR + 60;
		return 5;
	}

	store_be32(bytes, (uint32) (value->day + (int32) (time / USECS_PER_DAY)) + 0x80000000U);
	time %= USECS_PER_DAY;
	bytes[4] = time / USECS_PER_HOUR + 60;
	time %= USECS_PER_HOUR;
	bytes[5] = time / USECS_PER_MINUTE + 60;
	time %= USECS_PER_MINUTE;
	bytes[6] = time / USECS_PER_SEC + 60;
	store_be32(bytes + 7, (uint32) (int32) (time % USECS_PER_SEC * 1000) + 0x80000000U);
	return 11;
}

/* The value of an exact number as a Numeric, or NULL for other types */
static Numeric
exact_number(Datum value, Oid type)
{
	switch (type)
	{
		case INT2OID:
			return int64_to_numeric(DatumGetInt16(value));
		case INT4OID:
			return int64_to_numeric(DatumGetInt32(value));
		case INT8OID:
			return int64_to_numeric(DatumGetInt64(value));
		case NUMBEROID:
		case NUMERICOID:
			return DatumGetNumeric(value);
		default:
			return NULL;
	}
}

/* Enough for the values that aren't strings */
#define ORA_BYTES_MAX	(ORA_NUMBER_DIGITS + 2)

/*
 * The bytes that Oracle stores for a value, and the number of its data type.
 * They are in buffer, or those of the value itself.  Returns false for types
 * that Oracle doesn't have.
 */
static bool
oracle_bytes(Datum value, Oid type, uint8 *buffer,
			 const uint8 **bytes, int *len, int *code)
{
	*bytes = buffer;
	switch (type)
	{
		case UNKNOWNOID:
			/* a literal */
			*bytes = (const uint8 *) DatumGetCString(value);
			*len = strlen(DatumGetCString(value));
			*code = 96;
			return true;
		case ORACHARCHAROID:
		case ORACHARBYTEOID:
		case BPCHAROID:
			*code = 96;
			break;
		case ORAVARCHARCHAROID:
		case ORAVARCHARBYTEOID:
		case VARCHAROID:
		case TEXTOID:
			*code = 1;
			break;
		case RAWOID:
		case BYTEAOID:
			*code = 23;
			break;
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case NUMBEROID:
		case NUMERICOID:
			*len = encode_number(exact_number(value, type), buffer);
			*code = 2;
			return true;
		case BINARY_FLOATOID:
		case FLOAT4OID:
			{
				float4		number = DatumGetFloat4(value);
				uint32		bits;

				memcpy(&bits, &number, sizeof(bits));
				*len = encode_float(bits, 4, isnan(number), buffer);
				*code = 100;
				return true;
			}
		case BINARY_DOUBLEOID:
		case FLOAT8OID:
			{
				float8		number = DatumGetFloat8(value);
				uint64		bits;

				memcpy(&bits, &number, sizeof(bits));
				*len = encode_float(bits, 8, isnan(number), buffer);
				*code = 101;
				return true;
			}
		case ORADATEOID:
			*len = encode_timestamp(DatumGetTimestamp(value), false, buffer);
			*code = 12;
			return true;
		case ORATIMESTAMPOID:
		case TIMESTAMPOID:
			*len = encode_timestamp(DatumGetTimestamp(value), false, buffer);
			*code = 180;
			return true;
		case ORATIMESTAMPLTZOID:
		case TIMESTAMPTZOID:
			*len = encode_timestamp(DatumGetTimestampTz(value), false, buffer);
			*code = 231;
			return true;
		case ORATIMESTAMPTZOID:
			{
				OraTimestampTz tz = DatumGetOraTimestampTz(value);
				int			minutes = ora_timestamptz_offset(tz, NULL) / SECS_PER_MINUTE;

				*len = encode_timestamp(tz.moment, true, buffer);
				buffer[(*len)++] = minutes / MINS_PER_HOUR + 20;
				buffer[(*len)++] = minutes % MINS_PER_HOUR + 60;
				*code = 181;
				return true;
			}
		case YMINTERVALOID:
			*len = encode_interval(DatumGetIntervalP(value), true, buffer);
			*code = 182;
			return true;
		case DSINTERVALOID:
			*len = encode_interval(DatumGetIntervalP(value), false, buffer);
			*code = 183;
			return true;
		default:
			return false;
	}

	/* strings and RAW */
	{
		struct varlena *string = PG_DETOAST_DATUM_PACKED(value);

		*bytes = (const uint8 *) VARDATA_ANY(string);
		*len = VARSIZE_ANY_EXHDR(string);
		return true;
	}
}

pg_noreturn static void
inconsistent_type(Oid type)
{
	ereport(ERROR,
			(ora_errcode(932),
			 errmsg("ORA-00932: inconsistent datatypes: %s can't be used here",
					format_type_be(type))));
}

/*
 * DUMP(value [, format [, start [, length]]])
 *
 * For a null value, this is the word NULL.
 */
Datum
ora_dump(PG_FUNCTION_ARGS)
{
	Datum		value;
	Oid			argtype = get_fn_expr_argtype(fcinfo->flinfo, 0);
	Oid			type = getBaseType(argtype);
	int			format;
	int64		start;
	int64		count;
	uint8		buffer[ORA_BYTES_MAX];
	const uint8 *bytes;
	int			len;
	int			code;
	bool		is_string;
	StringInfoData str;

	if (PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3))
		PG_RETURN_NULL();
	if (PG_ARGISNULL(0))
		PG_RETURN_TEXT_P(cstring_to_text("NULL"));
	value = PG_GETARG_DATUM(0);
	format = PG_GETARG_INT32(1);
	start = PG_GETARG_INT32(2);
	count = PG_GETARG_INT32(3);

	/* a CLOB is a domain of text and becomes a VARCHAR2, as in Oracle */
	if (argtype == BLOBOID || argtype == LONGOID || argtype == LONG_RAWOID ||
		!oracle_bytes(value, type, buffer, &bytes, &len, &code))
		inconsistent_type(argtype);
	is_string = (code == 1 || code == 96);

	if (count < 0)
		ereport(ERROR,
				(ora_errcode(1428),
				 errmsg("ORA-01428: argument '" INT64_FORMAT "' is out of range", count)));
	if (start < 0)
		start = Max(len + start, 0);	/* counts from the end */
	else if (start > 0)
		start--;
	start = Min(start, len);
	if (count == 0 || count > len - start)
		count = len - start;

	initStringInfo(&str);
	appendStringInfo(&str, "Typ=%d Len=%d", code, len);
	if (format > 1000)
	{
		format -= 1000;
		if (is_string)
			appendStringInfo(&str, " CharacterSet=%s", ora_database_charset());
	}
	appendStringInfoString(&str, ": ");

	for (int64 i = start; i < start + count; i++)
	{
		if (i > start)
			appendStringInfoChar(&str, ',');
		if (format == 8)
			appendStringInfo(&str, "%o", bytes[i]);
		else if (format == 17 && bytes[i] >= ' ' && bytes[i] < 0x7F)
			appendStringInfoChar(&str, bytes[i]);
		else if (format == 17 && bytes[i] < ' ')
			appendStringInfo(&str, "^%c", bytes[i] + '@');
		else if (format == 16 || format == 17)
			appendStringInfo(&str, "%x", bytes[i]);
		else
			appendStringInfo(&str, "%d", bytes[i]);
	}
	PG_RETURN_TEXT_P(cstring_to_text_with_len(str.data, str.len));
}

/* An argument of ORA_HASH, from 0 to 4294967295 */
static uint32
hash_argument(Numeric num)
{
	int64		value;
	ErrorSaveContext escontext = {T_ErrorSaveContext};

	num = DatumGetNumeric(DirectFunctionCall2(numeric_trunc, NumericGetDatum(num),
											  Int32GetDatum(0)));
	value = numeric_int8_safe(num, (Node *) &escontext);
	if (escontext.error_occurred || value < 0 || value > PG_UINT32_MAX)
		ereport(ERROR,
				(ora_errcode(1428),
				 errmsg("ORA-01428: argument '%s' is out of range",
						numeric_normalize(num))));
	return (uint32) value;
}

/*
 * ORA_HASH(value, max_bucket, seed)
 *
 * The algorithm of Oracle isn't public, so the values are our own.  They are
 * the same on all servers with the same encoding and byte order, as those of
 * hash partitioning.
 */
Datum
ora_hash(PG_FUNCTION_ARGS)
{
	Oid			argtype = get_fn_expr_argtype(fcinfo->flinfo, 0);
	Oid			type = getBaseType(argtype);
	Numeric		number;
	uint32		max_bucket;
	uint32		seed;
	uint8		buffer[ORA_BYTES_MAX];
	const uint8 *bytes;
	int			len;
	int			code;
	uint64		hash;

	if (argtype == CLOBOID || argtype == NCLOBOID || argtype == BLOBOID ||
		argtype == LONGOID || argtype == LONG_RAWOID)
		inconsistent_type(argtype);

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
		PG_RETURN_NULL();
	max_bucket = hash_argument(PG_GETARG_NUMERIC(1));
	seed = hash_argument(PG_GETARG_NUMERIC(2));

	number = exact_number(PG_GETARG_DATUM(0), type);
	if (number)
	{
		/* also those with more digits than Oracle can store */
		char	   *digits = numeric_normalize(number);

		hash = DatumGetUInt64(hash_any_extended((unsigned char *) digits,
												strlen(digits), seed));
	}
	else if (oracle_bytes(PG_GETARG_DATUM(0), type, buffer, &bytes, &len, &code))
		hash = DatumGetUInt64(hash_any_extended(bytes, len, seed));
	else
	{
		TypeCacheEntry *typentry = lookup_type_cache(type, TYPECACHE_HASH_EXTENDED_PROC_FINFO);

		if (!OidIsValid(typentry->hash_extended_proc_finfo.fn_oid) ||
			type_is_rowtype(type) || type_is_array(type))
			inconsistent_type(argtype);
		hash = DatumGetUInt64(FunctionCall2Coll(&typentry->hash_extended_proc_finfo,
												C_COLLATION_OID, PG_GETARG_DATUM(0),
												UInt64GetDatum(seed)));
	}

	PG_RETURN_NUMERIC(int64_to_numeric((uint32) hash % ((uint64) max_bucket + 1)));
}

/*
 * SOUNDEX, after Knuth: the first letter and the codes of the next consonants.
 * Letters with the same code count once if they are adjacent, also if there is
 * only an H or W between them.
 */
Datum
ora_soundex(PG_FUNCTION_ARGS)
{
	/*                         ABCDEFGHIJKLMNOPQRSTUVWXYZ */
	static const char codes[] = "01230120022455012623010202";
	text	   *arg = PG_GETARG_TEXT_PP(0);
	const char *p = VARDATA_ANY(arg);
	const char *end = p + VARSIZE_ANY_EXHDR(arg);
	char		result[4] = {'0', '0', '0', '0'};
	int			len = 0;
	char		last = '0';

	for (; p < end && len < 4; p++)
	{
		char		c = pg_ascii_toupper((unsigned char) *p);
		char		code;

		if (c < 'A' || c > 'Z')
			continue;
		code = codes[c - 'A'];
		if (len == 0)
			result[len++] = c;
		else if (code != '0' && code != last)
			result[len++] = code;
		if (c != 'H' && c != 'W')
			last = code;
	}

	if (len == 0)
		PG_RETURN_NULL();
	PG_RETURN_TEXT_P(cstring_to_text_with_len(result, 4));
}

/*
 * LENGTH2: the number of UCS2 code points, two for a character beyond U+FFFF
 */
Datum
ora_length2(PG_FUNCTION_ARGS)
{
	text	   *arg = PG_GETARG_TEXT_PP(0);
	const char *p = VARDATA_ANY(arg);
	int			len = VARSIZE_ANY_EXHDR(arg);
	int			result = pg_mbstrlen_with_len(p, len);

	if (GetDatabaseEncoding() == PG_UTF8)
	{
		for (int i = 0; i < len; i++)
		{
			if (((unsigned char) p[i] & 0xF8) == 0xF0)
				result++;
		}
	}
	PG_RETURN_INT32(result);
}

/*
 * BIN_TO_NUM: the arguments are the bits of the result
 */
Datum
ora_bin_to_num(PG_FUNCTION_ARGS)
{
	ArrayType  *array = PG_GETARG_ARRAYTYPE_P(0);
	Datum	   *bits;
	bool	   *nulls;
	int			nbits;
	int64		result = 0;

	deconstruct_array(array, ARR_ELEMTYPE(array), -1, false, TYPALIGN_INT,
					  &bits, &nulls, &nbits);
	if (nbits > 62)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("BIN_TO_NUM cannot have more than %d arguments", 62)));

	for (int i = 0; i < nbits; i++)
	{
		int			bit;

		if (nulls[i])
			PG_RETURN_NULL();
		bit = DatumGetInt32(DirectFunctionCall1(numeric_int4, bits[i]));
		if (bit != 0 && bit != 1)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("ORA-01428: argument '%d' is out of range", bit)));
		result = result * 2 + bit;
	}
	PG_RETURN_NUMERIC(int64_to_numeric(result));
}
