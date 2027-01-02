/*-------------------------------------------------------------------------
 *
 * testlibpq_bind_size.c
 *
 * Test bind variables of other sizes than that of the value.
 *
 * Portions Copyright (c) 2025-2026, IvorySQL Global Development Team
 *
 * src/interfaces/libpq/ivytest/testlibpq_bind_size.c
 *
 *-------------------------------------------------------------------------
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "libpq-fe.h"
#include "libpq-ivy.h"

#define INOUT		0x60000000
#define BOOL_TYPE	16
#define INT2_TYPE	21
#define INT4_TYPE	23
#define INT8_TYPE	20
#define NUMERIC_TYPE 1700
#define VARCHAR_TYPE 1043

/* a variable is in the middle of this, and the rest must stay as it is */
#define AREA		32
#define START		8
#define FILLER		0x5A

static void
exit_nicely(Ivyconn *conn)
{
	Ivyfinish(conn);
	exit(EXIT_FAILURE);
}

static void
check(Ivyconn *conn, void *ok, IvyError *errhp, const char *what)
{
	if (ok)
		return;
	printf("%s failed: %s\n", what, errhp ? errhp->error_msg : "");
	exit_nicely(conn);
}

static long long
read_integer(const void *var, int size)
{
	signed char value1;
	short		value2;
	int			value4;
	long long	value8;

	switch (size)
	{
		case 1:
			memcpy(&value1, var, size);
			return value1;
		case 2:
			memcpy(&value2, var, size);
			return value2;
		case 4:
			memcpy(&value4, var, size);
			return value4;
		default:
			memcpy(&value8, var, sizeof(value8));
			return value8;
	}
}

static void
write_integer(void *var, int size, long long value)
{
	signed char value1 = (signed char) value;
	short		value2 = (short) value;
	int			value4 = (int) value;

	switch (size)
	{
		case 1:
			memcpy(var, &value1, size);
			break;
		case 2:
			memcpy(var, &value2, size);
			break;
		case 4:
			memcpy(var, &value4, size);
			break;
		default:
			memcpy(var, &value, sizeof(value));
	}
}

/*
 * Run a block that assigns to :x, which is bound to a variable of the given
 * size, and show what is in the variable afterwards.
 */
static void
run(Ivyconn *conn, const char *expr, int type, int size, long long input,
	int byname)
{
	char		area[AREA];
	char		query[256];
	int			ind = 0;
	int			changed = 0;
	IvyPreparedStatement *stmt = NULL;
	IvyError   *errhp = NULL;
	IvyBindInfo *bindinfo = NULL;
	Ivyresult  *res;
	void	   *var = area + START;

	/* a larger area has the integer at its start */
	int			int_size = (type == INT4_TYPE || type == BOOL_TYPE) && size > 8 ? 4 : size;

	snprintf(query, sizeof(query), "begin :x := %s; end;", expr);
	memset(area, FILLER, sizeof(area));
	if (type == VARCHAR_TYPE)
		memset(var, ' ', size);
	else
	{
		memset(var, 0, size);
		if (type != NUMERIC_TYPE && (size <= 2 || size == 4 || size >= 8))
			write_integer(var, int_size, input);
	}

	check(conn, IvyHandleAlloc(NULL, (void **) &stmt, IVY_HANDLE_STMT, 4, NULL) ? conn : NULL,
		  NULL, "IvyHandleAlloc");
	check(conn, IvyHandleAlloc(NULL, (void **) &errhp, IVY_HANDLE_ERROR, 4, NULL) ? conn : NULL,
		  NULL, "IvyHandleAlloc");
	check(conn, IvyStmtPrepare(stmt, errhp, query, strlen(query), 0, 0) ? conn : NULL,
		  errhp, "IvyStmtPrepare");
	if (byname)
		check(conn, IvyBindByName(stmt, &bindinfo, errhp, ":x", 2, var, size,
								  type | INOUT, &ind, NULL, NULL, 0, NULL, 0) ? conn : NULL,
			  errhp, "IvyBindByName");
	else
		check(conn, IvyBindByPos(stmt, &bindinfo, errhp, 1, var, size,
								 type | INOUT, &ind, NULL, NULL, 0, NULL, 0) ? conn : NULL,
			  errhp, "IvyBindByPos");

	res = IvyStmtExecute(conn, stmt, errhp);
	check(conn, res, errhp, "IvyStmtExecute");

	for (int i = 0; i < AREA; i++)
	{
		if ((i < START || i >= START + size) && area[i] != FILLER)
			changed++;
	}

	printf("%s, size %d: indicator %d", expr, size, ind);
	if (type == VARCHAR_TYPE)
		printf(", value \"%.*s\"", ind < 0 ? 0 : size, (char *) var);
	else if (ind == 0 && type == NUMERIC_TYPE)
	{
		float		value;

		memcpy(&value, var, sizeof(value));
		printf(", value %g", value);
	}
	else if (ind == 0)
		printf(", value %lld", read_integer(var, int_size));
	printf(", bytes changed outside: %d\n", changed);

	Ivyclear(res);
	IvyFreeHandle(stmt, IVY_HANDLE_STMT);
	IvyFreeHandle(errhp, IVY_HANDLE_ERROR);
}

/* The same for the other functions, where the client gives the values. */
static void
run_select(Ivyconn *conn, const char *query, int size)
{
	char		area[AREA];
	char		errmsg[256] = "";
	int			ind = 0;
	int			changed = 0;
	Oid			types[1] = {VARCHAR_TYPE | 0x40000000};
	const char *values[1] = {NULL};
	int			lengths[1] = {0};
	int			formats[1] = {0};
	Ivyargmode	modes[1] = {argmode_out};
	IvyBindOutInfo *bindinfo = NULL;
	IvyPreparedStatement *stmt;
	Ivyresult  *res;

	memset(area, FILLER, sizeof(area));
	memset(area + START, ' ', size);
	stmt = IvyCreatePreparedStatement("bind_size", query, 1, types);
	if (!IvybindOutParameterByPos(stmt, &bindinfo, 1, area + START, size, &ind,
								  1, errmsg, sizeof(errmsg)))
		printf("IvybindOutParameterByPos failed: %s\n", errmsg);
	res = IvyexecPreparedStatement(conn, stmt, 1, values, lengths, formats,
								   modes, 0, errmsg, sizeof(errmsg));
	if (res == NULL)
		printf("IvyexecPreparedStatement failed: %s\n", errmsg);

	for (int i = 0; i < AREA; i++)
	{
		if ((i < START || i >= START + size) && area[i] != FILLER)
			changed++;
	}
	printf("size %d: indicator %d, value \"%.*s\", bytes changed outside: %d\n",
		   size, ind, size, area + START, changed);

	Ivyclear(res);
	IvyFreePreparedStatement(stmt);
}

/* A NUMBER for an integer variable, in the binary format */
static void
run_number(Ivyconn *conn, const char *number, int type, int size)
{
	unsigned char var[8] = {0};
	char		query[256];
	char		errmsg[256] = "";
	int			ind = 0;
	long long	value = 0;
	Oid			types[1] = {type | 0x40000000};
	const char *values[1] = {NULL};
	int			lengths[1] = {0};
	int			formats[1] = {0};
	Ivyargmode	modes[1] = {argmode_out};
	IvyBindOutInfo *bindinfo = NULL;
	IvyPreparedStatement *stmt;
	Ivyresult  *res;

	snprintf(query, sizeof(query),
			 "select cast(%s as number) from dual where $1 is null", number);
	stmt = IvyCreatePreparedStatement("bind_number", query, 1, types);
	if (!IvybindOutParameterByPos(stmt, &bindinfo, 1, var, size, &ind,
								  1, errmsg, sizeof(errmsg)))
		printf("IvybindOutParameterByPos failed: %s\n", errmsg);
	res = IvyexecPreparedStatement(conn, stmt, 1, values, lengths, formats,
								   modes, 1, errmsg, sizeof(errmsg));
	if (res == NULL)
		printf("IvyexecPreparedStatement failed: %s\n", errmsg);

	/* in network byte order */
	if (var[0] & 0x80)
		value = -1;
	for (int i = 0; i < size; i++)
		value = (long long) (((unsigned long long) value << 8) | var[i]);
	printf("%s, size %d: indicator %d, value %lld\n", number, size, ind, value);

	Ivyclear(res);
	IvyFreePreparedStatement(stmt);
}

/* Only the second of two parameters is bound. */
static void
run_gap(Ivyconn *conn)
{
	const char *query = "select :a, :b from dual";
	int			value = 1;
	int			ind = 0;
	IvyPreparedStatement *stmt = NULL;
	IvyError   *errhp = NULL;
	IvyBindInfo *bindinfo = NULL;
	Ivyresult  *res;

	IvyHandleAlloc(NULL, (void **) &stmt, IVY_HANDLE_STMT, 4, NULL);
	IvyHandleAlloc(NULL, (void **) &errhp, IVY_HANDLE_ERROR, 4, NULL);
	IvyStmtPrepare(stmt, errhp, query, strlen(query), 0, 0);
	IvyBindByPos(stmt, &bindinfo, errhp, 2, &value, sizeof(value),
				 INT4_TYPE, &ind, NULL, NULL, 0, NULL, 0);
	res = IvyStmtExecute(conn, stmt, errhp);
	printf("parameter without a variable: %s\n",
		   res == NULL ? errhp->error_msg : "no error");
	Ivyclear(res);
	IvyFreeHandle(stmt, IVY_HANDLE_STMT);
	IvyFreeHandle(errhp, IVY_HANDLE_ERROR);
}

int
main(void)
{
	static const int sizes[] = {1, 2, 3, 4, 8, 12};
	Ivyconn    *conn;
	const char *pgport = getenv("PGPORT");
	const char *conninfo = (pgport && pgport[0]) ?
		"user=system dbname=postgres" :
		"user=system dbname=postgres port=1521";

	conn = Ivyconnectdb(conninfo);
	if (Ivystatus(conn) == CONNECTION_BAD)
	{
		fprintf(stderr, "Connection to database failed.\n");
		fprintf(stderr, "%s", IvyerrorMessage(conn));
		exit_nicely(conn);
	}

	for (int i = 0; i < 6; i++)
	{
		printf("-- variables of %d bytes\n", sizes[i]);
		run(conn, "-5", INT4_TYPE, sizes[i], 0, 1);
		run(conn, "123456789", INT4_TYPE, sizes[i], 0, 0);
		run(conn, "-5", INT8_TYPE, sizes[i], 0, 0);
		run(conn, "1234567890123", INT8_TYPE, sizes[i], 0, 1);
		run(conn, "1.5", NUMERIC_TYPE, sizes[i], 0, 1);
		run(conn, "'abcdef'", VARCHAR_TYPE, sizes[i], 0, 0);
		run(conn, "null", INT4_TYPE, sizes[i], 7, 1);
	}

	printf("-- the value of the variable is read in its size, too\n");
	for (int i = 0; i < 6; i++)
	{
		if (sizes[i] == 3)
			continue;
		run(conn, ":x - 1", INT4_TYPE, sizes[i], -100, 1);
		run(conn, ":x - 1", INT8_TYPE, sizes[i], -100, 0);
	}

	printf("-- true is 1 and false is 0\n");
	for (int i = 0; i < 6; i++)
	{
		if (sizes[i] == 3)
			continue;
		run(conn, "true", BOOL_TYPE, sizes[i], 0, 1);
		run(conn, "false", BOOL_TYPE, sizes[i], 1, 0);
		run(conn, "not :x", BOOL_TYPE, sizes[i], 0, 1);
		run(conn, "not :x", BOOL_TYPE, sizes[i], 1, 1);
		run(conn, "null", BOOL_TYPE, sizes[i], 1, 1);
	}

	printf("-- OUT parameters of a statement\n");
	run_select(conn, "select 'abcdef'::varchar where $1::varchar is null", 4);
	run_select(conn, "select 'abcdef'::varchar where $1::varchar is null", 8);
	run_select(conn, "select 'abcdef'::varchar where $1::varchar = 'x'", 4);

	run_gap(conn);

	printf("-- numbers as integers\n");
	{
		const char *numbers[] = {"0", "23", "-23", "0.4", "0.5", "-0.5", "9999.5",
			"10000", "32767.4", "32767.5", "-32768", "123456789", "2147483648",
			"-2147483648", "9223372036854775807", "-9223372036854775808",
			"9223372036854775808", "9223372036854775807.5",
			"-9223372036854775808.5", "18446744073709551615.4",
			"18446744073709551615.5", "-18446744073709551615.5",
			"1e30", "1e-30"};

		for (int i = 0; i < (int) (sizeof(numbers) / sizeof(numbers[0])); i++)
		{
			run_number(conn, numbers[i], INT2_TYPE, 2);
			run_number(conn, numbers[i], INT4_TYPE, 4);
			run_number(conn, numbers[i], INT8_TYPE, 8);
		}
	}

	Ivyfinish(conn);
	return 0;
}
