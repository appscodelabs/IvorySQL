--
-- Dictionary views: USER_x, ALL_x, DBA_x and V$x
--
\pset format unaligned
\pset null NULL
SELECT 1 FROM dual WHERE 1 = 0;

CREATE USER regress_dict_scott;
CREATE USER regress_dict_joe;
SELECT user AS login_user FROM dual \gset
SET SESSION AUTHORIZATION regress_dict_scott;
SET search_path = regress_dict_scott;

CREATE TABLE dept (deptno number(2) CONSTRAINT pk_dept PRIMARY KEY,
	dname varchar2(14) CONSTRAINT uq_dname UNIQUE, loc varchar2(13));
CREATE TABLE emp (empno number(4) CONSTRAINT pk_emp PRIMARY KEY,
	ename varchar2(10) CONSTRAINT nn_ename NOT NULL,
	job varchar2(9 char) DEFAULT 'CLERK',
	hiredate date DEFAULT sysdate,
	sal number(7,2) DEFAULT -1 CONSTRAINT ck_sal CHECK (sal <> 0),
	deptno number(2) CONSTRAINT fk_dept REFERENCES dept ON DELETE CASCADE,
	created_by varchar2(128) DEFAULT user);
CREATE TABLE datatypes (c1 char(3), c2 char(3 char), vc varchar2(20 byte), n number, n5 number(5), n52 number(5,2),
	i integer, si smallint, bi bigint, f float, bf binary_float, bd binary_double, d date,
	ts timestamp, ts3 timestamp(3), tz timestamp with time zone, ltz timestamp(0) with local time zone,
	ym interval year to month, ds interval day to second, r raw(16), c clob, b blob, l long, t text,
	"MixedCase" number, ident number GENERATED ALWAYS AS IDENTITY, twice number GENERATED ALWAYS AS (n * 2) VIRTUAL);
CREATE INDEX emp_ix ON emp (upper(ename), sal DESC);
CREATE VIEW emp_view AS SELECT ename, sal FROM emp WHERE job = 'clerk';
CREATE MATERIALIZED VIEW dept_mv AS SELECT * FROM dept;
CREATE SEQUENCE emp_seq START WITH 5 INCREMENT BY 2 MAXVALUE 1000 CACHE 10;
CREATE SYNONYM employees FOR emp;
COMMENT ON TABLE emp IS 'Employees';
COMMENT ON COLUMN emp.ename IS 'Name';
CREATE TABLE sales (id number, d date) PARTITION BY RANGE (id)
	(PARTITION p1 VALUES LESS THAN (10), PARTITION p2 VALUES LESS THAN (MAXVALUE));
CREATE TABLE areas (id number, code varchar2(5)) PARTITION BY LIST (code)
	(PARTITION north VALUES ('1', 'n'), PARTITION other VALUES (DEFAULT));
CREATE TRIGGER emp_trg BEFORE INSERT OR UPDATE OF sal ON emp REFERENCING NEW AS n FOR EACH ROW WHEN (n.sal > 10)
BEGIN
  :n.job := 'RICH';
END;
/
CREATE FUNCTION raise_sal(p_sal number, p_note OUT varchar2, p_pct number DEFAULT 10) RETURN number IS
BEGIN
  p_note := 'x';
  RETURN p_sal * p_pct;
END;
/
CREATE PROCEDURE fire(p_ename emp.ename%TYPE) AUTHID CURRENT_USER IS
BEGIN
  NULL;
END;
/
CREATE PACKAGE hr IS
  PROCEDURE hire(p_name varchar2);
  PROCEDURE hire(p_no number);
  FUNCTION today RETURN date;
END;
/
CREATE PACKAGE BODY hr IS
  PROCEDURE hire(p_name varchar2) IS BEGIN NULL; END;
  PROCEDURE hire(p_no number) IS BEGIN NULL; END;
  FUNCTION today RETURN date IS BEGIN RETURN sysdate; END;
END;
/
CREATE TYPE address AS OBJECT (street varchar2(30), zip number(5),
  MEMBER FUNCTION label RETURN varchar2);
/
CREATE TYPE BODY address AS
  MEMBER FUNCTION label RETURN varchar2 IS BEGIN RETURN street; END;
END;
/
CREATE TYPE phones AS VARRAY(3) OF varchar2(20);
/
CREATE TYPE addresses AS TABLE OF address NOT NULL;
/
CREATE TABLE contacts (id number, phone phones, addr addresses) NESTED TABLE addr STORE AS contacts_addr;
INSERT INTO dept VALUES (10, 'SALES', 'PARIS');
ANALYZE dept;
GRANT USAGE ON SCHEMA regress_dict_scott TO regress_dict_joe;
GRANT SELECT ON emp TO regress_dict_joe;
GRANT UPDATE (loc) ON dept TO regress_dict_joe WITH GRANT OPTION;
GRANT SELECT ON emp_seq TO regress_dict_joe;

-- USER has the same case as the dictionary
SELECT user FROM dual;
SELECT count(*) FROM all_tables WHERE owner = user AND table_name = 'EMP';
CREATE VIEW who AS SELECT user AS u FROM dual;
SELECT u FROM who;
SELECT pg_get_viewdef('who'::regclass);
DROP VIEW who;
SELECT current_user, session_user FROM dual;
SELECT pg_typeof(user) FROM dual;

-- tables
SELECT table_name, status, num_rows, temporary, partitioned, nested FROM user_tables ORDER BY 1;
SELECT owner, table_name FROM all_tables WHERE owner = 'REGRESS_DICT_SCOTT' ORDER BY 2;
SELECT owner, table_name FROM dba_tables WHERE owner = 'REGRESS_DICT_SCOTT' AND table_name = 'EMP';

-- columns
SELECT column_id, column_name, data_type, data_length AS len, data_precision AS prec, data_scale AS scale,
	char_length AS clen, char_used AS used, nullable, data_default
FROM user_tab_columns WHERE table_name = 'DATATYPES' ORDER BY column_id;
SELECT column_name, data_type, data_length, nullable, data_default, default_length, num_distinct
FROM all_tab_columns WHERE owner = 'REGRESS_DICT_SCOTT' AND table_name IN ('EMP', 'DEPT') ORDER BY table_name, column_id;
SELECT column_name, virtual_column, identity_column, hidden_column FROM user_tab_cols
WHERE table_name = 'DATATYPES' AND column_id >= 25 ORDER BY column_id;
-- the standard's view, which PostgreSQL's tools use, knows the lengths, too
CREATE TABLE more_types (n number(3,-2), f float(20), ts timestamp(0), tz timestamp(3) with time zone,
	ym interval year(4) to month, ds interval day(3) to second(2));
SELECT lower(table_name) AS tab, ordinal_position AS pos, lower(column_name) AS col, character_maximum_length AS clen,
	character_octet_length AS olen, numeric_precision AS prec, numeric_precision_radix AS radix, numeric_scale AS scale,
	datetime_precision AS dprec, interval_type
FROM information_schema.columns WHERE lower(table_name) IN ('datatypes', 'more_types') ORDER BY 1, 2;
DROP TABLE more_types;
SELECT table_name, column_name, generation_type FROM user_tab_identity_cols;

-- OWNER and TABLE_NAME are a name that can be used in a query
DECLARE
  n number;
BEGIN
  FOR r IN (SELECT owner, table_name FROM all_tables WHERE owner = user AND table_name IN ('EMP', 'DEPT') ORDER BY 2) LOOP
    EXECUTE IMMEDIATE 'SELECT count(*) FROM ' || r.owner || '.' || r.table_name INTO n;
    RAISE NOTICE '%.%: %', r.owner, r.table_name, n;
  END LOOP;
END;
/

-- objects
SELECT object_name, subobject_name, object_type, status, temporary FROM user_objects ORDER BY object_type, object_name, 2;

-- views
SELECT view_name, text_length, text, read_only FROM user_views;
SELECT mview_name, query FROM user_mviews;

-- indexes
SELECT index_name, index_type, table_owner, table_name, uniqueness, status, partitioned FROM user_indexes ORDER BY 1;
SELECT index_name, column_name, column_position, descend FROM user_ind_columns ORDER BY 1, 3;
SELECT index_name, column_position, column_expression FROM user_ind_expressions;

-- constraints
SELECT constraint_name, constraint_type, table_name, search_condition, r_owner, r_constraint_name, delete_rule,
	status, index_name
FROM user_constraints ORDER BY table_name, constraint_name;
SELECT constraint_name, table_name, column_name, position FROM user_cons_columns ORDER BY table_name, constraint_name, position;

-- sequences
SELECT sequence_name, min_value, max_value, increment_by, cycle_flag, order_flag, cache_size, last_number
FROM user_sequences ORDER BY 1;
SELECT emp_seq.nextval FROM dual;
SELECT last_number FROM all_sequences WHERE sequence_owner = user AND sequence_name = 'EMP_SEQ';

-- comments, synonyms
SELECT table_name, table_type, comments FROM user_tab_comments WHERE comments IS NOT NULL;
SELECT table_name, column_name, comments FROM user_col_comments WHERE comments IS NOT NULL;
SELECT synonym_name, table_owner, table_name FROM user_synonyms;

-- partitions
SELECT table_name, partition_name, high_value, partition_position, subpartition_count
FROM user_tab_partitions ORDER BY 1, 4;
SELECT table_name, partitioning_type, partition_count, partitioning_key_count FROM user_part_tables ORDER BY 1;
SELECT name, column_name, column_position FROM user_part_key_columns ORDER BY 1;

-- routines
SELECT trigger_name, trigger_type, triggering_event, table_name, referencing_names, when_clause, status, trigger_body
FROM user_triggers;
SELECT object_name, procedure_name, object_type, overload, subprogram_id, authid FROM user_procedures
ORDER BY object_type, object_name, subprogram_id;
SELECT package_name, object_name, overload, argument_name, position, sequence, data_type, in_out, defaulted
FROM user_arguments WHERE object_name <> 'LABEL' ORDER BY 1 NULLS FIRST, 2, 3, 6;
SELECT name, type, line, rtrim(text, chr(10)) AS text FROM user_source ORDER BY type, name, line;
SELECT type_name, typecode, attributes, methods, final, instantiable FROM user_types ORDER BY 1;
SELECT * FROM user_coll_types ORDER BY type_name;
SELECT column_name, data_type, data_type_owner FROM user_tab_columns WHERE table_name = 'CONTACTS' ORDER BY column_id;
SELECT type_name, attr_name, attr_type_name, length, precision, scale, attr_no FROM user_type_attrs ORDER BY attr_no;
SELECT count(*) FROM user_errors;
SELECT name, type, referenced_owner, referenced_name, referenced_type FROM user_dependencies ORDER BY 2, 1, 4;

-- Types of packages, subtypes and pipelined functions.  A type that only the
-- body has is private.
CREATE PACKAGE staff IS
  SUBTYPE id_t IS number(8,2);
  SUBTYPE name_t IS varchar2(30);
  TYPE person IS RECORD (id id_t NOT NULL := 0, name name_t, home address, emp emp%ROWTYPE);
  TYPE people IS TABLE OF person;
  TYPE names IS VARRAY(5) OF varchar2(10 char);
  TYPE by_id IS TABLE OF emp.ename%TYPE INDEX BY PLS_INTEGER;
  TYPE by_name IS TABLE OF id_t INDEX BY varchar2(20);
  PROCEDURE p(a id_t, b name_t, c person, d people, e names, f by_id, g by_name, h boolean, i sys_refcursor,
    j phones, k emp%ROWTYPE);
  FUNCTION pipe RETURN people PIPELINED;
END;
/
CREATE PACKAGE BODY staff IS
  TYPE secret IS RECORD (x number);
  PROCEDURE p(a id_t, b name_t, c person, d people, e names, f by_id, g by_name, h boolean, i sys_refcursor,
    j phones, k emp%ROWTYPE) IS BEGIN NULL; END;
  FUNCTION pipe RETURN people PIPELINED IS BEGIN RETURN; END;
END;
/
CREATE FUNCTION f_types(a staff.id_t, b staff.name_t, c staff.person, d staff.names, e address, f emp%ROWTYPE)
RETURN staff.people IS BEGIN RETURN NULL; END;
/
CREATE FUNCTION f_pipe RETURN staff.names PIPELINED IS BEGIN PIPE ROW ('x'); RETURN; END;
/
CREATE FUNCTION f_pipe2 RETURN phones PIPELINED IS BEGIN PIPE ROW ('x'); RETURN; END;
/
SELECT object_name, procedure_name, pipelined FROM user_procedures
WHERE object_name = 'STAFF' OR object_name LIKE 'F\_%' ESCAPE '\' ORDER BY 1, 2;
SELECT object_name, argument_name AS arg, position AS pos, data_type, data_length AS len, data_precision AS prec,
	data_scale AS scale, type_name, type_subname, type_object_type, pls_type
FROM user_arguments WHERE package_name = 'STAFF' OR object_name LIKE 'F\_%' ESCAPE '\' ORDER BY 1, 3;
SELECT package_name, type_name, typecode, attributes FROM user_plsql_types ORDER BY 2;
SELECT type_name, attr_no, attr_name, attr_type_owner, attr_type_name, attr_type_package, length, precision, scale
FROM user_plsql_type_attrs ORDER BY 1, 2;
SELECT type_name, coll_type, upper_bound, elem_type_owner, elem_type_name, elem_type_package, length, precision, scale,
	char_used, index_by
FROM user_plsql_coll_types ORDER BY 1;
-- Packages are also read in PostgreSQL mode
SET ivorysql.compatible_mode = pg;
SELECT count(*) FROM sys.user_plsql_types;
SET ivorysql.compatible_mode = oracle;
-- The declarations are only for those who may execute the package.  Others see
-- routines that use its types, but not what the types are.
GRANT EXECUTE ON FUNCTION f_pipe TO regress_dict_joe;
RESET SESSION AUTHORIZATION;
SET ROLE regress_dict_joe;
SELECT count(*) FROM dba_plsql_types WHERE package_name = 'STAFF';
SELECT object_name, pipelined FROM all_procedures WHERE object_name = 'F_PIPE';
SELECT count(*) FROM all_arguments WHERE object_name = 'F_PIPE' AND type_subname IS NOT NULL;
RESET ROLE;
GRANT EXECUTE ON PACKAGE regress_dict_scott.staff TO regress_dict_joe;
SET ROLE regress_dict_joe;
SELECT count(*) FROM all_plsql_types WHERE package_name = 'STAFF';
SELECT type_owner, type_name, type_subname FROM all_arguments WHERE object_name = 'F_PIPE';
RESET ROLE;
SET SESSION AUTHORIZATION regress_dict_scott;
DROP FUNCTION f_types;
DROP FUNCTION f_pipe;
DROP FUNCTION f_pipe2;
DROP PACKAGE staff;

-- privileges and users
SELECT grantee, owner, table_name, grantor, privilege, grantable, type FROM user_tab_privs
WHERE grantee <> 'PUBLIC' ORDER BY table_name;
SELECT grantee, table_name, column_name, privilege, grantable FROM user_col_privs;
SELECT username, account_status FROM user_users;
SELECT username FROM all_users WHERE username LIKE 'REGRESS\_DICT\_%' ESCAPE '\' OR username = 'SYS' ORDER BY 1;
SELECT privilege FROM session_privs ORDER BY 1;
SELECT * FROM user_sys_privs WHERE privilege IN ('CREATE SESSION', 'CREATE TABLE') ORDER BY privilege;
SELECT * FROM user_role_privs;
SELECT role FROM session_roles;

-- What drivers ask for: primary key, foreign keys and indexes of a table
SELECT c.owner AS table_schem, c.table_name, c.column_name, c.position AS key_seq, c.constraint_name AS pk_name
FROM all_cons_columns c, all_constraints k
WHERE k.constraint_type = 'P' AND k.table_name = 'EMP' AND k.owner LIKE 'REGRESS/_DICT/_SCOTT' ESCAPE '/'
	AND k.constraint_name = c.constraint_name AND k.table_name = c.table_name AND k.owner = c.owner
ORDER BY column_name;
SELECT p.table_name AS pktable_name, pc.column_name AS pkcolumn_name, f.table_name AS fktable_name,
	fc.column_name AS fkcolumn_name, fc.position AS key_seq, decode(f.delete_rule, 'CASCADE', 0, 'SET NULL', 2, 1) AS delete_rule,
	f.constraint_name AS fk_name, p.constraint_name AS pk_name
FROM all_cons_columns pc, all_constraints p, all_cons_columns fc, all_constraints f
WHERE f.table_name = 'EMP' AND f.constraint_type = 'R' AND p.owner = f.r_owner
	AND p.constraint_name = f.r_constraint_name AND p.constraint_type = 'P'
	AND pc.owner = p.owner AND pc.constraint_name = p.constraint_name AND pc.table_name = p.table_name
	AND fc.owner = f.owner AND fc.constraint_name = f.constraint_name AND fc.table_name = f.table_name
	AND fc.position = pc.position;
SELECT i.index_name, decode(i.uniqueness, 'UNIQUE', 0, 1) AS non_unique, c.column_position, c.column_name
FROM all_indexes i, all_ind_columns c
WHERE i.table_name = 'EMP' AND i.index_name = c.index_name AND i.table_owner = c.table_owner
	AND i.table_name = c.table_name AND i.owner = c.index_owner
ORDER BY non_unique, index_name, c.column_position;

-- The setting for the case of identifiers doesn't matter
SET ivorysql.identifier_case_switch = normal;
SELECT table_name FROM user_tables WHERE table_name = 'EMP';
SET ivorysql.identifier_case_switch = lowercase;
SELECT table_name FROM user_tables WHERE table_name = 'EMP';
RESET ivorysql.identifier_case_switch;

-- A view that was created with FORCE, and a broken package
CREATE FORCE VIEW bad_view AS SELECT * FROM missing;
SELECT object_name, status FROM user_objects WHERE object_name = 'BAD_VIEW';
CREATE TABLE gone (a number);
CREATE PACKAGE bad_pkg IS PROCEDURE p(x gone%ROWTYPE); END;
/
DROP TABLE gone CASCADE;
SELECT object_name, procedure_name FROM user_procedures WHERE object_name = 'BAD_PKG';
DROP PACKAGE bad_pkg;
DROP VIEW bad_view;

-- Another user sees what he has rights on, and not the bodies of packages
SET SESSION AUTHORIZATION regress_dict_joe;
SELECT table_name FROM user_tables;
SELECT owner, table_name FROM all_tables WHERE owner LIKE 'REGRESS%' ORDER BY 2;
SELECT object_name, object_type FROM all_objects WHERE owner = 'REGRESS_DICT_SCOTT' ORDER BY 2, 1;
SELECT column_name, num_distinct, low_value FROM all_tab_columns
WHERE owner = 'REGRESS_DICT_SCOTT' AND table_name = 'DEPT' ORDER BY column_id;
SELECT DISTINCT name, type FROM all_source WHERE owner = 'REGRESS_DICT_SCOTT' ORDER BY 1, 2;
SELECT DISTINCT name, type FROM dba_source WHERE owner = 'REGRESS_DICT_SCOTT' ORDER BY 1, 2;
SELECT object_name, procedure_name FROM all_procedures WHERE owner = 'REGRESS_DICT_SCOTT' ORDER BY 1, 2;
SELECT sequence_name FROM all_sequences WHERE sequence_owner = 'REGRESS_DICT_SCOTT';
SELECT table_schema, table_name, privilege FROM all_tab_privs WHERE grantee = user ORDER BY 2;
SELECT table_name, privilege FROM user_tab_privs ORDER BY 1;
-- and no settings or statements that pg_settings and pg_stat_activity hide
SELECT count(*) FROM v$parameter WHERE name IN ('data_directory', 'hba_file');
SELECT count(*) FROM v$session WHERE username <> user AND sql_text <> '<insufficient privilege>';
SELECT username = :'login_user' AS login_user, type, server FROM v$session WHERE sid = pg_backend_pid();
SELECT count(*) FROM v$session s, v$process p WHERE s.paddr = p.addr AND s.sid = pg_backend_pid();
RESET SESSION AUTHORIZATION;

-- the database
SELECT regexp_replace(banner, '[0-9.]+(devel|beta[0-9]|rc[0-9])?(-[^, ]+)?', 'x', 1, 0) AS banner FROM v$version;
SELECT version, status FROM product_component_version;
SELECT status, database_status, instance_role FROM v$instance;
SELECT open_mode, database_role FROM v$database WHERE name = upper(current_database());
SELECT count(*) FROM global_name WHERE global_name = upper(current_database());
SELECT name, type, value FROM v$parameter WHERE name IN ('compatible', 'db_block_size') ORDER BY 1;
SELECT table_name, comments FROM dict WHERE table_name LIKE '%TAB\_COLUMNS' ESCAPE '\' ORDER BY 1;
SELECT count(*) FROM dictionary WHERE table_name LIKE '\_%' ESCAPE '\';
SELECT column_name FROM dict_columns WHERE table_name = 'V$VERSION';
ALTER SESSION SET nls_date_format = 'DD-MON-RR';
SELECT parameter, value FROM nls_session_parameters WHERE parameter IN ('NLS_DATE_FORMAT', 'NLS_LANGUAGE') ORDER BY 1;
SELECT count(*) FROM nls_database_parameters WHERE parameter = 'NLS_DATE_FORMAT' AND value <> 'DD-MON-RR';
SELECT value FROM v$nls_parameters WHERE parameter = 'NLS_DATE_FORMAT';
RESET nls_date_format;

-- A table with the name of a public synonym is the user's
CREATE TABLE regress_dict_scott.dictionary (word varchar2(10));
SET search_path = regress_dict_scott;
SELECT * FROM dictionary;
RESET search_path;

-- Everybody can use all of the views
SET ROLE regress_dict_joe;
DO $$
DECLARE
	r record;
	n bigint;
BEGIN
	FOR r IN SELECT c.relname FROM pg_class c WHERE c.relnamespace = 'sys'::regnamespace AND c.relkind = 'v'
		AND c.relname !~ '^_|scheduler' ORDER BY 1 LOOP
		BEGIN
			EXECUTE 'SELECT count(*) FROM (SELECT * FROM sys.' || r.relname || ') v WHERE v::text IS NOT NULL' INTO n;
		EXCEPTION WHEN OTHERS THEN
			RAISE NOTICE '%: %', r.relname, sqlerrm;
		END;
	END LOOP;
END
$$ LANGUAGE plpgsql;
/
RESET ROLE;

-- PostgreSQL mode: USER is unchanged, and the views can be used
SET ivorysql.compatible_mode = pg;
SELECT user = current_user AS same, pg_typeof(user);
SELECT table_name FROM sys.all_tables WHERE owner = 'REGRESS_DICT_SCOTT' AND table_name = 'EMP';
SET ivorysql.compatible_mode = oracle;

\set VERBOSITY terse
SET client_min_messages = warning;
DROP SCHEMA regress_dict_scott CASCADE;
DROP USER regress_dict_scott;
DROP USER regress_dict_joe;
