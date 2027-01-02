/*-------------------------------------------------------------------------
 *
 * sys_context.c
 *	  SYS_CONTEXT, and the functions behind DBMS_SESSION that are about the
 *	  session itself
 *
 * Names of objects and users are shown as in the data dictionary, see
 * ora_dict_name(), so that they can be compared with its columns.
 *
 * What only the server's administrators may know must not be shown to others
 * here: everybody can call these functions.
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  contrib/ivorysql_ora/src/builtin_functions/sys_context.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/htup_details.h"
#include "access/xlog.h"
#include "catalog/namespace.h"
#include "catalog/pg_authid.h"
#include "commands/contextcmds.h"
#include "commands/dbcommands.h"
#include "commands/ora_session.h"
#include "fmgr.h"
#include "libpq/libpq-be.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "parser/scansup.h"
#include "pgstat.h"
#include "postmaster/postmaster.h"
#include "utils/acl.h"
#include "utils/backend_status.h"
#include "utils/builtins.h"
#include "utils/formatting.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/ora_nls.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"

#include "../include/ivorysql_ora.h"

/* How long a result may be, unless the caller says something else */
#define DEFAULT_RESULT_LENGTH	256
#define MAX_RESULT_LENGTH		4000

PG_FUNCTION_INFO_V1(ora_sys_context);
PG_FUNCTION_INFO_V1(ora_session_role_enabled);
PG_FUNCTION_INFO_V1(ora_session_unique_id);
PG_FUNCTION_INFO_V1(ora_session_is_alive);

extern Datum ora_dbms_scheduler_get_bg_job_id(PG_FUNCTION_ARGS);
extern Datum ora_dbms_scheduler_get_fg_job_id(PG_FUNCTION_ARGS);
extern Datum ora_dbms_scheduler_get_scheduler_job(PG_FUNCTION_ARGS);

/*
 * The values of USERENV.  Each function returns NULL if there is no value.
 */

static char *
dictionary_name(const char *name)
{
	return name ? identifier_case_transform(name, strlen(name)) : NULL;
}

static char *
env_user(const char *arg)
{
	return dictionary_name(GetUserNameFromId(GetUserId(), true));
}

static char *
env_userid(const char *arg)
{
	return psprintf("%u", GetUserId());
}

static char *
env_session_user(const char *arg)
{
	return dictionary_name(GetUserNameFromId(GetSessionUserId(), true));
}

static char *
env_session_userid(const char *arg)
{
	return psprintf("%u", GetSessionUserId());
}

/* The user who logged in, if that one became another user */
static char *
env_proxy_user(const char *arg)
{
	if (GetAuthenticatedUserId() == GetSessionUserId())
		return NULL;
	return dictionary_name(GetUserNameFromId(GetAuthenticatedUserId(), true));
}

static char *
env_proxy_userid(const char *arg)
{
	if (GetAuthenticatedUserId() == GetSessionUserId())
		return NULL;
	return psprintf("%u", GetAuthenticatedUserId());
}

static char *
env_isdba(const char *arg)
{
	return superuser() ? "TRUE" : "FALSE";
}

/* As in current_schema() */
static Oid
current_schema_oid(void)
{
	List	   *search_path = fetch_search_path(false);

	return search_path ? linitial_oid(search_path) : InvalidOid;
}

static char *
env_schema(const char *arg)
{
	return dictionary_name(get_namespace_name(current_schema_oid()));
}

static char *
env_schemaid(const char *arg)
{
	Oid			nspid = current_schema_oid();

	return OidIsValid(nspid) ? psprintf("%u", nspid) : NULL;
}

static char *
env_database(const char *arg)
{
	return dictionary_name(get_database_name(MyDatabaseId));
}

static char *
env_database_role(const char *arg)
{
	return RecoveryInProgress() ? "PHYSICAL STANDBY" : "PRIMARY";
}

static char *
env_setting(const char *arg)
{
	const char *value = GetConfigOption(arg, true, false);

	return value && *value ? pstrdup(value) : NULL;
}

static char *
env_instance_name(const char *arg)
{
	char	   *name = env_setting("cluster_name");

	return name ? name : "ivorysql";
}

static char *
env_sort(const char *arg)
{
	char	   *locale;

	if (ora_session_sort() != ORA_SORT_BINARY)
		return nls_sort;
	locale = OraDatabaseLocale();
	return locale ? locale : "BINARY";
}

/* Is the client on the network?  Otherwise it has no address. */
static bool
has_remote_client(void)
{
	return MyProcPort != NULL &&
		(MyProcPort->raddr.addr.ss_family == AF_INET ||
		 MyProcPort->raddr.addr.ss_family == AF_INET6);
}

static char *
env_ip_address(const char *arg)
{
	char	   *address;
	char	   *zone;

	if (!has_remote_client() || MyProcPort->remote_host == NULL)
		return NULL;
	address = pstrdup(MyProcPort->remote_host);
	zone = strchr(address, '%');
	if (zone != NULL)
		*zone = '\0';
	return address;
}

static char *
env_host(const char *arg)
{
	if (has_remote_client() && log_hostname && MyProcPort->remote_hostname != NULL &&
		MyProcPort->remote_hostname[0] != '\0')
		return pstrdup(MyProcPort->remote_hostname);
	return env_ip_address(arg);
}

static char *
env_protocol(const char *arg)
{
	return has_remote_client() ? "tcp" : NULL;
}

static char *
env_sid(const char *arg)
{
	return psprintf("%d", MyProcPid);
}

/* The view V$SESSION calculates AUDSID in the same way */
static char *
env_sessionid(const char *arg)
{
	return psprintf(INT64_FORMAT,
					((int64) timestamptz_to_time_t(MyStartTimestamp) << 22) + MyProcPid);
}

/* Oracle's name of the encoding, as in NLS_DATABASE_PARAMETERS */
const char *
ora_database_charset(void)
{
	int			encoding = GetDatabaseEncoding();

	switch (encoding)
	{
		case PG_UTF8:
			return "AL32UTF8";
		case PG_LATIN1:
			return "WE8ISO8859P1";
		case PG_LATIN9:
			return "WE8ISO8859P15";
		case PG_WIN1252:
			return "WE8MSWIN1252";
		case PG_EUC_CN:
			return "ZHS16CGB231280";
		case PG_EUC_JP:
			return "JA16EUC";
		case PG_EUC_KR:
			return "KO16KSC5601";
		case PG_SQL_ASCII:
			return "US7ASCII";
		default:
			return pg_encoding_to_char(encoding);
	}
}

static char *
env_language(const char *arg)
{
	return psprintf("%s_%s.%s", GetConfigOption("nls_language", false, false),
					GetConfigOption("nls_territory", false, false), ora_database_charset());
}

static char *
env_lang(const char *arg)
{
	const OraLanguage *language =
		ora_find_language(GetConfigOption("nls_language", false, false));

	return language ? asc_toupper(language->abbreviation,
								  strlen(language->abbreviation)) : NULL;
}

/* See dbms_application_info.c */
static char *
env_session_info(const char *arg)
{
	return ora_session_info(arg, true);
}

/* The path of the server's files is not for everybody */
static char *
env_home(const char *arg)
{
	if (!has_privs_of_role(GetUserId(), ROLE_PG_READ_ALL_SETTINGS))
		return NULL;
	return pstrdup(DataDir);
}

static char *
env_job(const char *arg)
{
	LOCAL_FCINFO(fcinfo, 0);
	Datum		result;

	InitFunctionCallInfoData(*fcinfo, NULL, 0, InvalidOid, NULL, NULL);
	if (strcmp(arg, "bg") == 0)
		result = ora_dbms_scheduler_get_bg_job_id(fcinfo);
	else if (strcmp(arg, "fg") == 0)
		result = ora_dbms_scheduler_get_fg_job_id(fcinfo);
	else
		result = ora_dbms_scheduler_get_scheduler_job(fcinfo);
	return fcinfo->isnull ? NULL : TextDatumGetCString(result);
}

/*
 * The parameters of USERENV.  Those with neither a function nor a value have no
 * equivalent here.
 */
static const struct
{
	const char *name;
	char	   *(*func) (const char *arg);
	const char *arg;			/* of the function, or else the value */
}			userenv[] =
{
	{"ACTION", env_session_info, "ACTION"},
	{"AUDITED_CURSORID", NULL, NULL},
	{"AUTHENTICATED_IDENTITY", NULL, NULL},
	{"AUTHENTICATION_DATA", NULL, NULL},
	{"AUTHENTICATION_METHOD", NULL, NULL},
	{"BG_JOB_ID", env_job, "bg"},
	{"CDB_DOMAIN", NULL, NULL},
	{"CDB_NAME", NULL, NULL},
	{"CLIENT_IDENTIFIER", env_session_info, "CLIENT_IDENTIFIER"},
	{"CLIENT_INFO", env_session_info, "CLIENT_INFO"},
	{"CLIENT_PROGRAM_NAME", env_setting, "application_name"},
	{"CON_ID", NULL, "0"},
	{"CON_NAME", env_database, NULL},
	{"CURRENT_BIND", NULL, NULL},
	{"CURRENT_EDITION_ID", NULL, NULL},
	{"CURRENT_EDITION_NAME", NULL, "ORA$BASE"},
	{"CURRENT_SCHEMA", env_schema, NULL},
	{"CURRENT_SCHEMAID", env_schemaid, NULL},
	{"CURRENT_SQL", NULL, NULL},
	{"CURRENT_SQL1", NULL, NULL},
	{"CURRENT_SQL2", NULL, NULL},
	{"CURRENT_SQL3", NULL, NULL},
	{"CURRENT_SQL4", NULL, NULL},
	{"CURRENT_SQL5", NULL, NULL},
	{"CURRENT_SQL6", NULL, NULL},
	{"CURRENT_SQL7", NULL, NULL},
	{"CURRENT_SQL_LENGTH", NULL, NULL},
	{"CURRENT_USER", env_user, NULL},
	{"CURRENT_USERID", env_userid, NULL},
	{"DATABASE_ROLE", env_database_role, NULL},
	{"DBLINK_INFO", NULL, NULL},
	{"DB_DOMAIN", NULL, NULL},
	{"DB_NAME", env_database, NULL},
	{"DB_SUPPLEMENTAL_LOG_LEVEL", NULL, NULL},
	{"DB_UNIQUE_NAME", env_database, NULL},
	{"DRAIN_STATUS", NULL, NULL},
	{"ENTERPRISE_IDENTITY", NULL, NULL},
	{"ENTRYID", NULL, NULL},
	{"FG_JOB_ID", env_job, "fg"},
	{"GLOBAL_CONTEXT_MEMORY", NULL, NULL},
	{"GLOBAL_UID", NULL, NULL},
	{"HOST", env_host, NULL},
	{"IDENTIFICATION_TYPE", NULL, NULL},
	{"INSTANCE", NULL, "1"},
	{"INSTANCE_NAME", env_instance_name, NULL},
	{"IP_ADDRESS", env_ip_address, NULL},
	{"ISDBA", env_isdba, NULL},
	{"IS_APPLICATION_PDB", NULL, "NO"},
	{"IS_APPLICATION_ROOT", NULL, "NO"},
	{"IS_APPLY_SERVER", NULL, "FALSE"},
	{"IS_DG_ROLLING_UPGRADE", NULL, "FALSE"},
	{"LANG", env_lang, NULL},
	{"LANGUAGE", env_language, NULL},
	{"LDAP_SERVER_TYPE", NULL, NULL},
	{"MODULE", env_session_info, "MODULE"},
	{"NETWORK_PROTOCOL", env_protocol, NULL},
	{"NLS_CALENDAR", env_setting, "nls_calendar"},
	{"NLS_CURRENCY", env_setting, "nls_currency"},
	{"NLS_DATE_FORMAT", env_setting, "nls_date_format"},
	{"NLS_DATE_LANGUAGE", env_setting, "nls_date_language"},
	{"NLS_SORT", env_sort, NULL},
	{"NLS_TERRITORY", env_setting, "nls_territory"},
	{"ORACLE_HOME", env_home, NULL},
	{"OS_USER", NULL, NULL},
#ifdef WIN32
	{"PLATFORM_SLASH", NULL, "\\"},
#else
	{"PLATFORM_SLASH", NULL, "/"},
#endif
	{"POLICY_INVOKER", NULL, NULL},
	{"PROXY_ENTERPRISE_IDENTITY", NULL, NULL},
	{"PROXY_USER", env_proxy_user, NULL},
	{"PROXY_USERID", env_proxy_userid, NULL},
	{"SCHEDULER_JOB", env_job, "name"},
	{"SERVER_HOST", NULL, NULL},
	{"SERVICE_NAME", env_database, NULL},
	{"SESSIONID", env_sessionid, NULL},
	{"SESSION_DEFAULT_COLLATION", NULL, NULL},
	{"SESSION_EDITION_ID", NULL, NULL},
	{"SESSION_EDITION_NAME", NULL, "ORA$BASE"},
	{"SESSION_USER", env_session_user, NULL},
	{"SESSION_USERID", env_session_userid, NULL},
	{"SID", env_sid, NULL},
	{"STATEMENTID", NULL, NULL},
	{"TERMINAL", NULL, NULL},
	{"UNIFIED_AUDIT_SESSIONID", NULL, NULL},
};

/*
 * Get a role by the name that the dictionary shows, or by its real name.
 */
static Oid
find_role(const char *name)
{
	Oid			roleid = get_role_oid(identifier_case_transform(name, strlen(name)), true);

	return OidIsValid(roleid) ? roleid : get_role_oid(name, true);
}

/* Does the current user have the privileges of the role? */
static bool
role_is_enabled(const char *name)
{
	Oid			roleid = find_role(name);

	return OidIsValid(roleid) && has_privs_of_role(GetUserId(), roleid);
}

/*
 * SYS_SESSION_ROLES: Oracle has only the names of roles here.  DBA, LOGIN,
 * CREATEROLE and CREATEDB stand for attributes, unless there is such a role.
 */
static char *
session_role(const char *name)
{
	bool		result;

	if (OidIsValid(find_role(name)))
		result = role_is_enabled(name);
	else if (pg_strcasecmp(name, "dba") == 0)
		result = superuser();
	else if (pg_strcasecmp(name, "login") == 0 ||
			 pg_strcasecmp(name, "createrole") == 0 ||
			 pg_strcasecmp(name, "createdb") == 0)
	{
		HeapTuple	tup = SearchSysCache1(AUTHOID, ObjectIdGetDatum(GetUserId()));
		Form_pg_authid role;

		if (!HeapTupleIsValid(tup))
			return NULL;
		role = (Form_pg_authid) GETSTRUCT(tup);
		if (pg_strcasecmp(name, "login") == 0)
			result = role->rolcanlogin;
		else if (pg_strcasecmp(name, "createrole") == 0)
			result = role->rolcreaterole;
		else
			result = role->rolcreatedb;
		ReleaseSysCache(tup);
	}
	else
		result = false;
	return result ? "TRUE" : "FALSE";
}

/*
 * SYS_CONTEXT(namespace, parameter [, length])
 */
Datum
ora_sys_context(PG_FUNCTION_ARGS)
{
	char	   *namespace;
	char	   *parameter;
	char	   *value = NULL;
	int			maxlen = DEFAULT_RESULT_LENGTH;
	int			len;

	if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
		PG_RETURN_NULL();
	namespace = text_to_cstring(PG_GETARG_TEXT_PP(0));
	parameter = text_to_cstring(PG_GETARG_TEXT_PP(1));

	/* a wrong length is ignored, as in Oracle */
	if (PG_NARGS() > 2 && !PG_ARGISNULL(2))
	{
		float8		length = PG_GETARG_FLOAT8(2);

		if (length >= 1 && length <= MAX_RESULT_LENGTH)
			maxlen = (int) length;
	}

	if (pg_strcasecmp(namespace, "userenv") == 0)
	{
		bool		found = false;

		for (int i = 0; i < lengthof(userenv) && !found; i++)
		{
			if (pg_strcasecmp(parameter, userenv[i].name) != 0)
				continue;
			found = true;
			value = userenv[i].func ? userenv[i].func(userenv[i].arg) :
				unconstify(char *, userenv[i].arg);
		}
		if (!found)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("invalid USERENV parameter: %s", parameter)));
	}
	else if (pg_strcasecmp(namespace, "sys_session_roles") == 0)
		value = session_role(parameter);
	else
	{
		/*
		 * Null if there is no such context.  Don't look at settings of the
		 * server with that name: everybody can change them.
		 */
		value = ora_session_context_value(namespace, parameter);
	}

	if (value == NULL || *value == '\0')
		PG_RETURN_NULL();
	len = strlen(value);
	if (len > maxlen)
		len = pg_mbcliplen(value, len, maxlen);
	PG_RETURN_TEXT_P(cstring_to_text_with_len(value, len));
}

/*
 * DBMS_SESSION.IS_ROLE_ENABLED
 */
Datum
ora_session_role_enabled(PG_FUNCTION_ARGS)
{
	PG_RETURN_BOOL(role_is_enabled(text_to_cstring(PG_GETARG_TEXT_PP(0))));
}

/*
 * DBMS_SESSION.UNIQUE_SESSION_ID: the time in microseconds at which the session
 * started, and the process ID.  The former can't be guessed, so somebody who
 * knows the identifier got it from the session.
 */
static char *
unique_session_id(TimestampTz start, int pid)
{
	return psprintf("%016" PRIX64 "%06X", (uint64) start, (unsigned int) pid);
}

Datum
ora_session_unique_id(PG_FUNCTION_ARGS)
{
	PG_RETURN_TEXT_P(cstring_to_text(unique_session_id(MyStartTimestamp, MyProcPid)));
}

Datum
ora_session_is_alive(PG_FUNCTION_ARGS)
{
	char	   *id = text_to_cstring(PG_GETARG_TEXT_PP(0));
	int			nbackends = pgstat_fetch_stat_numbackends();

	for (int i = 1; i <= nbackends; i++)
	{
		LocalPgBackendStatus *local = pgstat_get_local_beentry_by_index(i);

		if (pg_strcasecmp(id, unique_session_id(local->backendStatus.st_proc_start_timestamp,
												local->backendStatus.st_procpid)) == 0)
			PG_RETURN_BOOL(true);
	}
	PG_RETURN_BOOL(false);
}
