/*
 *	number_text.c
 *
 *	Objects with strings that were made of numbers, intervals or JSON
 *
 *	In Oracle mode, 0.5 || '' and TO_CHAR(0.5) used to be 0.5, as in PostgreSQL.
 *	Now they are .5, as in Oracle.  An index on such an expression has the old
 *	strings, so a query would miss rows without any error.  The same is true for
 *	everything else that stores the result of an expression or relies on it.
 *
 *	In the same way, if JSON_VALUE returns one of Oracle's strings, a boolean used
 *	to be "t" and is "true" now, and new JSON objects and arrays have no blanks.
 *	If it returns one of Oracle's types for dates or intervals, the formats of the
 *	session decided what the string means.
 *
 *	The abbreviations of time zones, which TO_CHAR shows for TZD and EXTRACT for
 *	TIMEZONE_ABBR, have changed for UTC and for regions without letters.
 *
 *	Copyright (c) 2026-2027, IvorySQL Global Development Team
 *	src/bin/pg_upgrade/number_text.c
 */

#include "postgres_fe.h"

#include "access/transam.h"
#include "fe_utils/string_utils.h"
#include "pg_upgrade.h"

/* The operators || for a string and any other type */
#define OID_TEXT_ANY_CONCAT_OP	2779
#define OID_ANY_TEXT_CONCAT_OP	2780

/* The type json */
#define OID_JSON	114

/*
 * JSON_QUERY_OP, JSON_VALUE_OP, and JSCTOR_JSON_ARRAYAGG, which is the last one
 * of those that make an object or array.  PostgreSQL 19 has one more.
 */
#define OP_JSON_QUERY	1
#define OP_JSON_VALUE	2
#define CTOR_JSON_ARRAYAGG \
	(GET_MAJOR_VERSION(old_cluster.major_version) < 1900 ? 4 : 5)

/* What an expression does */
typedef enum
{
	NUMBER_TEXT_NONE,
	NUMBER_TEXT_MAYBE,			/* uses a format, or a function of the user */
	NUMBER_TEXT_YES,
} NumberText;

typedef struct NumberTextObject
{
	struct NumberTextObject *next;
	char		kind;			/* see the query */
	Oid			relid;			/* table, index or domain */
	char	   *attnum;
	char	   *nspname;
	char	   *relname;
	char	   *name;			/* of the constraint, column or table */
	NumberText	found;
} NumberTextObject;

typedef struct NumberTextDb
{
	struct NumberTextDb *next;
	char	   *db_name;
	NumberTextObject *first;
	NumberTextObject **last;
} NumberTextDb;

typedef struct OidList
{
	Oid		   *oids;
	int			count;
} OidList;

typedef struct ExpressionInfo
{
	OidList		types;			/* numbers and intervals */
	OidList		strings;		/* of Oracle */
	OidList		dates;			/* of Oracle, and intervals */
	OidList		functions;		/* of the system, which make a string of them */
	OidList		zone_functions; /* and those that can show a time zone */
	OidList		user_functions;
	OidList		user_operators;
	NumberText	found;
} ExpressionInfo;

static NumberTextDb *affected_dbs = NULL;

/* What is different in the old cluster? */
static bool old_number_text = false;
static bool old_json_text = false;
static bool old_json_dates = false;
static bool old_zone_abbr = false;

/*
 * The first rows have the OIDs that ExpressionInfo needs, the others the
 * objects with their expressions.
 */
static const char *const number_text_query =
"WITH RECURSIVE number_types(oid) AS ( "
"    SELECT t.oid FROM pg_catalog.pg_type t "
"    JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace "
"    WHERE (n.nspname = 'pg_catalog' AND t.typname IN ('numeric', 'float4', 'float8')) "
"       OR (n.nspname = 'sys' AND t.typname IN ('number', "
"           'dsinterval', 'yminterval')) "
"  UNION "
"    SELECT t.oid FROM pg_catalog.pg_type t "
"    JOIN number_types b ON t.typbasetype = b.oid WHERE t.typtype = 'd' "
"), string_types(oid) AS ( "
"    SELECT t.oid FROM pg_catalog.pg_type t "
"    JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace "
"    WHERE n.nspname = 'sys' AND t.typname IN ('oravarcharchar', "
"          'oravarcharbyte', 'oracharchar', 'oracharbyte', 'clob', 'nclob', 'blob') "
"  UNION "
"    SELECT t.oid FROM pg_catalog.pg_type t "
"    JOIN string_types b ON t.typbasetype = b.oid WHERE t.typtype = 'd' "
"), date_types(oid) AS ( "
"    SELECT t.oid FROM pg_catalog.pg_type t "
"    JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace "
"    WHERE n.nspname = 'sys' AND t.typname IN ('oradate', 'oratimestamp', "
"          'oratimestamptz', 'oratimestampltz', 'dsinterval', 'yminterval') "
"  UNION "
"    SELECT t.oid FROM pg_catalog.pg_type t "
"    JOIN date_types b ON t.typbasetype = b.oid WHERE t.typtype = 'd' "
"), user_functions(oid) AS ( "
"    SELECT p.oid FROM pg_catalog.pg_proc p "
"    JOIN pg_catalog.pg_language l ON l.oid = p.prolang "
"    WHERE p.oid >= 16384 AND l.lanname IN ('plisql', 'plpgsql', 'sql') AND "
"          p.pronamespace <> 'sys'::pg_catalog.regnamespace "
"), objects(kind, sort, relid, attnum, class, name, expr) AS ( "
"    SELECT 'T', 1, oid, 0, NULL::pg_catalog.oid, NULL::pg_catalog.text, NULL::pg_catalog.text "
"    FROM number_types "
"  UNION ALL "
"    SELECT 'S', 1, oid, 0, NULL, NULL, NULL FROM string_types "
"  UNION ALL "
"    SELECT 'D', 1, oid, 0, NULL, NULL, NULL FROM date_types "
"  UNION ALL "
"    SELECT 'F', 1, p.oid, 0, NULL, NULL, NULL FROM pg_catalog.pg_proc p "
"    WHERE p.pronamespace = 'sys'::pg_catalog.regnamespace AND "
"          p.proname IN ('to_char', 'to_nchar', 'substr') AND "
"          p.proargtypes[0] IN (SELECT oid FROM number_types) "
"  UNION ALL "
"    SELECT 'Z', 1, p.oid, 0, NULL, NULL, NULL FROM pg_catalog.pg_proc p "
"    JOIN pg_catalog.pg_type t ON t.oid = p.proargtypes[CASE p.proname WHEN 'to_char' THEN 0 ELSE 1 END] "
"    WHERE p.pronamespace = 'sys'::pg_catalog.regnamespace AND "
"          p.proname IN ('to_char', '_extract_timezone') AND p.pronargs >= 2 AND "
"          t.typname IN ('oratimestamptz', 'oratimestampltz') "
"  UNION ALL "
"    SELECT 'U', 1, oid, 0, NULL, NULL, NULL FROM user_functions "
"  UNION ALL "
"    SELECT 'O', 1, o.oid, 0, NULL, NULL, NULL FROM pg_catalog.pg_operator o "
"    JOIN user_functions u ON u.oid = o.oprcode::pg_catalog.oid "
"  UNION ALL "
"    SELECT 'i', 2, i.indexrelid, 0, i.indexrelid, t.relname::pg_catalog.text, "
"           pg_catalog.concat_ws(' ', i.indexprs::pg_catalog.text, i.indpred::pg_catalog.text) "
"    FROM pg_catalog.pg_index i "
"    JOIN pg_catalog.pg_class t ON t.oid = i.indrelid "
"    WHERE i.indexprs IS NOT NULL OR i.indpred IS NOT NULL "
"  UNION ALL "
"    SELECT 'g', 2, d.adrelid, d.adnum, d.adrelid, a.attname::pg_catalog.text, "
"           d.adbin::pg_catalog.text "
"    FROM pg_catalog.pg_attrdef d JOIN pg_catalog.pg_attribute a "
"      ON a.attrelid = d.adrelid AND a.attnum = d.adnum "
"    WHERE a.attgenerated = 's' "
"  UNION ALL "
"    SELECT 'c', 2, conrelid, 0, conrelid, conname::pg_catalog.text, "
"           conbin::pg_catalog.text "
"    FROM pg_catalog.pg_constraint WHERE contype = 'c' AND conrelid <> 0 "
"  UNION ALL "
"    SELECT 's', 2, stxrelid, 0, stxrelid, stxname::pg_catalog.text, "
"           stxexprs::pg_catalog.text "
"    FROM pg_catalog.pg_statistic_ext WHERE stxexprs IS NOT NULL "
"  UNION ALL "
"    SELECT 'm', 2, r.ev_class, 0, r.ev_class, NULL, r.ev_action::pg_catalog.text "
"    FROM pg_catalog.pg_rewrite r "
"    JOIN pg_catalog.pg_class c ON c.oid = r.ev_class WHERE c.relkind = 'm' "
"  UNION ALL "
"    SELECT 'p', 2, partrelid, 0, partrelid, NULL, partexprs::pg_catalog.text "
"    FROM pg_catalog.pg_partitioned_table WHERE partexprs IS NOT NULL "
") "
"SELECT o.kind, o.sort, o.relid, o.attnum, n.nspname, c.relname, o.name, o.expr "
"FROM objects o "
"LEFT JOIN pg_catalog.pg_class c ON c.oid = o.class "
"LEFT JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
"WHERE o.sort = 1 OR (o.relid >= 16384 AND c.relkind IN ('r', 'i', 'm', 'p', 'f')) "
"UNION ALL "
"SELECT 'd', 2, t.oid, 0, n.nspname, t.typname, c.conname::pg_catalog.text, "
"       c.conbin::pg_catalog.text "
"FROM pg_catalog.pg_constraint c "
"JOIN pg_catalog.pg_type t ON t.oid = c.contypid "
"JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace "
"WHERE c.contype = 'c' AND t.oid >= 16384 "
"ORDER BY 2, 5, 6, 7";

StaticAssertDecl(FirstNormalObjectId == 16384, "number_text_query needs this OID");

static void
add_oid(OidList *list, Oid oid)
{
	list->oids = pg_realloc_array(list->oids, Oid, list->count + 1);
	list->oids[list->count++] = oid;
}

static bool
has_oid(const OidList *list, Oid oid)
{
	for (int i = 0; i < list->count; i++)
		if (list->oids[i] == oid)
			return true;
	return false;
}

/*
 * Does a part of the text form of an expression ask for the abbreviation of a time
 * zone?  The bytes of a constant are numbers there, between brackets.
 */
static NumberText
find_zone_abbr(const char *p, const char *end)
{
	static const char *const words[] = {"tzd", "timezone_abbr"};
	NumberText	result = NUMBER_TEXT_MAYBE;

	while ((p = memchr(p, '[', end - p)) != NULL)
	{
		char		str[1024];
		int			len = 0;

		for (p++; p < end && *p != ']' && len < (int) sizeof(str) - 1;)
		{
			char	   *next;
			long		byte = strtol(p, &next, 10);

			if (next == p)
				break;
			p = next;
			/* the length before the string doesn't matter */
			if (byte > 0)
				str[len++] = pg_tolower((unsigned char) byte);
			while (*p == ' ')
				p++;
		}
		str[len] = '\0';
		for (int i = 0; i < lengthof(words); i++)
			if (strstr(str, words[i]) != NULL)
				return NUMBER_TEXT_YES;
		/* a constant without them: another format or field */
		if (len > 0)
			result = NUMBER_TEXT_NONE;
	}
	return result;
}

/*
 * Read a node of the text form of an expression, which begins at "p" with a
 * brace.  Returns the position after it, and the type of its result if it is
 * known.
 */
static const char *
scan_node(const char *p, ExpressionInfo *info, Oid *type)
{
	const char *tag = ++p;
	size_t		taglen = strcspn(p, " {}()");
	const char *field = NULL;
	size_t		fieldlen = 0;
	int			nargs = 0;
	bool		number = false;
	Oid			function = InvalidOid;
	Oid			operator = InvalidOid;
	Oid			returning = InvalidOid;
	Oid			variant = 0;	/* of a JSON function */
	NumberText	found = NUMBER_TEXT_NONE;

#define IS_TAG(s) (taglen == strlen(s) && strncmp(tag, s, taglen) == 0)
#define IS_FIELD(s) (fieldlen == strlen(s) && strncmp(field, s, fieldlen) == 0)

	*type = InvalidOid;
	p += taglen;
	while (*p != '\0' && *p != '}')
	{
		if (*p == '{')
		{
			Oid			argtype;
			bool		is_returning = strncmp(p, "{JSONRETURNING ", 15) == 0;

			p = scan_node(p, info, &argtype);
			if (is_returning)
			{
				returning = argtype;
				continue;
			}
			nargs++;
			number |= has_oid(&info->types, argtype);
		}
		else if (*p == '\\' && p[1] != '\0')
			p += 2;
		else if (*p == ':' && p[-1] == ' ')
		{
			Oid			value;

			field = ++p;
			fieldlen = strcspn(p, " {}()");
			p += fieldlen;
			if (*p != ' ' || !isdigit((unsigned char) p[1]))
				continue;
			value = atooid(p + 1);
			if (IS_FIELD("funcid"))
				function = value;
			else if (IS_FIELD("opno"))
				operator = value;
			else if (IS_TAG("JSONEXPR") ? IS_FIELD("op") :
					 IS_TAG("JSONCONSTRUCTOREXPR") && IS_FIELD("type"))
				variant = value;
			else if (IS_TAG("JSONRETURNING") && IS_FIELD("typid"))
				*type = value;
			else if (IS_TAG("SUBSCRIPTINGREF") ? IS_FIELD("refrestype") :
					 (*type == InvalidOid && fieldlen >= 4 &&
					  (strncmp(p - 4, "type", 4) == 0 ||
					   strncmp(p - 6, "typeId", 6) == 0)))
				*type = value;
		}
		else
			p++;
	}

	if (!old_number_text)
		number = false;

	if (IS_TAG("JSONEXPR") || IS_TAG("JSONCONSTRUCTOREXPR"))
	{
		*type = returning;
		if (old_json_text &&
			(IS_TAG("JSONEXPR") ?
			 (variant == OP_JSON_QUERY && returning == OID_JSON) ||
			 ((variant == OP_JSON_QUERY || variant == OP_JSON_VALUE) &&
			  has_oid(&info->strings, returning)) :
			 variant <= CTOR_JSON_ARRAYAGG &&
			 (returning == OID_JSON || has_oid(&info->strings, returning))))
			found = NUMBER_TEXT_YES;

		/* the default formats gave the same result for most strings */
		else if (old_json_dates && IS_TAG("JSONEXPR") &&
				 variant == OP_JSON_VALUE && has_oid(&info->dates, returning))
			found = NUMBER_TEXT_MAYBE;
	}
	else if (IS_TAG("COERCEVIAIO"))
	{
		if (number && !has_oid(&info->types, *type))
			found = NUMBER_TEXT_YES;
	}
	else if (operator != InvalidOid)
	{
		if (number && (operator == OID_TEXT_ANY_CONCAT_OP ||
					   operator == OID_ANY_TEXT_CONCAT_OP))
			found = NUMBER_TEXT_YES;
		else if (has_oid(&info->user_operators, operator))
			found = NUMBER_TEXT_MAYBE;
	}
	else if (function != InvalidOid)
	{
		/* most formats give the same result as before */
		if (old_number_text && has_oid(&info->functions, function))
			found = nargs == 1 ? NUMBER_TEXT_YES : NUMBER_TEXT_MAYBE;
		else if (old_zone_abbr && has_oid(&info->zone_functions, function))
			found = find_zone_abbr(tag, p);
		else if (has_oid(&info->user_functions, function))
			found = NUMBER_TEXT_MAYBE;
	}
	info->found = Max(info->found, found);

	return *p == '}' ? p + 1 : p;
}

static void
process_number_text(DbInfo *dbinfo, PGresult *res, void *arg)
{
	ExpressionInfo info = {0};
	NumberTextDb *db = NULL;

	for (int row = 0; row < PQntuples(res); row++)
	{
		char		kind = PQgetvalue(res, row, 0)[0];
		Oid			oid = atooid(PQgetvalue(res, row, 2));
		NumberTextObject *object;

		switch (kind)
		{
			case 'T':
				add_oid(&info.types, oid);
				continue;
			case 'S':
				add_oid(&info.strings, oid);
				continue;
			case 'D':
				add_oid(&info.dates, oid);
				continue;
			case 'F':
				add_oid(&info.functions, oid);
				continue;
			case 'Z':
				add_oid(&info.zone_functions, oid);
				continue;
			case 'U':
				add_oid(&info.user_functions, oid);
				continue;
			case 'O':
				add_oid(&info.user_operators, oid);
				continue;
		}

		info.found = NUMBER_TEXT_NONE;
		for (const char *p = PQgetvalue(res, row, 7); *p;)
		{
			Oid			type;

			if (*p == '{')
				p = scan_node(p, &info, &type);
			else
				p++;
		}
		if (info.found == NUMBER_TEXT_NONE)
			continue;

		if (db == NULL)
		{
			db = pg_malloc0_object(NumberTextDb);
			db->db_name = pg_strdup(dbinfo->db_name);
			db->last = &db->first;
			db->next = affected_dbs;
			affected_dbs = db;
		}
		object = pg_malloc0_object(NumberTextObject);
		object->kind = kind;
		object->relid = oid;
		object->attnum = pg_strdup(PQgetvalue(res, row, 3));
		object->nspname = pg_strdup(PQgetvalue(res, row, 4));
		object->relname = pg_strdup(PQgetvalue(res, row, 5));
		object->name = pg_strdup(PQgetvalue(res, row, 6));
		object->found = info.found;
		*db->last = object;
		db->last = &object->next;
	}

	pg_free(info.types.oids);
	pg_free(info.strings.oids);
	pg_free(info.dates.oids);
	pg_free(info.functions.oids);
	pg_free(info.zone_functions.oids);
	pg_free(info.user_functions.oids);
	pg_free(info.user_operators.oids);
}

/*
 * Is this a cluster in Oracle mode that writes numbers, or JSON, as PostgreSQL
 * does?
 */
static bool
has_old_text(ClusterInfo *cluster)
{
	PGconn	   *conn;
	PGresult   *res;

	if (!cluster->controldata.database_mode_is_oracle)
		return false;

	/* the functions that the new way needs */
	conn = connectToServer(cluster, "template1");
	res = executeQueryOrDie(conn,
							"SELECT pg_catalog.count(*) FILTER (WHERE proname = 'ora_number_to_text'), "
							"       pg_catalog.count(*) FILTER (WHERE proname = 'ora_json_compact') "
							"FROM pg_catalog.pg_proc "
							"WHERE pronamespace = 'pg_catalog'::pg_catalog.regnamespace");
	old_number_text = strcmp(PQgetvalue(res, 0, 0), "0") == 0;
	old_json_text = strcmp(PQgetvalue(res, 0, 1), "0") == 0;
	old_json_dates = old_json_text ||
		cluster->controldata.cat_ver < JSON_DATES_CAT_VER;
	old_zone_abbr = old_json_text ||
		cluster->controldata.cat_ver < TIMEZONE_ABBR_CAT_VER;
	PQclear(res);
	PQfinish(conn);
	return old_number_text || old_json_text || old_json_dates || old_zone_abbr;
}

/*
 * check_for_number_text()
 *
 * Find the objects in the old cluster.  Rows that may be in the wrong partition
 * are a reason not to upgrade, as nothing can be done about it afterwards
 * without moving the rows.
 */
void
check_for_number_text(ClusterInfo *cluster)
{
	UpgradeTask *task;
	char		path[MAXPGPATH];
	FILE	   *file = NULL;

	prep_status("Checking for values that are converted to strings");

	if (!has_old_text(cluster))
	{
		check_ok();
		return;
	}

	task = upgrade_task_create();
	upgrade_task_add_step(task, number_text_query, process_number_text, true, NULL);
	upgrade_task_run(task, cluster);
	upgrade_task_free(task);

	snprintf(path, sizeof(path), "%s/%s", log_opts.basedir, "partitions_number_text.txt");
	for (NumberTextDb *db = affected_dbs; db; db = db->next)
	{
		bool		db_used = false;

		for (NumberTextObject *object = db->first; object; object = object->next)
		{
			if (object->kind != 'p' || object->found != NUMBER_TEXT_YES)
				continue;
			if (file == NULL && (file = fopen_priv(path, "w")) == NULL)
				pg_fatal("could not open file \"%s\": %m", path);
			if (!db_used)
				fprintf(file, "In database: %s\n", db->db_name);
			db_used = true;
			fprintf(file, "  %s.%s\n", object->nspname, object->relname);
		}
	}
	if (file)
	{
		fclose(file);
		pg_log(PG_REPORT, "fatal");
		pg_fatal("Your installation contains partitioned tables whose partition key converts\n"
				 "numbers, intervals or JSON to strings.  Such a string has changed, for example\n"
				 "from 0.5 to .5 or from t to true, so rows can belong to another partition than the one that\n"
				 "has them, and queries would not find them.  Dump these tables, drop them,\n"
				 "and restore them after the upgrade.\n"
				 "A list of these tables is in the file:\n"
				 "    %s", path);
	}

	if (affected_dbs == NULL)
	{
		check_ok();
		return;
	}

	report_status(PG_WARNING, "warning");
	if (user_opts.check)
		pg_log(PG_WARNING, "\n"
			   "Your installation contains indexes, constraints, generated columns or other\n"
			   "objects that convert numbers, intervals or JSON to strings.  Such a string has\n"
			   "changed, for example from 0.5 to .5 or from t to true, so they must be rebuilt\n"
			   "or checked again.  After upgrading, you will be given a script that does this.");
}

/* ALTER TABLE ... SET EXPRESSION with the expression as the new server shows it */
static void
write_generated_column(FILE *script, PGconn *conn, const NumberTextObject *object)
{
	PGresult   *res;

	res = executeQueryOrDie(conn,
							"SELECT pg_catalog.pg_get_expr(adbin, adrelid) "
							"FROM pg_catalog.pg_attrdef WHERE adrelid = %u AND adnum = %s",
							object->relid, object->attnum);
	if (PQntuples(res) != 1)
		pg_fatal("could not find the expression of column \"%s\" of table \"%s.%s\"",
				 object->name, object->nspname, object->relname);
	fprintf(script, "ALTER TABLE ONLY %s.%s ALTER COLUMN %s SET EXPRESSION AS (%s);\n",
			quote_identifier(object->nspname), quote_identifier(object->relname),
			quote_identifier(object->name), PQgetvalue(res, 0, 0));
	PQclear(res);
}

static void
write_command(FILE *script, const char *command, const char *nspname,
			  const char *relname)
{
	fprintf(script, "%s %s.%s;\n", command, quote_identifier(nspname),
			quote_identifier(relname));
}

static void
write_validation(FILE *script, const char *command, const NumberTextObject *object)
{
	fprintf(script, "%s %s.%s VALIDATE CONSTRAINT %s;\n", command,
			quote_identifier(object->nspname), quote_identifier(object->relname),
			quote_identifier(object->name));
}

/*
 * invalidate_number_text()
 *
 * Mark indexes and constraints in the new cluster as invalid, and write a script
 * to repair everything.
 */
void
invalidate_number_text(ClusterInfo *cluster)
{
	char	   *output_path = "rebuild_number_text.sql";
	FILE	   *script;

	if (affected_dbs == NULL)
		return;

	prep_status("Invalidating strings made of other values");

	if ((script = fopen_priv(output_path, "w")) == NULL)
		pg_fatal("could not open file \"%s\": %m", output_path);

	for (NumberTextDb *db = affected_dbs; db; db = db->next)
	{
		PGconn	   *conn = connectToServer(cluster, db->db_name);
		PQExpBufferData buf;

		PQclear(executeQueryOrDie(conn, "SET ivorysql.compatible_mode = oracle"));
		PQclear(executeQueryOrDie(conn, "SET ivorysql.identifier_case_switch = normal"));

		initPQExpBuffer(&buf);
		appendPsqlMetaConnect(&buf, db->db_name);
		fputs(buf.data, script);
		fputs("SET ivorysql.compatible_mode = oracle;\n"
			  "SET ivorysql.identifier_case_switch = normal;\n", script);

		for (NumberTextObject *object = db->first; object; object = object->next)
		{
			/* only an index uses the strings of its table without checking them */
			if (object->kind == 'i')
				PQclear(executeQueryOrDie(conn,
										  "UPDATE pg_catalog.pg_index SET indisvalid = false "
										  "WHERE indexrelid = %u", object->relid));
			else if (object->kind == 'c' || object->kind == 'd')
			{
				char	   *name = PQescapeLiteral(conn, object->name, strlen(object->name));

				PQclear(executeQueryOrDie(conn,
										  "UPDATE pg_catalog.pg_constraint SET convalidated = false "
										  "WHERE contype = 'c' AND conenforced AND %s = %u AND conname = %s",
										  object->kind == 'c' ? "conrelid" : "contypid",
										  object->relid, name));
				PQfreemem(name);
			}
		}

		/* The values of generated columns first, which others can depend on */
		for (NumberTextObject *object = db->first; object; object = object->next)
			if (object->kind == 'g')
				write_generated_column(script, conn, object);
		for (NumberTextObject *object = db->first; object; object = object->next)
			if (object->kind == 'i')
				write_command(script, "REINDEX INDEX", object->nspname, object->relname);
		for (NumberTextObject *object = db->first; object; object = object->next)
		{
			if (object->kind == 'c')
				write_validation(script, "ALTER TABLE", object);
			else if (object->kind == 'd')
				write_validation(script, "ALTER DOMAIN", object);
		}
		/* statistics of these expressions; an index is in the schema of its table */
		for (NumberTextObject *object = db->first; object; object = object->next)
		{
			if (object->kind == 'i')
				write_command(script, "ANALYZE", object->nspname, object->name);
			else if (object->kind == 's')
				write_command(script, "ANALYZE", object->nspname, object->relname);
		}
		for (NumberTextObject *object = db->first; object; object = object->next)
		{
			if (object->kind == 'm')
				write_command(script, "-- This one has old strings until you refresh it:\n"
							  "-- REFRESH MATERIALIZED VIEW", object->nspname, object->relname);
			else if (object->kind == 'p')
				write_command(script, "-- Check whether the partition key converts numbers to strings:\n"
							  "-- TABLE", object->nspname, object->relname);
		}

		termPQExpBuffer(&buf);
		PQfinish(conn);
	}
	fclose(script);

	report_status(PG_WARNING, "warning");
	pg_log(PG_WARNING, "\n"
		   "Your installation contains indexes, constraints, generated columns or other\n"
		   "objects that convert numbers, intervals or JSON to strings.  Such a string has\n"
		   "changed, for example from 0.5 to .5 or from t to true.  The file\n"
		   "    %s\n"
		   "when executed by psql by the database superuser will rebuild these indexes and\n"
		   "columns and check the constraints; until then, the indexes will not be used,\n"
		   "and queries can miss rows if they compare such a generated column.",
		   output_path);
}
