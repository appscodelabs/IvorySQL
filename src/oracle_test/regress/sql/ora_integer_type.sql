--
-- INTEGER, INT and SMALLINT are NUMBER(38,0) in Oracle
--
SET ivorysql.integer_types = oracle;
CREATE SCHEMA ora_integer_type;
SET search_path = ora_integer_type, public;

CREATE TABLE it (id INTEGER PRIMARY KEY, i INT, s SMALLINT, a INTEGER[]);
\d it
INSERT INTO it VALUES (100000000000, 2.5, 70000, ARRAY[3000000000]), (1, -2.5, 1, NULL);
SELECT * FROM it ORDER BY id;
INSERT INTO it (id) VALUES (1E38);
SELECT CAST(2.5 AS INTEGER) AS a, pg_typeof(CAST(2.5 AS INT)) AS b, CAST(3000000000 AS SMALLINT) AS c FROM dual;
SELECT column_name, data_type, data_length, data_precision, data_scale FROM user_tab_columns WHERE table_name = 'IT' ORDER BY column_id;

-- syntax that Oracle doesn't have keeps PostgreSQL's types
SELECT pg_typeof(2.5::INT) AS a, pg_typeof(INTEGER '5') AS b, 'int'::regtype AS c, pg_typeof(5::pls_integer) AS d FROM dual;
CREATE TYPE it_row AS (a INTEGER, b SMALLINT);
\d it_row
CREATE SEQUENCE it_seq AS INTEGER;
\d it_seq
SELECT * FROM json_to_record('{"a": 1}') AS x(a INT);
PREPARE it_p(INT) AS SELECT $1;
SELECT parameter_types FROM pg_prepared_statements WHERE name = 'it_p';
DEALLOCATE it_p;

-- functions that are not in PL/iSQL, and what uses them
CREATE FUNCTION it_plus(a INT, b INT) RETURNS INT LANGUAGE internal STRICT IMMUTABLE AS 'int4pl';
/
CREATE OR REPLACE FUNCTION it_plus(a INT, b INT) RETURN INT LANGUAGE internal STRICT IMMUTABLE AS 'int4pl';
/
ALTER FUNCTION it_plus(INT, INT) COST 2;
\df it_plus
SELECT it_plus(1, 2) AS a, it_plus(CAST(1 AS INTEGER), id) AS b FROM it WHERE id = 1;
SELECT it_plus(id, 1) FROM it WHERE id = 100000000000;
CREATE FUNCTION it_sql(a INT, b OUT SMALLINT) LANGUAGE sql AS 'SELECT a::int2';
/
\df it_sql
CREATE FUNCTION it_srf(INT, INT) RETURNS SETOF INT LANGUAGE internal AS 'generate_series_int4';
/
SELECT * FROM it_srf(1, 2);
-- only in C, FLOAT is another type as well
CREATE FUNCTION it_sqrt(a FLOAT) RETURNS DOUBLE PRECISION LANGUAGE internal STRICT AS 'dsqrt';
/
CREATE FUNCTION it_float(a FLOAT) RETURNS DOUBLE PRECISION LANGUAGE sql AS 'SELECT a';
/
SELECT it_sqrt(2.25) AS a, pg_typeof(it_sqrt(1)) AS b, it_float(0.1) AS c, pg_typeof(it_float(1)) AS d FROM dual;
CREATE PROCEDURE it_proc(a INT, b OUT INT) LANGUAGE internal AS 'int4abs';
/
\df it_proc
CREATE AGGREGATE it_sum(INT) (SFUNC = it_plus, STYPE = INT, INITCOND = '0');
SELECT it_sum(id) FROM it WHERE id = 1;
COMMENT ON AGGREGATE it_sum(INT) IS 'sum';
DROP AGGREGATE it_sum(INT);
CREATE OPERATOR === (LEFTARG = INT, RIGHTARG = INT, FUNCTION = it_plus);
SELECT 2 === 3 AS a FROM dual;
DROP OPERATOR === (INT, INT);
CREATE OPERATOR CLASS it_ops FOR TYPE INT USING hash AS OPERATOR 1 = (INT, INT), FUNCTION 1 hashint4(INT);
DROP OPERATOR CLASS it_ops USING hash;
CREATE TYPE it_enum AS ENUM ('x');
CREATE FUNCTION it_cast(INT) RETURNS it_enum LANGUAGE sql IMMUTABLE AS $$ SELECT 'x'::it_enum $$;
/
CREATE CAST (INT AS it_enum) WITH FUNCTION it_cast(INT);
DROP CAST (INT AS it_enum);
DROP FUNCTION it_cast(INT);
DROP PROCEDURE it_proc(INT, INT);
DROP FUNCTION it_plus(INT, INT);

-- PL/iSQL
CREATE FUNCTION it_f(a INTEGER, b SMALLINT DEFAULT 2) RETURN INTEGER IS
  v INTEGER := 2.5;
  c it.i%TYPE := 7.5;
  p PLS_INTEGER := 2.5;
  TYPE t IS TABLE OF INTEGER INDEX BY INTEGER;
  x t;
BEGIN
  v := v + 3000000000;
  x(v - 3000000000) := c;
  RAISE NOTICE '% % % %', v, c, p, x(3);
  RETURN a * b;
END;
/
\df it_f
SELECT it_f(2000000000), it_f(a => 1, b => 0.5) FROM dual;
-- a result has no scale, as in Oracle
DROP FUNCTION it_f(INTEGER, SMALLINT);
DECLARE
  p PLS_INTEGER := 2147483647;
BEGIN
  p := p + 1;
END;
/
-- the setting of a function
CREATE FUNCTION it_set RETURN varchar2 SET ivorysql.integer_types = postgres AS $$
  v INTEGER := 2.5;
BEGIN
  RETURN pg_typeof(v)::text;
END;
$$ LANGUAGE plisql;
/
CREATE FUNCTION it_noset RETURN varchar2 IS
  v INTEGER := 2.5;
BEGIN
  RETURN pg_typeof(v)::text;
END;
/
SELECT it_set, it_noset FROM dual;
SET ivorysql.integer_types = postgres;
SELECT it_set, it_noset FROM dual;
\c -
SET search_path = ora_integer_type, public;
SET ivorysql.integer_types = postgres;
SELECT it_set, it_noset FROM dual;

-- objects that were created with the other setting: functions keep their types
CREATE TABLE it_old (id INT PRIMARY KEY, s SMALLINT, v INTEGER);
INSERT INTO it_old SELECT g, g, g FROM generate_series(1, 5000) g;
CREATE INDEX it_old_v ON it_old (v);
ANALYZE it_old;
CREATE FUNCTION it_of(a INTEGER, b SMALLINT) RETURN INTEGER IS BEGIN RETURN a; END;
/
CREATE PACKAGE it_opk IS
  FUNCTION f(a INTEGER) RETURN INTEGER;
END;
/
CREATE PACKAGE BODY it_opk IS
  FUNCTION f(a INTEGER) RETURN INTEGER IS
    v INTEGER := 2.5;
  BEGIN
    RAISE NOTICE '%', pg_typeof(v);
    RETURN a + v;
  END;
END;
/
CREATE TYPE it_oo AS OBJECT (a INTEGER, MEMBER FUNCTION f RETURN INTEGER);
/
CREATE TYPE BODY it_oo AS MEMBER FUNCTION f RETURN INTEGER IS BEGIN RETURN SELF.a + 1; END; END;
/
CREATE VIEW it_ov AS SELECT it_opk.f(1) AS a, it_oo(1).f() AS b, it_of(1, 1) AS c FROM dual;
\c -
SET search_path = ora_integer_type, public;
SET ivorysql.integer_types = oracle;
\d it_old
SELECT v.*, pg_typeof(a) AS ta, pg_typeof(b) AS tb, pg_typeof(c) AS tc FROM it_ov v;
CREATE OR REPLACE FUNCTION it_of(a INTEGER, b SMALLINT) RETURN INTEGER IS
  v INTEGER := 3000000000;
BEGIN
  RETURN a + 1;
END;
/
\df it_of
SELECT it_of(1, 2) FROM dual;
SELECT c FROM it_ov;
-- a package gets the types of the setting when it is replaced
CREATE OR REPLACE PACKAGE it_opk IS
  FUNCTION f(a INTEGER) RETURN INTEGER;
END;
/
SELECT it_opk.f(3000000000), pg_typeof(it_opk.f(1)) FROM dual;
SELECT a FROM it_ov;
DROP VIEW it_ov;
CREATE PACKAGE it_npk IS
  FUNCTION f(a INTEGER) RETURN INTEGER;
END;
/
CREATE PACKAGE BODY it_npk IS
  FUNCTION f(a INTEGER) RETURN INTEGER IS
  BEGIN
    RETURN a + 3000000000;
  END;
END;
/
CREATE VIEW it_nv AS SELECT it_npk.f(1) AS a FROM dual;
\c -
SET search_path = ora_integer_type, public;
SET ivorysql.integer_types = postgres;
SELECT a, pg_typeof(a) FROM it_nv;
RESET ivorysql.integer_types;
SET ivorysql.integer_types = oracle;

-- old and new columns: foreign keys, joins and indexes
CREATE TABLE it_ref (id INTEGER PRIMARY KEY, o INTEGER REFERENCES it_old ON DELETE CASCADE ON UPDATE CASCADE);
INSERT INTO it_ref SELECT g, g FROM generate_series(1, 5000) g;
CREATE INDEX it_ref_o ON it_ref (o);
ANALYZE it_ref;
INSERT INTO it_ref VALUES (6000, 6000);
UPDATE it_old SET id = 7000 WHERE id = 7;
SELECT o FROM it_ref WHERE id = 7;
DELETE FROM it_old WHERE id = 7000;
SELECT COUNT(*) FROM it_ref WHERE id = 7;
EXPLAIN (COSTS OFF) SELECT it_old.v FROM it_old, it_ref WHERE it_old.id = it_ref.o AND it_ref.id = 5;
EXPLAIN (COSTS OFF) SELECT it_ref.id FROM it_old, it_ref WHERE it_old.id = it_ref.o AND it_old.id = 5;
SELECT it_old.v, it_ref.id FROM it_old, it_ref WHERE it_old.id = it_ref.o AND it_ref.id = 5;
CREATE TABLE it_child (id INTEGER PRIMARY KEY, r pg_catalog.int4 REFERENCES it_ref);
INSERT INTO it_child VALUES (1, 5);
INSERT INTO it_child VALUES (2, 7);
DELETE FROM it_ref WHERE id = 5;
DECLARE
  a it_old.v%TYPE := 5;
  n INTEGER;
BEGIN
  SELECT COUNT(*) INTO n FROM it_ref WHERE o = a;
  RAISE NOTICE '% % %', pg_typeof(a), pg_typeof(n), n;
END;
/
ALTER TABLE it_old MODIFY s INTEGER;
\d it_old
CREATE TABLE it_part (a INTEGER, b INT) PARTITION BY RANGE (a)
  (PARTITION p1 VALUES LESS THAN (10), PARTITION p2 VALUES LESS THAN (MAXVALUE));
INSERT INTO it_part VALUES (5, 5), (5000000000, 5);
EXPLAIN (COSTS OFF) SELECT p.b FROM it_part p WHERE a = 5;
SELECT p.a FROM it_part p, it_old o WHERE p.a = o.id;
CREATE TABLE it_opart (a pg_catalog.int4, b INT) PARTITION BY RANGE (a)
  (PARTITION op1 VALUES LESS THAN (10), PARTITION op2 VALUES LESS THAN (MAXVALUE));
INSERT INTO it_opart VALUES (5, 5), (50, 5);
EXPLAIN (COSTS OFF) SELECT p.b FROM it_opart p WHERE a = CAST(5 AS INTEGER);
EXPLAIN (COSTS OFF) SELECT p.b FROM it_opart p WHERE a < CAST(5.5 AS NUMBER);
DECLARE
  n INTEGER := 50;
  r INTEGER;
BEGIN
  SELECT a INTO r FROM it_opart WHERE a = n;
  RAISE NOTICE '%', r;
END;
/

-- identity columns
CREATE TABLE it_id (id INTEGER GENERATED ALWAYS AS IDENTITY, b INT DEFAULT 4);
INSERT INTO it_id VALUES (DEFAULT, 1);
INSERT INTO it_id VALUES (DEFAULT, 2), (DEFAULT, DEFAULT);
INSERT INTO it_id VALUES (5, 2), (DEFAULT, DEFAULT);
INSERT INTO it_id (b) VALUES (3);
SELECT * FROM it_id ORDER BY id;
\d it_id

-- functions of SQL accept such a column
SELECT SUBSTR('abcdef', id, id) AS a, CHR(64 + id) AS b, LPAD('x', id, '-') AS c, ROUND(1.256, id) AS d, MOD(id, 2) AS e, LEVEL AS f
  FROM it_id WHERE id = 2 CONNECT BY LEVEL <= 1;
SELECT id FROM it_id WHERE ROWNUM <= (SELECT MIN(id) FROM it_id);
SELECT generate_series(1, id) FROM it_id WHERE id = 2;

\set VERBOSITY terse
SET client_min_messages = warning;
DROP SCHEMA ora_integer_type CASCADE;
RESET client_min_messages;
