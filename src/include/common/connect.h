/*-------------------------------------------------------------------------
 *
 * Interfaces in support of FE/BE connections.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/common/connect.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef CONNECT_H
#define CONNECT_H

/*
 * This SQL statement installs an always-secure search path, so malicious
 * users can't take control.  CREATE of an unqualified name will fail, because
 * this selects no creation schema.  This does not demote pg_temp, so it is
 * suitable where we control the entire FE/BE connection but not suitable in
 * SECURITY DEFINER functions.  This is portable to PostgreSQL 7.3, which
 * introduced schemas.  When connected to an older version from code that
 * might work with the old server, skip this.
 */
#define ALWAYS_SECURE_SEARCH_PATH_SQL \
	"SELECT pg_catalog.set_config('search_path', '', false);"

/*
 * This one makes the output and input of Oracle's types for dates exact and
 * independent of the settings of the server and its databases and roles, for
 * connections that transmit values.  PostgreSQL's types can read these formats,
 * too, and the output of PostgreSQL's types in the ISO style can be read with
 * them.  TIMESTAMP WITH LOCAL TIME ZONE has no time zone in its output, so the
 * time zone must be known as well.  ivorysql.iso_datetime_io is for TIMESTAMP
 * WITH TIME ZONE, whose output has both the offset and the region then.
 *
 * The other settings are for expressions that are sent to the server: these
 * must mean the same there.  And TRUNCATE must not end the transaction there.
 *
 * It does nothing if the cluster isn't in Oracle mode.  Servers that report the
 * parameter IVORYSQL_PARAMETER understand it; others don't need it.
 */
#define IVORYSQL_PARAMETER "ivorysql.compatible_mode"
#define SET_TRANSMISSION_NLS_SQL \
	"SELECT pg_catalog.set_config(s.name, f.value, false) " \
	"FROM pg_catalog.pg_settings s JOIN (VALUES " \
	"('TimeZone', 'GMT'), " \
	"('ivorysql.iso_datetime_io', 'gmt'), " \
	"('ivorysql.datetime_ignore_nls_mask', '0'), " \
	"('ivorysql.ddl_commit', 'off'), " \
	"('nls_calendar', 'GREGORIAN'), " \
	"('nls_date_format', 'YYYY-MM-DD HH24:MI:SS BC'), " \
	"('nls_date_language', 'AMERICAN'), " \
	"('nls_numeric_characters', '.,'), " \
	"('nls_sort', 'BINARY'), " \
	"('nls_timestamp_format', 'YYYY-MM-DD HH24:MI:SS.FF6 BC'), " \
	"('nls_timestamp_tz_format', 'YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM BC')) " \
	"f(name, value) ON s.name = f.name " \
	"WHERE NOT EXISTS (SELECT 1 FROM pg_catalog.pg_settings m " \
	"WHERE m.name = 'ivorysql.database_mode' AND m.setting = 'pg')"

/*
 * For programs that need transactions with DDL statements.  Nothing happens on
 * servers without this setting.
 */
#define SET_DDL_COMMIT_OFF_SQL \
	"SELECT pg_catalog.set_config(name, 'off', false) " \
	"FROM pg_catalog.pg_settings WHERE name = 'ivorysql.ddl_commit'"

#endif							/* CONNECT_H */
