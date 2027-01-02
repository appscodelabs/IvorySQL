/***************************************************************
 *
 * DBMS_UTILITY Package: more of its subprograms
 *
 * contrib/ivorysql_ora/src/builtin_packages/dbms_utility/dbms_utility--1.1--1.2.sql
 *
 ***************************************************************/

CREATE FUNCTION sys._ora_get_time() RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_get_time'
LANGUAGE C VOLATILE;

CREATE FUNCTION sys._ora_get_cpu_time() RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_get_cpu_time'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE FUNCTION sys._ora_get_endianness() RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_get_endianness'
LANGUAGE C STABLE PARALLEL SAFE;

CREATE FUNCTION sys._ora_get_hash_value(name pg_catalog.text, base sys.number, hash_size sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_get_hash_value'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_comma_to_table(list pg_catalog.text) RETURNS pg_catalog.text[]
AS 'MODULE_PATHNAME', 'ora_comma_to_table'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

/*
 * An object by its name as the dictionary views show it, in one schema or, if
 * that is null, among the public synonyms.  Synonyms are resolved.  name_class
 * is that of Oracle's name spaces: 1 for tables, routines and so on, 3 for
 * triggers and 4 for indexes.  There is no row if the current user may not see
 * the object.
 */
GRANT SELECT ON sys._ora_object_list TO PUBLIC;	-- the same rows as DBA_OBJECTS
CREATE FUNCTION sys._ora_find_object(schema pg_catalog.name, name pg_catalog.text, class pg_catalog.int4,
	OUT object pg_catalog.oid, OUT object_schema pg_catalog.text, OUT object_name pg_catalog.text,
	OUT object_type pg_catalog.text)
RETURNS SETOF pg_catalog.record
LANGUAGE sql STABLE
SET search_path TO pg_catalog
AS $$
	WITH RECURSIVE found(oid, name, owner, namespace, type, is_public, depth) AS (
		SELECT o.oid, o.name, o.owner, o.namespace, o.type, o.is_public, 0
		FROM sys._ora_object_list o
		WHERE o.name IN ($2::pg_catalog.name, pg_catalog.lower($2)::pg_catalog.name, pg_catalog.upper($2)::pg_catalog.name)
			AND sys._ora_name(o.name)::pg_catalog.text = $2
			AND CASE WHEN $1 IS NULL THEN o.is_public
				ELSE NOT o.is_public AND o.namespace = (SELECT n.oid FROM pg_catalog.pg_namespace n WHERE n.nspname = $1) END
			AND o.name_class = $3 AND o.visible AND NOT o.extra AND o.subname IS NULL
		UNION ALL
		SELECT o.oid, o.name, o.owner, o.namespace, o.type, o.is_public, f.depth + 1
		FROM found f
		JOIN pg_catalog.pg_synonym y ON y.oid = f.oid
		JOIN sys._ora_object_list o ON o.name = y.synobjname
		LEFT JOIN pg_catalog.pg_namespace n ON n.oid = o.namespace
		WHERE f.type = 'SYNONYM' AND f.depth < 16 AND NOT o.is_public AND n.nspname = y.synobjschema
			AND o.name_class = $3 AND o.visible AND NOT o.extra AND o.subname IS NULL)
	SELECT f.oid, sys._ora_owner(f.owner, f.namespace)::pg_catalog.text, sys._ora_name(f.name)::pg_catalog.text, f.type::pg_catalog.text
	FROM found f WHERE f.type <> 'SYNONYM' ORDER BY f.depth, f.oid LIMIT 1
$$;

/*
 * DBMS_UTILITY.NAME_RESOLVE
 *
 * "schemas" are those in search_path; an object in them comes before a public
 * synonym.  Errors have the numbers of Oracle.
 */
CREATE FUNCTION sys._ora_name_resolve(name pg_catalog.text, context pg_catalog.numeric, schemas pg_catalog.name[],
	OUT schema pg_catalog.text, OUT part1 pg_catalog.text, OUT part2 pg_catalog.text, OUT dblink pg_catalog.text,
	OUT part1_type pg_catalog.int4, OUT object_number pg_catalog.int8)
LANGUAGE plpgsql STABLE
SET search_path TO pg_catalog
AS $$
DECLARE
	rest pg_catalog.text := $1;
	token pg_catalog.text[];
	parts pg_catalog.text[];
	nparts pg_catalog.int4;
	object_id pg_catalog.oid;
	object_schema pg_catalog.text;
	object_name pg_catalog.text;
	object_type pg_catalog.text;
	place pg_catalog.name;
	class pg_catalog.int4 := CASE $2 WHEN 3 THEN 3 WHEN 9 THEN 4 ELSE 1 END;
	used pg_catalog.int4 := 1;	/* parts for the schema and the object */
BEGIN
	IF $2 < 0 OR $2 > 11 OR $2 <> pg_catalog.trunc($2) THEN
		RAISE EXCEPTION USING ERRCODE = 'invalid_parameter_value',
			MESSAGE = 'ORA-20005: ORU-10034: context argument must be integral, 0 to 11';
	END IF;

	/* the parts of the name, as the dictionary views show them */
	LOOP
		token := pg_catalog.regexp_match(rest, '^\s*("[^"]+"|[[:alpha:]][[:alnum:]_$#]*)\s*(.*)$');
		IF token IS NULL OR pg_catalog.cardinality(parts) = 3 THEN
			RAISE EXCEPTION USING ERRCODE = 'invalid_name', MESSAGE = 'ORA-00931: missing identifier';
		END IF;
		parts := parts || sys._ora_identifier(token[1]);
		rest := token[2];
		EXIT WHEN rest IS NULL OR pg_catalog.length(rest) = 0;
		IF pg_catalog.left(rest, 1) = '@' THEN
			/* Names in other databases are not looked up */
			dblink := pg_catalog.upper((pg_catalog.regexp_match(rest, '^@\s*([[:alpha:]][[:alnum:]_$#]*(?:\.[[:alnum:]_$#]+)*)\s*$'))[1]);
			IF dblink IS NULL THEN
				RAISE EXCEPTION USING ERRCODE = 'invalid_name', MESSAGE = 'ORA-00931: missing identifier';
			END IF;
			schema := parts[1];
			part1 := parts[2];
			part2 := parts[3];
			part1_type := 0;
			RETURN;
		ELSIF pg_catalog.left(rest, 1) <> '.' THEN
			RAISE EXCEPTION USING ERRCODE = 'invalid_name', MESSAGE = 'ORA-00931: missing identifier';
		END IF;
		rest := pg_catalog.substr(rest, 2);
	END LOOP;
	nparts := pg_catalog.cardinality(parts);

	/* Java and editions, which don't exist here */
	IF $2 IN (4, 5, 8, 10) THEN
		nparts := 0;
	END IF;

	/* the first part as an object, and then as a schema */
	IF nparts IN (1, 2) THEN
		FOREACH place IN ARRAY schemas || ARRAY['sys'::pg_catalog.name, NULL] LOOP
			SELECT f.object, f.object_schema, f.object_name, f.object_type
				INTO object_id, object_schema, object_name, object_type
				FROM sys._ora_find_object(place, parts[1], class) f;
			EXIT WHEN FOUND;
		END LOOP;
	END IF;
	IF nparts >= 2 AND (object_type IS NULL OR ($2 = 1 AND object_type <> 'PACKAGE')) THEN
		used := 2;
		object_type := NULL;
		FOR place IN SELECT n.nspname FROM pg_catalog.pg_namespace n
			WHERE n.nspname IN (parts[1]::pg_catalog.name, pg_catalog.lower(parts[1])::pg_catalog.name, pg_catalog.upper(parts[1])::pg_catalog.name)
				AND sys._ora_name(n.nspname)::pg_catalog.text = parts[1]
		LOOP
			SELECT f.object, f.object_schema, f.object_name, f.object_type
				INTO object_id, object_schema, object_name, object_type
				FROM sys._ora_find_object(place, parts[2], class) f;
			EXIT WHEN FOUND;
		END LOOP;
	END IF;

	IF object_type IS NULL THEN
		RAISE EXCEPTION USING ERRCODE = 'undefined_object',
			MESSAGE = pg_catalog.format('ORA-06564: object %s does not exist or is not accessible to the user', pg_catalog.btrim($1));
	END IF;

	part1_type := CASE
		WHEN $2 = 1 THEN CASE object_type WHEN 'PROCEDURE' THEN 7 WHEN 'FUNCTION' THEN 8 WHEN 'PACKAGE' THEN 9 END
		WHEN $2 IN (0, 2) AND object_type IN ('TABLE', 'MATERIALIZED VIEW') THEN 2
		WHEN $2 IN (0, 2) AND object_type = 'VIEW' THEN 4
		WHEN $2 = 2 AND object_type = 'SEQUENCE' THEN 6
		WHEN $2 = 3 THEN 12
		WHEN $2 = 7 AND object_type = 'TYPE' THEN 13
		WHEN $2 = 9 THEN 1 END;
	IF part1_type IS NULL THEN
		RAISE EXCEPTION USING ERRCODE = 'wrong_object_type',
			MESSAGE = 'ORA-04047: object specified is incompatible with the flag specified';
	END IF;

	schema := object_schema;
	object_number := object_id::pg_catalog.int8;
	IF part1_type IN (7, 8) THEN
		part2 := object_name;
	ELSE
		part1 := object_name;
	END IF;
	IF nparts > used THEN
		/* Oracle doesn't check if the package has such a routine */
		IF part1_type <> 9 THEN
			RAISE EXCEPTION USING ERRCODE = 'invalid_name', MESSAGE = 'ORA-06563: name has too many parts';
		END IF;
		part2 := parts[used + 1];
	END IF;
END
$$;

/* The update can run with ivorysql.compatible_mode = pg */
DO $do$
DECLARE
	old_mode text := pg_catalog.current_setting('ivorysql.compatible_mode');
BEGIN
PERFORM pg_catalog.set_config('ivorysql.compatible_mode', 'oracle', true);

EXECUTE $pkg$
CREATE OR REPLACE PACKAGE sys.dbms_utility AUTHID CURRENT_USER IS
  TYPE uncl_array IS TABLE OF VARCHAR2(227) INDEX BY BINARY_INTEGER;
  TYPE name_array IS TABLE OF VARCHAR2(30) INDEX BY BINARY_INTEGER;
  TYPE lname_array IS TABLE OF VARCHAR2(4000) INDEX BY BINARY_INTEGER;
  TYPE maxname_array IS TABLE OF VARCHAR2(32767) INDEX BY BINARY_INTEGER;
  TYPE dblink_array IS TABLE OF VARCHAR2(128) INDEX BY BINARY_INTEGER;
  TYPE index_table_type IS TABLE OF BINARY_INTEGER INDEX BY BINARY_INTEGER;
  TYPE number_array IS TABLE OF NUMBER INDEX BY BINARY_INTEGER;

  FUNCTION format_error_backtrace RETURN TEXT;
  FUNCTION format_error_stack RETURN TEXT;
  FUNCTION format_call_stack RETURN TEXT;

  FUNCTION get_time RETURN NUMBER;
  FUNCTION get_cpu_time RETURN NUMBER;
  FUNCTION get_hash_value(name VARCHAR2, base NUMBER, hash_size NUMBER) RETURN NUMBER;
  FUNCTION get_endianness RETURN NUMBER;

  PROCEDURE comma_to_table(list IN VARCHAR2, tablen OUT BINARY_INTEGER, tab OUT uncl_array);
  PROCEDURE table_to_comma(tab IN uncl_array, tablen OUT BINARY_INTEGER, list OUT VARCHAR2);

  PROCEDURE exec_ddl_statement(parse_string IN VARCHAR2);

  PROCEDURE name_resolve(name IN VARCHAR2, context IN NUMBER, schema OUT VARCHAR2, part1 OUT VARCHAR2,
    part2 OUT VARCHAR2, dblink OUT VARCHAR2, part1_type OUT NUMBER, object_number OUT NUMBER);

  PROCEDURE db_version(version OUT VARCHAR2, compatibility OUT VARCHAR2);
  FUNCTION port_string RETURN VARCHAR2;
  FUNCTION is_cluster_database RETURN BOOLEAN;
  FUNCTION current_instance RETURN NUMBER;
END;
$pkg$;

EXECUTE $pkg$
CREATE OR REPLACE PACKAGE BODY sys.dbms_utility IS
  FUNCTION format_error_backtrace RETURN TEXT IS
  BEGIN
    RETURN sys.ora_format_error_backtrace();
  END;

  FUNCTION format_error_stack RETURN TEXT IS
  BEGIN
    RETURN sys.ora_format_error_stack();
  END;

  FUNCTION format_call_stack RETURN TEXT IS
  BEGIN
    RETURN sys.ora_format_call_stack();
  END;

  FUNCTION get_time RETURN NUMBER IS
  BEGIN
    RETURN sys._ora_get_time();
  END;

  FUNCTION get_cpu_time RETURN NUMBER IS
  BEGIN
    RETURN sys._ora_get_cpu_time();
  END;

  FUNCTION get_hash_value(name VARCHAR2, base NUMBER, hash_size NUMBER) RETURN NUMBER IS
  BEGIN
    RETURN sys._ora_get_hash_value(name, base, hash_size);
  END;

  FUNCTION get_endianness RETURN NUMBER IS
  BEGIN
    RETURN sys._ora_get_endianness();
  END;

  PROCEDURE comma_to_table(list IN VARCHAR2, tablen OUT BINARY_INTEGER, tab OUT uncl_array) IS
    names pg_catalog.text[] := sys._ora_comma_to_table(list);
  BEGIN
    tablen := pg_catalog.cardinality(names);
    FOR i IN 1 .. tablen LOOP
      tab(i) := names[i];
    END LOOP;
    tab(tablen + 1) := NULL;
  END;

  -- The list ends at the first element that is NULL or doesn't exist
  PROCEDURE table_to_comma(tab IN uncl_array, tablen OUT BINARY_INTEGER, list OUT VARCHAR2) IS
    i BINARY_INTEGER := 1;
  BEGIN
    WHILE tab.EXISTS(i) AND tab(i) IS NOT NULL LOOP
      list := list || CASE WHEN i > 1 THEN ',' END || tab(i);
      i := i + 1;
    END LOOP;
    tablen := i - 1;
  END;

  -- Oracle only parses other statements, and doesn't execute them
  PROCEDURE exec_ddl_statement(parse_string IN VARCHAR2) IS
  BEGIN
    IF parse_string !~* '^\s*(create|alter|drop|grant|revoke|comment|truncate|rename|analyze|purge)\y'
       OR parse_string ~* '^\s*alter\s+(session|system)\y' THEN
      RAISE EXCEPTION USING ERRCODE = 'feature_not_supported',
        MESSAGE = 'DBMS_UTILITY.EXEC_DDL_STATEMENT only supports DDL statements';
    END IF;
    EXECUTE IMMEDIATE parse_string;
  END;

  PROCEDURE name_resolve(name IN VARCHAR2, context IN NUMBER, schema OUT VARCHAR2, part1 OUT VARCHAR2,
    part2 OUT VARCHAR2, dblink OUT VARCHAR2, part1_type OUT NUMBER, object_number OUT NUMBER) IS
  BEGIN
    SELECT r.schema, r.part1, r.part2, r.dblink, r.part1_type, r.object_number
      INTO schema, part1, part2, dblink, part1_type, object_number
      FROM sys._ora_name_resolve(name, context, pg_catalog.current_schemas(false)) r;
  END;

  PROCEDURE db_version(version OUT VARCHAR2, compatibility OUT VARCHAR2) IS
  BEGIN
    SELECT p.version INTO version FROM sys.product_component_version p;
    compatibility := version;
  END;

  FUNCTION port_string RETURN VARCHAR2 IS
  BEGIN
    RETURN pg_catalog.substring(pg_catalog.version(), ' on ([^ ,]+),');
  END;

  FUNCTION is_cluster_database RETURN BOOLEAN IS
  BEGIN
    RETURN FALSE;
  END;

  FUNCTION current_instance RETURN NUMBER IS
  BEGIN
    RETURN 1;
  END;
END;
$pkg$;

PERFORM pg_catalog.set_config('ivorysql.compatible_mode', old_mode, true);
END $do$ LANGUAGE plpgsql;
