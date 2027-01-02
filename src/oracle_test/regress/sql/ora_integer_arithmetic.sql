--
-- Arithmetic with integers in SQL, whose result is a NUMBER in Oracle
--
SHOW ivorysql.integer_types;
SELECT 2147483647 + 1 FROM dual;
SET ivorysql.integer_types = oracle;

CREATE SCHEMA ora_integer_arithmetic;
SET search_path = ora_integer_arithmetic, public;
CREATE TABLE ia (id int4 PRIMARY KEY, v int4, b int8, s int2, n number);
INSERT INTO ia SELECT g, g, g, g, g FROM generate_series(1, 5000) g;
CREATE INDEX ia_b ON ia (b);
CREATE INDEX ia_h ON ia USING hash (v);
ANALYZE ia;

-- the range of the integers doesn't matter
SELECT 100000 * 100000 AS a, 2147483647 + 1 AS b, -2147483647 - 10 AS c, 9223372036854775807 + 1 AS d FROM dual;
SELECT 2147483647 + 1 - 1 AS a, LENGTH('abc') * 1000000000 AS b, 7 / 2 * 2 AS c, ABS(-2147483648) AS d FROM dual;
SELECT -i AS a, -b AS b, ABS(i) AS c, ABS(b) AS d FROM (SELECT (-2147483648)::int4 AS i, (-9223372036854775808)::int8 AS b FROM dual) q;
SELECT COUNT(*) * 10000000000000000000 AS a, SUM(id) * 2 AS b, MAX(id) + 1 AS c, AVG(id + 1) AS d FROM ia;
SELECT pg_typeof(id + 1) AS a, pg_typeof(s - b) AS b, pg_typeof(-id) AS c, pg_typeof(ABS(id)) AS d, pg_typeof(id * s) AS e,
       pg_typeof(MOD(id, 2)) AS f, pg_typeof(id + n) AS g, pg_typeof(id + 1.5::float8) AS h FROM ia WHERE id = 1;
SELECT pg_typeof(SUM(id)) AS a, pg_typeof(COUNT(*)) AS b, pg_typeof(AVG(id)) AS c, pg_typeof(MAX(id)) AS d FROM ia;
SELECT 1 + NULL AS a, NULL * id AS b FROM ia WHERE id = 1;

-- the operators of PostgreSQL
SELECT id OPERATOR(pg_catalog.+) 2147483647 FROM ia WHERE id = 1;
SELECT pg_typeof(id OPERATOR(pg_catalog.+) 1) FROM ia WHERE id = 1;

-- where an integer is expected
SELECT SUBSTR('abcdef', 1 + 1, 1 + 1) AS a, LPAD('x', 2 * 2, '.') AS b, ROUND(1.2345, 1 + 1) AS c, CHR(64 + 1) AS d,
       ADD_MONTHS(DATE '2024-01-31', 1 + 1) AS e, INSTR('abcabc', 'c', 1, 1 + 1) AS f, repeat('ab', 1 + 1) AS g FROM dual;
SELECT DATE '2024-01-01' + (2 + 3) AS a, INTERVAL '1' DAY * (1 + 1) AS b, 'a' || (1 + 1) AS c, TO_CHAR(1 + 1, '999') AS d FROM dual;
SELECT id FROM ia ORDER BY id LIMIT 1 + 1 OFFSET 1 + 1;
SELECT id FROM ia WHERE ROWNUM <= 1 + 1 ORDER BY id;
SELECT LEVEL * 2 AS a FROM dual CONNECT BY LEVEL <= 1 + 2;
SELECT * FROM generate_series(1, 1 + 1);
SELECT ('{1,2,3}'::int4[])[1 + 1] AS a, '{"a": [1, 2, 3]}'::jsonb -> 'a' -> (1 + 1) AS b, '{1}'::int4[] || (1 + 1) AS c,
       B'101' << (1 + 1) AS d;
SELECT id, SUM(id) OVER (ORDER BY id ROWS 1 + 1 PRECEDING) AS a, SUM(id) OVER (ORDER BY id RANGE 1 + 1 PRECEDING) AS b,
       SUM(id) OVER (ORDER BY id RANGE BETWEEN 1.9 PRECEDING AND 0.5 FOLLOWING) AS c, LAG(id, 1 + 1) OVER (ORDER BY id) AS d,
       NTILE(1 + 1) OVER (ORDER BY id) AS e FROM ia WHERE id < 6;
SELECT SUM(id) OVER (ORDER BY id RANGE 1 - 2 PRECEDING) FROM ia WHERE id < 6;

-- functions with several versions
CREATE FUNCTION f1(a int4) RETURNS text LANGUAGE sql AS $$ SELECT 'int4' $$;
/
CREATE FUNCTION f1(a number) RETURNS text LANGUAGE sql AS $$ SELECT 'number' $$;
/
CREATE FUNCTION f2(a int4) RETURNS text LANGUAGE sql AS $$ SELECT 'int4' $$;
/
CREATE FUNCTION f2(a int8) RETURNS text LANGUAGE sql AS $$ SELECT 'int8' $$;
/
CREATE FUNCTION f3(a int4) RETURNS text LANGUAGE sql AS $$ SELECT 'int4' $$;
/
CREATE FUNCTION f3(a varchar2) RETURNS text LANGUAGE sql AS $$ SELECT 'varchar2' $$;
/
CREATE FUNCTION f4(a int4, b int4 DEFAULT 2 * 3) RETURNS int4 LANGUAGE sql AS $$ SELECT a * b $$;
/
CREATE FUNCTION f5(a anyelement, b anyelement) RETURNS text LANGUAGE sql AS $$ SELECT 'any' $$;
/
SELECT f1(1) AS a, f1(1 + 1) AS b, f2(1 + 1) AS c, f2(1 + 1::int8) AS d, f3(1 + 1) AS e, f3(ABS(-1)) AS f, f3(1 + 1 + 1) AS g, f3(CAST(1 AS number)) AS h FROM dual;
SELECT f4(1 + 1) AS a, f4(1 + 1, 1 + 1) AS b, f4(b => 1 + 1, a => 3 + 1) AS c, f5(1, 1 + 1) AS d FROM dual;
SELECT f4(100000 * 100000) FROM dual;
CREATE OPERATOR <<< (PROCEDURE = int4lt, LEFTARG = int4, RIGHTARG = int4);
SELECT COUNT(*) FROM ia WHERE id + 1 + 1 <<< 5 AND ABS(id) + 1 <<< 2 + 2;

-- indexes on integers
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE id = 5;
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE id = 2 + 3;
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE id IN (1 + 1, 2 + 3);
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE b = 100;
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE b = 2 + 3;
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE b IN (1 + 1, 2 + 3);
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE b > 5000 - 3;
EXPLAIN (COSTS OFF) SELECT v FROM ia WHERE b = 9223372036854775807 + 3;
EXPLAIN (COSTS OFF) SELECT a.v FROM ia a, ia c WHERE a.id = c.v + 1 AND c.id = 7;
EXPLAIN (COSTS OFF) SELECT a.v FROM ia a, ia c WHERE c.v + 1 = a.b AND c.id = 7;
EXPLAIN (COSTS OFF) SELECT a.v FROM ia a, ia c WHERE a.v = c.v + 1 AND c.id = 7;
EXPLAIN (COSTS OFF) SELECT a.v FROM ia a, ia c WHERE a.v = c.n AND c.id = 7;
EXPLAIN (COSTS OFF) SELECT (SELECT MAX(a.v) FROM ia a WHERE a.id = c.v - 1) FROM ia c;
SELECT a.v FROM ia a, ia c WHERE a.id = c.v + 1 AND c.id = 7;
SELECT a.v FROM ia a, ia c WHERE c.v + 1 = a.b AND c.id = 7;

-- the same results with and without an index, also at the end of the range
INSERT INTO ia (id, b) VALUES (2147483647, 9223372036854775807), (-2147483648, -9223372036854775808);
CREATE TABLE ia_cmp (x number);
INSERT INTO ia_cmp VALUES (-9223372036854775809), (-9223372036854775808), (-9223372036854775807.5), (-2147483649), (-2147483648),
  (-2147483647.5), (2.5), (3), (2147483646.5), (2147483647), (2147483648), (9223372036854775806.5), (9223372036854775807),
  (9223372036854775808), (1E30), (NULL);
CREATE FUNCTION ia_counts(col text) RETURNS SETOF text LANGUAGE plpgsql AS $$
DECLARE
  op text;
  r text;
BEGIN
  FOREACH op IN ARRAY ARRAY['=', '<', '<=', '>', '>='] LOOP
    EXECUTE format('SELECT string_agg(n::text, '' '' ORDER BY x) FROM (SELECT c.x, (SELECT count(*) FROM ia WHERE %I %s c.x) AS n FROM ia_cmp c) q',
                   col, op) INTO r;
    RETURN NEXT op || ' ' || r;
    EXECUTE format('SELECT string_agg(n::text, '' '' ORDER BY x) FROM (SELECT c.x, (SELECT count(*) FROM ia WHERE c.x %s %I) AS n FROM ia_cmp c) q',
                   op, col) INTO r;
    RETURN NEXT op || ' ' || r;
  END LOOP;
END $$;
/
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT c.x, (SELECT COUNT(*) FROM ia WHERE b < c.x) AS n FROM ia_cmp c;
CREATE TABLE ia_index AS SELECT 'id' AS col, r, ROWNUM AS nr FROM ia_counts('id') r UNION ALL SELECT 'b', r, ROWNUM FROM ia_counts('b') r;
SET enable_seqscan = on;
SET enable_indexscan = off;
SET enable_indexonlyscan = off;
SET enable_bitmapscan = off;
CREATE TABLE ia_seq AS SELECT 'id' AS col, r, ROWNUM AS nr FROM ia_counts('id') r UNION ALL SELECT 'b', r, ROWNUM FROM ia_counts('b') r;
RESET enable_indexscan;
RESET enable_indexonlyscan;
RESET enable_bitmapscan;
SELECT col, r FROM ia_index ORDER BY col, nr;
SELECT * FROM ia_index MINUS SELECT * FROM ia_seq;
-- not DELETE: an index can contain rows that another session may still see
TRUNCATE ia;
INSERT INTO ia SELECT g, g, g, g, g FROM generate_series(1, 5000) g;

-- an index with the operators of PostgreSQL
SET ivorysql.integer_types = postgres;
CREATE INDEX ia_x ON ia ((v + 1));
CREATE INDEX ia_y ON ia ((id * 2 - s));
CREATE VIEW ia_old AS SELECT id + 1 AS a, -id AS b, id - b AS c, id * 2 AS d, ABS(id) AS e FROM ia;
SELECT pg_get_viewdef('ia_old');
RESET ivorysql.integer_types;
SET ivorysql.integer_types = oracle;
SELECT pg_get_viewdef('ia_old');
SELECT pg_get_indexdef('ia_x'::regclass);
ANALYZE ia;
EXPLAIN (COSTS OFF) SELECT id FROM ia WHERE v + 1 = 5;
EXPLAIN (COSTS OFF) SELECT id FROM ia WHERE v + 1 > 4999;
EXPLAIN (COSTS OFF) SELECT id FROM ia WHERE id * 2 - s = 5;
SELECT id FROM ia WHERE v + 1 = 5;
SELECT id FROM ia WHERE id * 2 - s = 5;
DROP INDEX ia_x, ia_y;

-- objects
CREATE VIEW ia_new AS SELECT id + 1 AS a, -id AS b, id - b AS c, id * 2 AS d, ABS(id) AS e FROM ia;
SELECT pg_get_viewdef('ia_new');
\d ia_new
SET ivorysql.integer_types = postgres;
SELECT pg_get_viewdef('ia_new');
SET ivorysql.integer_types = oracle;
CREATE TABLE ia_part (i int4, v int4 DEFAULT 1 + 1, CHECK (i + 1 > 0)) PARTITION BY RANGE (i)
  (PARTITION p1 VALUES LESS THAN (5 * 2), PARTITION p2 VALUES LESS THAN (100 * 100));
INSERT INTO ia_part (i) VALUES (1), (5 + 6);
UPDATE ia_part SET v = v + 1, i = i + 1 WHERE i = 5 + 6;
SELECT * FROM ia_part ORDER BY i;
EXPLAIN (COSTS OFF) SELECT * FROM ia_part WHERE i = 5 + 6;
INSERT INTO ia_part VALUES (1, 2147483647 + 1);

-- a view that is compiled again keeps its arithmetic
CREATE TABLE ia_t (a int4);
CREATE VIEW ia_new2 AS SELECT a + 1 AS b FROM ia_t;
SET ivorysql.integer_types = postgres;
CREATE VIEW ia_old2 AS SELECT a + ABS(-a) AS b FROM ia_t;
DROP TABLE ia_t;
CREATE TABLE ia_t (a int4);
INSERT INTO ia_t VALUES (1);
SELECT pg_typeof(b) FROM ia_new2;
SET ivorysql.integer_types = oracle;
SELECT pg_typeof(b) FROM ia_old2;
DROP TABLE ia_t;
CREATE TABLE ia_t (a int4);
INSERT INTO ia_t VALUES (1);
SELECT pg_typeof(b) FROM ia_new2;
SET ivorysql.integer_types = postgres;
SELECT pg_typeof(b) FROM ia_old2;
SET ivorysql.integer_types = oracle;

-- the SQL of a function has the arithmetic of the first call in a session
CREATE FUNCTION ia_type RETURN varchar2 IS
  t varchar2(20);
  i pls_integer := 1;
BEGIN
  SELECT pg_typeof(i + 1)::text INTO t FROM dual;
  RETURN t;
END;
/
CREATE FUNCTION ia_type_set RETURN varchar2 SET ivorysql.integer_types = postgres AS $$
  t varchar2(20);
  i pls_integer := 1;
BEGIN
  SELECT pg_typeof(i + 1)::text INTO t FROM dual;
  RETURN t;
END;
$$ LANGUAGE plisql;
/
SELECT ia_type, ia_type_set FROM dual;
SET ivorysql.integer_types = postgres;
SELECT ia_type, ia_type_set FROM dual;
DISCARD PLANS;
SELECT ia_type, ia_type_set FROM dual;
SET ivorysql.integer_types = oracle;

-- constraints, defaults and prepared statements keep theirs
SET ivorysql.integer_types = postgres;
CREATE TABLE ia_c (a int4 CONSTRAINT ia_c_check CHECK (a + 1 > 0), b number DEFAULT 2147483647 + 0);
PREPARE ia_p AS SELECT pg_typeof(id + 1) FROM ia WHERE id = 1;
SET ivorysql.integer_types = oracle;
INSERT INTO ia_c (a) VALUES (2147483647);
INSERT INTO ia_c (a) VALUES (-1);
INSERT INTO ia_c (a) VALUES (1);
SELECT * FROM ia_c;
EXPLAIN (VERBOSE, COSTS OFF) EXECUTE ia_p;
DEALLOCATE ia_p;
-- expressions that don't use an index with the operators of PostgreSQL, but
-- have the same results
CREATE INDEX ia_z ON ia_c ((a + 1));
SELECT a FROM ia_c WHERE a + 1 IN (2, 3);
SELECT MAX(a + 1) FROM ia_c;
INSERT INTO ia_c (a) VALUES (1) ON CONFLICT ((a + 1)) DO NOTHING;

-- recursive queries: the column becomes a NUMBER
WITH RECURSIVE r (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 5) SELECT SUM(n) AS s, MIN(pg_typeof(n)::text) AS t FROM r;
WITH RECURSIVE r (n, k) AS (SELECT 1, 1 UNION SELECT n + 1, k * 10000000000 FROM r WHERE n < 4) SELECT * FROM r;
WITH RECURSIVE r (n) AS (SELECT 1 UNION ALL SELECT (n + 1) % 3 FROM r) CYCLE n SET c USING p SELECT * FROM r;
WITH RECURSIVE r (n, m) AS (SELECT 1, 7 UNION ALL SELECT n + 1, m FROM r WHERE n < 3)
  SEARCH BREADTH FIRST BY n, m SET o CYCLE n SET c USING p SELECT * FROM r ORDER BY o;
WITH RECURSIVE r (n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 3) SEARCH DEPTH FIRST BY n SET o SELECT * FROM r ORDER BY o;
WITH r (n) AS (SELECT 1 FROM dual UNION ALL SELECT n + 1 FROM r WHERE n < 5) SELECT SUM(n) FROM r;

-- PL/iSQL calculates with PLS_INTEGER, but its SQL statements don't
DECLARE
  i pls_integer := 2000000000;
  n number;
BEGIN
  SELECT i + i INTO n FROM dual;
  raise notice '%', n;
  EXECUTE IMMEDIATE 'SELECT 100000 * 100000 FROM dual' INTO n;
  raise notice '%', n;
  UPDATE ia SET b = id * 2 WHERE id = i - 1999999999;
  raise notice '%', SQL%ROWCOUNT;
  n := i + i;
EXCEPTION
  WHEN OTHERS THEN raise notice '%', SQLERRM;
END;
/
-- other languages have the arithmetic of PostgreSQL
DO LANGUAGE plpgsql $$ BEGIN PERFORM 2147483647 + 1; END $$;
CREATE FUNCTION f6(a int4) RETURNS int4 LANGUAGE sql AS $$ SELECT a + 1 $$;
/
SELECT f6(1 + 1) FROM dual;
SELECT f6(2147483647) FROM dual;
CREATE FUNCTION f7(a int4) RETURNS number LANGUAGE sql BEGIN ATOMIC SELECT a + 1; END;
/
SELECT f7(2147483647) FROM dual;

-- and so has PostgreSQL mode
SET ivorysql.compatible_mode = pg;
SELECT 2147483647 + 1;
SELECT pg_typeof(1 + 1);
SELECT pg_get_viewdef('ia_old'::regclass);
SELECT pg_get_viewdef('ia_new'::regclass);
RESET ivorysql.compatible_mode;

SET client_min_messages = warning;
DROP SCHEMA ora_integer_arithmetic CASCADE;
RESET client_min_messages;
RESET search_path;
RESET ivorysql.integer_types;
