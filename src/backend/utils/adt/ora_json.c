/*-------------------------------------------------------------------------
 *
 * ora_json.c
 *	  Oracle's types for dates and intervals in JSON
 *
 * JSON has no dates, so they are strings in the formats of ISO 8601.  The
 * settings of the session for dates have no influence on them: other programs
 * must be able to read the strings, and indexes can contain the values that
 * JSON_VALUE() makes of them.
 *
 *		DATE							2026-01-02T03:04:05
 *		TIMESTAMP						2026-01-02T03:04:05.123456
 *		TIMESTAMP WITH TIME ZONE		2026-01-02T03:04:05.123456+02:00
 *		TIMESTAMP WITH LOCAL TIME ZONE	2026-01-02T01:04:05.123456Z
 *		INTERVAL DAY TO SECOND			P1DT2H3M4.5S
 *		INTERVAL YEAR TO MONTH			P1Y2M
 *
 * Portions Copyright (c) 2027, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/backend/utils/adt/ora_json.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>

#include "catalog/pg_type.h"
#include "nodes/miscnodes.h"
#include "utils/builtins.h"
#include "utils/datetime.h"
#include "utils/ora_json.h"
#include "utils/ora_timestamptz.h"
#include "utils/timestamp.h"

/* Is this one of the types that this file is for? */
bool
ora_json_is_date(Oid type)
{
	return type == ORADATEOID || type == ORATIMESTAMPOID ||
		type == ORATIMESTAMPTZOID || type == ORATIMESTAMPLTZOID ||
		type == DSINTERVALOID || type == YMINTERVALOID;
}


/* ----------
 * Output
 * ----------
 */

/* A year before Christ has a minus sign; there is no year 0 */
static char *
write_timestamp(Timestamp value, bool fraction, const char *zone)
{
	char		buf[MAXDATELEN + 1];
	struct pg_tm tm;
	fsec_t		fsec;

	if (TIMESTAMP_NOT_FINITE(value))
	{
		EncodeSpecialTimestamp(value, buf);
		return pstrdup(buf);
	}
	if (timestamp2tm(value, NULL, &tm, &fsec, NULL, NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));
	snprintf(buf, sizeof(buf), "%s%04d-%02d-%02dT%02d:%02d:%02d",
			 tm.tm_year > 0 ? "" : "-", tm.tm_year > 0 ? tm.tm_year : 1 - tm.tm_year,
			 tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	return fraction ? psprintf("%s.%06d%s", buf, (int) fsec, zone) : pstrdup(buf);
}

static char *
write_timestamptz(OraTimestampTz value)
{
	int			offset;
	int			minutes;

	if (TIMESTAMP_NOT_FINITE(value.moment))
		return write_timestamp(value.moment, true, "");

	/* ISO 8601 has no seconds in an offset, but one can be entered with them */
	offset = ora_timestamptz_offset(value, NULL);
	if (offset == 0 || offset % SECS_PER_MINUTE != 0)
		return write_timestamp(value.moment, true, "Z");
	minutes = abs(offset) / SECS_PER_MINUTE;
	return write_timestamp(value.moment + offset * USECS_PER_SEC, true,
						   psprintf("%c%02d:%02d", offset < 0 ? '-' : '+',
									minutes / MINS_PER_HOUR, minutes % MINS_PER_HOUR));
}

/* All fields of Oracle's intervals have the same sign, which comes first */
static char *
write_dsinterval(const Interval *value)
{
	StringInfoData buf;
	int64		day = value->day + value->time / USECS_PER_DAY;
	int64		time = value->time % USECS_PER_DAY;
	int64		hour;
	int64		minute;

	if (day > 0 && time < 0)
	{
		day--;
		time += USECS_PER_DAY;
	}
	else if (day < 0 && time > 0)
	{
		day++;
		time -= USECS_PER_DAY;
	}

	initStringInfo(&buf);
	appendStringInfoString(&buf, day < 0 || time < 0 ? "-P" : "P");
	day = Abs(day);
	time = Abs(time);
	if (day != 0 || time == 0)
		appendStringInfo(&buf, INT64_FORMAT "D", day);
	if (time != 0)
	{
		appendStringInfoChar(&buf, 'T');
		hour = time / USECS_PER_HOUR;
		time %= USECS_PER_HOUR;
		minute = time / USECS_PER_MINUTE;
		time %= USECS_PER_MINUTE;
		if (hour != 0)
			appendStringInfo(&buf, "%dH", (int) hour);
		if (minute != 0)
			appendStringInfo(&buf, "%dM", (int) minute);
		if (time != 0)
		{
			appendStringInfo(&buf, "%d", (int) (time / USECS_PER_SEC));
			if (time % USECS_PER_SEC != 0)
			{
				appendStringInfo(&buf, ".%06d", (int) (time % USECS_PER_SEC));
				while (buf.data[buf.len - 1] == '0')
					buf.data[--buf.len] = '\0';
			}
			appendStringInfoChar(&buf, 'S');
		}
	}
	return buf.data;
}

static char *
write_yminterval(const Interval *value)
{
	int64		month = Abs((int64) value->month);
	int			year = month / MONTHS_PER_YEAR;
	StringInfoData buf;

	initStringInfo(&buf);
	appendStringInfoString(&buf, value->month < 0 ? "-P" : "P");
	month %= MONTHS_PER_YEAR;
	if (year != 0 || month == 0)
		appendStringInfo(&buf, "%dY", year);
	if (month != 0)
		appendStringInfo(&buf, "%dM", (int) month);
	return buf.data;
}

/* The string for a value of one of these types, which needs no escapes */
char *
ora_json_date_out(Datum value, Oid type)
{
	switch (type)
	{
		case ORADATEOID:
			return write_timestamp(DatumGetTimestamp(value), false, "");
		case ORATIMESTAMPOID:
			return write_timestamp(DatumGetTimestamp(value), true, "");
		case ORATIMESTAMPLTZOID:
			return write_timestamp(DatumGetTimestampTz(value), true, "Z");
		case ORATIMESTAMPTZOID:
			return write_timestamptz(DatumGetOraTimestampTz(value));
		case DSINTERVALOID:
			return write_dsinterval(DatumGetIntervalP(value));
		case YMINTERVALOID:
			return write_yminterval(DatumGetIntervalP(value));
		default:
			elog(ERROR, "unexpected type %u of a date in JSON", type);
	}
	return NULL;				/* keep compiler quiet */
}


/* ----------
 * Input
 * ----------
 */

/* Read a number of exactly this many digits, and what follows it */
static bool
read_digits(const char **str, int digits, int min, int max, int *result)
{
	const char *p = *str;

	*result = 0;
	for (int i = 0; i < digits; i++, p++)
	{
		if (!isdigit((unsigned char) *p))
			return false;
		*result = *result * 10 + (*p - '0');
	}
	if (isdigit((unsigned char) *p) || *result < min || *result > max)
		return false;
	*str = p;
	return true;
}

/* Read the digits after a decimal point as microseconds, rounded */
static bool
read_fraction(const char **str, int *usec)
{
	const char *p = *str;
	int			scale = USECS_PER_SEC / 10;

	*usec = 0;
	if (!isdigit((unsigned char) *p))
		return false;
	for (; isdigit((unsigned char) *p); p++)
	{
		if (scale > 0)
			*usec += (*p - '0') * scale;
		else if (scale == 0 && *p >= '5')
			(*usec)++;
		scale = scale > 1 ? scale / 10 : scale == 1 ? 0 : -1;
	}
	*str = p;
	return true;
}

/*
 * YYYY-MM-DD[Thh:mm:ss[.s...][Z|(+|-)hh:mm]]
 *
 * Earlier versions wrote blanks instead of the T and in front of the offset.  The
 * offset is 0 if there is none.
 */
static bool
read_timestamp(const char *str, Timestamp *value, int *offset)
{
	struct pg_tm tm = {0};
	int			fsec = 0;
	bool		bc = false;

	*offset = 0;
	if (strcmp(str, "infinity") == 0)
	{
		TIMESTAMP_NOEND(*value);
		return true;
	}
	if (strcmp(str, "-infinity") == 0)
	{
		TIMESTAMP_NOBEGIN(*value);
		return true;
	}

	if (*str == '-')
	{
		bc = true;
		str++;
	}
	if (!read_digits(&str, 4, 1, 9999, &tm.tm_year) || *str++ != '-' ||
		!read_digits(&str, 2, 1, MONTHS_PER_YEAR, &tm.tm_mon) || *str++ != '-' ||
		!read_digits(&str, 2, 1, 31, &tm.tm_mday))
		return false;
	if (bc)
		tm.tm_year = 1 - tm.tm_year;
	if (tm.tm_mday > day_tab[isleap(tm.tm_year)][tm.tm_mon - 1])
		return false;

	if (*str == 'T' || *str == ' ')
	{
		str++;
		if (!read_digits(&str, 2, 0, HOURS_PER_DAY - 1, &tm.tm_hour) || *str++ != ':' ||
			!read_digits(&str, 2, 0, MINS_PER_HOUR - 1, &tm.tm_min) || *str++ != ':' ||
			!read_digits(&str, 2, 0, SECS_PER_MINUTE - 1, &tm.tm_sec))
			return false;
		if (*str == '.')
		{
			str++;
			if (!read_fraction(&str, &fsec))
				return false;
		}
		if (*str == 'Z')
			str++;
		else if (*str != '\0')
		{
			int			sign;
			int			hour;
			int			minute;

			if (*str == ' ')
				str++;
			if (*str != '+' && *str != '-')
				return false;
			sign = *str++ == '-' ? -1 : 1;
			if (!read_digits(&str, 2, 0, MAX_TZDISP_HOUR, &hour) || *str++ != ':' ||
				!read_digits(&str, 2, 0, MINS_PER_HOUR - 1, &minute))
				return false;
			*offset = sign * (hour * SECS_PER_HOUR + minute * SECS_PER_MINUTE);
		}
	}
	return *str == '\0' && tm2timestamp(&tm, fsec, NULL, value) == 0;
}

/* Oracle has dates from 1 January 4712 BC to 31 December 9999 */
static bool
is_valid_year(Timestamp value)
{
	struct pg_tm tm;
	fsec_t		fsec;

	return timestamp2tm(value, NULL, &tm, &fsec, NULL, NULL) == 0 &&
		tm.tm_year >= -4711 && tm.tm_year <= 9999;
}

/* Read an unsigned number with any count of digits */
static bool
read_count(const char **str, int64 *result)
{
	const char *p = *str;

	*result = 0;
	if (!isdigit((unsigned char) *p))
		return false;
	for (; isdigit((unsigned char) *p); p++)
	{
		*result = *result * 10 + (*p - '0');
		if (*result > PG_INT32_MAX)
			return false;
	}
	*str = p;
	return true;
}

/*
 * [-]PnYnM and [-]PnDTnHnMn.nS, or the text form of the types, which earlier
 * versions wrote.  This returns the latter, for the input function.
 */
static char *
read_interval(const char *str, Oid type)
{
	const char *units = type == YMINTERVALOID ? "YM" : "DTHMS";
	int64		fields[256] = {0};
	int64		usec;
	int			fraction = 0;
	bool		negative = false;
	bool		found = false;
	bool		in_time = false;

	if (*str == '-' || *str == '+')
		negative = *str++ == '-';
	if (*str != 'P')
	{
		int			n = strspn(str, "0123456789");
		const char *sep = type == YMINTERVALOID ? "-" : " ";

		/* leave the details to the input function if it looks like its own */
		if (n == 0 || strncmp(str + n, sep, 1) != 0 ||
			strspn(str + n + 1, type == YMINTERVALOID ? "0123456789" : "0123456789:.") !=
			strlen(str + n + 1))
			return NULL;
		return psprintf("%c%s", negative ? '-' : '+', str);
	}

	str++;
	while (*str != '\0')
	{
		const char *unit;
		int64		n;

		if (*str == 'T' && !in_time && type == DSINTERVALOID)
		{
			in_time = true;
			units = "HMS";
			found = false;		/* at least one field has to follow */
			str++;
			continue;
		}
		if (!read_count(&str, &n))
			return NULL;
		if (*str == '.' && in_time)
		{
			str++;
			if (!read_fraction(&str, &fraction) || *str != 'S')
				return NULL;
		}
		unit = *str == '\0' || *str == 'T' ? NULL : strchr(units, *str);
		if (unit == NULL || (type == DSINTERVALOID && !in_time && *str != 'D'))
			return NULL;
		fields[(unsigned char) *str] = n;
		units = unit + 1;
		found = true;
		str++;
	}
	if (!found)
		return NULL;

	if (type == YMINTERVALOID)
	{
		int64		month = fields['Y'] * MONTHS_PER_YEAR + fields['M'];

		return psprintf("%c" INT64_FORMAT "-%d", negative ? '-' : '+',
						month / MONTHS_PER_YEAR, (int) (month % MONTHS_PER_YEAR));
	}

	usec = (fields['H'] * SECS_PER_HOUR + fields['M'] * SECS_PER_MINUTE +
			fields['S']) * USECS_PER_SEC + fraction;
	fields['D'] += usec / USECS_PER_DAY;
	usec %= USECS_PER_DAY;
	return psprintf("%c" INT64_FORMAT " %02d:%02d:%02d.%06d", negative ? '-' : '+',
					fields['D'], (int) (usec / USECS_PER_HOUR),
					(int) (usec % USECS_PER_HOUR / USECS_PER_MINUTE),
					(int) (usec % USECS_PER_MINUTE / USECS_PER_SEC),
					(int) (usec % USECS_PER_SEC));
}

/*
 * Make a value of one of these types from a string in JSON.  "input" is the input
 * function of the type.  If the string isn't in one of the formats, return false
 * without an error, so that the caller can try something else.
 *
 * The types without a time zone get the time in UTC, and a time without a time
 * zone is one in UTC.
 */
bool
ora_json_date_in(FmgrInfo *input, const char *str, Oid type, Oid ioparam,
				 int32 typmod, Node *escontext, Datum *result, bool *failed)
{
	Timestamp	local;
	Timestamp	moment;
	int			offset;

	*failed = false;
	if (type == DSINTERVALOID || type == YMINTERVALOID)
	{
		char	   *text = read_interval(str, type);

		if (text == NULL)
			return false;
		*failed = !InputFunctionCallSafe(input, text, ioparam, typmod, escontext, result);
		return true;
	}

	if (!read_timestamp(str, &local, &offset))
		return false;
	moment = local;
	if (!TIMESTAMP_NOT_FINITE(local))
	{
		moment -= offset * USECS_PER_SEC;
		if (type == ORADATEOID)
		{
			/* a DATE has no fraction, and it isn't rounded */
			moment -= moment % USECS_PER_SEC;
			if (moment % USECS_PER_SEC < 0)
				moment -= USECS_PER_SEC;
		}
		else if (typmod >= 0 && typmod < MAX_TIMESTAMP_PRECISION)
			AdjustTimestampForTypmod(&moment, typmod, NULL);
		if (!is_valid_year(moment))
		{
			*failed = true;
			*result = (Datum) 0;
			errsave(escontext,
					(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
					 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0"),
					 errdetail("The string in JSON is \"%s\".", str)));
			return true;
		}
	}

	if (type == ORATIMESTAMPTZOID)
	{
		OraTimestampTz value;

		value.moment = moment;
		value.zone = offset;
		*result = OraTimestampTzGetDatum(value);
	}
	else
		*result = TimestampGetDatum(moment);
	return true;
}

/* The error for a string that can't be read */
void
ora_json_date_error(const char *str, Oid type, Node *escontext)
{
	errsave(escontext,
			(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
			 errmsg("invalid string for type %s in JSON: \"%s\"", format_type_be(type), str),
			 type == DSINTERVALOID || type == YMINTERVALOID ?
			 errhint("JSON has intervals in the format of ISO 8601, such as %s.",
					 type == DSINTERVALOID ? "\"P1DT2H3M4.5S\"" : "\"P1Y2M\"") :
			 errhint("JSON has dates in the format of ISO 8601, such as %s.",
					 "\"2026-01-02T03:04:05\"")));
}

/* A DATE without its time */
Datum
ora_json_truncate_date(Datum value)
{
	Timestamp	date = DatumGetTimestamp(value);
	int64		time;

	if (TIMESTAMP_NOT_FINITE(date))
		return value;
	time = date % USECS_PER_DAY;
	return TimestampGetDatum(date - (time < 0 ? time + USECS_PER_DAY : time));
}
