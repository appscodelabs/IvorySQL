/*
 * Oracle's data dictionary: the views USER_*, ALL_* and DBA_*, the V$ views,
 * and some others that client drivers and tools query.
 *
 * Conventions:
 *
 * - Names are shown as Oracle shows them, see ora_dict_name() in
 *   sysview_functions.c, so that  WHERE table_name = 'EMP'  works.
 * - OWNER is the role that owns the object, not its schema.  Objects in the
 *   schema sys belong to SYS.
 * - The system catalogs in pg_catalog and information_schema, and temporary
 *   objects of other sessions, are not shown.
 * - The names, the order and the types of the columns are those of Oracle 19c.
 *   Columns without an equivalent are NULL, or have the value that describes
 *   what happens here.
 * - USER_ views show what belongs to the current user, ALL_ views what the
 *   current user has any right on, and DBA_ views everything.  Everybody may
 *   read the DBA_ and V$ views, because they show nothing that the catalogs
 *   don't show to the same user.  Where a catalog hides something, as pg_stats
 *   does for columns that the user may not read, the views hide it too.
 *   Therefore they must call functions that check the rights of the current
 *   user, and not read protected tables with the rights of their owner.
 * - view_security--1.1--1.2.sql makes security barriers of the ALL_ and USER_
 *   views.
 */

CREATE FUNCTION sys._ora_name(pg_catalog.name) RETURNS sys.oravarcharbyte
AS 'MODULE_PATHNAME', 'ora_dict_name'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE LEAKPROOF;

CREATE FUNCTION sys._ora_owner(owner pg_catalog.oid, namespace pg_catalog.oid)
RETURNS sys.oravarcharbyte
AS 'MODULE_PATHNAME', 'ora_dict_owner'
LANGUAGE C STABLE STRICT PARALLEL SAFE LEAKPROOF;

CREATE FUNCTION sys._ora_data_type(typid pg_catalog.oid, typmod pg_catalog.int4)
RETURNS sys.oravarcharbyte
AS 'MODULE_PATHNAME', 'ora_dict_data_type'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_data_type_owner(typid pg_catalog.oid)
RETURNS sys.oravarcharbyte
AS 'MODULE_PATHNAME', 'ora_dict_data_type_owner'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

/* which: l = length, p = precision, s = scale, c = length in characters */
CREATE FUNCTION sys._ora_type_size(typid pg_catalog.oid, typmod pg_catalog.int4, which pg_catalog.text)
RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_dict_type_size'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_char_used(typid pg_catalog.oid) RETURNS sys.oravarcharbyte
AS 'MODULE_PATHNAME', 'ora_dict_char_used'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_is_pipelined(func pg_catalog.oid) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_dict_is_pipelined'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_date(pg_catalog.timestamptz) RETURNS sys.oradate
AS 'MODULE_PATHNAME', 'ora_dict_date'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_shows_schema(namespace pg_catalog.oid) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_dict_shows_schema'
LANGUAGE C STABLE STRICT PARALLEL RESTRICTED;

CREATE FUNCTION sys._ora_rel_visible(rel pg_catalog.oid, namespace pg_catalog.oid, owner pg_catalog.oid)
RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_dict_rel_visible'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_partition_position(parent pg_catalog.oid, partition pg_catalog.oid)
RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_dict_partition_position'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

/* An identifier, with or without quotes, as the views show the name */
CREATE FUNCTION sys._ora_identifier(pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE sql STABLE PARALLEL SAFE
RETURN CASE
	WHEN $1 !~ '^"' THEN sys._ora_name(pg_catalog.lower($1)::pg_catalog.name)::pg_catalog.text
	WHEN pg_catalog.current_setting('ivorysql.identifier_case_switch') = 'interchange' THEN pg_catalog.btrim($1, '"')
	ELSE sys._ora_name(pg_catalog.btrim($1, '"')::pg_catalog.name)::pg_catalog.text END;

/* Whether an object belongs to the current user, for the USER_ views */
CREATE FUNCTION sys._ora_is_mine(owner pg_catalog.oid, namespace pg_catalog.oid)
RETURNS pg_catalog.bool
LANGUAGE sql STABLE PARALLEL SAFE
RETURN pg_catalog.pg_get_userbyid(owner) OPERATOR(pg_catalog.=) current_user
	AND namespace OPERATOR(pg_catalog.<>) 9900::pg_catalog.oid;

/*
 * Is this the hidden function that holds the body of a trigger?  Such a
 * function has the names of the OLD and NEW rows, or another mark, in probin,
 * which is otherwise only used by functions in C (language 13).
 */
CREATE FUNCTION sys._ora_is_inline_trigger(rettype pg_catalog.oid, lang pg_catalog.oid, probin pg_catalog.text)
RETURNS pg_catalog.bool
LANGUAGE sql IMMUTABLE PARALLEL SAFE
RETURN rettype IN (2279, 3838) AND lang <> 13 AND probin IS NOT NULL;

/* Does a trigger ON SCHEMA still belong to the owner of the schema? */
CREATE FUNCTION sys._ora_system_trigger_is_active(trigger pg_catalog.oid) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_system_trigger_is_active'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

/* Is a column of a view one of a table that is NOT NULL there? */
CREATE FUNCTION sys._ora_view_column_not_null(view pg_catalog.oid, attnum pg_catalog.int2) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_dict_view_column_not_null'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

/* Do all types in the signature of a routine exist? */
CREATE FUNCTION sys._ora_routine_is_valid(routine pg_catalog.oid) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_dict_routine_is_valid'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

/*
 * The name of a partition.  CREATE TABLE ... PARTITION BY (...) stores it as an
 * option of the partition; see ora_partition.c.
 */
CREATE FUNCTION sys._ora_partition_name(relname pg_catalog.name, options pg_catalog.text[])
RETURNS pg_catalog.text
LANGUAGE sql STABLE PARALLEL SAFE
RETURN sys._ora_name(COALESCE((SELECT o.option_value FROM pg_catalog.pg_options_to_table(options) o
	WHERE o.option_name = 'partition_name'), relname::pg_catalog.text)::pg_catalog.name);

/*
 * The text of a default.  The cast that PostgreSQL adds to a literal is left
 * out, and SYSDATE and so on are shown as they were written.
 */
CREATE FUNCTION sys._ora_default_text(expr pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE
RETURN CASE
	WHEN expr ~ '^''-[0-9.]+''::(integer|bigint|smallint|(sys\.)?number|numeric|pg_catalog\.(int[248]|numeric))(\([0-9, -]+\))?$' THEN
		pg_catalog.substring(expr, '^''([^'']*)')
	WHEN expr ~ '^''([^'']|'''')*''::[a-z0-9_ ."]+(\([0-9, ]+\))?$' THEN
		pg_catalog.substring(expr, '^(''(?:[^'']|'''')*'')::')
	WHEN expr ~ '^\(?-?[0-9.]+\)?::[a-z0-9_ ."]+(\([0-9, ]+\))?$' THEN
		pg_catalog.substring(expr, '^\(?(-?[0-9.]+)')
	WHEN expr ~ '^\(?(sys\.)?"user"\(\)\)?::(sys\.)?[a-z0-9]+(\(128( byte)?\))?$' THEN 'USER'
	WHEN expr ~* '^(sys\.)?"?(sysdate|systimestamp)"?\(\)$' THEN
		pg_catalog.upper(pg_catalog.substring(pg_catalog.lower(expr), '(sysdate|systimestamp)'))
	/* an expression without a string, in which this could be something else */
	WHEN expr ~* '\m(sysdate|systimestamp)"?\(\)' AND expr !~ '''' THEN
		pg_catalog.regexp_replace(pg_catalog.regexp_replace(pg_catalog.regexp_replace(pg_catalog.regexp_replace(expr,
			'(sys\.)?("sysdate"|\msysdate)\(\)', 'SYSDATE', 'gi'),
			'(sys\.)?("systimestamp"|\msystimestamp)\(\)', 'SYSTIMESTAMP', 'gi'),
			'\((-?[0-9.]+)\)::(sys\.)?(number|numeric|integer)\M', '\1', 'g'),
			'^\(([^()]*)\)$', '\1')
	ELSE expr END;

/*
 * Create the views USER_x, ALL_x and DBA_x.
 *
 * "columns" has a line with the name, the type and the value of each column; a
 * line that starts with white space continues the one before.  "source" is the
 * FROM and WHERE clause.  The columns are defined once, in the view _ora_x,
 * which has these columns in addition:
 *
 * _mine     whether the object belongs to the current user
 * _visible  whether the current user may see it in ALL_x
 *
 * and others whose names start with "_".  The columns in "not_in_user" are
 * left out of USER_x.  The names of columns are not quoted, because that would
 * change their case if ivorysql.identifier_case_switch is "interchange".
 */
CREATE FUNCTION sys._ora_create_dictionary_views(family pg_catalog.text,
	description pg_catalog.text, columns pg_catalog.text, source pg_catalog.text,
	not_in_user pg_catalog.text[] DEFAULT '{owner}')
RETURNS void
LANGUAGE plpgsql
SET search_path TO pg_catalog
AS $$
DECLARE
	line pg_catalog.text;
	parts pg_catalog.text[];
	expressions pg_catalog.text[];
	names pg_catalog.text[];
	scope pg_catalog.text;
	typename pg_catalog.text;
	viewname pg_catalog.text;
BEGIN
	FOR line IN SELECT pg_catalog.regexp_split_to_table(pg_catalog.btrim(columns, E'\n'), '\n(?=\S)') LOOP
		parts := pg_catalog.regexp_match(line, '^(\S+)\s+(\S+)\s+(.*)$');
		IF parts IS NULL THEN
			RAISE EXCEPTION 'invalid column of dictionary view %: %', family, line;
		END IF;
		IF pg_catalog.starts_with(parts[1], '_') THEN
			typename := parts[2];
		ELSE
			names := names || parts[1];
			typename := CASE pg_catalog.split_part(parts[2], '(', 1)
				WHEN 'varchar2' THEN pg_catalog.replace(parts[2], 'varchar2', 'sys.oravarcharbyte')
				WHEN 'char' THEN pg_catalog.replace(parts[2], 'char', 'sys.oracharbyte')
				WHEN 'date' THEN 'sys.oradate'
				ELSE 'sys.' || parts[2] END;
		END IF;
		expressions := expressions || pg_catalog.format('(%s)::%s AS %s', parts[3], typename, parts[1]);
	END LOOP;

	EXECUTE pg_catalog.format('CREATE VIEW sys.%I AS SELECT %s %s',
		'_ora_' || family, pg_catalog.array_to_string(expressions, ', '), source);

	FOREACH scope IN ARRAY ARRAY['user', 'all', 'dba'] LOOP
		viewname := scope || '_' || family;
		EXECUTE pg_catalog.format('CREATE VIEW sys.%I AS SELECT %s FROM sys.%I v %s',
			viewname,
			(SELECT pg_catalog.string_agg('v.' || n, ', ' ORDER BY i)
			 FROM pg_catalog.unnest(names) WITH ORDINALITY u(n, i)
			 WHERE scope <> 'user' OR n <> ALL (not_in_user)),
			'_ora_' || family,
			CASE scope WHEN 'user' THEN 'WHERE _mine' WHEN 'all' THEN 'WHERE _visible' ELSE '' END);
		EXECUTE pg_catalog.format('GRANT SELECT ON sys.%I TO PUBLIC', viewname);
		EXECUTE pg_catalog.format('COMMENT ON VIEW sys.%I IS %L', viewname,
			pg_catalog.format(description, CASE scope WHEN 'user' THEN 'owned by the user'
				WHEN 'all' THEN 'accessible to the user' ELSE 'in the database' END));
	END LOOP;
END
$$;

/*
 * These views had other names, types or orders of columns than in Oracle:
 * names of sequences were in lower case, flags were of type boolean, and the
 * owner was a regrole or the schema.
 */
DROP VIEW sys.user_sequences, sys.all_sequences, sys.dba_sequences,
	sys.user_views, sys.all_views, sys.dba_views,
	sys.user_cons_columns, sys.all_cons_columns, sys.dba_cons_columns,
	sys.user_procedures, sys.all_procedures, sys.dba_procedures,
	sys.user_source, sys.all_source, sys.dba_source,
	sys.all_tab_columns,
	sys.user_arguments, sys.all_arguments, sys.dba_arguments, sys._ora_arguments,
	sys.v$session, sys.v$process, sys.v$parameter;
DROP FUNCTION sys._ora_src_count(pg_catalog.oid),
	sys._ora_package_source(pg_catalog.name, pg_catalog.text, pg_catalog.text),
	sys._ora_source_package_name_matches(pg_catalog.text, pg_catalog.text, pg_catalog.text);

/*
 * All objects.  The pair (classid, oid) identifies them in pg_depend; it is
 * not unique, because a materialized view is also a table, and the body of a
 * package is a second object.  "extra" marks the additional rows.
 */
CREATE VIEW sys._ora_object_list AS
SELECT 'pg_class'::pg_catalog.regclass::pg_catalog.oid AS classid, c.oid,
	c.relname AS name, NULL::pg_catalog.text AS subname,
	CASE c.relkind WHEN 'v' THEN 'VIEW' WHEN 'm' THEN 'MATERIALIZED VIEW'
		WHEN 'S' THEN 'SEQUENCE' ELSE 'TABLE' END AS type,
	1 AS name_class, c.relowner AS owner, c.relnamespace AS namespace,
	c.relpersistence IN ('t', 'g') AS temporary,
	CASE WHEN c.relkind = 'v' AND EXISTS (SELECT 1 FROM pg_catalog.pg_force_view f WHERE f.fvoid = c.oid)
		THEN 'INVALID' ELSE 'VALID' END AS status,
	sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner) AS visible,
	false AS extra, false AS is_public
FROM pg_catalog.pg_class c
WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm', 'S') AND NOT c.relispartition
	AND NOT (c.relkind = 'S' AND c.relhasrowid)	-- numbers the rows of a table
UNION ALL
SELECT 'pg_class'::pg_catalog.regclass, c.oid, c.relname, NULL, 'TABLE', 1, c.relowner,
	c.relnamespace, false, 'VALID', sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner), true, false
FROM pg_catalog.pg_class c
WHERE c.relkind = 'm'
UNION ALL
SELECT 'pg_class'::pg_catalog.regclass, c.oid, c.relname, NULL, 'INDEX', 4, c.relowner,
	c.relnamespace, c.relpersistence IN ('t', 'g'), 'VALID',
	sys._ora_rel_visible(i.indrelid, c.relnamespace, c.relowner), false, false
FROM pg_catalog.pg_class c JOIN pg_catalog.pg_index i ON i.indexrelid = c.oid
WHERE c.relkind IN ('i', 'I') AND NOT c.relispartition
	AND NOT (i.indisunique AND i.indkey::pg_catalog.text = '-7')	-- belongs to a table WITH ROWID
UNION ALL
SELECT 'pg_class'::pg_catalog.regclass, c.oid, r.relname, sys._ora_partition_name(c.relname, c.reloptions),
	CASE WHEN c.relkind IN ('i', 'I') THEN 'INDEX' ELSE 'TABLE' END
		|| CASE WHEN p.relispartition THEN ' SUBPARTITION' ELSE ' PARTITION' END,
	CASE WHEN c.relkind IN ('i', 'I') THEN 4 ELSE 1 END, r.relowner, r.relnamespace, false, 'VALID',
	sys._ora_rel_visible(COALESCE(x.indrelid, r.oid), r.relnamespace, r.relowner), false, false
FROM pg_catalog.pg_class c
JOIN pg_catalog.pg_inherits h ON h.inhrelid = c.oid
JOIN pg_catalog.pg_class p ON p.oid = h.inhparent
JOIN pg_catalog.pg_class r ON r.oid = pg_catalog.pg_partition_root(c.oid)
LEFT JOIN pg_catalog.pg_index x ON x.indexrelid = r.oid
WHERE c.relispartition
UNION ALL
SELECT 'pg_proc'::pg_catalog.regclass, p.oid, p.proname, NULL,
	CASE p.prokind WHEN 'p' THEN 'PROCEDURE' ELSE 'FUNCTION' END, 1, p.proowner,
	p.pronamespace, false, CASE WHEN sys._ora_routine_is_valid(p.oid) THEN 'VALID' ELSE 'INVALID' END,
	pg_catalog.pg_has_role(p.proowner, 'USAGE')
		OR (pg_catalog.has_schema_privilege(p.pronamespace, 'USAGE')
			AND pg_catalog.has_function_privilege(p.oid, 'EXECUTE')), false, false
FROM pg_catalog.pg_proc p
WHERE NOT sys._ora_is_inline_trigger(p.prorettype, p.prolang, p.probin)
UNION ALL
SELECT 'pg_package'::pg_catalog.regclass, k.oid, k.pkgname, NULL,
	CASE WHEN k.pkgtypeoid = 0 THEN 'PACKAGE' ELSE 'TYPE' END, 1, k.pkgowner,
	k.pkgnamespace, false, 'VALID',
	pg_catalog.pg_has_role(k.pkgowner, 'USAGE')
		OR (pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
			AND (pg_catalog.has_package_privilege(k.oid, 'EXECUTE')
				OR (k.pkgtypeoid <> 0 AND pg_catalog.has_type_privilege(k.pkgtypeoid, 'USAGE')))), false, false
FROM pg_catalog.pg_package k
UNION ALL
SELECT 'pg_package_body'::pg_catalog.regclass, b.oid, k.pkgname, NULL,
	CASE WHEN k.pkgtypeoid = 0 THEN 'PACKAGE BODY' ELSE 'TYPE BODY' END, 2, k.pkgowner,
	k.pkgnamespace, false, 'VALID', pg_catalog.pg_has_role(k.pkgowner, 'USAGE'), false, false
FROM pg_catalog.pg_package k JOIN pg_catalog.pg_package_body b ON b.pkgoid = k.oid
UNION ALL
SELECT 'pg_type'::pg_catalog.regclass, t.oid, t.typname, NULL, 'TYPE', 1, t.typowner,
	t.typnamespace, false, 'VALID',
	pg_catalog.pg_has_role(t.typowner, 'USAGE')
		OR (pg_catalog.has_schema_privilege(t.typnamespace, 'USAGE')
			AND pg_catalog.has_type_privilege(t.oid, 'USAGE')), false, false
FROM pg_catalog.pg_type t LEFT JOIN pg_catalog.pg_class c ON c.oid = t.typrelid
WHERE (c.relkind = 'c' OR t.typcollkind <> 'n')
	AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_package k WHERE k.pkgtypeoid = t.oid)
UNION ALL
SELECT 'pg_trigger'::pg_catalog.regclass, t.oid, t.tgname, NULL, 'TRIGGER', 3, c.relowner,
	c.relnamespace, false, 'VALID', sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner), false, false
FROM pg_catalog.pg_trigger t JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid
WHERE NOT t.tgisinternal AND t.tgparentid = 0
UNION ALL
SELECT 'pg_system_trigger'::pg_catalog.regclass, t.oid, t.stgname, NULL, 'TRIGGER', 3, t.stgowner,
	t.stgnamespace, false, 'VALID', pg_catalog.pg_has_role(t.stgowner, 'USAGE'), false, false
FROM pg_catalog.pg_system_trigger t
UNION ALL
/* 2200 is any schema that the views show, as public synonyms have none */
SELECT 'pg_synonym'::pg_catalog.regclass, s.oid, s.synname, NULL, 'SYNONYM', 1, s.synowner,
	CASE WHEN s.synnamespace = 0 THEN 2200 ELSE s.synnamespace END, false, 'VALID',
	s.synnamespace = 0 OR pg_catalog.pg_has_role(s.synowner, 'USAGE')
		OR pg_catalog.has_schema_privilege(s.synnamespace, 'USAGE'), false, s.synnamespace = 0
FROM pg_catalog.pg_synonym s;

SELECT sys._ora_create_dictionary_views('objects', 'Objects %s',
$c$
owner             varchar2(128) CASE WHEN o.is_public THEN 'PUBLIC' ELSE sys._ora_owner(o.owner, o.namespace) END
object_name       varchar2(128) sys._ora_name(o.name)
subobject_name    varchar2(128) o.subname
object_id         number        o.oid::pg_catalog.int8
data_object_id    number        CASE WHEN o.classid = 'pg_class'::pg_catalog.regclass AND NOT (o.temporary AND o.type = 'TABLE')
	THEN NULLIF(pg_catalog.pg_relation_filenode(o.oid), 0)::pg_catalog.int8 END
object_type       varchar2(23)  o.type
created           date          NULL
last_ddl_time     date          NULL
timestamp         varchar2(19)  NULL
status            varchar2(7)   o.status
temporary         varchar2(1)   CASE WHEN o.temporary THEN 'Y' ELSE 'N' END
generated         varchar2(1)   'N'
secondary         varchar2(1)   'N'
namespace         number        o.name_class
edition_name      varchar2(128) NULL
sharing           varchar2(18)  'NONE'
editionable       varchar2(1)   NULL
oracle_maintained varchar2(1)   CASE WHEN o.namespace = 9900 THEN 'Y' ELSE 'N' END
application       varchar2(1)   'N'
default_collation varchar2(100) NULL
duplicated        varchar2(1)   'N'
sharded           varchar2(1)   'N'
created_appid     number        NULL
created_vsnid     number        NULL
modified_appid    number        NULL
modified_vsnid    number        NULL
_mine boolean sys._ora_is_mine(o.owner, o.namespace)
	AND NOT o.is_public
_visible boolean o.visible
$c$, 'FROM sys._ora_object_list o WHERE sys._ora_shows_schema(o.namespace)');

SELECT sys._ora_create_dictionary_views('tables', 'Tables %s',
$c$
owner                     varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
table_name                varchar2(128) sys._ora_name(c.relname)
tablespace_name           varchar2(30)  CASE WHEN c.relkind NOT IN ('p', 'f') AND c.relpersistence NOT IN ('t', 'g') THEN (SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
		WHERE s.oid = COALESCE(NULLIF(c.reltablespace, 0), (SELECT d.dattablespace FROM pg_catalog.pg_database d
			WHERE d.datname = pg_catalog.current_database()))) END
cluster_name              varchar2(128) NULL
iot_name                  varchar2(128) NULL
status                    varchar2(8)   'VALID'
pct_free                  number        CASE WHEN c.relkind IN ('r', 'm') THEN 100 - COALESCE((SELECT o.option_value::pg_catalog.int4
		FROM pg_catalog.pg_options_to_table(c.reloptions) o WHERE o.option_name = 'fillfactor'), 100) END
pct_used                  number        NULL
ini_trans                 number        NULL
max_trans                 number        NULL
initial_extent            number        NULL
next_extent               number        NULL
min_extents               number        NULL
max_extents               number        NULL
pct_increase              number        NULL
freelists                 number        NULL
freelist_groups           number        NULL
logging                   varchar2(3)   CASE WHEN c.relkind = 'p' THEN NULL WHEN c.relpersistence = 'p' THEN 'YES' ELSE 'NO' END
backed_up                 varchar2(1)   'N'
num_rows                  number        CASE WHEN c.reltuples >= 0 THEN c.reltuples::pg_catalog.int8 END
blocks                    number        CASE WHEN c.reltuples >= 0 AND c.relkind <> 'p' THEN c.relpages END
empty_blocks              number        NULL
avg_space                 number        NULL
chain_cnt                 number        NULL
avg_row_len               number        NULL
avg_space_freelist_blocks number        NULL
num_freelist_blocks       number        NULL
degree                    varchar2(10)  '1'
instances                 varchar2(10)  '1'
cache                     varchar2(5)   'N'
table_lock                varchar2(8)   'ENABLED'
sample_size               number        NULL
last_analyzed             date          sys._ora_date(COALESCE(GREATEST(pg_catalog.pg_stat_get_last_analyze_time(c.oid),
		pg_catalog.pg_stat_get_last_autoanalyze_time(c.oid)),
	pg_catalog.pg_stat_get_last_analyze_time(c.oid), pg_catalog.pg_stat_get_last_autoanalyze_time(c.oid)))
partitioned               varchar2(3)   CASE WHEN c.relkind = 'p' THEN 'YES' ELSE 'NO' END
iot_type                  varchar2(12)  NULL
temporary                 varchar2(1)   CASE WHEN c.relpersistence IN ('t', 'g') THEN 'Y' ELSE 'N' END
secondary                 varchar2(1)   'N'
nested                    varchar2(3)   'NO'
buffer_pool               varchar2(7)   NULL
flash_cache               varchar2(7)   NULL
cell_flash_cache          varchar2(7)   NULL
row_movement              varchar2(8)   CASE WHEN c.relkind = 'p' THEN 'ENABLED' ELSE 'DISABLED' END
global_stats              varchar2(3)   CASE WHEN c.reltuples >= 0 THEN 'YES' ELSE 'NO' END
user_stats                varchar2(3)   'NO'
duration                  varchar2(15)  CASE WHEN c.relpersistence = 'g' THEN (SELECT CASE pg_catalog.lower(o.option_value) WHEN 'preserve' THEN 'SYS$SESSION' ELSE 'SYS$TRANSACTION' END
		FROM pg_catalog.pg_options_to_table(c.reloptions) o WHERE o.option_name = 'global_temporary') END
skip_corrupt              varchar2(8)   'DISABLED'
monitoring                varchar2(3)   'YES'
cluster_owner             varchar2(128) NULL
dependencies              varchar2(8)   'DISABLED'
compression               varchar2(8)   CASE WHEN c.relkind <> 'p' THEN 'DISABLED' END
compress_for              varchar2(30)  NULL
dropped                   varchar2(3)   'NO'
read_only                 varchar2(3)   'NO'
segment_created           varchar2(3)   CASE WHEN c.relkind IN ('p', 'f') THEN 'N/A' ELSE 'YES' END
result_cache              varchar2(7)   'DEFAULT'
clustering                varchar2(3)   'NO'
activity_tracking         varchar2(23)  NULL
dml_timestamp             varchar2(25)  NULL
has_identity              varchar2(3)   CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_attribute a WHERE a.attrelid = c.oid
		AND a.attidentity IN ('a', 'd', 'i', 'o', 'n') AND NOT a.attisdropped) THEN 'YES' ELSE 'NO' END
container_data            varchar2(3)   'NO'
inmemory                  varchar2(8)   'DISABLED'
inmemory_priority         varchar2(8)   NULL
inmemory_distribute       varchar2(15)  NULL
inmemory_compression      varchar2(17)  NULL
inmemory_duplicate        varchar2(13)  NULL
default_collation         varchar2(100) NULL
duplicated                varchar2(1)   'N'
sharded                   varchar2(1)   'N'
external                  varchar2(3)   CASE WHEN c.relkind = 'f' THEN 'YES' ELSE 'NO' END
hybrid                    varchar2(3)   'NO'
cellmemory                varchar2(24)  NULL
containers_default        varchar2(3)   'NO'
container_map             varchar2(3)   'NO'
extended_data_link        varchar2(3)   'NO'
extended_data_link_map    varchar2(3)   'NO'
inmemory_service          varchar2(12)  NULL
inmemory_service_name     varchar2(1000) NULL
container_map_object      varchar2(3)   'NO'
memoptimize_read          varchar2(8)   'DISABLED'
memoptimize_write         varchar2(8)   'DISABLED'
has_sensitive_column      varchar2(3)   'NO'
admit_null                varchar2(3)   'NO'
data_link_dml_enabled     varchar2(3)   'NO'
logical_replication       varchar2(8)   'ENABLED'
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
WHERE c.relkind IN ('r', 'p', 'f', 'm') AND NOT c.relispartition
	AND sys._ora_shows_schema(c.relnamespace)$s$);

/*
 * The columns of tables and views.  *_TAB_COLS has hidden columns too, but
 * there are none here, so it only has more columns than *_TAB_COLUMNS.
 * Statistics are shown under the same conditions as in pg_stats.
 */
SELECT sys._ora_create_dictionary_views('tab_cols', 'Columns of tables and views %s',
$c$
owner                varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
table_name           varchar2(128) sys._ora_name(c.relname)
column_name          varchar2(128) sys._ora_name(a.attname)
data_type            varchar2(128) sys._ora_data_type(a.atttypid, a.atttypmod)
data_type_mod        varchar2(3)   NULL
data_type_owner      varchar2(128) sys._ora_data_type_owner(a.atttypid)
data_length          number        sys._ora_type_size(a.atttypid, a.atttypmod, 'l')
data_precision       number        sys._ora_type_size(a.atttypid, a.atttypmod, 'p')
data_scale           number        sys._ora_type_size(a.atttypid, a.atttypmod, 's')
nullable             varchar2(1)   CASE WHEN a.attnotnull OR (c.relkind = 'v' AND sys._ora_view_column_not_null(c.oid, a.attnum)) THEN 'N' ELSE 'Y' END
column_id            number        (SELECT pg_catalog.count(*) FROM pg_catalog.pg_attribute b
	WHERE b.attrelid = a.attrelid AND b.attnum > 0 AND b.attnum <= a.attnum AND NOT b.attisdropped)
default_length       number        CASE WHEN a.atthasdef THEN (SELECT pg_catalog.octet_length(sys._ora_default_text(pg_catalog.pg_get_expr(d.adbin, d.adrelid)))
	FROM pg_catalog.pg_attrdef d WHERE d.adrelid = a.attrelid AND d.adnum = a.attnum) END
data_default         long          CASE WHEN a.atthasdef THEN (SELECT sys._ora_default_text(pg_catalog.pg_get_expr(d.adbin, d.adrelid))
	FROM pg_catalog.pg_attrdef d WHERE d.adrelid = a.attrelid AND d.adnum = a.attnum) END
num_distinct         number        CASE WHEN pg_catalog.has_column_privilege(c.oid, a.attnum, 'SELECT')
		AND NOT (c.relrowsecurity AND pg_catalog.row_security_active(c.oid))
	THEN (SELECT CASE WHEN s.stadistinct >= 0 THEN s.stadistinct
		WHEN c.reltuples >= 0 THEN pg_catalog.round(-s.stadistinct * c.reltuples) END
		FROM pg_catalog.pg_statistic s WHERE s.starelid = c.oid AND s.staattnum = a.attnum
		ORDER BY s.stainherit LIMIT 1) END
low_value            raw(1000)     NULL
high_value           raw(1000)     NULL
density              number        NULL
num_nulls            number        CASE WHEN pg_catalog.has_column_privilege(c.oid, a.attnum, 'SELECT')
		AND NOT (c.relrowsecurity AND pg_catalog.row_security_active(c.oid))
	THEN (SELECT CASE WHEN c.reltuples >= 0 THEN pg_catalog.round(s.stanullfrac * c.reltuples) END
		FROM pg_catalog.pg_statistic s WHERE s.starelid = c.oid AND s.staattnum = a.attnum
		ORDER BY s.stainherit LIMIT 1) END
num_buckets          number        NULL
last_analyzed        date          sys._ora_date(COALESCE(GREATEST(pg_catalog.pg_stat_get_last_analyze_time(c.oid),
		pg_catalog.pg_stat_get_last_autoanalyze_time(c.oid)),
	pg_catalog.pg_stat_get_last_analyze_time(c.oid), pg_catalog.pg_stat_get_last_autoanalyze_time(c.oid)))
sample_size          number        NULL
character_set_name   varchar2(44)  CASE WHEN sys._ora_data_type(a.atttypid, a.atttypmod) IN ('CHAR', 'VARCHAR2', 'CLOB') THEN 'CHAR_CS'
	WHEN sys._ora_data_type(a.atttypid, a.atttypmod) = 'NCLOB' THEN 'NCHAR_CS' END
char_col_decl_length number        CASE WHEN sys._ora_data_type(a.atttypid, a.atttypmod) IN ('CHAR', 'VARCHAR2')
	THEN sys._ora_type_size(a.atttypid, a.atttypmod, 'l') END
global_stats         varchar2(3)   CASE WHEN c.reltuples >= 0 THEN 'YES' ELSE 'NO' END
user_stats           varchar2(3)   'NO'
avg_col_len          number        CASE WHEN pg_catalog.has_column_privilege(c.oid, a.attnum, 'SELECT')
		AND NOT (c.relrowsecurity AND pg_catalog.row_security_active(c.oid))
	THEN (SELECT s.stawidth
		FROM pg_catalog.pg_statistic s WHERE s.starelid = c.oid AND s.staattnum = a.attnum
		ORDER BY s.stainherit LIMIT 1) END
char_length          number        sys._ora_type_size(a.atttypid, a.atttypmod, 'c')
char_used            varchar2(1)   sys._ora_char_used(a.atttypid)
v80_fmt_image        varchar2(3)   'NO'
data_upgraded        varchar2(3)   'YES'
hidden_column        varchar2(3)   'NO'
virtual_column       varchar2(3)   CASE WHEN a.attgenerated IN ('v', 's') THEN 'YES' ELSE 'NO' END
segment_column_id    number        CASE WHEN a.attgenerated = 'v' OR c.relkind = 'v' THEN NULL ELSE a.attnum END
internal_column_id   number        a.attnum
histogram            varchar2(15)  'NONE'
qualified_col_name   varchar2(4000) sys._ora_name(a.attname)
user_generated       varchar2(3)   'YES'
default_on_null      varchar2(3)   CASE a.attidentity WHEN 'n' THEN 'YES' ELSE 'NO' END
identity_column      varchar2(3)   CASE WHEN a.attidentity IN ('a', 'd', 'i', 'o', 'n') THEN 'YES' ELSE 'NO' END
evaluation_edition   varchar2(128) NULL
unusable_before      varchar2(128) NULL
unusable_beginning   varchar2(128) NULL
collation            varchar2(100) NULL
collated_column_id   number        NULL
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid
WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm') AND NOT c.relispartition
	AND a.attnum > 0 AND NOT a.attisdropped AND sys._ora_shows_schema(c.relnamespace)$s$);

DO $$
DECLARE
	scope pg_catalog.text;
BEGIN
	FOREACH scope IN ARRAY ARRAY['user', 'all', 'dba'] LOOP
		EXECUTE pg_catalog.format('CREATE VIEW sys.%I AS SELECT %s FROM sys._ora_tab_cols v %s',
			scope || '_tab_columns',
			(SELECT pg_catalog.string_agg('v.' || a.attname::pg_catalog.text, ', ' ORDER BY a.attnum)
			 FROM pg_catalog.pg_attribute a
			 WHERE a.attrelid = ('sys.' || scope || '_tab_cols')::pg_catalog.regclass AND a.attnum > 0
				AND a.attname NOT IN ('hidden_column', 'virtual_column', 'segment_column_id',
					'internal_column_id', 'qualified_col_name', 'user_generated', 'collated_column_id')),
			CASE scope WHEN 'user' THEN 'WHERE _mine' WHEN 'all' THEN 'WHERE _visible' ELSE ' ' END);
		EXECUTE pg_catalog.format('GRANT SELECT ON sys.%I TO PUBLIC', scope || '_tab_columns');
		EXECUTE pg_catalog.format('COMMENT ON VIEW sys.%I IS %L', scope || '_tab_columns',
			pg_catalog.obj_description(('sys.' || scope || '_tab_cols')::pg_catalog.regclass, 'pg_class'));
	END LOOP;
END
$$;

SELECT sys._ora_create_dictionary_views('views', 'Views %s',
$c$
owner                  varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
view_name              varchar2(128) sys._ora_name(c.relname)
text_length            number        pg_catalog.length(pg_catalog.btrim(pg_catalog.pg_get_viewdef(c.oid), ' ;'))
text                   long          pg_catalog.btrim(pg_catalog.pg_get_viewdef(c.oid), ' ;')
text_vc                varchar2(4000) pg_catalog.btrim(pg_catalog.pg_get_viewdef(c.oid), ' ;')
type_text_length       number        NULL
type_text              varchar2(4000) NULL
oid_text_length        number        NULL
oid_text               varchar2(4000) NULL
view_type_owner        varchar2(128) NULL
view_type              varchar2(128) NULL
superview_name         varchar2(128) NULL
editioning_view        varchar2(1)   'N'
read_only              varchar2(1)   CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_force_view f WHERE f.fvoid = c.oid) THEN 'N'
	WHEN pg_catalog.pg_relation_is_updatable(c.oid, false) = 0 THEN 'Y' ELSE 'N' END
container_data         varchar2(1)   'N'
bequeath               varchar2(12)  CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_options_to_table(c.reloptions) o
		WHERE o.option_name = 'security_invoker' AND o.option_value::pg_catalog.bool)
	THEN 'CURRENT_USER' ELSE 'DEFINER' END
origin_con_id          number        0
default_collation      varchar2(100) NULL
containers_default     varchar2(3)   'NO'
container_map          varchar2(3)   'NO'
extended_data_link     varchar2(3)   'NO'
extended_data_link_map varchar2(3)   'NO'
has_sensitive_column   varchar2(3)   'NO'
admit_null             varchar2(3)   'NO'
pdb_local_only         varchar2(3)   'NO'
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
WHERE c.relkind = 'v' AND sys._ora_shows_schema(c.relnamespace)$s$);

SELECT sys._ora_create_dictionary_views('mviews', 'Materialized views %s',
$c$
owner                  varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
mview_name             varchar2(128) sys._ora_name(c.relname)
container_name         varchar2(128) sys._ora_name(c.relname)
query                  long          pg_catalog.btrim(pg_catalog.pg_get_viewdef(c.oid), ' ;')
query_len              number        pg_catalog.length(pg_catalog.btrim(pg_catalog.pg_get_viewdef(c.oid), ' ;'))
updatable              varchar2(1)   'N'
update_log             varchar2(128) NULL
master_rollback_seg    varchar2(128) NULL
master_link            varchar2(128) NULL
rewrite_enabled        varchar2(1)   'N'
rewrite_capability     varchar2(9)   'NONE'
refresh_mode           varchar2(9)   'DEMAND'
refresh_method         varchar2(8)   'COMPLETE'
build_mode             varchar2(9)   CASE WHEN c.relispopulated THEN 'IMMEDIATE' ELSE 'DEFERRED' END
fast_refreshable       varchar2(18)  'NO'
last_refresh_type      varchar2(8)   NULL
last_refresh_date      date          NULL
last_refresh_end_time  date          NULL
staleness              varchar2(19)  CASE WHEN c.relispopulated THEN 'UNKNOWN' ELSE 'UNUSABLE' END
after_fast_refresh     varchar2(19)  NULL
unknown_prebuilt       varchar2(1)   NULL
unknown_plsql_func     varchar2(1)   NULL
unknown_external_table varchar2(1)   NULL
unknown_consider_fresh varchar2(1)   NULL
unknown_import         varchar2(1)   NULL
unknown_trusted_fd     varchar2(1)   NULL
compile_state          varchar2(19)  'VALID'
use_no_index           varchar2(1)   NULL
stale_since            date          NULL
num_pct_tables         number        NULL
num_fresh_pct_regions  number        NULL
num_stale_pct_regions  number        NULL
segment_created        varchar2(3)   'YES'
evaluation_edition     varchar2(128) NULL
unusable_before        varchar2(128) NULL
unusable_beginning     varchar2(128) NULL
default_collation      varchar2(100) NULL
on_query_computation   varchar2(1)   'N'
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
WHERE c.relkind = 'm' AND sys._ora_shows_schema(c.relnamespace)$s$, '{}');

SELECT sys._ora_create_dictionary_views('indexes', 'Indexes on tables %s',
$c$
owner                   varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
index_name              varchar2(128) sys._ora_name(c.relname)
index_type              varchar2(27)  CASE WHEN m.amname NOT IN ('btree', 'hash') THEN 'DOMAIN'
	WHEN i.indexprs IS NOT NULL THEN 'FUNCTION-BASED NORMAL' ELSE 'NORMAL' END
table_owner             varchar2(128) sys._ora_owner(t.relowner, t.relnamespace)
table_name              varchar2(128) sys._ora_name(t.relname)
table_type              varchar2(11)  'TABLE'
uniqueness              varchar2(9)   CASE WHEN i.indisunique THEN 'UNIQUE' ELSE 'NONUNIQUE' END
compression             varchar2(13)  'DISABLED'
prefix_length           number        NULL
tablespace_name         varchar2(30)  CASE WHEN c.relkind = 'i' AND c.relpersistence NOT IN ('t', 'g') THEN (SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
		WHERE s.oid = COALESCE(NULLIF(c.reltablespace, 0), (SELECT d.dattablespace FROM pg_catalog.pg_database d
			WHERE d.datname = pg_catalog.current_database()))) END
ini_trans               number        NULL
max_trans               number        NULL
initial_extent          number        NULL
next_extent             number        NULL
min_extents             number        NULL
max_extents             number        NULL
pct_increase            number        NULL
pct_threshold           number        NULL
include_column          number        NULL
freelists               number        NULL
freelist_groups         number        NULL
pct_free                number        NULL
logging                 varchar2(3)   CASE WHEN c.relkind = 'I' THEN NULL WHEN c.relpersistence IN ('p', 'g') THEN 'YES' ELSE 'NO' END
blevel                  number        NULL
leaf_blocks             number        CASE WHEN c.relkind = 'i' AND t.reltuples >= 0 THEN c.relpages END
distinct_keys           number        NULL
avg_leaf_blocks_per_key number        NULL
avg_data_blocks_per_key number        NULL
clustering_factor       number        NULL
status                  varchar2(8)   CASE WHEN c.relkind = 'I' THEN 'N/A' WHEN i.indisvalid THEN 'VALID' ELSE 'UNUSABLE' END
num_rows                number        CASE WHEN t.reltuples >= 0 AND c.relkind = 'i' THEN c.reltuples::pg_catalog.int8 END
sample_size             number        NULL
last_analyzed           date          sys._ora_date(COALESCE(GREATEST(pg_catalog.pg_stat_get_last_analyze_time(t.oid),
		pg_catalog.pg_stat_get_last_autoanalyze_time(t.oid)),
	pg_catalog.pg_stat_get_last_analyze_time(t.oid), pg_catalog.pg_stat_get_last_autoanalyze_time(t.oid)))
degree                  varchar2(40)  '1'
instances               varchar2(40)  '1'
partitioned             varchar2(3)   CASE WHEN c.relkind = 'I' THEN 'YES' ELSE 'NO' END
temporary               varchar2(1)   CASE WHEN c.relpersistence IN ('t', 'g') THEN 'Y' ELSE 'N' END
generated               varchar2(1)   'N'
secondary               varchar2(1)   'N'
buffer_pool             varchar2(7)   NULL
flash_cache             varchar2(7)   NULL
cell_flash_cache        varchar2(7)   NULL
user_stats              varchar2(3)   'NO'
duration                varchar2(15)  CASE WHEN c.relpersistence = 'g' THEN (SELECT CASE pg_catalog.lower(o.option_value) WHEN 'preserve' THEN 'SYS$SESSION' ELSE 'SYS$TRANSACTION' END
		FROM pg_catalog.pg_options_to_table(t.reloptions) o WHERE o.option_name = 'global_temporary') END
pct_direct_access       number        NULL
ityp_owner              varchar2(128) NULL
ityp_name               varchar2(128) CASE WHEN m.amname NOT IN ('btree', 'hash') THEN sys._ora_name(m.amname) END
parameters              varchar2(1000) NULL
global_stats            varchar2(3)   CASE WHEN t.reltuples >= 0 THEN 'YES' ELSE 'NO' END
domidx_status           varchar2(12)  NULL
domidx_opstatus         varchar2(6)   NULL
funcidx_status          varchar2(8)   CASE WHEN i.indexprs IS NOT NULL THEN 'ENABLED' END
join_index              varchar2(3)   'NO'
iot_redundant_pkey_elim varchar2(3)   'NO'
dropped                 varchar2(3)   'NO'
visibility              varchar2(9)   'VISIBLE'
domidx_management       varchar2(14)  NULL
segment_created         varchar2(3)   CASE WHEN c.relkind = 'I' THEN 'N/A' ELSE 'YES' END
orphaned_entries        varchar2(3)   'NO'
indexing                varchar2(7)   'FULL'
auto                    varchar2(3)   'NO'
constraint_index        varchar2(3)   CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_constraint k
		WHERE k.conrelid = i.indrelid AND k.conindid = i.indexrelid AND k.contype IN ('p', 'u'))
	THEN 'YES' ELSE 'NO' END
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(t.oid, t.relnamespace, t.relowner)
$c$, $s$FROM pg_catalog.pg_index i
JOIN pg_catalog.pg_class c ON c.oid = i.indexrelid
JOIN pg_catalog.pg_class t ON t.oid = i.indrelid
JOIN pg_catalog.pg_am m ON m.oid = c.relam
WHERE NOT c.relispartition AND sys._ora_shows_schema(c.relnamespace)
	AND NOT (i.indisunique AND i.indkey::pg_catalog.text = '-7')$s$);

/* The columns of the key; an expression is named like the hidden column that Oracle makes for it */
SELECT sys._ora_create_dictionary_views('ind_columns', 'Columns of indexes on tables %s',
$c$
index_owner        varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
index_name         varchar2(128) sys._ora_name(c.relname)
table_owner        varchar2(128) sys._ora_owner(t.relowner, t.relnamespace)
table_name         varchar2(128) sys._ora_name(t.relname)
column_name        varchar2(4000) CASE WHEN k.attnum = 0 THEN 'SYS_NC' || pg_catalog.lpad(k.pos::pg_catalog.text, 5, '0') || '$'
	ELSE (SELECT sys._ora_name(a.attname)::pg_catalog.text FROM pg_catalog.pg_attribute a
		WHERE a.attrelid = i.indrelid AND a.attnum = k.attnum) END
column_position    number        k.pos
column_length      number        (SELECT sys._ora_type_size(a.atttypid, a.atttypmod, 'l') FROM pg_catalog.pg_attribute a
	WHERE a.attrelid = c.oid AND a.attnum = k.pos)
char_length        number        (SELECT sys._ora_type_size(a.atttypid, a.atttypmod, 'c') FROM pg_catalog.pg_attribute a
	WHERE a.attrelid = c.oid AND a.attnum = k.pos)
descend            varchar2(4)   CASE WHEN i.indoption[(k.pos - 1)::pg_catalog.int4] & 1 = 1 THEN 'DESC' ELSE 'ASC' END
collated_column_id number        NULL
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(t.oid, t.relnamespace, t.relowner)
$c$, $s$FROM pg_catalog.pg_index i
JOIN pg_catalog.pg_class c ON c.oid = i.indexrelid
JOIN pg_catalog.pg_class t ON t.oid = i.indrelid
CROSS JOIN LATERAL pg_catalog.unnest(i.indkey::pg_catalog.int2[]) WITH ORDINALITY k(attnum, pos)
WHERE k.pos <= i.indnkeyatts AND NOT c.relispartition
	AND NOT (i.indisunique AND i.indkey::pg_catalog.text = '-7')
	AND sys._ora_shows_schema(c.relnamespace)$s$, '{index_owner,table_owner}');

SELECT sys._ora_create_dictionary_views('ind_expressions', 'Expressions in indexes on tables %s',
$c$
index_owner       varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
index_name        varchar2(128) sys._ora_name(c.relname)
table_owner       varchar2(128) sys._ora_owner(t.relowner, t.relnamespace)
table_name        varchar2(128) sys._ora_name(t.relname)
column_expression long          pg_catalog.pg_get_indexdef(i.indexrelid, k.pos::pg_catalog.int4, true)
column_position   number        k.pos
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(t.oid, t.relnamespace, t.relowner)
$c$, $s$FROM pg_catalog.pg_index i
JOIN pg_catalog.pg_class c ON c.oid = i.indexrelid
JOIN pg_catalog.pg_class t ON t.oid = i.indrelid
CROSS JOIN LATERAL pg_catalog.unnest(i.indkey::pg_catalog.int2[]) WITH ORDINALITY k(attnum, pos)
WHERE i.indexprs IS NOT NULL AND k.attnum = 0 AND k.pos <= i.indnkeyatts AND NOT c.relispartition
	AND sys._ora_shows_schema(c.relnamespace)$s$, '{index_owner,table_owner}');

/*
 * Constraints of tables.  PostgreSQL has a NOT NULL constraint for each column
 * of a primary key, which Oracle doesn't have, so these are left out.
 */
CREATE VIEW sys._ora_constraint_list AS
SELECT k.*, c.relname, c.relowner, c.relnamespace
FROM pg_catalog.pg_constraint k
JOIN pg_catalog.pg_class c ON c.oid = k.conrelid
WHERE k.contype IN ('p', 'u', 'c', 'f', 'n')
	AND NOT c.relispartition AND k.conparentid = 0
	AND c.relkind IN ('r', 'p', 'f')
	AND sys._ora_shows_schema(c.relnamespace)
	AND NOT (k.contype = 'n' AND EXISTS (SELECT 1 FROM pg_catalog.pg_constraint p
		WHERE p.conrelid = k.conrelid AND p.contype = 'p' AND k.conkey[1] = ANY (p.conkey)));

SELECT sys._ora_create_dictionary_views('constraints', 'Constraints on tables %s',
$c$
owner               varchar2(128) sys._ora_owner(k.relowner, k.relnamespace)
constraint_name     varchar2(128) sys._ora_name(k.conname)
constraint_type     varchar2(1)   CASE k.contype WHEN 'p' THEN 'P' WHEN 'u' THEN 'U' WHEN 'f' THEN 'R' ELSE 'C' END
table_name          varchar2(128) sys._ora_name(k.relname)
search_condition    long          CASE k.contype WHEN 'c' THEN pg_catalog.pg_get_expr(k.conbin, k.conrelid)
	WHEN 'n' THEN (SELECT '"' || sys._ora_name(a.attname)::pg_catalog.text || '" IS NOT NULL'
		FROM pg_catalog.pg_attribute a WHERE a.attrelid = k.conrelid AND a.attnum = k.conkey[1]) END
search_condition_vc varchar2(4000) CASE k.contype WHEN 'c' THEN pg_catalog.pg_get_expr(k.conbin, k.conrelid)
	WHEN 'n' THEN (SELECT '"' || sys._ora_name(a.attname)::pg_catalog.text || '" IS NOT NULL'
		FROM pg_catalog.pg_attribute a WHERE a.attrelid = k.conrelid AND a.attnum = k.conkey[1]) END
r_owner             varchar2(128) (SELECT sys._ora_owner(r.relowner, r.relnamespace) FROM pg_catalog.pg_class r
	WHERE k.contype = 'f' AND r.oid = k.confrelid)
r_constraint_name   varchar2(128) (SELECT sys._ora_name(r.conname) FROM pg_catalog.pg_constraint r
	WHERE k.contype = 'f' AND r.conrelid = k.confrelid AND r.conindid = k.conindid AND r.contype IN ('p', 'u')
	ORDER BY r.contype LIMIT 1)
delete_rule         varchar2(11)  CASE WHEN k.contype = 'f' THEN CASE k.confdeltype WHEN 'c' THEN 'CASCADE'
	WHEN 'n' THEN 'SET NULL' WHEN 'd' THEN 'SET DEFAULT' ELSE 'NO ACTION' END END
status              varchar2(8)   CASE WHEN k.conenforced THEN 'ENABLED' ELSE 'DISABLED' END
deferrable          varchar2(14)  CASE WHEN k.condeferrable THEN 'DEFERRABLE' ELSE 'NOT DEFERRABLE' END
deferred            varchar2(9)   CASE WHEN k.condeferred THEN 'DEFERRED' ELSE 'IMMEDIATE' END
validated           varchar2(13)  CASE WHEN k.convalidated THEN 'VALIDATED' ELSE 'NOT VALIDATED' END
generated           varchar2(14)  'USER NAME'
bad                 varchar2(3)   NULL
rely                varchar2(4)   NULL
last_change         date          NULL
index_owner         varchar2(128) CASE WHEN k.contype IN ('p', 'u') THEN sys._ora_owner(k.relowner, k.relnamespace) END
index_name          varchar2(128) (SELECT sys._ora_name(x.relname) FROM pg_catalog.pg_class x
	WHERE k.contype IN ('p', 'u') AND x.oid = k.conindid)
invalid             varchar2(7)   NULL
view_related        varchar2(14)  NULL
origin_con_id       number        0
_mine boolean sys._ora_is_mine(k.relowner, k.relnamespace)
_visible boolean sys._ora_rel_visible(k.conrelid, k.relnamespace, k.relowner)
$c$, 'FROM sys._ora_constraint_list k', '{}');

SELECT sys._ora_create_dictionary_views('cons_columns', 'Columns of constraints on tables %s',
$c$
owner           varchar2(128) sys._ora_owner(k.relowner, k.relnamespace)
constraint_name varchar2(128) sys._ora_name(k.conname)
table_name      varchar2(128) sys._ora_name(k.relname)
column_name     varchar2(4000) sys._ora_name(a.attname)
position        number        CASE WHEN k.contype NOT IN ('c', 'n') THEN u.pos END
_mine boolean sys._ora_is_mine(k.relowner, k.relnamespace)
_visible boolean sys._ora_rel_visible(k.conrelid, k.relnamespace, k.relowner)
$c$, $s$FROM sys._ora_constraint_list k
CROSS JOIN LATERAL pg_catalog.unnest(k.conkey) WITH ORDINALITY u(attnum, pos)
JOIN pg_catalog.pg_attribute a ON a.attrelid = k.conrelid AND a.attnum = u.attnum$s$, '{}');

SELECT sys._ora_create_dictionary_views('sequences', 'Sequences %s',
$c$
sequence_owner varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
sequence_name  varchar2(128) sys._ora_name(c.relname)
min_value      number        s.seqmin
max_value      number        s.seqmax
increment_by   number        s.seqincrement
cycle_flag     varchar2(1)   CASE WHEN s.seqcycle THEN 'Y' ELSE 'N' END
order_flag     varchar2(1)   'N'
cache_size     number        s.seqcache
last_number    number        CASE WHEN pg_catalog.has_sequence_privilege(c.oid, 'SELECT,USAGE')
	THEN COALESCE(pg_catalog.pg_sequence_last_value(c.oid)::pg_catalog.numeric + s.seqincrement::pg_catalog.numeric,
		s.seqstart::pg_catalog.numeric) END
scale_flag     varchar2(1)   CASE WHEN s.flags & 16 = 16 THEN 'Y' ELSE 'N' END
extend_flag    varchar2(1)   CASE WHEN s.flags & 2048 = 2048 THEN 'Y' ELSE 'N' END
sharded_flag   varchar2(1)   'N'
session_flag   varchar2(1)   CASE WHEN s.flags & 64 = 64 THEN 'Y' ELSE 'N' END
keep_value     varchar2(1)   'N'
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_sequence s JOIN pg_catalog.pg_class c ON c.oid = s.seqrelid
WHERE sys._ora_shows_schema(c.relnamespace) AND NOT c.relhasrowid$s$, '{sequence_owner}');

/*
 * Triggers; "header" is the definition without the body or the name of the
 * function.  "system" is true for triggers ON SCHEMA and ON DATABASE, which
 * are in another catalog.
 */
CREATE VIEW sys._ora_trigger_list AS
SELECT d.oid, d.system, d.funcid, d.inline, d.definition,
	CASE WHEN d.inline THEN pg_catalog.left(d.definition, -pg_catalog.length(d.prosrc))
		ELSE pg_catalog.regexp_replace(d.definition, ' EXECUTE (FUNCTION|PROCEDURE) .*$', ' ') END AS header
FROM (SELECT t.oid, false AS system, p.oid AS funcid, p.prosrc, pg_catalog.pg_get_triggerdef(t.oid) AS definition,
		sys._ora_is_inline_trigger(p.prorettype, p.prolang, p.probin) AS inline
	FROM pg_catalog.pg_trigger t
	JOIN pg_catalog.pg_proc p ON p.oid = t.tgfoid
	JOIN pg_catalog.pg_language l ON l.oid = p.prolang
	WHERE NOT t.tgisinternal AND t.tgparentid = 0
	UNION ALL
	SELECT t.oid, true, p.oid, p.prosrc, pg_catalog.pg_get_system_triggerdef(t.oid), true
	FROM pg_catalog.pg_system_trigger t
	JOIN pg_catalog.pg_proc p ON p.oid = t.stgfoid) d;

/*
 * The names of the new and the old row in the body of a trigger, as the other
 * views show names.  The function has them in probin, as identifiers.
 */
CREATE FUNCTION sys._ora_trigger_row_names(names pg_catalog.text) RETURNS pg_catalog.text[]
LANGUAGE sql STABLE STRICT PARALLEL SAFE
RETURN (SELECT pg_catalog.array_agg(sys._ora_name(COALESCE(pg_catalog.replace(m.part[1], '""', '"'),
		m.part[2])::pg_catalog.name)::pg_catalog.text ORDER BY m.ord)
	FROM pg_catalog.regexp_matches($1, '"((?:[^"]|"")+)"|([^", ]+)', 'g') WITH ORDINALITY m(part, ord));

/* A name as the views show it, in double quotes if it needs them */
CREATE FUNCTION sys._ora_quoted(pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE
RETURN CASE WHEN $1 OPERATOR(pg_catalog.=) pg_catalog.upper($1)
		AND $1 OPERATOR(pg_catalog.~) '^[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*$' THEN $1
	ELSE pg_catalog.concat('"', pg_catalog.replace($1, '"', '""'), '"') END;

SELECT sys._ora_create_dictionary_views('triggers', 'Triggers %s',
$c$
owner             varchar2(128) CASE WHEN d.system THEN sys._ora_owner(s.stgowner, s.stgnamespace) ELSE sys._ora_owner(c.relowner, c.relnamespace) END
trigger_name      varchar2(128) sys._ora_name(CASE WHEN d.system THEN s.stgname ELSE t.tgname END)
trigger_type      varchar2(16)  CASE WHEN d.system THEN CASE WHEN s.stgbefore THEN 'BEFORE EVENT' ELSE 'AFTER EVENT' END
	WHEN t.tgtype & 7936 <> 0 THEN 'COMPOUND' WHEN t.tgtype & 64 = 64 THEN 'INSTEAD OF'
	ELSE CASE WHEN t.tgtype & 2 = 2 THEN 'BEFORE ' ELSE 'AFTER ' END
		|| CASE WHEN t.tgtype & 1 = 1 THEN 'EACH ROW' ELSE 'STATEMENT' END END
triggering_event  varchar2(246) CASE WHEN d.system THEN pg_catalog.substring(d.header, ' (?:BEFORE|AFTER) ([A-Z ]+) ON ') ELSE pg_catalog.concat_ws(' OR ', CASE WHEN t.tgtype & 4 = 4 THEN 'INSERT' END,
	CASE WHEN t.tgtype & 16 = 16 THEN 'UPDATE' END, CASE WHEN t.tgtype & 8 = 8 THEN 'DELETE' END,
	CASE WHEN t.tgtype & 32 = 32 THEN 'TRUNCATE' END) END
table_owner       varchar2(128) CASE WHEN s.stgschema = 0 THEN 'SYS' WHEN d.system THEN sys._ora_owner(n.nspowner, n.oid)
	ELSE sys._ora_owner(c.relowner, c.relnamespace) END
base_object_type  varchar2(18)  CASE WHEN s.stgschema = 0 THEN 'DATABASE' WHEN d.system THEN 'SCHEMA' WHEN c.relkind = 'v' THEN 'VIEW' ELSE 'TABLE' END
table_name        varchar2(128) sys._ora_name(c.relname)
column_name       varchar2(4000) NULL
referencing_names varchar2(422) CASE WHEN d.inline AND NOT d.system THEN 'REFERENCING NEW AS '
	|| sys._ora_quoted((sys._ora_trigger_row_names(p.probin))[1]) || ' OLD AS '
	|| sys._ora_quoted((sys._ora_trigger_row_names(p.probin))[2]) ELSE 'REFERENCING NEW AS NEW OLD AS OLD' END
when_clause       varchar2(4000) CASE WHEN t.tgqual IS NOT NULL OR s.stgqual IS NOT NULL
	THEN (pg_catalog.regexp_match(d.header, ' WHEN \((.*)\)\s*$'))[1] END
status            varchar2(8)   CASE WHEN t.tgenabled = 'D' OR NOT s.stgenabled OR (d.system AND NOT sys._ora_system_trigger_is_active(d.oid))
	THEN 'DISABLED' ELSE 'ENABLED' END
description       varchar2(4000) pg_catalog.substring(d.header, '^CREATE (?:CONSTRAINT )?TRIGGER (.*)$')
action_type       varchar2(11)  CASE WHEN d.inline AND p.prosrc !~* '^call\M' THEN 'PL/SQL' ELSE 'CALL' END
trigger_body      long          CASE WHEN d.inline AND p.prosrc ~* '^call\M' THEN p.prosrc WHEN d.inline THEN pg_catalog.rtrim(p.prosrc, E' \t\r\n;') || ';' ELSE pg_catalog.substring(d.definition, ' (EXECUTE (?:FUNCTION|PROCEDURE) .*)$') END
crossedition      varchar2(7)   'NO'
before_statement  varchar2(3)   CASE WHEN t.tgtype & 256 <> 0 OR t.tgtype & (7936 | 67) = 2 THEN 'YES' ELSE 'NO' END
before_row        varchar2(3)   CASE WHEN t.tgtype & 512 <> 0 OR t.tgtype & (7936 | 67) = 3 THEN 'YES' ELSE 'NO' END
after_row         varchar2(3)   CASE WHEN t.tgtype & 1024 <> 0 OR t.tgtype & (7936 | 67) = 1 THEN 'YES' ELSE 'NO' END
after_statement   varchar2(3)   CASE WHEN t.tgtype & 2048 <> 0 OR t.tgtype & (7936 | 67) = 0 THEN 'YES' ELSE 'NO' END
instead_of_row    varchar2(3)   CASE WHEN t.tgtype & 64 = 64 THEN 'YES' ELSE 'NO' END
fire_once         varchar2(3)   CASE WHEN t.tgenabled = 'A' THEN 'NO' ELSE 'YES' END
apply_server_only varchar2(3)   CASE WHEN t.tgenabled = 'R' THEN 'YES' ELSE 'NO' END
_mine boolean CASE WHEN d.system THEN sys._ora_is_mine(s.stgowner, s.stgnamespace) ELSE sys._ora_is_mine(c.relowner, c.relnamespace) END
_visible boolean CASE WHEN d.system THEN pg_catalog.pg_has_role(s.stgowner, 'USAGE') ELSE sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner) END
$c$, $s$FROM sys._ora_trigger_list d
JOIN pg_catalog.pg_proc p ON p.oid = d.funcid
LEFT JOIN pg_catalog.pg_trigger t ON t.oid = d.oid AND NOT d.system
LEFT JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid
LEFT JOIN pg_catalog.pg_system_trigger s ON s.oid = d.oid AND d.system
LEFT JOIN pg_catalog.pg_namespace n ON n.oid = s.stgschema
WHERE sys._ora_shows_schema(COALESCE(c.relnamespace, s.stgnamespace))$s$);

SELECT sys._ora_create_dictionary_views('trigger_ordering', 'FOLLOWS and PRECEDES clauses of triggers %s',
$c$
trigger_owner            varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
trigger_name             varchar2(128) sys._ora_name(t.tgname)
referenced_trigger_owner varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
referenced_trigger_name  varchar2(128) sys._ora_name(r.name::pg_catalog.name)
ordering_type            varchar2(8)   r.type
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM sys._ora_trigger_list d
JOIN pg_catalog.pg_trigger t ON t.oid = d.oid AND NOT d.system
JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid
CROSS JOIN LATERAL (SELECT pg_catalog.unnest(t.tgfollows), 'FOLLOWS'
	UNION ALL SELECT pg_catalog.unnest(t.tgprecedes), 'PRECEDES') AS r (name, type)
WHERE sys._ora_shows_schema(c.relnamespace)$s$, '{trigger_owner}');

/*
 * The columns that the source of a trigger uses, with USAGE as in
 * ALL_TRIGGER_COLS.  This only reads the text: a column gets a value if it
 * stands before := or in an INTO clause.  The names of the rows are as
 * sys._ora_trigger_row_names() returns them.
 *
 * The names and the source are text of any user.  So the patterns here are
 * constants, which split the source into names, and everything else compares
 * strings.  They must not look through the rest of the source again and again if
 * something isn't complete, such as a comment.  In them, every character beyond
 * ASCII is a letter, whatever the locale of the database is.
 */
CREATE FUNCTION sys._ora_trigger_columns(source pg_catalog.text, row_names pg_catalog.text[])
RETURNS TABLE (column_name pg_catalog.text, usage pg_catalog.text)
LANGUAGE sql STABLE PARALLEL SAFE
SET search_path TO pg_catalog
AS $$
	WITH code(t) AS (
		/* without comments and strings, but not if they are in a quoted name */
		SELECT pg_catalog.regexp_replace($1,
			'("[^"]*")|--[^\n]*|/\*(?:[^*]|\*+[^*/])*(?:\*+/|\**$)|''[^'']*''', '\1 ', 'g')),
	words(list, name, attributes, is_out) AS (
		/* a list after INTO, or a name with those after the dots, and := */
		SELECT m[1], m[2], m[3], m[4] IS NOT NULL
		FROM code, pg_catalog.regexp_matches(t,
			'\minto\M\s*(:?(?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*)(?:\s*\.\s*(?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))*(?:\s*,\s*:?(?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*)(?:\s*\.\s*(?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))*)*)|((?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))((?:\s*\.\s*(?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))*)(\s*:=)?', 'gi') m),
	refs(name, attributes, is_out) AS (
		SELECT name, attributes, is_out FROM words WHERE pg_catalog.length(attributes) > 0
		UNION ALL
		SELECT m[1], m[2], true FROM words, pg_catalog.regexp_matches(list,
			'((?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))((?:\s*\.\s*(?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))*)', 'gi') m
		WHERE pg_catalog.length(m[2]) > 0),
	named(tuple, name, is_out) AS (
		SELECT CASE sys._ora_identifier(name) WHEN $2[1] THEN 'NEW' WHEN $2[2] THEN 'OLD' END,
			sys._ora_identifier(pg_catalog.substring(attributes,
				'^\s*\.\s*((?:"[^"]+"|[^\x01-\x40\x5b-\x60\x7b-\x7f][^\x01-\x22\x25-\x2f\x3a-\x40\x5b-\x5e\x60\x7b-\x7f]*))')), is_out
		FROM refs)
	SELECT name, pg_catalog.concat_ws(' ',
		CASE WHEN pg_catalog.bool_or(tuple = 'NEW') THEN pg_catalog.concat_ws(' ', 'NEW',
			CASE WHEN pg_catalog.bool_or(tuple = 'NEW' AND NOT is_out) THEN 'IN' END,
			CASE WHEN pg_catalog.bool_or(tuple = 'NEW' AND is_out) THEN 'OUT' END) END,
		CASE WHEN pg_catalog.bool_or(tuple = 'OLD') THEN 'OLD IN' END)
	FROM named WHERE tuple IS NOT NULL GROUP BY name
$$;

SELECT sys._ora_create_dictionary_views('trigger_cols', 'Columns used by triggers %s',
$c$
trigger_owner varchar2(128)  sys._ora_owner(c.relowner, c.relnamespace)
trigger_name  varchar2(128)  sys._ora_name(t.tgname)
table_owner   varchar2(128)  sys._ora_owner(c.relowner, c.relnamespace)
table_name    varchar2(128)  sys._ora_name(c.relname)
column_name   varchar2(4000) sys._ora_name(a.attname)
column_list   varchar2(3)    CASE WHEN a.attnum = ANY (t.tgattr::pg_catalog.int2[]) THEN 'YES' ELSE 'NO' END
column_usage  varchar2(17)   COALESCE(u.usage, 'NONE')
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM sys._ora_trigger_list d
JOIN pg_catalog.pg_trigger t ON t.oid = d.oid AND NOT d.system
JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid
JOIN pg_catalog.pg_proc p ON p.oid = d.funcid
JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid AND a.attnum > 0 AND NOT a.attisdropped
LEFT JOIN LATERAL sys._ora_trigger_columns(p.prosrc,
	CASE WHEN d.inline THEN sys._ora_trigger_row_names(p.probin) ELSE '{NEW,OLD}' END) u
	ON u.column_name = sys._ora_name(a.attname)::pg_catalog.text
WHERE sys._ora_shows_schema(c.relnamespace)
	AND (u.usage IS NOT NULL OR a.attnum = ANY (t.tgattr::pg_catalog.int2[]))$s$, '{}');

/*
 * Distributed transactions that are prepared, for the recovery of transaction
 * managers.  The gateway gives them names of this form: ora, the format in
 * hexadecimal, and the global and the branch identifier in base64url without
 * the padding.  Others are not shown, nor those that the user can't finish.
 */
CREATE VIEW sys.dba_pending_transactions AS
SELECT ('x' || pg_catalog.lpad(p.parts[1], 8, '0'))::pg_catalog.bit(32)::pg_catalog.int8::sys.number AS formatid,
	pg_catalog.decode(pg_catalog.rpad(pg_catalog.translate(p.parts[2], '-_', '+/'),
		(pg_catalog.length(p.parts[2]) + 3) / 4 * 4, '='), 'base64')::sys.raw AS globalid,
	pg_catalog.decode(pg_catalog.rpad(pg_catalog.translate(p.parts[3], '-_', '+/'),
		(pg_catalog.length(p.parts[3]) + 3) / 4 * 4, '='), 'base64')::sys.raw AS branchid
FROM (SELECT pg_catalog.regexp_match(x.gid, '^ora\.([0-9a-f]{1,8})\.([A-Za-z0-9_-]{1,86})\.([A-Za-z0-9_-]{0,86})$') AS parts
	FROM pg_catalog.pg_prepared_xacts x
	WHERE x.database = pg_catalog.current_database()
		AND (x.owner = current_user OR EXISTS (SELECT 1 FROM pg_catalog.pg_roles r
			WHERE r.rolname = current_user AND r.rolsuper))
	OFFSET 0) p
WHERE p.parts IS NOT NULL
	/* other lengths are not base64 */
	AND pg_catalog.length(p.parts[2]) % 4 <> 1 AND pg_catalog.length(p.parts[3]) % 4 <> 1;
GRANT SELECT ON sys.dba_pending_transactions TO PUBLIC;
COMMENT ON VIEW sys.dba_pending_transactions IS 'Distributed transactions that are prepared';

/* Drivers query these.  There is nothing to show. */
SELECT sys._ora_create_dictionary_views('java_classes', 'Java classes %s',
$c$
owner         varchar2(128)  NULL
name          varchar2(4000) NULL
major         number         NULL
minor         number         NULL
kind          varchar2(9)    NULL
accessibility varchar2(9)    NULL
is_inner      varchar2(3)    NULL
is_abstract   varchar2(3)    NULL
is_final      varchar2(3)    NULL
is_debug      varchar2(3)    NULL
source        varchar2(4000) NULL
super         varchar2(4000) NULL
outer         varchar2(4000) NULL
_mine boolean NULL
_visible boolean NULL
$c$, 'WHERE false');

SELECT sys._ora_create_dictionary_views('xml_schemas', 'XML schemas %s',
$c$
owner           varchar2(128) NULL
schema_url      varchar2(700) NULL
local           varchar2(3)   NULL
schema          xmltype       NULL
int_objname     varchar2(4000) NULL
qual_schema_url varchar2(4000) NULL
hier_type       varchar2(11)  NULL
_mine boolean NULL
_visible boolean NULL
$c$, 'WHERE false');

SELECT sys._ora_create_dictionary_views('tab_identity_cols', 'Identity columns of tables %s',
$c$
owner            varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
table_name       varchar2(128) sys._ora_name(c.relname)
column_name      varchar2(128) sys._ora_name(a.attname)
generation_type  varchar2(10)  CASE WHEN a.attidentity IN ('a', 'i') THEN 'ALWAYS' ELSE 'BY DEFAULT' END
sequence_name    varchar2(128) sys._ora_name(q.relname)
identity_options varchar2(298) pg_catalog.format('START WITH: %s, INCREMENT BY: %s, MAX_VALUE: %s, MIN_VALUE: %s, CYCLE_FLAG: %s, CACHE_SIZE: %s, ORDER_FLAG: N',
	s.seqstart, s.seqincrement, s.seqmax, s.seqmin, CASE WHEN s.seqcycle THEN 'Y' ELSE 'N' END, s.seqcache)
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid
JOIN pg_catalog.pg_depend d ON d.classid = 'pg_class'::pg_catalog.regclass AND d.deptype = 'i'
	AND d.refclassid = 'pg_class'::pg_catalog.regclass AND d.refobjid = c.oid AND d.refobjsubid = a.attnum
JOIN pg_catalog.pg_sequence s ON s.seqrelid = d.objid
JOIN pg_catalog.pg_class q ON q.oid = s.seqrelid
WHERE c.relkind IN ('r', 'p') AND NOT c.relispartition AND a.attidentity IN ('a', 'd', 'i', 'o', 'n')
	AND NOT a.attisdropped AND sys._ora_shows_schema(c.relnamespace)$s$);

SELECT sys._ora_create_dictionary_views('tab_comments', 'Comments on tables and views %s',
$c$
owner         varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
table_name    varchar2(128) sys._ora_name(c.relname)
table_type    varchar2(11)  CASE c.relkind WHEN 'v' THEN 'VIEW' ELSE 'TABLE' END
comments      varchar2(4000) (SELECT d.description FROM pg_catalog.pg_description d
	WHERE d.objoid = c.oid AND d.classoid = 'pg_class'::pg_catalog.regclass AND d.objsubid = 0)
origin_con_id number        0
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm') AND NOT c.relispartition
	AND sys._ora_shows_schema(c.relnamespace)$s$);

SELECT sys._ora_create_dictionary_views('col_comments', 'Comments on columns of tables and views %s',
$c$
owner         varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
table_name    varchar2(128) sys._ora_name(c.relname)
column_name   varchar2(128) sys._ora_name(a.attname)
comments      varchar2(4000) (SELECT d.description FROM pg_catalog.pg_description d
	WHERE d.objoid = c.oid AND d.classoid = 'pg_class'::pg_catalog.regclass AND d.objsubid = a.attnum)
origin_con_id number        0
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_class c
JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid
WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm') AND NOT c.relispartition
	AND a.attnum > 0 AND NOT a.attisdropped AND sys._ora_shows_schema(c.relnamespace)$s$);

/*
 * The upper bound, or the list of values, of a partition.  Numbers are not in
 * quotes, unless the key has a column of a character type.
 */
CREATE FUNCTION sys._ora_high_value(parent pg_catalog.oid, bound pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE sql STABLE STRICT PARALLEL SAFE
RETURN (SELECT CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_partitioned_table k
			CROSS JOIN LATERAL pg_catalog.unnest(k.partattrs) n(attnum)
			LEFT JOIN pg_catalog.pg_attribute a ON a.attrelid = k.partrelid AND a.attnum = n.attnum AND n.attnum > 0
			LEFT JOIN pg_catalog.pg_type y ON y.oid = a.atttypid
			WHERE k.partrelid = parent AND y.typcategory IS DISTINCT FROM 'N')
		THEN b.value
		ELSE pg_catalog.regexp_replace(b.value, '''(-?[0-9.]+)''', '\1', 'g') END
	FROM (SELECT pg_catalog.substring(bound, '^FOR VALUES (?:IN|FROM .* TO) \((.*)\)$') AS value) b);

SELECT sys._ora_create_dictionary_views('tab_partitions', 'Partitions of tables %s',
$c$
table_owner            varchar2(128) sys._ora_owner(t.relowner, t.relnamespace)
table_name             varchar2(128) sys._ora_name(t.relname)
composite              varchar2(3)   CASE WHEN c.relkind = 'p' THEN 'YES' ELSE 'NO' END
partition_name         varchar2(128) sys._ora_partition_name(c.relname, c.reloptions)
subpartition_count     number        (SELECT pg_catalog.count(*) FROM pg_catalog.pg_inherits s WHERE s.inhparent = c.oid)
high_value             long          CASE WHEN pg_catalog.pg_get_expr(c.relpartbound, c.oid) = 'DEFAULT' THEN
		CASE (SELECT k.partstrat FROM pg_catalog.pg_partitioned_table k WHERE k.partrelid = t.oid)
			WHEN 'r' THEN 'MAXVALUE' ELSE 'DEFAULT' END
	ELSE sys._ora_high_value(t.oid, pg_catalog.pg_get_expr(c.relpartbound, c.oid)) END
high_value_length      number        pg_catalog.length(CASE WHEN pg_catalog.pg_get_expr(c.relpartbound, c.oid) = 'DEFAULT' THEN
		CASE (SELECT k.partstrat FROM pg_catalog.pg_partitioned_table k WHERE k.partrelid = t.oid)
			WHEN 'r' THEN 'MAXVALUE' ELSE 'DEFAULT' END
	ELSE sys._ora_high_value(t.oid, pg_catalog.pg_get_expr(c.relpartbound, c.oid)) END)
partition_position     number        sys._ora_partition_position(t.oid, c.oid)
tablespace_name        varchar2(30)  CASE WHEN c.relkind = 'r' THEN (SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
		WHERE s.oid = COALESCE(NULLIF(c.reltablespace, 0), (SELECT d.dattablespace FROM pg_catalog.pg_database d
			WHERE d.datname = pg_catalog.current_database()))) END
pct_free               number        NULL
pct_used               number        NULL
ini_trans              number        NULL
max_trans              number        NULL
initial_extent         number        NULL
next_extent            number        NULL
min_extent             number        NULL
max_extent             number        NULL
max_size               number        NULL
pct_increase           number        NULL
freelists              number        NULL
freelist_groups        number        NULL
logging                varchar2(7)   CASE WHEN c.relkind = 'p' THEN 'NONE' WHEN c.relpersistence = 'p' THEN 'YES' ELSE 'NO' END
compression            varchar2(8)   CASE WHEN c.relkind = 'p' THEN 'NONE' ELSE 'DISABLED' END
compress_for           varchar2(30)  NULL
num_rows               number        CASE WHEN c.reltuples >= 0 THEN c.reltuples::pg_catalog.int8 END
blocks                 number        CASE WHEN c.reltuples >= 0 AND c.relkind = 'r' THEN c.relpages END
empty_blocks           number        NULL
avg_space              number        NULL
chain_cnt              number        NULL
avg_row_len            number        NULL
sample_size            number        NULL
last_analyzed          date          sys._ora_date(COALESCE(GREATEST(pg_catalog.pg_stat_get_last_analyze_time(c.oid),
		pg_catalog.pg_stat_get_last_autoanalyze_time(c.oid)),
	pg_catalog.pg_stat_get_last_analyze_time(c.oid), pg_catalog.pg_stat_get_last_autoanalyze_time(c.oid)))
buffer_pool            varchar2(7)   NULL
flash_cache            varchar2(7)   NULL
cell_flash_cache       varchar2(7)   NULL
global_stats           varchar2(3)   CASE WHEN c.reltuples >= 0 THEN 'YES' ELSE 'NO' END
user_stats             varchar2(3)   'NO'
is_nested              varchar2(3)   'NO'
parent_table_partition varchar2(128) NULL
interval               varchar2(3)   CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_options_to_table(c.reloptions) o
		WHERE o.option_name = 'interval_partition' AND o.option_value::pg_catalog.bool)
	THEN 'YES' ELSE 'NO' END
segment_created        varchar2(4)   CASE WHEN c.relkind = 'p' THEN 'NONE' ELSE 'YES' END
indexing               varchar2(4)   'ON'
read_only              varchar2(4)   'NO'
inmemory               varchar2(8)   'DISABLED'
inmemory_priority      varchar2(8)   NULL
inmemory_distribute    varchar2(15)  NULL
inmemory_compression   varchar2(17)  NULL
inmemory_duplicate     varchar2(13)  NULL
cellmemory             varchar2(24)  NULL
inmemory_service       varchar2(12)  NULL
inmemory_service_name  varchar2(100) NULL
memoptimize_read       varchar2(8)   'DISABLED'
memoptimize_write      varchar2(8)   'DISABLED'
_mine boolean sys._ora_is_mine(t.relowner, t.relnamespace)
_visible boolean sys._ora_rel_visible(t.oid, t.relnamespace, t.relowner)
$c$, $s$FROM pg_catalog.pg_class t
JOIN pg_catalog.pg_inherits h ON h.inhparent = t.oid
JOIN pg_catalog.pg_class c ON c.oid = h.inhrelid
WHERE t.relkind = 'p' AND NOT t.relispartition AND sys._ora_shows_schema(t.relnamespace)$s$, '{table_owner}');

SELECT sys._ora_create_dictionary_views('part_tables', 'Partitioned tables %s',
$c$
owner                     varchar2(128) sys._ora_owner(t.relowner, t.relnamespace)
table_name                varchar2(128) sys._ora_name(t.relname)
partitioning_type         varchar2(9)   CASE p.partstrat WHEN 'r' THEN 'RANGE' WHEN 'l' THEN 'LIST' ELSE 'HASH' END
subpartitioning_type      varchar2(9)   COALESCE((SELECT CASE s.partstrat WHEN 'r' THEN 'RANGE' WHEN 'l' THEN 'LIST' ELSE 'HASH' END
	FROM pg_catalog.pg_inherits h JOIN pg_catalog.pg_partitioned_table s ON s.partrelid = h.inhrelid
	WHERE h.inhparent = t.oid ORDER BY h.inhrelid LIMIT 1), 'NONE')
partition_count           number        CASE WHEN EXISTS (SELECT 1 FROM pg_catalog.pg_options_to_table(t.reloptions) o
		WHERE o.option_name = 'partition_interval') THEN 1048575
	ELSE (SELECT pg_catalog.count(*) FROM pg_catalog.pg_inherits h WHERE h.inhparent = t.oid) END
def_subpartition_count    number        0
partitioning_key_count    number        p.partnatts
subpartitioning_key_count number        COALESCE((SELECT s.partnatts
	FROM pg_catalog.pg_inherits h JOIN pg_catalog.pg_partitioned_table s ON s.partrelid = h.inhrelid
	WHERE h.inhparent = t.oid ORDER BY h.inhrelid LIMIT 1), 0)
status                    varchar2(8)   'VALID'
def_tablespace_name       varchar2(30)  (SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
		WHERE s.oid = COALESCE(NULLIF(t.reltablespace, 0), (SELECT d.dattablespace FROM pg_catalog.pg_database d
			WHERE d.datname = pg_catalog.current_database())))
def_pct_free              number        NULL
def_pct_used              number        NULL
def_ini_trans             number        NULL
def_max_trans             number        NULL
def_initial_extent        varchar2(40)  NULL
def_next_extent           varchar2(40)  NULL
def_min_extents           varchar2(40)  NULL
def_max_extents           varchar2(40)  NULL
def_max_size              varchar2(40)  NULL
def_pct_increase          varchar2(40)  NULL
def_freelists             number        NULL
def_freelist_groups       number        NULL
def_logging               varchar2(7)   'YES'
def_compression           varchar2(8)   'NONE'
def_compress_for          varchar2(30)  NULL
def_buffer_pool           varchar2(7)   NULL
def_flash_cache           varchar2(7)   NULL
def_cell_flash_cache      varchar2(7)   NULL
ref_ptn_constraint_name   varchar2(128) NULL
interval                  varchar2(1000) (SELECT o.option_value FROM pg_catalog.pg_options_to_table(t.reloptions) o
	WHERE o.option_name = 'partition_interval')
autolist                  varchar2(3)   'NO'
interval_subpartition     varchar2(1000) NULL
autolist_subpartition     varchar2(3)   'NO'
is_nested                 varchar2(3)   'NO'
def_segment_creation      varchar2(4)   'NO'
def_indexing              varchar2(3)   'ON'
def_inmemory              varchar2(8)   'NONE'
def_inmemory_priority     varchar2(8)   NULL
def_inmemory_distribute   varchar2(15)  NULL
def_inmemory_compression  varchar2(17)  NULL
def_inmemory_duplicate    varchar2(13)  NULL
def_read_only             varchar2(3)   'NO'
def_cellmemory            varchar2(24)  NULL
def_inmemory_service      varchar2(12)  NULL
def_inmemory_service_name varchar2(1000) NULL
_mine boolean sys._ora_is_mine(t.relowner, t.relnamespace)
_visible boolean sys._ora_rel_visible(t.oid, t.relnamespace, t.relowner)
$c$, $s$FROM pg_catalog.pg_partitioned_table p
JOIN pg_catalog.pg_class t ON t.oid = p.partrelid
WHERE NOT t.relispartition AND sys._ora_shows_schema(t.relnamespace)$s$);

SELECT sys._ora_create_dictionary_views('part_key_columns', 'Partitioning columns of tables and indexes %s',
$c$
owner              varchar2(128) sys._ora_owner(c.relowner, c.relnamespace)
name               varchar2(128) sys._ora_name(c.relname)
object_type        char(5)       c.object_type
column_name        varchar2(4000) sys._ora_name(a.attname)
column_position    number        k.pos
collated_column_id number        NULL
_mine boolean sys._ora_is_mine(c.relowner, c.relnamespace)
_visible boolean sys._ora_rel_visible(p.partrelid, c.relnamespace, c.relowner)
$c$, $s$FROM pg_catalog.pg_partitioned_table p
JOIN (SELECT t.oid AS tableid, t.relname, t.relowner, t.relnamespace, 'TABLE' AS object_type
	FROM pg_catalog.pg_class t WHERE t.relkind = 'p' AND NOT t.relispartition
	UNION ALL
	SELECT i.indrelid, x.relname, x.relowner, x.relnamespace, 'INDEX'
	FROM pg_catalog.pg_index i JOIN pg_catalog.pg_class x ON x.oid = i.indexrelid
	WHERE x.relkind = 'I' AND NOT x.relispartition) c ON c.tableid = p.partrelid
CROSS JOIN LATERAL pg_catalog.unnest(p.partattrs::pg_catalog.int2[]) WITH ORDINALITY k(attnum, pos)
JOIN pg_catalog.pg_attribute a ON a.attrelid = p.partrelid AND a.attnum = k.attnum
WHERE sys._ora_shows_schema(c.relnamespace)$s$);

/*
 * Types: object types, and composite types, which are like object types
 * without methods.
 */
CREATE VIEW sys._ora_type_list AS
SELECT t.oid, t.typname, t.typowner, t.typnamespace, t.typrelid, k.oid AS packageid,
	t.typcollkind, t.typcollnotnull, t.typcolllimit, e.typelem, t.typtypmod,
	COALESCE(k.pkgfinal, true) AS final, COALESCE(k.pkginstantiable, true) AS instantiable,
	pg_catalog.pg_has_role(t.typowner, 'USAGE')
		OR (pg_catalog.has_schema_privilege(t.typnamespace, 'USAGE')
			AND pg_catalog.has_type_privilege(t.oid, 'USAGE')) AS visible
FROM pg_catalog.pg_type t
LEFT JOIN pg_catalog.pg_class c ON c.oid = t.typrelid
LEFT JOIN pg_catalog.pg_type e ON e.oid = t.typbasetype AND t.typcollkind <> 'n'
LEFT JOIN pg_catalog.pg_package k ON k.pkgtypeoid = t.oid
WHERE (c.relkind = 'c' OR t.typcollkind <> 'n') AND sys._ora_shows_schema(t.typnamespace);

SELECT sys._ora_create_dictionary_views('types', 'Types %s',
$c$
owner            varchar2(128) sys._ora_owner(t.typowner, t.typnamespace)
type_name        varchar2(128) sys._ora_name(t.typname)
type_oid         raw(16)       pg_catalog.decode(pg_catalog.lpad(pg_catalog.to_hex(t.oid::pg_catalog.int8), 32, '0'), 'hex')
typecode         varchar2(128) CASE t.typcollkind WHEN 'n' THEN 'OBJECT' ELSE 'COLLECTION' END
attributes       number        (SELECT pg_catalog.count(*) FROM pg_catalog.pg_attribute a
	WHERE a.attrelid = t.typrelid AND a.attnum > 0 AND NOT a.attisdropped)
methods          number        CASE WHEN t.packageid IS NULL THEN 0 ELSE (SELECT pg_catalog.count(*)
	FROM pg_catalog.pg_get_subprocs_in_package() s WHERE s.oid = t.packageid) END
predefined       varchar2(3)   'NO'
incomplete       varchar2(3)   'NO'
final            varchar2(3)   CASE WHEN t.final THEN 'YES' ELSE 'NO' END
instantiable     varchar2(3)   CASE WHEN t.instantiable THEN 'YES' ELSE 'NO' END
persistable      varchar2(3)   'YES'
supertype_owner  varchar2(128) NULL
supertype_name   varchar2(128) NULL
local_attributes number        NULL
local_methods    number        NULL
typeid           raw(16)       NULL
_mine boolean sys._ora_is_mine(t.typowner, t.typnamespace)
_visible boolean t.visible
$c$, 'FROM sys._ora_type_list t');

SELECT sys._ora_create_dictionary_views('type_attrs', 'Attributes of types %s',
$c$
owner              varchar2(128) sys._ora_owner(t.typowner, t.typnamespace)
type_name          varchar2(128) sys._ora_name(t.typname)
attr_name          varchar2(128) sys._ora_name(a.attname)
attr_type_mod      varchar2(7)   NULL
attr_type_owner    varchar2(128) sys._ora_data_type_owner(a.atttypid)
attr_type_name     varchar2(128) sys._ora_data_type(a.atttypid, -1)
length             number        CASE WHEN a.atttypmod >= 4 AND sys._ora_data_type(a.atttypid, -1) IN ('CHAR', 'VARCHAR2')
	THEN sys._ora_type_size(a.atttypid, a.atttypmod, 'c')
	WHEN a.atttypmod >= 4 AND sys._ora_data_type(a.atttypid, -1) = 'RAW'
	THEN sys._ora_type_size(a.atttypid, a.atttypmod, 'l') END
precision          number        sys._ora_type_size(a.atttypid, a.atttypmod, 'p')
scale              number        sys._ora_type_size(a.atttypid, a.atttypmod, 's')
character_set_name varchar2(44)  CASE WHEN sys._ora_data_type(a.atttypid, -1) IN ('CHAR', 'VARCHAR2', 'CLOB') THEN 'CHAR_CS'
	WHEN sys._ora_data_type(a.atttypid, -1) = 'NCLOB' THEN 'NCHAR_CS' END
attr_no            number        (SELECT pg_catalog.count(*) FROM pg_catalog.pg_attribute b
	WHERE b.attrelid = a.attrelid AND b.attnum > 0 AND b.attnum <= a.attnum AND NOT b.attisdropped)
inherited          varchar2(3)   'NO'
char_used          varchar2(1)   sys._ora_char_used(a.atttypid)
_mine boolean sys._ora_is_mine(t.typowner, t.typnamespace)
_visible boolean t.visible
$c$, $s$FROM sys._ora_type_list t
JOIN pg_catalog.pg_attribute a ON a.attrelid = t.typrelid
WHERE a.attnum > 0 AND NOT a.attisdropped$s$);

/* Collection types, which are domains over arrays */
SELECT sys._ora_create_dictionary_views('coll_types', 'Collection types %s',
$c$
owner              varchar2(128) sys._ora_owner(t.typowner, t.typnamespace)
type_name          varchar2(128) sys._ora_name(t.typname)
coll_type          varchar2(128) CASE t.typcollkind WHEN 't' THEN 'TABLE' ELSE 'VARYING ARRAY' END
upper_bound        number        NULLIF(t.typcolllimit, -1)
elem_type_mod      varchar2(7)   NULL
elem_type_owner    varchar2(128) sys._ora_data_type_owner(t.typelem)
elem_type_name     varchar2(128) sys._ora_data_type(t.typelem, -1)
length             number        CASE WHEN t.typtypmod >= 4 AND sys._ora_data_type(t.typelem, -1) IN ('CHAR', 'VARCHAR2')
	THEN sys._ora_type_size(t.typelem, t.typtypmod, 'c')
	WHEN t.typtypmod >= 4 AND sys._ora_data_type(t.typelem, -1) = 'RAW'
	THEN sys._ora_type_size(t.typelem, t.typtypmod, 'l') END
precision          number        sys._ora_type_size(t.typelem, t.typtypmod, 'p')
scale              number        sys._ora_type_size(t.typelem, t.typtypmod, 's')
character_set_name varchar2(44)  CASE WHEN sys._ora_data_type(t.typelem, -1) IN ('CHAR', 'VARCHAR2', 'CLOB') THEN 'CHAR_CS'
	WHEN sys._ora_data_type(t.typelem, -1) = 'NCLOB' THEN 'NCHAR_CS' END
elem_storage       varchar2(7)   NULL
nulls_stored       varchar2(3)   CASE WHEN t.typcollnotnull THEN 'NO' ELSE 'YES' END
char_used          varchar2(1)   sys._ora_char_used(t.typelem)
_mine boolean sys._ora_is_mine(t.typowner, t.typnamespace)
_visible boolean t.visible
$c$, 'FROM sys._ora_type_list t WHERE t.typcollkind <> ''n''');

/*
 * Records and collections that are declared in the specification of a package.
 * Subtypes are not listed: where one is used, the views show the type that it
 * is based on.  As in ALL_SOURCE, a specification is only shown to those who
 * may execute the package.
 */
SELECT sys._ora_create_dictionary_views('plsql_types', 'Types declared in packages %s',
$c$
owner          varchar2(128) sys._ora_owner(k.pkgowner, k.pkgnamespace)
type_name      varchar2(136) sys._ora_name(a.type_name::pg_catalog.name)
package_name   varchar2(128) sys._ora_name(k.pkgname)
type_oid       raw(16)       NULL
typecode       varchar2(58)  CASE a.kind WHEN 'r' THEN 'PL/SQL RECORD' ELSE 'COLLECTION' END
attributes     number        (SELECT pg_catalog.count(*) FROM pg_catalog.pg_get_types_in_package() b
	WHERE b.oid = a.oid AND b.type_name = a.type_name AND b.attr_no > 0)
contains_plsql varchar2(3)   NULL
_mine boolean sys._ora_is_mine(k.pkgowner, k.pkgnamespace)
_visible boolean pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
$c$, $s$FROM pg_catalog.pg_get_types_in_package() a
JOIN pg_catalog.pg_package k ON k.oid = a.oid
LEFT JOIN pg_catalog.pg_package e ON e.oid = a.attr_package
WHERE a.attr_no = 0 AND sys._ora_shows_schema(k.pkgnamespace)$s$);

SELECT sys._ora_create_dictionary_views('plsql_type_attrs', 'Fields of records declared in packages %s',
$c$
owner              varchar2(128) sys._ora_owner(k.pkgowner, k.pkgnamespace)
type_name          varchar2(136) sys._ora_name(a.type_name::pg_catalog.name)
package_name       varchar2(128) sys._ora_name(k.pkgname)
attr_name          varchar2(128) sys._ora_name(a.attr_name::pg_catalog.name)
attr_type_mod      varchar2(7)   NULL
attr_type_owner    varchar2(128) CASE WHEN a.attr_kind <> '-' THEN sys._ora_owner(e.pkgowner, e.pkgnamespace) ELSE sys._ora_data_type_owner(a.attr_type) END
attr_type_name     varchar2(136) CASE WHEN a.attr_kind <> '-' THEN sys._ora_name(a.attr_subname::pg_catalog.name) ELSE sys._ora_data_type(a.attr_type, -1) END
attr_type_package  varchar2(128) CASE WHEN a.attr_kind <> '-' THEN sys._ora_name(e.pkgname) END
length             number        CASE WHEN a.attr_typmod >= 4 AND sys._ora_data_type(a.attr_type, -1) IN ('CHAR', 'VARCHAR2')
	THEN sys._ora_type_size(a.attr_type, a.attr_typmod, 'c')
	WHEN a.attr_typmod >= 4 AND sys._ora_data_type(a.attr_type, -1) = 'RAW'
	THEN sys._ora_type_size(a.attr_type, a.attr_typmod, 'l') END
precision          number        sys._ora_type_size(a.attr_type, a.attr_typmod, 'p')
scale              number        sys._ora_type_size(a.attr_type, a.attr_typmod, 's')
character_set_name varchar2(44)  CASE WHEN sys._ora_data_type(a.attr_type, -1) IN ('CHAR', 'VARCHAR2', 'CLOB') THEN 'CHAR_CS'
	WHEN sys._ora_data_type(a.attr_type, -1) = 'NCLOB' THEN 'NCHAR_CS' END
attr_no            number        a.attr_no
char_used          varchar2(1)   sys._ora_char_used(a.attr_type)
_mine boolean sys._ora_is_mine(k.pkgowner, k.pkgnamespace)
_visible boolean pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
$c$, $s$FROM pg_catalog.pg_get_types_in_package() a
JOIN pg_catalog.pg_package k ON k.oid = a.oid
LEFT JOIN pg_catalog.pg_package e ON e.oid = a.attr_package
WHERE a.attr_no > 0 AND sys._ora_shows_schema(k.pkgnamespace)$s$);

SELECT sys._ora_create_dictionary_views('plsql_coll_types', 'Collection types declared in packages %s',
$c$
owner              varchar2(128) sys._ora_owner(k.pkgowner, k.pkgnamespace)
type_name          varchar2(128) sys._ora_name(a.type_name::pg_catalog.name)
package_name       varchar2(128) sys._ora_name(k.pkgname)
coll_type          varchar2(128) CASE a.kind WHEN 't' THEN 'TABLE' WHEN 'v' THEN 'VARYING ARRAY' ELSE 'PL/SQL INDEX TABLE' END
upper_bound        number        a.upper_bound
elem_type_owner    varchar2(128) CASE WHEN a.attr_kind <> '-' THEN sys._ora_owner(e.pkgowner, e.pkgnamespace) ELSE sys._ora_data_type_owner(a.attr_type) END
elem_type_name     varchar2(136) CASE WHEN a.attr_kind <> '-' THEN sys._ora_name(a.attr_subname::pg_catalog.name) ELSE sys._ora_data_type(a.attr_type, -1) END
elem_type_package  varchar2(128) CASE WHEN a.attr_kind <> '-' THEN sys._ora_name(e.pkgname) END
length             number        CASE WHEN a.attr_typmod >= 4 AND sys._ora_data_type(a.attr_type, -1) IN ('CHAR', 'VARCHAR2')
	THEN sys._ora_type_size(a.attr_type, a.attr_typmod, 'c')
	WHEN a.attr_typmod >= 4 AND sys._ora_data_type(a.attr_type, -1) = 'RAW'
	THEN sys._ora_type_size(a.attr_type, a.attr_typmod, 'l') END
precision          number        sys._ora_type_size(a.attr_type, a.attr_typmod, 'p')
scale              number        sys._ora_type_size(a.attr_type, a.attr_typmod, 's')
character_set_name varchar2(44)  CASE WHEN sys._ora_data_type(a.attr_type, -1) IN ('CHAR', 'VARCHAR2', 'CLOB') THEN 'CHAR_CS'
	WHEN sys._ora_data_type(a.attr_type, -1) = 'NCLOB' THEN 'NCHAR_CS' END
elem_storage       varchar2(7)   NULL
nulls_stored       varchar2(3)   'YES'
char_used          varchar2(1)   sys._ora_char_used(a.attr_type)
index_by           varchar2(14)  CASE a.kind WHEN 'i' THEN 'BINARY_INTEGER' WHEN 's' THEN 'VARCHAR2' END
elem_type_mod      varchar2(7)   NULL
_mine boolean sys._ora_is_mine(k.pkgowner, k.pkgnamespace)
_visible boolean pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
$c$, $s$FROM pg_catalog.pg_get_types_in_package() a
JOIN pg_catalog.pg_package k ON k.oid = a.oid
LEFT JOIN pg_catalog.pg_package e ON e.oid = a.attr_package
WHERE a.attr_no = 0 AND a.kind <> 'r' AND sys._ora_shows_schema(k.pkgnamespace)$s$);

/*
 * Functions and procedures.  Those in packages and types have the name of the
 * package in OBJECT_NAME and their own in PROCEDURE_NAME, and there is a row
 * for the package itself.
 */
SELECT sys._ora_create_dictionary_views('procedures', 'Functions, procedures and packages %s',
$c$
owner          varchar2(128) sys._ora_owner(p.owner, p.namespace)
object_name    varchar2(128) sys._ora_name(p.name)
procedure_name varchar2(128) sys._ora_name(p.subname)
object_id      number        p.oid::pg_catalog.int8
subprogram_id  number        p.subprogram_id
overload       varchar2(40)  p.overload
object_type    varchar2(13)  p.type
aggregate      varchar2(3)   CASE WHEN p.aggregate THEN 'YES' ELSE 'NO' END
pipelined      varchar2(3)   CASE WHEN p.pipelined THEN 'YES' ELSE 'NO' END
impltypeowner  varchar2(128) NULL
impltypename   varchar2(128) NULL
parallel       varchar2(3)   CASE WHEN p.parallel THEN 'YES' ELSE 'NO' END
interface      varchar2(3)   'NO'
deterministic  varchar2(3)   CASE WHEN p.deterministic THEN 'YES' ELSE 'NO' END
authid         varchar2(12)  CASE WHEN p.definer THEN 'DEFINER' ELSE 'CURRENT_USER' END
result_cache   varchar2(3)   'NO'
origin_con_id  number        0
polymorphic    varchar2(5)   'NULL'
_mine boolean sys._ora_is_mine(p.owner, p.namespace)
_visible boolean p.visible
$c$, $s$FROM (
	SELECT p.oid, p.proname AS name, NULL::pg_catalog.name AS subname, 1 AS subprogram_id,
		NULL::pg_catalog.text AS overload,
		CASE p.prokind WHEN 'p' THEN 'PROCEDURE' ELSE 'FUNCTION' END AS type,
		p.prokind = 'a' AS aggregate, p.proparallel <> 'u' AS parallel,
		p.provolatile = 'i' AS deterministic, sys._ora_is_pipelined(p.oid) AS pipelined,
		p.prosecdef AS definer,
		p.proowner AS owner, p.pronamespace AS namespace,
		pg_catalog.pg_has_role(p.proowner, 'USAGE')
			OR (pg_catalog.has_schema_privilege(p.pronamespace, 'USAGE')
				AND pg_catalog.has_function_privilege(p.oid, 'EXECUTE')) AS visible
	FROM pg_catalog.pg_proc p
	WHERE NOT sys._ora_is_inline_trigger(p.prorettype, p.prolang, p.probin)
	UNION ALL
	SELECT t.oid, t.tgname, NULL, 1, NULL, 'TRIGGER', false, false, false, false, true, c.relowner, c.relnamespace,
		sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
	FROM pg_catalog.pg_trigger t JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid
	WHERE NOT t.tgisinternal AND t.tgparentid = 0
	UNION ALL
	SELECT t.oid, t.stgname, NULL, 1, NULL, 'TRIGGER', false, false, false, false, true, t.stgowner, t.stgnamespace,
		pg_catalog.pg_has_role(t.stgowner, 'USAGE')
	FROM pg_catalog.pg_system_trigger t
	UNION ALL
	SELECT k.oid, k.pkgname, NULL, 0, NULL, CASE WHEN k.pkgtypeoid = 0 THEN 'PACKAGE' ELSE 'TYPE' END,
		false, false, false, false, k.define_invok, k.pkgowner, k.pkgnamespace,
		pg_catalog.pg_has_role(k.pkgowner, 'USAGE')
			OR (pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
				AND pg_catalog.has_package_privilege(k.oid, 'EXECUTE'))
	FROM pg_catalog.pg_package k
	UNION ALL
	SELECT k.oid, k.pkgname, s.proc_name::pg_catalog.name, s.fno + 1,
		CASE WHEN s.overloads > 1 THEN s.overload::pg_catalog.text END,
		CASE WHEN k.pkgtypeoid = 0 THEN 'PACKAGE' ELSE 'TYPE' END,
		false, false, false, s.pipelined, k.define_invok, k.pkgowner, k.pkgnamespace,
		pg_catalog.pg_has_role(k.pkgowner, 'USAGE')
			OR (pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
				AND pg_catalog.has_package_privilege(k.oid, 'EXECUTE'))
	FROM pg_catalog.pg_package k
	JOIN (SELECT s.oid, s.proc_name, s.fno, s.pipelined,
			pg_catalog.count(*) OVER (PARTITION BY s.oid, s.proc_name) AS overloads,
			pg_catalog.row_number() OVER (PARTITION BY s.oid, s.proc_name ORDER BY s.fno) AS overload
		FROM pg_catalog.pg_get_subprocs_in_package() s) s ON s.oid = k.oid
) p
WHERE sys._ora_shows_schema(p.namespace)$s$);

/*
 * Arguments of functions and procedures.  As in Oracle, a parameter that is
 * declared with a subtype has the type that the subtype is based on.  For a
 * record or collection of a package, TYPE_NAME is the package, and TYPE_SUBNAME
 * is the type.
 */
CREATE VIEW sys._ora_arguments AS
WITH args AS (
	SELECT p.proowner AS owner_oid, p.pronamespace AS namespace_oid, p.oid AS object_oid,
		p.proname::pg_catalog.text AS object_name, NULL::pg_catalog.text AS package_name,
		NULL::pg_catalog.text AS overload, 1 AS subprogram_id, p.prokind AS kind,
		q.argument_name, q.data_type, q.in_out, q.position,
		pg_catalog.pg_get_function_arg_default(p.oid, q.position) IS NOT NULL AS defaulted,
		r.type_name, r.type_subname, r.type_object_type,
		COALESCE(r.type_kind, '-') AS type_kind, r.type_package,
		r.data_length, r.data_precision, r.data_scale, r.pls_type
	FROM pg_catalog.pg_proc p
	CROSS JOIN LATERAL (
		/* the result of a function, also if it has no arguments */
		SELECT NULL::pg_catalog.text AS argument_name, p.prorettype AS data_type,
			'o'::pg_catalog.text AS in_out, 0 AS position
		WHERE p.prokind = 'f'
		UNION ALL
		SELECT p.proargnames[x.ord], x.type_oid,
			COALESCE(p.proargmodes[x.ord]::pg_catalog.text, 'i'), x.ord::pg_catalog.int4
		FROM pg_catalog.unnest(COALESCE(p.proallargtypes, p.proargtypes::pg_catalog.oid[]))
			WITH ORDINALITY AS x(type_oid, ord)) q
	LEFT JOIN pg_catalog.pg_get_function_arg_reference_typerowtype() r
		ON r.oid = p.oid AND r.position = q.position
	WHERE p.prokind IN ('f', 'p')
		AND p.pronamespace NOT IN ('pg_catalog'::pg_catalog.regnamespace,
			'pg_toast'::pg_catalog.regnamespace, 'information_schema'::pg_catalog.regnamespace)
		AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_trigger g WHERE g.tgfoid = p.oid)
		AND NOT sys._ora_is_inline_trigger(p.prorettype, p.prolang, p.probin)
	UNION ALL
	SELECT s.owner, s.namespace, s.oid, s.proc_name, s.package_name,
		CASE WHEN s.overload_count > 1 THEN s.overload_no::pg_catalog.text END,
		s.fno + 1, s.kind, NULLIF(s.argnames[x.ord], '_NULL_'), s.argtypes[x.ord - 1],
		s.argmodes[x.ord]::pg_catalog.text, x.ord - CASE WHEN s.kind = 'f' THEN 1 ELSE 0 END,
		s.argdefaults[x.ord] IS NOT NULL AND s.argdefaults[x.ord] <> '_NULL_',
		NULLIF(s.type_names[x.ord], '_NULL_'), s.type_subnames[x.ord],
		NULLIF(s.type_object_types[x.ord], '_NULL_'), s.type_kinds[x.ord], s.type_packages[x.ord],
		NULLIF(s.data_lengths[x.ord], 0), NULLIF(s.data_precisions[x.ord], 0),
		CASE WHEN s.data_precisions[x.ord] > 0 THEN s.data_scales[x.ord] END, s.argtypenames[x.ord]
	FROM (SELECT s.*,
			pg_catalog.count(*) OVER (PARTITION BY s.oid, s.proc_name) AS overload_count,
			pg_catalog.row_number() OVER (PARTITION BY s.oid, s.proc_name ORDER BY s.fno) AS overload_no
		FROM pg_catalog.pg_get_subprocs_in_package() s) s
	CROSS JOIN LATERAL pg_catalog.generate_subscripts(s.argnames, 1) AS x(ord))
SELECT
	sys._ora_name(pg_catalog.pg_get_userbyid(a.owner_oid))::sys.oravarcharbyte(128) AS owner,
	sys._ora_name(a.object_name::pg_catalog.name)::sys.oravarcharbyte(128) AS object_name,
	sys._ora_name(a.package_name::pg_catalog.name)::sys.oravarcharbyte(128) AS package_name,
	a.object_oid::pg_catalog.int8::sys.number AS object_id,
	a.overload::sys.oravarcharbyte(40) AS overload,
	a.subprogram_id::sys.number AS subprogram_id,
	sys._ora_name(a.argument_name::pg_catalog.name)::sys.oravarcharbyte(128) AS argument_name,
	a.position::sys.number AS position,
	(CASE WHEN a.kind = 'f' THEN a.position + 1 ELSE a.position END)::sys.number AS sequence,
	0::sys.number AS data_level,
	(CASE
		WHEN a.type_kind = 'r' OR a.type_object_type IN ('table', 'view') THEN 'PL/SQL RECORD'
		WHEN a.type_kind = 't' OR t.typcollkind = 't' THEN 'TABLE'
		WHEN a.type_kind = 'v' OR t.typcollkind = 'v' THEN 'VARRAY'
		WHEN a.type_kind IN ('i', 's') THEN 'PL/SQL TABLE'
		WHEN t.typtype = 'c' THEN CASE c.relkind WHEN 'c' THEN 'OBJECT' ELSE 'PL/SQL RECORD' END
		WHEN t.oid = 'pg_catalog.record'::pg_catalog.regtype THEN 'PL/SQL RECORD'
		WHEN t.oid = 'pg_catalog.refcursor'::pg_catalog.regtype THEN 'REF CURSOR'
		WHEN t.oid = 'pg_catalog.bool'::pg_catalog.regtype THEN 'PL/SQL BOOLEAN'
		/* PLS_INTEGER, as INTEGER is a NUMBER */
		WHEN t.oid = 'pg_catalog.int4'::pg_catalog.regtype THEN 'BINARY_INTEGER'
		WHEN t.typname = 'number' AND a.data_scale = -127 THEN 'FLOAT'
		ELSE pg_catalog.regexp_replace(sys._ora_data_type(t.oid, -1)::pg_catalog.text, '\(\d+\)', pg_catalog.repeat(' ', 0), 'g')
	END)::sys.oravarcharbyte(30) AS data_type,
	(CASE WHEN a.defaulted THEN 'Y' ELSE 'N' END)::sys.oravarcharbyte(1) AS defaulted,
	NULL::sys.long AS default_value,
	NULL::sys.number AS default_length,
	(CASE COALESCE(a.in_out, 'i') WHEN 'i' THEN 'IN' WHEN 'o' THEN 'OUT' WHEN 'b' THEN 'IN/OUT' END)::sys.oravarcharbyte(9) AS in_out,
	(CASE WHEN a.data_length IS NOT NULL THEN a.data_length
		WHEN t.typname IN ('int2', 'int8', 'float4', 'float8', 'numeric', 'number') THEN 22
		WHEN t.typname IN ('long', 'long_raw') THEN 32760 END)::sys.number AS data_length,
	(CASE WHEN a.data_precision IS NOT NULL THEN a.data_precision
		WHEN t.typname IN ('int2', 'int8') THEN 38
		WHEN t.typname = 'float4' THEN 63
		WHEN t.typname = 'float8' THEN 126
		WHEN t.typname IN ('timestamp', 'timestamptz', 'oratimestamp', 'oratimestamptz', 'oratimestampltz') THEN 6
		END)::sys.number AS data_precision,
	(CASE WHEN a.data_precision = 38 AND a.data_scale = 0 THEN NULL	-- INTEGER
		WHEN a.data_scale IS NOT NULL THEN a.data_scale
		WHEN t.typname IN ('float4', 'float8') THEN -127 END)::sys.number AS data_scale,
	(CASE WHEN t.typname IN ('numeric', 'number', 'int2', 'int8', 'float4', 'float8') THEN 10 END)::sys.number AS radix,
	(CASE WHEN sys._ora_data_type(t.oid, -1) IN ('CHAR', 'VARCHAR2', 'CLOB') THEN 'CHAR_CS'
		WHEN sys._ora_data_type(t.oid, -1) = 'NCLOB' THEN 'NCHAR_CS' END)::sys.oravarcharbyte(44) AS character_set_name,
	(CASE WHEN a.type_kind <> '-' THEN sys._ora_owner(k.pkgowner, k.pkgnamespace)
		WHEN t.typcollkind <> 'n' OR c.relkind IS NOT NULL THEN sys._ora_owner(t.typowner, t.typnamespace)
		END)::sys.oravarcharbyte(128) AS type_owner,
	(CASE WHEN a.type_kind <> '-' THEN sys._ora_name(k.pkgname)
		WHEN t.typcollkind <> 'n' OR c.relkind IS NOT NULL THEN sys._ora_name(t.typname)
		END)::sys.oravarcharbyte(128) AS type_name,
	(CASE WHEN a.type_kind <> '-' THEN sys._ora_name(a.type_subname::pg_catalog.name) END)::sys.oravarcharbyte(128) AS type_subname,
	NULL::sys.oravarcharbyte(128) AS type_link,
	(CASE WHEN a.type_kind <> '-' THEN 'PACKAGE'
		WHEN t.typcollkind <> 'n' OR c.relkind = 'c' THEN 'TYPE'
		WHEN c.relkind IN ('v', 'm') THEN 'VIEW'
		WHEN c.relkind IS NOT NULL THEN 'TABLE' END)::sys.oravarcharbyte(128) AS type_object_type,
	(CASE
		WHEN a.type_kind <> '-' OR t.typcollkind <> 'n' OR t.typtype NOT IN ('b', 'd') THEN NULL
		WHEN t.typname IN ('nclob', 'clob') THEN 'CLOB'
		WHEN t.typname = 'long_raw' THEN 'LONG RAW'
		WHEN t.typname = 'bool' THEN 'BOOLEAN'
		WHEN t.oid = 'pg_catalog.int4'::pg_catalog.regtype THEN
			CASE WHEN a.pls_type ~* 'binary_integer' THEN 'BINARY_INTEGER' ELSE 'PLS_INTEGER' END
		WHEN t.typname = 'number' AND a.data_precision = 38 AND a.data_scale = 0 THEN 'INTEGER'
		WHEN t.typtype = 'd' THEN sys._ora_data_type(t.oid, -1)
		ELSE sys.ora_case_trans(COALESCE(NULLIF(a.pls_type, '_NULL_'), t.oid::pg_catalog.regtype::pg_catalog.text)::sys.oravarcharbyte)
	END)::sys.oravarcharbyte(30) AS pls_type,
	(CASE WHEN sys._ora_data_type(t.oid, -1) IN ('CHAR', 'VARCHAR2') THEN a.data_length ELSE 0 END)::sys.number AS char_length,
	COALESCE(sys._ora_char_used(t.oid), '0')::sys.oravarcharbyte(1) AS char_used,
	0::sys.number AS origin_con_id,
	a.owner_oid AS _owner_oid, a.namespace_oid AS _namespace_oid, a.object_oid AS _object_oid,
	a.package_name IS NOT NULL AS _is_package
FROM args a
LEFT JOIN pg_catalog.pg_type t ON t.oid = a.data_type
LEFT JOIN pg_catalog.pg_class c ON c.oid = t.typrelid AND t.typtype = 'c'
LEFT JOIN pg_catalog.pg_package k ON k.oid = a.type_package AND a.type_kind <> '-';

/* Objects in the schema sys belong to SYS, as in the other views */
CREATE VIEW sys.dba_arguments AS
SELECT
	(CASE WHEN _namespace_oid = 9900 THEN 'SYS' ELSE owner END)::sys.oravarcharbyte(128) AS owner,
	object_name, package_name, object_id, overload, subprogram_id, argument_name, position, sequence,
	data_level, data_type, defaulted, default_value, default_length, in_out, data_length,
	data_precision, data_scale, radix, character_set_name, type_owner, type_name, type_subname,
	type_link, type_object_type, pls_type, char_length, char_used, origin_con_id
FROM sys._ora_arguments
ORDER BY owner, object_id, subprogram_id, sequence;

CREATE VIEW sys.all_arguments AS
SELECT
	(CASE WHEN _namespace_oid = 9900 THEN 'SYS' ELSE owner END)::sys.oravarcharbyte(128) AS owner,
	object_name, package_name, object_id, overload, subprogram_id, argument_name, position, sequence,
	data_level, data_type, defaulted, default_value, default_length, in_out, data_length,
	data_precision, data_scale, radix, character_set_name, type_owner, type_name, type_subname,
	type_link, type_object_type, pls_type, char_length, char_used, origin_con_id
FROM sys._ora_arguments
WHERE pg_catalog.has_schema_privilege(_namespace_oid, 'USAGE')
	AND CASE WHEN _is_package THEN pg_catalog.has_package_privilege(_object_oid, 'EXECUTE')
		ELSE pg_catalog.has_function_privilege(_object_oid, 'EXECUTE') END
ORDER BY owner, object_id, subprogram_id, sequence;

CREATE VIEW sys.user_arguments AS
SELECT
	object_name, package_name, object_id, overload, subprogram_id, argument_name, position, sequence,
	data_level, data_type, defaulted, default_value, default_length, in_out, data_length,
	data_precision, data_scale, radix, character_set_name, type_owner, type_name, type_subname,
	type_link, type_object_type, pls_type, char_length, char_used, origin_con_id
FROM sys._ora_arguments
WHERE sys._ora_is_mine(_owner_oid, _namespace_oid)
ORDER BY object_id, subprogram_id, sequence;

GRANT SELECT ON sys.dba_arguments, sys.all_arguments, sys.user_arguments TO PUBLIC;

/*
 * The source of functions, procedures, packages, types and triggers.  As in
 * Oracle, TEXT includes the end of the line.  The bodies of packages and types
 * are shown to their owner and to roles that may read everything only.
 */
CREATE FUNCTION sys._ora_package_source(pkgname pg_catalog.name, typrelid pg_catalog.oid,
	spec_source pg_catalog.text, body_source pg_catalog.text)
RETURNS TABLE (type pg_catalog.text, source pg_catalog.text)
LANGUAGE sql STABLE PARALLEL SAFE
SET search_path TO pg_catalog
AS $$
	SELECT s.type, s.type || ' '
		|| CASE WHEN pg_catalog.quote_ident(pkgname::text) = pkgname::text
		        THEN pg_catalog.upper(pkgname::text COLLATE pg_catalog.U&"C")
		        ELSE pg_catalog.quote_ident(pkgname::text) END
		|| CASE WHEN s.type = 'TYPE' THEN
			/* the stored declaration has the methods only, as in a package */
			' AS OBJECT (' || pg_catalog.chr(10)
			|| COALESCE((SELECT pg_catalog.string_agg('  ' || pg_catalog.quote_ident(a.attname::text) || ' '
					|| pg_catalog.format_type(a.atttypid, a.atttypmod), ',' || pg_catalog.chr(10) ORDER BY a.attnum)
				FROM pg_catalog.pg_attribute a
				WHERE a.attrelid = typrelid AND a.attnum > 0 AND NOT a.attisdropped), ' ')
			|| COALESCE(',' || pg_catalog.chr(10) || '  ' || pg_catalog.regexp_replace(
				pg_catalog.substring(s.source, '^\s*(\S.*);\s*end\s*$'), ';[ \t]*\n\s*', E',\n  ', 'g'), ' ')
			|| ')'
		ELSE ' IS' || pg_catalog.chr(10)
			|| CASE WHEN pg_catalog.right(pg_catalog.rtrim(s.source, E' \t\r\n'), 1) = ';'
				THEN s.source ELSE pg_catalog.rtrim(s.source, E' \t\r\n') || ';' END
		END
	FROM (VALUES (CASE WHEN typrelid = 0 THEN 'PACKAGE' ELSE 'TYPE' END, spec_source),
		(CASE WHEN typrelid = 0 THEN 'PACKAGE BODY' ELSE 'TYPE BODY' END, body_source)) AS s(type, source)
	WHERE s.source IS NOT NULL
$$;

SELECT sys._ora_create_dictionary_views('source', 'Source of stored objects %s',
$c$
owner         varchar2(128) sys._ora_owner(s.owner, s.namespace)
name          varchar2(128) sys._ora_name(s.name)
type          varchar2(12)  s.type
line          number        l.line
text          varchar2(4000) l.text
origin_con_id number        0
_mine boolean sys._ora_is_mine(s.owner, s.namespace)
_visible boolean s.visible
$c$, $s$FROM (
	SELECT p.proname AS name, p.proowner AS owner, p.pronamespace AS namespace,
		CASE p.prokind WHEN 'p' THEN 'PROCEDURE' ELSE 'FUNCTION' END AS type,
		CASE WHEN sys._ora_routine_is_valid(p.oid) THEN pg_catalog.substring(pg_catalog.pg_get_functiondef(p.oid),
				pg_catalog.length('CREATE OR REPLACE ') + 1)
			ELSE p.prosrc END AS source,
		pg_catalog.has_schema_privilege(p.pronamespace, 'USAGE')
			AND pg_catalog.has_function_privilege(p.oid, 'EXECUTE') AS visible
	FROM pg_catalog.pg_proc p
	WHERE p.prokind IN ('f', 'p', 'w')
		AND NOT sys._ora_is_inline_trigger(p.prorettype, p.prolang, p.probin)
	UNION ALL
	SELECT t.tgname, c.relowner, c.relnamespace, 'TRIGGER',
		pg_catalog.rtrim(pg_catalog.substring(pg_catalog.pg_get_triggerdef(t.oid), pg_catalog.length('CREATE ') + 1),
			E' \t\r\n;') || ';',
		sys._ora_rel_visible(c.oid, c.relnamespace, c.relowner)
	FROM pg_catalog.pg_trigger t JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid
	WHERE NOT t.tgisinternal AND t.tgparentid = 0
	UNION ALL
	SELECT t.stgname, t.stgowner, t.stgnamespace, 'TRIGGER',
		pg_catalog.rtrim(pg_catalog.substring(pg_catalog.pg_get_system_triggerdef(t.oid), pg_catalog.length('CREATE ') + 1),
			E' \t\r\n;') || ';',
		pg_catalog.pg_has_role(t.stgowner, 'USAGE')
	FROM pg_catalog.pg_system_trigger t
	UNION ALL
	SELECT t.typname, t.typowner, t.typnamespace, 'TYPE',
		pg_catalog.rtrim('TYPE ' || pg_catalog.quote_ident(t.typname::pg_catalog.text) || ' AS '
			|| CASE t.typcollkind WHEN 't' THEN 'TABLE' ELSE 'VARRAY(' || t.typcolllimit || ')' END
			|| ' OF ' || pg_catalog.format_type(t.typelem, t.typtypmod)
			|| CASE WHEN t.typcollnotnull THEN ' NOT NULL' ELSE ' ' END),
		t.visible
	FROM sys._ora_type_list t
	WHERE t.typcollkind <> 'n'
	UNION ALL
	SELECT k.pkgname, k.pkgowner, k.pkgnamespace, s.type, s.source,
		pg_catalog.has_schema_privilege(k.pkgnamespace, 'USAGE')
			AND (pg_catalog.has_package_privilege(k.oid, 'EXECUTE')
				OR (k.pkgtypeoid <> 0 AND pg_catalog.has_type_privilege(k.pkgtypeoid, 'USAGE')))
	FROM pg_catalog.pg_package k
	LEFT JOIN pg_catalog.pg_package_body b ON b.pkgoid = k.oid
		AND (pg_catalog.pg_has_role(k.pkgowner, 'USAGE') OR pg_catalog.pg_has_role('pg_read_all_data', 'USAGE'))
	CROSS JOIN LATERAL sys._ora_package_source(k.pkgname,
		COALESCE((SELECT t.typrelid FROM pg_catalog.pg_type t WHERE t.oid = k.pkgtypeoid), 0),
		k.pkgsrc, b.bodysrc) s
) s
CROSS JOIN LATERAL pg_catalog.regexp_split_to_table(s.source, '(?<=\n)') WITH ORDINALITY l(text, line)
WHERE sys._ora_shows_schema(s.namespace)$s$);

/*
 * Errors of stored objects.  There are none: a routine with an error is not
 * created.
 */
SELECT sys._ora_create_dictionary_views('errors', 'Errors of stored objects %s',
$c$
owner          varchar2(128) NULL
name           varchar2(128) NULL
type           varchar2(12)  NULL
sequence       number        NULL
line           number        NULL
position       number        NULL
text           varchar2(4000) NULL
attribute      varchar2(9)   NULL
message_number number        NULL
_mine boolean false
_visible boolean false
$c$, 'WHERE false');

/*
 * Dependencies, as far as PostgreSQL records them: those of views, of types,
 * of the declarations and, for SQL functions with a parsed body, the bodies of
 * routines, of triggers and of synonyms.  What the statements in a PL/iSQL
 * body refer to is not recorded.
 */
CREATE VIEW sys._ora_dependency_list AS
SELECT DISTINCT e.classid, e.objid,
	CASE WHEN r.relkind <> 'c' THEN 'pg_class'::pg_catalog.regclass::pg_catalog.oid
		WHEN k.oid IS NOT NULL THEN 'pg_package'::pg_catalog.regclass::pg_catalog.oid
		ELSE e.refclassid END AS refclassid,
	CASE WHEN r.relkind <> 'c' THEN r.oid WHEN k.oid IS NOT NULL THEN k.oid
		WHEN t.typelem <> 0 THEN t.typelem ELSE e.refobjid END AS refobjid
FROM (
	SELECT 'pg_class'::pg_catalog.regclass::pg_catalog.oid AS classid, w.ev_class AS objid, d.refclassid, d.refobjid
	FROM pg_catalog.pg_rewrite w
	JOIN pg_catalog.pg_depend d ON d.classid = 'pg_rewrite'::pg_catalog.regclass AND d.objid = w.oid
	WHERE d.deptype = 'n' AND NOT (d.refclassid = 'pg_class'::pg_catalog.regclass AND d.refobjid = w.ev_class)
	UNION ALL
	SELECT d.classid, d.objid, d.refclassid, d.refobjid
	FROM pg_catalog.pg_depend d
	WHERE d.classid IN ('pg_proc'::pg_catalog.regclass, 'pg_package'::pg_catalog.regclass,
			'pg_package_body'::pg_catalog.regclass)
		AND d.deptype IN ('n', 't')
	UNION ALL
	SELECT 'pg_package_body'::pg_catalog.regclass, b.oid, 'pg_package'::pg_catalog.regclass, b.pkgoid
	FROM pg_catalog.pg_package_body b
	UNION ALL
	SELECT CASE WHEN k.oid IS NULL THEN 'pg_type'::pg_catalog.regclass::pg_catalog.oid
			ELSE 'pg_package'::pg_catalog.regclass::pg_catalog.oid END,
		COALESCE(k.oid, t.oid), d.refclassid, d.refobjid
	FROM pg_catalog.pg_type t
	JOIN pg_catalog.pg_class c ON c.oid = t.typrelid AND c.relkind = 'c'
	JOIN pg_catalog.pg_depend d ON d.classid = 'pg_class'::pg_catalog.regclass AND d.objid = c.oid AND d.deptype = 'n'
	LEFT JOIN pg_catalog.pg_package k ON k.pkgtypeoid = t.oid
	UNION ALL
	SELECT 'pg_trigger'::pg_catalog.regclass, t.oid, 'pg_class'::pg_catalog.regclass, t.tgrelid
	FROM pg_catalog.pg_trigger t WHERE NOT t.tgisinternal
	UNION ALL
	SELECT 'pg_synonym'::pg_catalog.regclass, s.oid, o.classid, o.oid
	FROM pg_catalog.pg_synonym s
	JOIN pg_catalog.pg_namespace n ON n.nspname = s.synobjschema
	JOIN (SELECT 'pg_class'::pg_catalog.regclass::pg_catalog.oid AS classid, c.oid, c.relname AS name, c.relnamespace AS namespace
		FROM pg_catalog.pg_class c WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm', 'S')
		UNION ALL
		SELECT 'pg_proc'::pg_catalog.regclass, p.oid, p.proname, p.pronamespace FROM pg_catalog.pg_proc p
		UNION ALL
		SELECT 'pg_package'::pg_catalog.regclass, k.oid, k.pkgname, k.pkgnamespace FROM pg_catalog.pg_package k
		) o ON o.name = s.synobjname AND o.namespace = n.oid
) e
LEFT JOIN pg_catalog.pg_type t ON e.refclassid = 'pg_type'::pg_catalog.regclass AND t.oid = e.refobjid
LEFT JOIN pg_catalog.pg_class r ON r.oid = t.typrelid
LEFT JOIN pg_catalog.pg_package k ON k.pkgtypeoid = t.oid;

SELECT sys._ora_create_dictionary_views('dependencies', 'Dependencies of objects %s',
$c$
owner                varchar2(128) CASE WHEN o.is_public THEN 'PUBLIC' ELSE sys._ora_owner(o.owner, o.namespace) END
name                 varchar2(128) sys._ora_name(o.name)
type                 varchar2(18)  o.type
referenced_owner     varchar2(128) sys._ora_owner(r.owner, r.namespace)
referenced_name      varchar2(128) sys._ora_name(r.name)
referenced_type      varchar2(18)  r.type
referenced_link_name varchar2(128) NULL
dependency_type      varchar2(4)   'HARD'
_mine boolean sys._ora_is_mine(o.owner, o.namespace) AND NOT o.is_public
_visible boolean o.visible
$c$, $s$FROM sys._ora_dependency_list d
JOIN sys._ora_object_list o ON o.classid = d.classid AND o.oid = d.objid
JOIN sys._ora_object_list r ON r.classid = d.refclassid AND r.oid = d.refobjid
WHERE NOT o.extra AND NOT r.extra AND (o.classid, o.oid) <> (r.classid, r.oid)
	/* these are operators, casts and functions of SQL in Oracle, not objects */
	AND NOT (r.classid = 'pg_proc'::pg_catalog.regclass AND r.namespace = 9900)
	AND sys._ora_shows_schema(o.namespace) AND sys._ora_shows_schema(r.namespace)$s$);

/*
 * Privileges on objects.  The privileges that an owner has on his own objects
 * are not shown, as in Oracle.  USAGE of a sequence is SELECT in Oracle, and
 * USAGE of a type is EXECUTE.  Privileges that don't exist in Oracle have
 * their PostgreSQL names.
 */
CREATE VIEW sys._ora_privilege_list AS
SELECT DISTINCT p.type, p.name, p.owner, p.namespace, p.grantor, p.grantee,
	CASE WHEN p.privilege <> 'USAGE' THEN p.privilege
		WHEN p.type = 'SEQUENCE' THEN 'SELECT' ELSE 'EXECUTE' END AS privilege,
	p.grantable, p.column_name
FROM (
	SELECT CASE c.relkind WHEN 'v' THEN 'VIEW' WHEN 'm' THEN 'MATERIALIZED VIEW' WHEN 'S' THEN 'SEQUENCE'
			ELSE 'TABLE' END AS type,
		c.relname AS name, c.relowner AS owner, c.relnamespace AS namespace,
		a.grantor, a.grantee, a.privilege_type AS privilege, a.is_grantable AS grantable,
		NULL::pg_catalog.name AS column_name
	FROM pg_catalog.pg_class c CROSS JOIN LATERAL pg_catalog.aclexplode(c.relacl) a
	WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm', 'S') AND NOT c.relispartition
		AND NOT (c.relkind = 'S' AND c.relhasrowid)
	UNION ALL
	SELECT CASE c.relkind WHEN 'v' THEN 'VIEW' ELSE 'TABLE' END, c.relname, c.relowner, c.relnamespace,
		a.grantor, a.grantee, a.privilege_type, a.is_grantable, b.attname
	FROM pg_catalog.pg_class c
	JOIN pg_catalog.pg_attribute b ON b.attrelid = c.oid
	CROSS JOIN LATERAL pg_catalog.aclexplode(b.attacl) a
	WHERE c.relkind IN ('r', 'p', 'f', 'v', 'm') AND NOT c.relispartition AND NOT b.attisdropped
	UNION ALL
	SELECT CASE p.prokind WHEN 'p' THEN 'PROCEDURE' ELSE 'FUNCTION' END, p.proname, p.proowner, p.pronamespace,
		a.grantor, a.grantee, a.privilege_type, a.is_grantable, NULL
	FROM pg_catalog.pg_proc p
	CROSS JOIN LATERAL pg_catalog.aclexplode(COALESCE(p.proacl, pg_catalog.acldefault('f', p.proowner))) a
	WHERE NOT sys._ora_is_inline_trigger(p.prorettype, p.prolang, p.probin)
	UNION ALL
	SELECT 'PACKAGE', k.pkgname, k.pkgowner, k.pkgnamespace, a.grantor, a.grantee, a.privilege_type, a.is_grantable, NULL
	FROM pg_catalog.pg_package k CROSS JOIN LATERAL pg_catalog.aclexplode(k.pkgacl) a
	WHERE k.pkgtypeoid = 0
	UNION ALL
	SELECT 'TYPE', t.typname, t.typowner, t.typnamespace, a.grantor, a.grantee, a.privilege_type, a.is_grantable, NULL
	FROM pg_catalog.pg_type t
	LEFT JOIN pg_catalog.pg_class c ON c.oid = t.typrelid
	CROSS JOIN LATERAL pg_catalog.aclexplode(COALESCE(t.typacl, pg_catalog.acldefault('T', t.typowner))) a
	WHERE c.relkind = 'c' OR t.typcollkind <> 'n'
) p
WHERE p.grantee <> p.owner AND sys._ora_shows_schema(p.namespace);

SELECT sys._ora_create_dictionary_views('tab_privs', 'Privileges on objects %s',
$c$
grantee    varchar2(128) CASE WHEN p.grantee = 0 THEN 'PUBLIC' ELSE sys._ora_owner(p.grantee, 0) END
owner      varchar2(128) sys._ora_owner(p.owner, p.namespace)
table_name varchar2(128) sys._ora_name(p.name)
grantor    varchar2(128) sys._ora_owner(p.grantor, 0)
privilege  varchar2(40)  p.privilege
grantable  varchar2(3)   CASE WHEN p.grantable THEN 'YES' ELSE 'NO' END
hierarchy  varchar2(3)   'NO'
common     varchar2(3)   'NO'
type       varchar2(24)  p.type
inherited  varchar2(3)   'NO'
_mine boolean pg_catalog.pg_get_userbyid(p.owner) = current_user OR pg_catalog.pg_get_userbyid(p.grantor) = current_user
	OR (p.grantee <> 0 AND pg_catalog.pg_get_userbyid(p.grantee) = current_user)
_visible boolean p.grantee = 0 OR pg_catalog.pg_has_role(p.owner, 'USAGE') OR pg_catalog.pg_has_role(p.grantor, 'USAGE')
	OR pg_catalog.pg_has_role(p.grantee, 'USAGE')
$c$, 'FROM sys._ora_privilege_list p WHERE p.column_name IS NULL', '{}');

/* ALL_TAB_PRIVS has the columns in another order */
DROP VIEW sys.all_tab_privs;
CREATE VIEW sys.all_tab_privs AS
SELECT grantor, grantee, owner AS table_schema, table_name, privilege, grantable, hierarchy, common, type, inherited
FROM sys._ora_tab_privs WHERE _visible;
GRANT SELECT ON sys.all_tab_privs TO PUBLIC;
COMMENT ON VIEW sys.all_tab_privs IS 'Privileges on objects accessible to the user';

SELECT sys._ora_create_dictionary_views('col_privs', 'Privileges on columns %s',
$c$
grantee     varchar2(128) CASE WHEN p.grantee = 0 THEN 'PUBLIC' ELSE sys._ora_owner(p.grantee, 0) END
owner       varchar2(128) sys._ora_owner(p.owner, p.namespace)
table_name  varchar2(128) sys._ora_name(p.name)
column_name varchar2(128) sys._ora_name(p.column_name)
grantor     varchar2(128) sys._ora_owner(p.grantor, 0)
privilege   varchar2(40)  p.privilege
grantable   varchar2(3)   CASE WHEN p.grantable THEN 'YES' ELSE 'NO' END
common      varchar2(3)   'NO'
inherited   varchar2(3)   'NO'
_mine boolean pg_catalog.pg_get_userbyid(p.owner) = current_user OR pg_catalog.pg_get_userbyid(p.grantor) = current_user
	OR (p.grantee <> 0 AND pg_catalog.pg_get_userbyid(p.grantee) = current_user)
_visible boolean p.grantee = 0 OR pg_catalog.pg_has_role(p.owner, 'USAGE') OR pg_catalog.pg_has_role(p.grantor, 'USAGE')
	OR pg_catalog.pg_has_role(p.grantee, 'USAGE')
$c$, 'FROM sys._ora_privilege_list p WHERE p.column_name IS NOT NULL', '{}');

/* ALL_COL_PRIVS has the columns in another order */
DROP VIEW sys.all_col_privs;
CREATE VIEW sys.all_col_privs AS
SELECT grantor, grantee, owner AS table_schema, table_name, column_name, privilege, grantable, common, inherited
FROM sys._ora_col_privs WHERE _visible;
GRANT SELECT ON sys.all_col_privs TO PUBLIC;
COMMENT ON VIEW sys.all_col_privs IS 'Privileges on columns accessible to the user';

/* Roles of PostgreSQL.  Those that can log in, or own a schema, are users. */
CREATE VIEW sys._ora_user_list AS
SELECT r.oid, sys._ora_owner(r.oid, 0) AS username, r.rolcanlogin, r.rolvaliduntil,
	r.oid < 16384 AS maintained
FROM pg_catalog.pg_roles r
WHERE r.rolcanlogin OR EXISTS (SELECT 1 FROM pg_catalog.pg_namespace n
	WHERE n.nspowner = r.oid AND r.rolname <> 'pg_database_owner')
UNION ALL
SELECT 0, 'SYS', false, NULL, true
WHERE NOT EXISTS (SELECT 1 FROM pg_catalog.pg_roles r WHERE r.rolname = 'sys');

CREATE VIEW sys.all_users AS SELECT
	u.username::sys.oravarcharbyte(128) AS username,
	(u.oid::pg_catalog.int8)::sys.number AS user_id,
	NULL::sys.oradate AS created,
	'NO'::sys.oravarcharbyte(3) AS common,
	(CASE WHEN u.maintained THEN 'Y' ELSE 'N' END)::sys.oravarcharbyte(1) AS oracle_maintained,
	'NO'::sys.oravarcharbyte(3) AS inherited,
	NULL::sys.oravarcharbyte(100) AS default_collation,
	'NO'::sys.oravarcharbyte(3) AS implicit,
	'NO'::sys.oravarcharbyte(3) AS all_shard
FROM sys._ora_user_list u;

CREATE VIEW sys.dba_users AS SELECT
	u.username::sys.oravarcharbyte(128) AS username,
	(u.oid::pg_catalog.int8)::sys.number AS user_id,
	NULL::sys.oravarcharbyte(4000) AS password,
	(CASE WHEN NOT u.rolcanlogin THEN 'LOCKED'
		WHEN u.rolvaliduntil <= CURRENT_TIMESTAMP THEN 'EXPIRED' ELSE 'OPEN' END)::sys.oravarcharbyte(32) AS account_status,
	NULL::sys.oradate AS lock_date,
	(CASE WHEN pg_catalog.isfinite(u.rolvaliduntil) THEN sys._ora_date(u.rolvaliduntil) END)::sys.oradate AS expiry_date,
	((SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
			WHERE s.oid = (SELECT d.dattablespace FROM pg_catalog.pg_database d
				WHERE d.datname = pg_catalog.current_database())))::sys.oravarcharbyte(30) AS default_tablespace,
	((SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
			WHERE s.oid = (SELECT d.dattablespace FROM pg_catalog.pg_database d
				WHERE d.datname = pg_catalog.current_database())))::sys.oravarcharbyte(30) AS temporary_tablespace,
	((SELECT pg_catalog.upper(s.spcname::pg_catalog.text) FROM pg_catalog.pg_tablespace s
			WHERE s.oid = (SELECT d.dattablespace FROM pg_catalog.pg_database d
				WHERE d.datname = pg_catalog.current_database())))::sys.oravarcharbyte(30) AS local_temp_tablespace,
	NULL::sys.oradate AS created,
	'DEFAULT'::sys.oravarcharbyte(128) AS profile,
	NULL::sys.oravarcharbyte(128) AS initial_rsrc_consumer_group,
	NULL::sys.oravarcharbyte(4000) AS external_name,
	NULL::sys.oravarcharbyte(12) AS password_versions,
	'N'::sys.oravarcharbyte(1) AS editions_enabled,
	(CASE WHEN u.rolcanlogin THEN 'PASSWORD' ELSE 'NONE' END)::sys.oravarcharbyte(8) AS authentication_type,
	'N'::sys.oravarcharbyte(1) AS proxy_only_connect,
	'NO'::sys.oravarcharbyte(3) AS common,
	NULL::sys.oratimestamptz AS last_login,
	(CASE WHEN u.maintained THEN 'Y' ELSE 'N' END)::sys.oravarcharbyte(1) AS oracle_maintained,
	'NO'::sys.oravarcharbyte(3) AS inherited,
	NULL::sys.oravarcharbyte(100) AS default_collation,
	'NO'::sys.oravarcharbyte(3) AS implicit,
	'NO'::sys.oravarcharbyte(3) AS all_shard,
	NULL::sys.oradate AS password_change_date
FROM sys._ora_user_list u;

CREATE VIEW sys.user_users AS SELECT
	username, user_id, account_status, lock_date, expiry_date, default_tablespace, temporary_tablespace,
	local_temp_tablespace, created, initial_rsrc_consumer_group, external_name, proxy_only_connect, common,
	oracle_maintained, inherited, default_collation, implicit, all_shard, password_change_date
FROM sys.dba_users
WHERE user_id = (SELECT r.oid::pg_catalog.int8::sys.number FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

/* Membership in roles */
CREATE VIEW sys.dba_role_privs AS SELECT
	sys._ora_owner(m.member, 0)::sys.oravarcharbyte(128) AS grantee,
	sys._ora_owner(m.roleid, 0)::sys.oravarcharbyte(128) AS granted_role,
	(CASE WHEN m.admin_option THEN 'YES' ELSE 'NO' END)::sys.oravarcharbyte(3) AS admin_option,
	'NO'::sys.oravarcharbyte(3) AS delegate_option,
	(CASE WHEN m.inherit_option THEN 'YES' ELSE 'NO' END)::sys.oravarcharbyte(3) AS default_role,
	'NO'::sys.oravarcharbyte(3) AS common,
	'NO'::sys.oravarcharbyte(3) AS inherited
FROM pg_catalog.pg_auth_members m;

CREATE VIEW sys.user_role_privs AS SELECT
	sys._ora_owner(m.member, 0)::sys.oravarcharbyte(128) AS username,
	sys._ora_owner(m.roleid, 0)::sys.oravarcharbyte(128) AS granted_role,
	(CASE WHEN m.admin_option THEN 'YES' ELSE 'NO' END)::sys.oravarcharbyte(3) AS admin_option,
	'NO'::sys.oravarcharbyte(3) AS delegate_option,
	(CASE WHEN m.inherit_option THEN 'YES' ELSE 'NO' END)::sys.oravarcharbyte(3) AS default_role,
	'NO'::sys.oravarcharbyte(3) AS os_granted,
	'NO'::sys.oravarcharbyte(3) AS common,
	'NO'::sys.oravarcharbyte(3) AS inherited
FROM pg_catalog.pg_auth_members m
WHERE pg_catalog.pg_get_userbyid(m.member) = current_user;

CREATE VIEW sys.session_roles AS
SELECT sys._ora_owner(r.oid, 0)::sys.oravarcharbyte(128) AS role
FROM pg_catalog.pg_roles r
WHERE r.rolname <> current_user AND NOT r.rolcanlogin AND pg_catalog.pg_has_role(r.oid, 'USAGE');

/*
 * The system privileges that the attributes of the current user, and its
 * rights on schemas, amount to.
 */
CREATE VIEW sys.session_privs AS
SELECT p.privilege::sys.oravarcharbyte(40) AS privilege
FROM (SELECT r.rolsuper, r.rolcreaterole,
		pg_catalog.has_database_privilege(pg_catalog.current_database(), 'CONNECT') AS can_connect,
		EXISTS (SELECT 1 FROM pg_catalog.pg_namespace n WHERE sys._ora_shows_schema(n.oid)
			AND pg_catalog.has_schema_privilege(n.oid, 'CREATE')) AS can_create,
		pg_catalog.pg_has_role('pg_read_all_data', 'USAGE') AS can_read,
		pg_catalog.pg_has_role('pg_write_all_data', 'USAGE') AS can_write
	FROM pg_catalog.pg_roles r WHERE r.rolname = current_user) r
CROSS JOIN LATERAL (VALUES
	('CREATE SESSION', r.can_connect), ('ALTER SESSION', r.can_connect),
	('CREATE TABLE', r.can_create), ('CREATE VIEW', r.can_create),
	('CREATE SEQUENCE', r.can_create), ('CREATE SYNONYM', r.can_create),
	('CREATE PROCEDURE', r.can_create), ('CREATE TRIGGER', r.can_create),
	('CREATE TYPE', r.can_create), ('CREATE MATERIALIZED VIEW', r.can_create),
	('UNLIMITED TABLESPACE', r.can_create),
	('CREATE USER', r.rolcreaterole), ('ALTER USER', r.rolcreaterole), ('DROP USER', r.rolcreaterole),
	('CREATE ROLE', r.rolcreaterole),
	('SELECT ANY TABLE', r.can_read), ('READ ANY TABLE', r.can_read), ('SELECT ANY SEQUENCE', r.can_read),
	('INSERT ANY TABLE', r.can_write), ('UPDATE ANY TABLE', r.can_write), ('DELETE ANY TABLE', r.can_write),
	('ALTER SYSTEM', r.rolsuper), ('ALTER DATABASE', r.rolsuper), ('CREATE ANY TABLE', r.rolsuper),
	('ALTER ANY TABLE', r.rolsuper), ('DROP ANY TABLE', r.rolsuper), ('CREATE ANY VIEW', r.rolsuper),
	('DROP ANY VIEW', r.rolsuper), ('CREATE ANY INDEX', r.rolsuper), ('DROP ANY INDEX', r.rolsuper),
	('CREATE ANY PROCEDURE', r.rolsuper), ('DROP ANY PROCEDURE', r.rolsuper),
	('EXECUTE ANY PROCEDURE', r.rolsuper), ('CREATE ANY SEQUENCE', r.rolsuper),
	('DROP ANY SEQUENCE', r.rolsuper), ('CREATE ANY TRIGGER', r.rolsuper), ('DROP ANY TRIGGER', r.rolsuper),
	('CREATE ANY TYPE', r.rolsuper), ('DROP ANY TYPE', r.rolsuper), ('EXECUTE ANY TYPE', r.rolsuper),
	('CREATE PUBLIC SYNONYM', r.rolsuper OR pg_catalog.pg_has_role('pg_create_public_synonym', 'USAGE')),
	('DROP PUBLIC SYNONYM', r.rolsuper), ('SELECT ANY DICTIONARY', r.rolsuper), ('GRANT ANY PRIVILEGE', r.rolsuper),
	('GRANT ANY ROLE', r.rolsuper), ('DROP ANY ROLE', r.rolsuper), ('ALTER ANY ROLE', r.rolsuper)
	) p(privilege, granted)
WHERE p.granted;

/*
 * The same with ADMIN_OPTION.  Unlike in Oracle, privileges that come from a
 * role or from PUBLIC are included, because it isn't recorded which ones were
 * granted with the name that they have in Oracle.
 */
CREATE VIEW sys.user_sys_privs AS
SELECT sys._ora_name(current_user)::sys.oravarcharbyte(128) AS username,
	p.privilege,
	(CASE WHEN CASE p.privilege::pg_catalog.text WHEN 'CREATE SESSION'
			THEN pg_catalog.has_database_privilege(pg_catalog.current_database(), 'CONNECT WITH GRANT OPTION')
		WHEN 'CREATE PUBLIC SYNONYM'
			THEN pg_catalog.pg_has_role('pg_create_public_synonym', 'USAGE WITH ADMIN OPTION')
		ELSE false END THEN 'YES' ELSE 'NO' END)::sys.oravarcharbyte(3) AS admin_option,
	'NO'::sys.oravarcharbyte(3) AS common,
	'NO'::sys.oravarcharbyte(3) AS inherited
FROM sys.session_privs p;

/*
 * The locale that the database sorts and compares strings by, or NULL if it
 * does that in binary order.  ALTER SESSION SET NLS_SORT = BINARY must agree;
 * see OraDatabaseLocale().
 */
CREATE VIEW sys._ora_database_order AS
SELECT CASE WHEN d.datlocprovider = 'b' OR d.datlocprovider = 'c'
		AND (d.datcollate IN ('C', 'POSIX') OR pg_catalog.lower(d.datcollate) IN ('c.utf-8', 'c.utf8'))
	THEN NULL ELSE COALESCE(d.datlocale, d.datcollate) END AS locale
FROM pg_catalog.pg_database d
WHERE d.datname = pg_catalog.current_database();

/* Application contexts, see CREATE CONTEXT */
CREATE VIEW sys.session_context AS
SELECT c.namespace::sys.oravarcharbyte(128) AS namespace, c.attribute::sys.oravarcharbyte(128) AS attribute,
	c.value::sys.oravarcharbyte(4000) AS value
FROM sys.ora_dbms_session_list_context() c;

CREATE VIEW sys.dba_context AS
SELECT pg_catalog.upper(c.ctxname)::sys.oravarcharbyte(128) AS namespace,
	sys._ora_name(c.ctxschema)::sys.oravarcharbyte(128) AS schema,
	sys._ora_name(c.ctxpackage)::sys.oravarcharbyte(128) AS package,
	'ACCESSED LOCALLY'::sys.oravarcharbyte(22) AS type,
	0::sys.number AS origin_con_id,
	'YES'::sys.oravarcharbyte(5) AS tracking
FROM pg_catalog.pg_context c;

/* Those with attributes in this session */
CREATE VIEW sys.all_context AS
SELECT c.namespace, c.schema, c.package
FROM sys.dba_context c
WHERE c.namespace::pg_catalog.text IN (SELECT s.namespace FROM sys.ora_dbms_session_list_context() s);

/* Settings of the national language support */
CREATE VIEW sys._ora_nls_parameter_list AS
SELECT p.pos, p.parameter, p.session_value,
	COALESCE((SELECT CASE WHEN s.name = 'nls_sort' AND s.reset_val = 'BINARY'
			THEN (SELECT COALESCE(o.locale, 'BINARY') FROM sys._ora_database_order o)
			WHEN s.name = 'nls_comp' AND s.reset_val = 'BINARY'
			THEN (SELECT CASE WHEN o.locale IS NULL THEN 'BINARY' ELSE 'LINGUISTIC' END FROM sys._ora_database_order o)
			ELSE s.reset_val END
		FROM pg_catalog.pg_settings s WHERE s.name = p.setting), p.session_value) AS initial_value
FROM (VALUES
	(1, 'NLS_LANGUAGE', 'nls_language', pg_catalog.current_setting('nls_language')),
	(2, 'NLS_TERRITORY', 'nls_territory', pg_catalog.current_setting('nls_territory')),
	(3, 'NLS_CURRENCY', 'nls_currency', pg_catalog.current_setting('nls_currency')),
	(4, 'NLS_ISO_CURRENCY', 'nls_iso_currency', pg_catalog.current_setting('nls_iso_currency')),
	(5, 'NLS_NUMERIC_CHARACTERS', 'nls_numeric_characters', pg_catalog.current_setting('nls_numeric_characters')),
	(6, 'NLS_CALENDAR', 'nls_calendar', pg_catalog.current_setting('nls_calendar')),
	(7, 'NLS_DATE_FORMAT', 'nls_date_format', pg_catalog.current_setting('nls_date_format')),
	(8, 'NLS_DATE_LANGUAGE', 'nls_date_language', pg_catalog.current_setting('nls_date_language')),
	(9, 'NLS_SORT', 'nls_sort', CASE WHEN pg_catalog.current_setting('nls_sort') <> 'BINARY'
		THEN pg_catalog.current_setting('nls_sort')
		ELSE (SELECT COALESCE(o.locale, 'BINARY') FROM sys._ora_database_order o) END),
	(10, 'NLS_TIME_FORMAT', 'nls_time_format', pg_catalog.current_setting('nls_time_format')),
	(11, 'NLS_TIMESTAMP_FORMAT', 'nls_timestamp_format', pg_catalog.current_setting('nls_timestamp_format')),
	(12, 'NLS_TIME_TZ_FORMAT', 'nls_time_tz_format', pg_catalog.current_setting('nls_time_tz_format')),
	(13, 'NLS_TIMESTAMP_TZ_FORMAT', 'nls_timestamp_tz_format', pg_catalog.current_setting('nls_timestamp_tz_format')),
	(14, 'NLS_DUAL_CURRENCY', 'nls_dual_currency', pg_catalog.current_setting('nls_dual_currency')),
	(15, 'NLS_COMP', 'nls_comp', CASE WHEN pg_catalog.current_setting('nls_comp') <> 'BINARY'
		THEN pg_catalog.current_setting('nls_comp')
		ELSE (SELECT CASE WHEN o.locale IS NULL THEN 'BINARY' ELSE 'LINGUISTIC' END FROM sys._ora_database_order o) END),
	(16, 'NLS_LENGTH_SEMANTICS', 'nls_length_semantics', pg_catalog.upper(pg_catalog.current_setting('nls_length_semantics'))),
	(17, 'NLS_NCHAR_CONV_EXCP', NULL, 'FALSE')
	) p(pos, parameter, setting, session_value);

CREATE VIEW sys.nls_session_parameters AS
SELECT p.parameter::sys.oravarcharbyte(30) AS parameter, p.session_value::sys.oravarcharbyte(64) AS value
FROM sys._ora_nls_parameter_list p;

CREATE VIEW sys.nls_database_parameters AS
SELECT p.parameter::sys.oravarcharbyte(128) AS parameter, p.value::sys.oravarcharbyte(64) AS value
FROM (SELECT parameter, CASE WHEN parameter = 'NLS_LENGTH_SEMANTICS' THEN pg_catalog.upper(initial_value) ELSE initial_value END AS value
		FROM sys._ora_nls_parameter_list
	UNION ALL SELECT 'NLS_CHARACTERSET', CASE pg_catalog.getdatabaseencoding() WHEN 'UTF8' THEN 'AL32UTF8'
		WHEN 'LATIN1' THEN 'WE8ISO8859P1' WHEN 'LATIN9' THEN 'WE8ISO8859P15' WHEN 'WIN1252' THEN 'WE8MSWIN1252'
		WHEN 'EUC_CN' THEN 'ZHS16CGB231280' WHEN 'EUC_JP' THEN 'JA16EUC' WHEN 'EUC_KR' THEN 'KO16KSC5601'
		WHEN 'SQL_ASCII' THEN 'US7ASCII' ELSE pg_catalog.getdatabaseencoding()::pg_catalog.text END
	UNION ALL SELECT 'NLS_NCHAR_CHARACTERSET', CASE pg_catalog.getdatabaseencoding() WHEN 'UTF8' THEN 'AL32UTF8'
		WHEN 'LATIN1' THEN 'WE8ISO8859P1' WHEN 'LATIN9' THEN 'WE8ISO8859P15' WHEN 'WIN1252' THEN 'WE8MSWIN1252'
		WHEN 'EUC_CN' THEN 'ZHS16CGB231280' WHEN 'EUC_JP' THEN 'JA16EUC' WHEN 'EUC_KR' THEN 'KO16KSC5601'
		WHEN 'SQL_ASCII' THEN 'US7ASCII' ELSE pg_catalog.getdatabaseencoding()::pg_catalog.text END
	UNION ALL SELECT 'NLS_RDBMS_VERSION', '19.0.0.0.0') p;

CREATE VIEW sys.v$nls_parameters AS
SELECT p.parameter::sys.oravarcharbyte(64) AS parameter, p.value::sys.oravarcharbyte(64) AS value, 0::sys.number AS con_id
FROM (SELECT parameter, session_value AS value FROM sys._ora_nls_parameter_list
	UNION ALL SELECT 'NLS_CHARACTERSET', CASE pg_catalog.getdatabaseencoding() WHEN 'UTF8' THEN 'AL32UTF8'
		WHEN 'LATIN1' THEN 'WE8ISO8859P1' WHEN 'LATIN9' THEN 'WE8ISO8859P15' WHEN 'WIN1252' THEN 'WE8MSWIN1252'
		WHEN 'EUC_CN' THEN 'ZHS16CGB231280' WHEN 'EUC_JP' THEN 'JA16EUC' WHEN 'EUC_KR' THEN 'KO16KSC5601'
		WHEN 'SQL_ASCII' THEN 'US7ASCII' ELSE pg_catalog.getdatabaseencoding()::pg_catalog.text END
	UNION ALL SELECT 'NLS_NCHAR_CHARACTERSET', CASE pg_catalog.getdatabaseencoding() WHEN 'UTF8' THEN 'AL32UTF8'
		WHEN 'LATIN1' THEN 'WE8ISO8859P1' WHEN 'LATIN9' THEN 'WE8ISO8859P15' WHEN 'WIN1252' THEN 'WE8MSWIN1252'
		WHEN 'EUC_CN' THEN 'ZHS16CGB231280' WHEN 'EUC_JP' THEN 'JA16EUC' WHEN 'EUC_KR' THEN 'KO16KSC5601'
		WHEN 'SQL_ASCII' THEN 'US7ASCII' ELSE pg_catalog.getdatabaseencoding()::pg_catalog.text END) p;

/*
 * The languages and territories that the server knows, what they stand for, and
 * where each value comes from: the documentation of Oracle, the Unicode CLDR, a
 * choice of ours, or the file ora_nls.conf of this site.
 */
CREATE FUNCTION sys._ora_nls_locale_data(OUT kind pg_catalog.text, OUT name pg_catalog.text,
	OUT field pg_catalog.text, OUT value pg_catalog.text, OUT source pg_catalog.text)
RETURNS SETOF pg_catalog.record
AS 'MODULE_PATHNAME', 'ora_nls_locale_data'
LANGUAGE C STABLE STRICT PARALLEL SAFE ROWS 2700;

CREATE VIEW sys.nls_locale_data AS
SELECT d.kind::sys.oravarcharbyte(9) AS kind, d.name::sys.oravarcharbyte(64) AS name,
	pg_catalog.upper(d.field)::sys.oravarcharbyte(30) AS field, d.value::sys.oravarcharbyte(4000) AS value,
	d.source::sys.oravarcharbyte(10) AS source
FROM sys._ora_nls_locale_data() d
WHERE d.kind IN ('LANGUAGE', 'TERRITORY');

CREATE VIEW sys.v$nls_valid_values AS
SELECT v.parameter::sys.oravarcharbyte(64) AS parameter, v.value::sys.oravarcharbyte(64) AS value,
	v.isdeprecated::sys.oravarcharbyte(5) AS isdeprecated, 0::sys.number AS con_id
FROM (SELECT d.kind AS parameter, d.name AS value,
		CASE WHEN d.field = 'replaced_by' THEN 'TRUE' ELSE 'FALSE' END AS isdeprecated
	FROM sys._ora_nls_locale_data() d
	WHERE d.field IN ('abbreviation', 'date_format', 'replaced_by') OR d.kind = 'SORT'
	UNION ALL SELECT 'CHARACTERSET', p.value::pg_catalog.text, 'FALSE'
	FROM sys.nls_database_parameters p WHERE p.parameter::pg_catalog.text = 'NLS_CHARACTERSET') v;

/*
 * The version.  Programs take the version of Oracle, whose features they can
 * use, out of these strings, so name the one that this is compatible with, but
 * also what it really is.
 */
CREATE VIEW sys._ora_version AS
SELECT 'Oracle Database 19c compatible: '
	|| pg_catalog.regexp_replace(pg_catalog.version(), '^PostgreSQL (\S+) \((\S+ [^)]*)\).*$', '\2, PostgreSQL \1') AS product;

CREATE VIEW sys.v$version AS SELECT
	(v.product || ' - Production')::sys.oravarcharbyte(160) AS banner,
	(v.product || ' - Production' || pg_catalog.chr(10) || 'Version 19.0.0.0.0')::sys.oravarcharbyte(320) AS banner_full,
	(v.product || ' - Production')::sys.oravarcharbyte(160) AS banner_legacy,
	0::sys.number AS con_id
FROM sys._ora_version v;

CREATE VIEW sys.product_component_version AS SELECT
	v.product::sys.oravarcharbyte(160) AS product,
	'19.0.0.0.0'::sys.oravarcharbyte(80) AS version,
	'19.0.0.0.0'::sys.oravarcharbyte(160) AS version_full,
	'Production'::sys.oravarcharbyte(80) AS status
FROM sys._ora_version v;

CREATE VIEW sys.v$instance AS SELECT
	1::sys.number AS instance_number,
	(CASE WHEN pg_catalog.length(pg_catalog.current_setting('cluster_name')) > 0
		THEN pg_catalog.current_setting('cluster_name') ELSE 'ivorysql' END)::sys.oravarcharbyte(64) AS instance_name,
	NULL::sys.oravarcharbyte(64) AS host_name,
	'19.0.0.0.0'::sys.oravarcharbyte(17) AS version,
	'19.0.0.0.0'::sys.oravarcharbyte(17) AS version_legacy,
	'19.0.0.0.0'::sys.oravarcharbyte(17) AS version_full,
	sys._ora_date(pg_catalog.pg_postmaster_start_time())::sys.oradate AS startup_time,
	'OPEN'::sys.oravarcharbyte(12) AS status,
	'NO'::sys.oravarcharbyte(3) AS parallel,
	1::sys.number AS U&"thread#",
	(CASE WHEN pg_catalog.current_setting('archive_mode') = 'off' THEN 'STOPPED' ELSE 'STARTED' END)::sys.oravarcharbyte(7) AS archiver,
	NULL::sys.oravarcharbyte(15) AS log_switch_wait,
	'ALLOWED'::sys.oravarcharbyte(10) AS logins,
	'NO'::sys.oravarcharbyte(3) AS shutdown_pending,
	'ACTIVE'::sys.oravarcharbyte(17) AS database_status,
	(CASE WHEN pg_catalog.pg_is_in_recovery() THEN 'SECONDARY_INSTANCE' ELSE 'PRIMARY_INSTANCE' END)::sys.oravarcharbyte(18) AS instance_role,
	'NORMAL'::sys.oravarcharbyte(9) AS active_state,
	'NO'::sys.oravarcharbyte(3) AS blocked,
	0::sys.number AS con_id,
	'REGULAR'::sys.oravarcharbyte(11) AS instance_mode,
	NULL::sys.oravarcharbyte(7) AS edition,
	NULL::sys.oravarcharbyte(80) AS family,
	'SINGLE'::sys.oravarcharbyte(15) AS database_type;

CREATE VIEW sys.v$database AS SELECT
	(d.oid::pg_catalog.int8)::sys.number AS dbid,
	sys._ora_name(d.datname)::sys.oravarcharbyte(128) AS name,
	NULL::sys.oradate AS created,
	NULL::sys.number AS U&"resetlogs_change#",
	NULL::sys.oradate AS resetlogs_time,
	NULL::sys.number AS U&"prior_resetlogs_change#",
	NULL::sys.oradate AS prior_resetlogs_time,
	(CASE WHEN pg_catalog.current_setting('archive_mode') = 'off' THEN 'NOARCHIVELOG' ELSE 'ARCHIVELOG' END)::sys.oravarcharbyte(12) AS log_mode,
	NULL::sys.number AS U&"checkpoint_change#",
	NULL::sys.number AS U&"archive_change#",
	(CASE WHEN pg_catalog.pg_is_in_recovery() THEN 'STANDBY' ELSE 'CURRENT' END)::sys.oravarcharbyte(7) AS controlfile_type,
	NULL::sys.oradate AS controlfile_created,
	NULL::sys.number AS U&"controlfile_sequence#",
	NULL::sys.number AS U&"controlfile_change#",
	NULL::sys.oradate AS controlfile_time,
	NULL::sys.oravarcharbyte(11) AS open_resetlogs,
	NULL::sys.oradate AS version_time,
	(CASE WHEN pg_catalog.pg_is_in_recovery() THEN 'READ ONLY WITH APPLY' ELSE 'READ WRITE' END)::sys.oravarcharbyte(20) AS open_mode,
	'MAXIMUM PERFORMANCE'::sys.oravarcharbyte(20) AS protection_mode,
	'MAXIMUM PERFORMANCE'::sys.oravarcharbyte(20) AS protection_level,
	NULL::sys.oravarcharbyte(8) AS remote_archive,
	NULL::sys.number AS U&"activation#",
	NULL::sys.number AS U&"switchover#",
	(CASE WHEN pg_catalog.pg_is_in_recovery() THEN 'PHYSICAL STANDBY' ELSE 'PRIMARY' END)::sys.oravarcharbyte(16) AS database_role,
	NULL::sys.number AS U&"archivelog_change#",
	NULL::sys.oravarcharbyte(8) AS archivelog_compression,
	NULL::sys.oravarcharbyte(20) AS switchover_status,
	NULL::sys.oravarcharbyte(8) AS dataguard_broker,
	NULL::sys.oravarcharbyte(7) AS guard_status,
	NULL::sys.oravarcharbyte(8) AS supplemental_log_data_min,
	NULL::sys.oravarcharbyte(3) AS supplemental_log_data_pk,
	NULL::sys.oravarcharbyte(3) AS supplemental_log_data_ui,
	'NO'::sys.oravarcharbyte(39) AS force_logging,
	NULL::sys.number AS platform_id,
	NULL::sys.oravarcharbyte(101) AS platform_name,
	NULL::sys.number AS U&"recovery_target_incarnation#",
	NULL::sys.number AS U&"last_open_incarnation#",
	NULL::sys.number AS current_scn,
	'NO'::sys.oravarcharbyte(18) AS flashback_on,
	NULL::sys.oravarcharbyte(3) AS supplemental_log_data_fk,
	NULL::sys.oravarcharbyte(3) AS supplemental_log_data_all,
	sys._ora_name(d.datname)::sys.oravarcharbyte(128) AS db_unique_name,
	NULL::sys.number AS standby_became_primary_scn,
	NULL::sys.oravarcharbyte(19) AS fs_failover_mode,
	NULL::sys.oravarcharbyte(22) AS fs_failover_status,
	NULL::sys.oravarcharbyte(30) AS fs_failover_current_target,
	NULL::sys.number AS fs_failover_threshold,
	NULL::sys.oravarcharbyte(7) AS fs_failover_observer_present,
	NULL::sys.oravarcharbyte(512) AS fs_failover_observer_host,
	NULL::sys.oravarcharbyte(3) AS controlfile_converted,
	NULL::sys.oravarcharbyte(30) AS primary_db_unique_name,
	NULL::sys.oravarcharbyte(3) AS supplemental_log_data_pl,
	NULL::sys.number AS U&"min_required_capture_change#",
	'NO'::sys.oravarcharbyte(3) AS cdb,
	0::sys.number AS con_id,
	NULL::sys.oravarcharbyte(512) AS pending_role_change_tasks,
	NULL::sys.number AS con_dbid,
	NULL::sys.oravarcharbyte(3) AS force_full_db_caching,
	NULL::sys.oravarcharbyte(3) AS supplemental_log_data_sr
FROM pg_catalog.pg_database d
WHERE d.datname = pg_catalog.current_database();

/*
 * Sessions.  pg_stat_activity decides what the current user may see of other
 * sessions, so nearly all columns are NULL for the sessions of other users.
 * SID is the process ID, and SERIAL# is derived from the time when the session
 * started, so that both together identify a session.  SQL_TEXT and
 * TRANSACTION_START don't exist in Oracle.
 */
CREATE FUNCTION sys._ora_session_serial(started pg_catalog.timestamptz)
RETURNS pg_catalog.int8
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.mod((EXTRACT(epoch FROM started) * 1000)::pg_catalog.int8, 2147483647::pg_catalog.int8);

/*
 * What a program tells about itself.  A gateway can call ora_set_session_info
 * for a client, as an alternative to DBMS_APPLICATION_INFO and
 * DBMS_SESSION.SET_IDENTIFIER.
 */
CREATE FUNCTION sys.ora_set_session_info(name pg_catalog.text, value pg_catalog.text)
RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_set_session_info'
LANGUAGE C VOLATILE;

CREATE FUNCTION sys._ora_get_session_info(name pg_catalog.text)
RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_get_session_info'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

/* These return only what the current user may see, as pg_stat_activity does */
CREATE FUNCTION sys._ora_session_info_list(OUT pid pg_catalog.int4, OUT session_start pg_catalog.timestamptz,
	OUT module pg_catalog.text, OUT action pg_catalog.text, OUT client_identifier pg_catalog.text,
	OUT client_info pg_catalog.text, OUT has_module pg_catalog.bool)
RETURNS SETOF pg_catalog.record
AS 'MODULE_PATHNAME', 'ora_session_info_list'
LANGUAGE C VOLATILE PARALLEL SAFE;

CREATE FUNCTION sys._ora_set_session_longops(INOUT rindex pg_catalog.int4, INOUT slno pg_catalog.int4,
	op_name pg_catalog.text, target pg_catalog.int4, context pg_catalog.int4, sofar pg_catalog.float8,
	totalwork pg_catalog.float8, target_desc pg_catalog.text, units pg_catalog.text)
RETURNS pg_catalog.record
AS 'MODULE_PATHNAME', 'ora_set_session_longops'
LANGUAGE C VOLATILE;

CREATE FUNCTION sys._ora_session_longops_list(OUT pid pg_catalog.int4, OUT session_start pg_catalog.timestamptz,
	OUT userid pg_catalog.oid, OUT opname pg_catalog.text, OUT target pg_catalog.int4,
	OUT target_desc pg_catalog.text, OUT sofar pg_catalog.float8, OUT totalwork pg_catalog.float8,
	OUT units pg_catalog.text, OUT start_time pg_catalog.timestamptz,
	OUT last_update_time pg_catalog.timestamptz, OUT context pg_catalog.int4)
RETURNS SETOF pg_catalog.record
AS 'MODULE_PATHNAME', 'ora_session_longops_list'
LANGUAGE C VOLATILE PARALLEL SAFE;

CREATE VIEW sys.v$session AS SELECT
	(pg_catalog.decode(pg_catalog.lpad(pg_catalog.to_hex(a.pid), 16, '0'), 'hex'))::sys.raw(8) AS saddr,
	a.pid::sys.number AS sid,
	sys._ora_session_serial(a.backend_start)::sys.number AS U&"serial#",
	((pg_catalog.floor(EXTRACT(epoch FROM a.backend_start))::pg_catalog.int8 << 22) + a.pid)::sys.number AS audsid,
	(pg_catalog.decode(pg_catalog.lpad(pg_catalog.to_hex(a.pid), 16, '0'), 'hex'))::sys.raw(8) AS paddr,
	(a.usesysid::pg_catalog.int8)::sys.number AS U&"user#",
	sys._ora_name(a.usename)::sys.oravarcharbyte(128) AS username,
	NULL::sys.number AS command,
	NULL::sys.number AS ownerid,
	NULL::sys.oravarcharbyte(16) AS taddr,
	NULL::sys.oravarcharbyte(16) AS lockwait,
	(CASE WHEN a.state IN ('active', 'fastpath function call') THEN 'ACTIVE'
		WHEN a.backend_type IS NOT NULL THEN 'INACTIVE' END)::sys.oravarcharbyte(8) AS status,
	'DEDICATED'::sys.oravarcharbyte(9) AS server,
	(a.usesysid::pg_catalog.int8)::sys.number AS U&"schema#",
	sys._ora_name(a.usename)::sys.oravarcharbyte(128) AS schemaname,
	NULL::sys.oravarcharbyte(128) AS osuser,
	NULL::sys.oravarcharbyte(24) AS process,
	(COALESCE(a.client_hostname, pg_catalog.host(a.client_addr)))::sys.oravarcharbyte(256) AS machine,
	a.client_port::sys.number AS port,
	NULL::sys.oravarcharbyte(30) AS terminal,
	a.application_name::sys.oravarcharbyte(64) AS program,
	(CASE WHEN a.backend_type = 'client backend' THEN 'USER'
		WHEN a.backend_type IS NOT NULL OR a.datid IS NULL OR a.usesysid IS NULL THEN 'BACKGROUND' ELSE 'USER' END)::sys.oravarcharbyte(10) AS type,
	NULL::sys.raw(8) AS sql_address,
	NULL::sys.number AS sql_hash_value,
	a.query_id::sys.oravarcharbyte(20) AS sql_id,
	NULL::sys.number AS sql_child_number,
	sys._ora_date(a.query_start)::sys.oradate AS sql_exec_start,
	NULL::sys.number AS sql_exec_id,
	NULL::sys.raw(8) AS prev_sql_addr,
	NULL::sys.number AS prev_hash_value,
	NULL::sys.oravarcharbyte(13) AS prev_sql_id,
	NULL::sys.number AS prev_child_number,
	NULL::sys.oradate AS prev_exec_start,
	NULL::sys.number AS prev_exec_id,
	NULL::sys.number AS plsql_entry_object_id,
	NULL::sys.number AS plsql_entry_subprogram_id,
	NULL::sys.number AS plsql_object_id,
	NULL::sys.number AS plsql_subprogram_id,
	(CASE WHEN i.has_module THEN i.module
		WHEN a.backend_start IS NOT NULL THEN a.application_name END)::sys.oravarcharbyte(64) AS module,
	NULL::sys.number AS module_hash,
	i.action::sys.oravarcharbyte(64) AS action,
	NULL::sys.number AS action_hash,
	i.client_info::sys.oravarcharbyte(64) AS client_info,
	NULL::sys.number AS fixed_table_sequence,
	NULL::sys.number AS U&"row_wait_obj#",
	NULL::sys.number AS U&"row_wait_file#",
	NULL::sys.number AS U&"row_wait_block#",
	NULL::sys.number AS U&"row_wait_row#",
	NULL::sys.number AS U&"top_level_call#",
	sys._ora_date(a.backend_start)::sys.oradate AS logon_time,
	(pg_catalog.floor(pg_catalog.date_part('epoch', CURRENT_TIMESTAMP)
		- pg_catalog.date_part('epoch', a.state_change))::pg_catalog.int8)::sys.number AS last_call_et,
	'NO'::sys.oravarcharbyte(3) AS pdml_enabled,
	'NONE'::sys.oravarcharbyte(13) AS failover_type,
	'NONE'::sys.oravarcharbyte(10) AS failover_method,
	'NO'::sys.oravarcharbyte(3) AS failed_over,
	NULL::sys.oravarcharbyte(32) AS resource_consumer_group,
	NULL::sys.oravarcharbyte(8) AS pdml_status,
	NULL::sys.oravarcharbyte(8) AS pddl_status,
	NULL::sys.oravarcharbyte(8) AS pq_status,
	NULL::sys.number AS current_queue_duration,
	i.client_identifier::sys.oravarcharbyte(64) AS client_identifier,
	(CASE WHEN a.blockers[1] IS NULL THEN 'NO HOLDER' ELSE 'VALID' END)::sys.oravarcharbyte(11) AS blocking_session_status,
	(CASE WHEN a.blockers[1] IS NOT NULL THEN 1 END)::sys.number AS blocking_instance,
	(a.blockers[1])::sys.number AS blocking_session,
	NULL::sys.oravarcharbyte(11) AS final_blocking_session_status,
	NULL::sys.number AS final_blocking_instance,
	NULL::sys.number AS final_blocking_session,
	NULL::sys.number AS U&"seq#",
	NULL::sys.number AS U&"event#",
	a.wait_event::sys.oravarcharbyte(64) AS event,
	NULL::sys.oravarcharbyte(64) AS p1text,
	NULL::sys.number AS p1,
	NULL::sys.raw(8) AS p1raw,
	NULL::sys.oravarcharbyte(64) AS p2text,
	NULL::sys.number AS p2,
	NULL::sys.raw(8) AS p2raw,
	NULL::sys.oravarcharbyte(64) AS p3text,
	NULL::sys.number AS p3,
	NULL::sys.raw(8) AS p3raw,
	NULL::sys.number AS wait_class_id,
	NULL::sys.number AS U&"wait_class#",
	a.wait_event_type::sys.oravarcharbyte(64) AS wait_class,
	NULL::sys.number AS wait_time,
	NULL::sys.number AS seconds_in_wait,
	(CASE WHEN a.wait_event IS NOT NULL THEN 'WAITING' ELSE 'WAITED KNOWN TIME' END)::sys.oravarcharbyte(19) AS state,
	NULL::sys.number AS wait_time_micro,
	NULL::sys.number AS time_remaining_micro,
	NULL::sys.number AS time_since_last_wait_micro,
	sys._ora_name(a.datname)::sys.oravarcharbyte(128) AS service_name,
	'DISABLED'::sys.oravarcharbyte(8) AS sql_trace,
	NULL::sys.oravarcharbyte(5) AS sql_trace_waits,
	NULL::sys.oravarcharbyte(5) AS sql_trace_binds,
	NULL::sys.oravarcharbyte(10) AS sql_trace_plan_stats,
	NULL::sys.number AS session_edition_id,
	NULL::sys.raw(8) AS creator_addr,
	NULL::sys.number AS U&"creator_serial#",
	NULL::sys.oravarcharbyte(64) AS ecid,
	NULL::sys.number AS sql_translation_profile_id,
	NULL::sys.number AS pga_tunable_mem,
	NULL::sys.oravarcharbyte(8) AS shard_ddl_status,
	0::sys.number AS con_id,
	NULL::sys.oravarcharbyte(1024) AS external_name,
	'FALSE'::sys.oravarcharbyte(5) AS plsql_debugger_connected,
	a.query::sys.oravarcharbyte(4000) AS sql_text,
	a.xact_start AS transaction_start
FROM (SELECT s.*, CASE WHEN s.wait_event_type = 'Lock' THEN pg_catalog.pg_blocking_pids(s.pid) END AS blockers
	FROM pg_catalog.pg_stat_activity s) a
LEFT JOIN sys._ora_session_info_list() i ON i.pid = a.pid AND i.session_start = a.backend_start;

/* The progress that DBMS_APPLICATION_INFO.SET_SESSION_LONGOPS reports */
CREATE VIEW sys.v$session_longops AS SELECT
	l.pid::sys.number AS sid,
	sys._ora_session_serial(l.session_start)::sys.number AS U&"serial#",
	l.opname::sys.oravarcharbyte(64) AS opname,
	l.target::sys.oravarcharbyte(64) AS target,
	l.target_desc::sys.oravarcharbyte(32) AS target_desc,
	l.sofar::sys.number AS sofar,
	l.totalwork::sys.number AS totalwork,
	l.units::sys.oravarcharbyte(32) AS units,
	sys._ora_date(l.start_time)::sys.oradate AS start_time,
	sys._ora_date(l.last_update_time)::sys.oradate AS last_update_time,
	NULL::sys.oradate AS timestamp,
	(CASE WHEN l.sofar > 0 AND l.totalwork >= l.sofar
		THEN pg_catalog.round(l.elapsed * (l.totalwork - l.sofar) / l.sofar) END)::sys.number AS time_remaining,
	pg_catalog.round(l.elapsed)::sys.number AS elapsed_seconds,
	l.context::sys.number AS context,
	pg_catalog.concat(l.opname, ': ', l.target_desc, ' ', l.target, ': ', l.sofar, ' out of ',
		l.totalwork, ' ', l.units, ' done')::sys.oravarcharbyte(512) AS message,
	sys._ora_name(pg_catalog.pg_get_userbyid(l.userid))::sys.oravarcharbyte(128) AS username,
	NULL::sys.raw(8) AS sql_address,
	NULL::sys.number AS sql_hash_value,
	NULL::sys.oravarcharbyte(13) AS sql_id,
	NULL::sys.number AS sql_plan_hash_value,
	NULL::sys.oradate AS sql_exec_start,
	NULL::sys.number AS sql_exec_id,
	NULL::sys.number AS sql_plan_line_id,
	NULL::sys.oravarcharbyte(30) AS sql_plan_operation,
	NULL::sys.oravarcharbyte(30) AS sql_plan_options,
	NULL::sys.number AS qcsid,
	0::sys.number AS con_id
FROM (SELECT o.*, pg_catalog.date_part('epoch', o.last_update_time)
		- pg_catalog.date_part('epoch', o.start_time) AS elapsed
	FROM sys._ora_session_longops_list() o) l;

/* USERNAME is the user of the database, not of the operating system */
CREATE VIEW sys.v$process AS SELECT
	(pg_catalog.decode(pg_catalog.lpad(pg_catalog.to_hex(a.pid), 16, '0'), 'hex'))::sys.raw(8) AS addr,
	a.pid::sys.number AS pid,
	a.pid::sys.oravarcharbyte(24) AS sosid,
	a.pid::sys.oravarcharbyte(24) AS spid,
	a.pid::sys.oravarcharbyte(24) AS stid,
	'PROCESS'::sys.oravarcharbyte(10) AS execution_type,
	(CASE WHEN a.backend_type <> 'client backend' THEN a.backend_type END)::sys.oravarcharbyte(64) AS pname,
	sys._ora_name(a.usename)::sys.oravarcharbyte(128) AS username,
	sys._ora_session_serial(a.backend_start)::sys.number AS U&"serial#",
	NULL::sys.oravarcharbyte(30) AS terminal,
	a.application_name::sys.oravarcharbyte(64) AS program,
	NULL::sys.oravarcharbyte(255) AS traceid,
	NULL::sys.oravarcharbyte(513) AS tracefile,
	(CASE WHEN a.backend_type <> 'client backend' THEN '1' END)::sys.oravarcharbyte(1) AS background,
	NULL::sys.oravarcharbyte(16) AS latchwait,
	NULL::sys.oravarcharbyte(16) AS latchspin,
	NULL::sys.number AS pga_used_mem,
	NULL::sys.number AS pga_alloc_mem,
	NULL::sys.number AS pga_freeable_mem,
	NULL::sys.number AS pga_max_mem,
	NULL::sys.number AS numa_default,
	NULL::sys.number AS numa_curr,
	NULL::sys.number AS cpu_used,
	0::sys.number AS con_id
FROM pg_catalog.pg_stat_activity a;

/* The settings that pg_settings shows to the user, and some of Oracle's */
CREATE VIEW sys.v$parameter AS SELECT
	(pg_catalog.row_number() OVER (ORDER BY p.name))::sys.number AS num,
	p.name::sys.oravarcharbyte(80) AS name,
	(CASE p.vartype WHEN 'bool' THEN 1 WHEN 'integer' THEN 3 ELSE 2 END)::sys.number AS type,
	(CASE WHEN p.vartype = 'bool' THEN CASE p.setting WHEN 'on' THEN 'TRUE' ELSE 'FALSE' END ELSE p.setting END)::sys.oravarcharbyte(4000) AS value,
	(CASE WHEN p.vartype = 'bool' THEN CASE p.setting WHEN 'on' THEN 'TRUE' ELSE 'FALSE' END
		ELSE p.setting || COALESCE(p.unit, ' ') END)::sys.oravarcharbyte(4000) AS display_value,
	(CASE WHEN p.vartype = 'bool' THEN CASE p.boot_val WHEN 'on' THEN 'TRUE' ELSE 'FALSE' END ELSE p.boot_val END)::sys.oravarcharbyte(255) AS default_value,
	(CASE WHEN p.setting IS NOT DISTINCT FROM p.boot_val THEN 'TRUE' ELSE 'FALSE' END)::sys.oravarcharbyte(9) AS isdefault,
	(CASE WHEN p.context IN ('user', 'superuser') THEN 'TRUE' ELSE 'FALSE' END)::sys.oravarcharbyte(5) AS isses_modifiable,
	(CASE WHEN p.context IN ('user', 'superuser', 'sighup') THEN 'IMMEDIATE'
		WHEN p.context IN ('postmaster', 'internal') THEN 'FALSE' ELSE 'DEFERRED' END)::sys.oravarcharbyte(9) AS issys_modifiable,
	'FALSE'::sys.oravarcharbyte(5) AS ispdb_modifiable,
	'FALSE'::sys.oravarcharbyte(5) AS isinstance_modifiable,
	(CASE WHEN p.source = 'session' THEN 'MODIFIED' ELSE 'FALSE' END)::sys.oravarcharbyte(10) AS ismodified,
	'FALSE'::sys.oravarcharbyte(5) AS isadjusted,
	'FALSE'::sys.oravarcharbyte(5) AS isdeprecated,
	'FALSE'::sys.oravarcharbyte(5) AS isbasic,
	p.short_desc::sys.oravarcharbyte(255) AS description,
	NULL::sys.oravarcharbyte(255) AS update_comment,
	NULL::sys.number AS hash,
	0::sys.number AS con_id
FROM (SELECT s.name, s.vartype, s.setting, s.boot_val, s.unit, s.context, s.source, s.short_desc
	FROM pg_catalog.pg_settings s
	UNION ALL
	SELECT o.name, o.vartype, o.setting, o.setting, NULL, 'internal', 'default', o.description
	FROM (VALUES
		('compatible', 'string', '19.0.0', 'Oracle version that the database is compatible with'),
		('db_name', 'string', pg_catalog.current_database()::pg_catalog.text, 'Name of the database'),
		('db_block_size', 'integer', pg_catalog.current_setting('block_size'), 'Size of a block in bytes'),
		('processes', 'integer', pg_catalog.current_setting('max_connections'), 'Maximum number of sessions'),
		('sessions', 'integer', pg_catalog.current_setting('max_connections'), 'Maximum number of sessions')
		) o(name, vartype, setting, description)) p;

/*
 * Views with names that a table of an application could have too.  The schema
 * sys comes first in every search path, so a view in it would hide the table.
 * Public synonyms come last, and that is what programs use in Oracle as well.
 */
CREATE VIEW sys._ora_dictionary AS
SELECT sys._ora_name(c.relname)::sys.oravarcharbyte(128) AS table_name,
	pg_catalog.obj_description(c.oid, 'pg_class')::sys.oravarcharbyte(4000) AS comments
FROM pg_catalog.pg_class c
WHERE c.relnamespace = 9900 AND c.relkind = 'v' AND c.relname !~ '^_'
UNION ALL
SELECT sys._ora_name(s.synname)::sys.oravarcharbyte(128),
	pg_catalog.obj_description(c.oid, 'pg_class')::sys.oravarcharbyte(4000)
FROM pg_catalog.pg_synonym s
JOIN pg_catalog.pg_class c ON c.relname = s.synobjname
WHERE s.synnamespace = 0 AND s.synobjschema = 'sys' AND c.relnamespace = 9900 AND c.relname ~ '^_ora_';

CREATE VIEW sys._ora_dict_columns AS
SELECT sys._ora_name(c.relname)::sys.oravarcharbyte(128) AS table_name,
	sys._ora_name(a.attname)::sys.oravarcharbyte(128) AS column_name,
	pg_catalog.col_description(c.oid, a.attnum::pg_catalog.int4)::sys.oravarcharbyte(4000) AS comments
FROM pg_catalog.pg_class c JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid
WHERE c.relnamespace = 9900 AND c.relkind = 'v' AND c.relname !~ '^_' AND a.attnum > 0 AND NOT a.attisdropped;

CREATE VIEW sys._ora_global_name AS
SELECT sys._ora_name(d.datname)::sys.oravarcharbyte(4000) AS global_name
FROM pg_catalog.pg_database d
WHERE d.datname = pg_catalog.current_database();

/*
 * Keep a public synonym of somebody else.  Only Oracle mode has the syntax.
 */
DO $$
DECLARE
	syn record;
	mode pg_catalog.text := pg_catalog.current_setting('ivorysql.compatible_mode');
BEGIN
	PERFORM pg_catalog.set_config('ivorysql.compatible_mode', 'oracle', true);
	FOR syn IN SELECT * FROM (VALUES ('dictionary', '_ora_dictionary'), ('dict', '_ora_dictionary'),
			('dict_columns', '_ora_dict_columns'), ('global_name', '_ora_global_name')) s(name, target)
		WHERE NOT EXISTS (SELECT 1 FROM pg_catalog.pg_synonym p
			WHERE p.synnamespace = 0 AND p.synname = s.name::pg_catalog.name)
	LOOP
		EXECUTE 'CREATE PUBLIC SYNONYM ' || syn.name || ' FOR sys.' || syn.target;
	END LOOP;
	PERFORM pg_catalog.set_config('ivorysql.compatible_mode', mode, true);
END
$$;

GRANT SELECT ON sys.all_users, sys.dba_users, sys.user_users, sys.dba_role_privs, sys.user_role_privs,
	sys.session_roles, sys.session_privs, sys.session_context, sys.all_context, sys.dba_context, sys.user_sys_privs, sys.nls_session_parameters, sys.nls_database_parameters,
	sys.v$nls_parameters, sys.v$nls_valid_values, sys.nls_locale_data, sys.v$version, sys.product_component_version, sys.v$instance, sys.v$database,
	sys.v$session, sys.v$session_longops, sys.v$process, sys.v$parameter, sys._ora_dictionary, sys._ora_dict_columns,
	sys._ora_global_name TO PUBLIC;

COMMENT ON VIEW sys.all_users IS 'Users of the database';
COMMENT ON VIEW sys.dba_users IS 'Users of the database, with their attributes';
COMMENT ON VIEW sys.user_users IS 'The current user';
COMMENT ON VIEW sys.dba_role_privs IS 'Roles granted to users and roles';
COMMENT ON VIEW sys.user_role_privs IS 'Roles granted to the current user';
COMMENT ON VIEW sys.session_roles IS 'Roles enabled in the session';
COMMENT ON VIEW sys.session_context IS 'Attributes of application contexts in the session';
COMMENT ON VIEW sys.all_context IS 'Application contexts that have attributes in the session';
COMMENT ON VIEW sys.dba_context IS 'Application contexts';
COMMENT ON VIEW sys.session_privs IS 'System privileges of the current user';
COMMENT ON VIEW sys.user_sys_privs IS 'System privileges of the current user, with ADMIN OPTION';
COMMENT ON VIEW sys.nls_session_parameters IS 'NLS parameters of the session';
COMMENT ON VIEW sys.nls_database_parameters IS 'NLS parameters that a session starts with';
COMMENT ON VIEW sys.v$nls_parameters IS 'NLS parameters of the session and the character sets';
COMMENT ON VIEW sys.v$nls_valid_values IS 'Valid values of NLS parameters';
COMMENT ON VIEW sys.nls_locale_data IS 'What the languages and territories stand for, and the source of each value';
COMMENT ON VIEW sys.v$version IS 'Version of the database';
COMMENT ON VIEW sys.product_component_version IS 'Version of the product';
COMMENT ON VIEW sys.v$instance IS 'State of the server';
COMMENT ON VIEW sys.v$database IS 'The current database';
COMMENT ON VIEW sys.v$session IS 'Sessions';
COMMENT ON VIEW sys.v$session_longops IS 'Progress of long operations';
COMMENT ON VIEW sys.v$process IS 'Server processes';
COMMENT ON VIEW sys.v$parameter IS 'Settings in effect in the session';
COMMENT ON VIEW sys._ora_dictionary IS 'The views of the data dictionary';
COMMENT ON VIEW sys._ora_dict_columns IS 'Columns of the views of the data dictionary';
COMMENT ON VIEW sys._ora_global_name IS 'Name of the database';
COMMENT ON VIEW sys.user_synonyms IS 'Synonyms owned by the user';
COMMENT ON VIEW sys.all_synonyms IS 'Synonyms accessible to the user';
COMMENT ON VIEW sys.dba_synonyms IS 'Synonyms in the database';
COMMENT ON VIEW sys.user_arguments IS 'Arguments of stored objects owned by the user';
COMMENT ON VIEW sys.all_arguments IS 'Arguments of stored objects accessible to the user';
COMMENT ON VIEW sys.dba_arguments IS 'Arguments of stored objects in the database';

DROP FUNCTION sys._ora_create_dictionary_views(pg_catalog.text, pg_catalog.text, pg_catalog.text,
	pg_catalog.text, pg_catalog.text[]);
