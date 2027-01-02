--
-- The choice of operators and functions for arguments of type NUMBER
--

--
-- PostgreSQL mode: the operators of NUMBER are in the schema "sys", which is
-- not in the search path there.  They are used nevertheless, so that no digits
-- are lost in double precision, and the indexes work.
--
CREATE TABLE numcand (id NUMBER(38,0) PRIMARY KEY, b NUMBER, v VARCHAR2(20));
INSERT INTO numcand SELECT LEVEL, LEVEL / 4, 'x' FROM dual CONNECT BY LEVEL <= 3000;
INSERT INTO numcand VALUES (12345678901234567891, 12345678901234567891.5, 'big');
ANALYZE numcand;
SET ivorysql.compatible_mode = pg;
CREATE TABLE numcand_int (id int PRIMARY KEY);
INSERT INTO numcand_int SELECT generate_series(1, 3000);
ANALYZE numcand_int;

EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id = 2;
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id = 2.5;
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id = '2';
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE 2::int8 = id;
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id IN (1, 2);
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id BETWEEN 2 AND 4;
EXPLAIN (COSTS OFF) SELECT MAX(id) FROM numcand;
EXPLAIN (COSTS OFF) SELECT n.v FROM numcand n JOIN numcand_int i ON n.id = i.id WHERE i.id = 5;
-- a floating-point number wins, as it does with numeric
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id = 2::float8;
PREPARE numcand_p(int) AS SELECT v FROM numcand WHERE id = $1;
EXPLAIN (COSTS OFF) EXECUTE numcand_p(4);

SELECT id FROM numcand WHERE id = 12345678901234567891;
SELECT MAX(id), MIN(id), SUM(id), MAX(b), MAX(v) FROM numcand;
SELECT id + 1 AS plus, id - 1 AS minus, id * 2 AS mul, id / 2 AS div, id % 10 AS mod, -id AS neg, +id AS pos, @ (-id) AS abs_op,
  ABS(-id) AS abs, ROUND(b) AS round, ROUND(b, 1) AS round1, TRUNC(b) AS trunc, CEIL(b) AS ceil, FLOOR(b) AS floor, MOD(id, 7) AS mod_f,
  SIGN(b) AS sign, NULLIF(id, 1) AS nullif, CASE id WHEN 12345678901234567891 THEN 'yes' END AS "case",
  GREATEST(id, 2) AS greatest, WIDTH_BUCKET(b, 0, 10, 5) AS bucket
  FROM numcand WHERE id > 4000 \gx
SELECT pg_typeof(id + 1) AS plus, pg_typeof(id / 2) AS div, pg_typeof(id + 1::float8) AS double, pg_typeof(ABS(id)) AS abs,
  pg_typeof(MAX(id)) AS max, pg_typeof(SUM(id)) AS sum, pg_typeof(SQRT(id)) AS sqrt FROM numcand WHERE id = 4 GROUP BY id \gx
-- joins with columns of other types, with indexes on both sides
CREATE TABLE numcand_num (id numeric PRIMARY KEY);
CREATE TABLE numcand_dbl (id float8 PRIMARY KEY);
INSERT INTO numcand_num SELECT generate_series(1, 3000);
INSERT INTO numcand_dbl SELECT generate_series(1, 3000);
ANALYZE numcand_num, numcand_dbl;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
EXPLAIN (COSTS OFF) SELECT n.v FROM numcand n JOIN numcand_int o ON n.id = o.id WHERE n.b = 3;
EXPLAIN (COSTS OFF) SELECT n.v FROM numcand n JOIN numcand_num o ON n.id = o.id WHERE n.b = 3;
EXPLAIN (COSTS OFF) SELECT n.v FROM numcand n JOIN numcand_num o ON n.id = o.id WHERE o.id = 3;
EXPLAIN (COSTS OFF) SELECT n.v FROM numcand n JOIN numcand_dbl o ON n.id = o.id WHERE n.b = 3;
EXPLAIN (COSTS OFF) SELECT * FROM numcand_num WHERE id > (SELECT b FROM numcand WHERE id = 11000);
EXPLAIN (COSTS OFF) SELECT * FROM numcand_num WHERE (SELECT b FROM numcand WHERE id = 11000) >= id;
EXPLAIN (COSTS OFF) SELECT * FROM numcand WHERE id > 2990::numeric;
SELECT COUNT(*) FROM numcand n JOIN numcand_num o ON n.id = o.id;
SELECT COUNT(*) FROM numcand_num WHERE id > (SELECT b FROM numcand WHERE id = 2002);
SELECT COUNT(*) FROM numcand_num WHERE (SELECT b FROM numcand WHERE id = 2002) >= id;
SET ivorysql.compatible_mode = oracle;
EXPLAIN (COSTS OFF) SELECT n.v FROM numcand n JOIN numcand_num o ON n.id = o.id WHERE n.b = 3;
SELECT COUNT(*) FROM numcand n JOIN numcand_num o ON n.id = o.id;
SET ivorysql.compatible_mode = pg;
RESET enable_hashjoin;
RESET enable_mergejoin;
DROP TABLE numcand_num, numcand_dbl;
-- STDDEV and so on keep the meaning that they have in PostgreSQL
SELECT STDDEV(id) IS NULL AS n, VARIANCE(id) IS NULL AS v FROM numcand WHERE id = 1;
SELECT MAX(1), MAX(2.5), MAX('a'::text);

-- Views show the same in both modes
CREATE VIEW numcand_v1 AS SELECT id + 1 AS a, -b AS b, ABS(b) AS c FROM numcand WHERE id = 7;
CREATE VIEW numcand_v2 AS SELECT MAX(id) AS a, MIN(b) AS b, SUM(b) AS c FROM numcand;
SELECT pg_get_viewdef('numcand_v1'), pg_get_viewdef('numcand_v2') \gx
SELECT pg_get_viewdef('numcand_v1') AS v1, pg_get_viewdef('numcand_v2') AS v2 \gset
CREATE VIEW numcand_v3 AS :v1
CREATE VIEW numcand_v4 AS :v2
SELECT pg_get_viewdef('numcand_v1') = pg_get_viewdef('numcand_v3') AS v3, pg_get_viewdef('numcand_v2') = pg_get_viewdef('numcand_v4') AS v4;
SELECT * FROM numcand_v3;
SELECT * FROM numcand_v4;
SET ivorysql.compatible_mode = oracle;
SELECT pg_get_viewdef('numcand_v1'), pg_get_viewdef('numcand_v2') FROM dual \gx
SELECT pg_get_viewdef('numcand_v1') AS v1, pg_get_viewdef('numcand_v2') AS v2 FROM dual \gset
CREATE VIEW numcand_v5 AS :v1
CREATE VIEW numcand_v6 AS :v2
SELECT * FROM numcand_v5;
SELECT * FROM numcand_v6;
-- Objects that were made with other operators keep them
SET ivorysql.compatible_mode = pg;
CREATE VIEW numcand_old AS SELECT (id)::double precision + (1)::double precision AS a, abs((b)::double precision) AS b
  FROM numcand WHERE (id)::double precision = (7)::double precision;
CREATE INDEX numcand_old_i ON numcand (((id)::double precision + (1)::double precision));
SELECT pg_get_viewdef('numcand_old'), pg_get_indexdef('numcand_old_i'::regclass) \gx
SELECT * FROM numcand_old;
SET ivorysql.compatible_mode = oracle;
SELECT pg_get_viewdef('numcand_old'), pg_get_indexdef('numcand_old_i'::regclass) FROM dual \gx
SELECT * FROM numcand_old;
DROP VIEW numcand_old;
DROP VIEW numcand_v1, numcand_v2, numcand_v3, numcand_v4, numcand_v5, numcand_v6;
DROP TABLE numcand, numcand_int;

--
-- Oracle mode: overloaded routines.  A number is rather passed to a NUMBER
-- than to a BINARY_DOUBLE, and rather to any number than to a string.
--
CREATE FUNCTION numcand_f(a NUMBER) RETURN VARCHAR2 IS BEGIN RETURN 'number'; END;
/
CREATE FUNCTION numcand_f(a VARCHAR2) RETURN VARCHAR2 IS BEGIN RETURN 'string'; END;
/
SELECT numcand_f(1), numcand_f(1.5), numcand_f('1'), numcand_f(LENGTH('a')), numcand_f(1d) FROM dual;
CREATE FUNCTION numcand_f(a BINARY_DOUBLE) RETURN VARCHAR2 IS BEGIN RETURN 'double'; END;
/
CREATE FUNCTION numcand_f(a DATE) RETURN VARCHAR2 IS BEGIN RETURN 'date'; END;
/
SELECT numcand_f(1), numcand_f(1.5), numcand_f(1d), numcand_f(1f), numcand_f('1'), numcand_f(SYSDATE), numcand_f(LENGTH('a')) FROM dual;
DECLARE
  i PLS_INTEGER := 1; n NUMBER := 1; d BINARY_DOUBLE := 1;
BEGIN
  RAISE NOTICE '% % % %', numcand_f(i), numcand_f(n), numcand_f(d), numcand_f(1);
END;
/
-- two arguments
CREATE FUNCTION numcand_g(a NUMBER, b VARCHAR2) RETURN VARCHAR2 IS BEGIN RETURN 'number, string'; END;
/
CREATE FUNCTION numcand_g(a VARCHAR2, b NUMBER) RETURN VARCHAR2 IS BEGIN RETURN 'string, number'; END;
/
SELECT numcand_g(1, 'a'), numcand_g('a', 1) FROM dual;
SELECT numcand_g(1, 1) FROM dual;
-- of a package, an object type, a block and a WITH clause
CREATE PACKAGE numcand_p IS
  PROCEDURE p(a VARCHAR2);
  PROCEDURE p(a NUMBER);
  FUNCTION f(a BINARY_DOUBLE) RETURN VARCHAR2;
  FUNCTION f(a NUMBER) RETURN VARCHAR2;
  FUNCTION f(a VARCHAR2) RETURN VARCHAR2;
END;
/
CREATE PACKAGE BODY numcand_p IS
  PROCEDURE p(a VARCHAR2) IS BEGIN RAISE NOTICE 'string'; END;
  PROCEDURE p(a NUMBER) IS BEGIN RAISE NOTICE 'number'; END;
  FUNCTION f(a BINARY_DOUBLE) RETURN VARCHAR2 IS BEGIN RETURN 'double'; END;
  FUNCTION f(a NUMBER) RETURN VARCHAR2 IS BEGIN RETURN 'number'; END;
  FUNCTION f(a VARCHAR2) RETURN VARCHAR2 IS BEGIN RETURN 'string'; END;
END;
/
DECLARE
  i PLS_INTEGER := 1;
BEGIN
  numcand_p.p(1); numcand_p.p(i); numcand_p.p('1'); numcand_p.p(LENGTH('a'));
  RAISE NOTICE '% % % %', numcand_p.f(1), numcand_p.f(i), numcand_p.f(1d), numcand_p.f('1');
END;
/
SELECT numcand_p.f(1), numcand_p.f(1.5), numcand_p.f(1d), numcand_p.f('1') FROM dual;
CREATE TYPE numcand_t AS OBJECT (x NUMBER,
  MEMBER FUNCTION m(a VARCHAR2) RETURN VARCHAR2, MEMBER FUNCTION m(a NUMBER) RETURN VARCHAR2);
/
CREATE TYPE BODY numcand_t AS
  MEMBER FUNCTION m(a VARCHAR2) RETURN VARCHAR2 IS BEGIN RETURN 'string'; END;
  MEMBER FUNCTION m(a NUMBER) RETURN VARCHAR2 IS BEGIN RETURN 'number'; END;
END;
/
SELECT numcand_t(1).m(1), numcand_t(1).m('1') FROM dual;
DECLARE
  PROCEDURE p(a VARCHAR2) IS BEGIN RAISE NOTICE 'string'; END;
  PROCEDURE p(a NUMBER) IS BEGIN RAISE NOTICE 'number'; END;
BEGIN
  p(1); p('1'); p(2.5);
END;
/
WITH FUNCTION f(a VARCHAR2) RETURN VARCHAR2 IS BEGIN RETURN 'string'; END;
  FUNCTION f(a NUMBER) RETURN VARCHAR2 IS BEGIN RETURN 'number'; END;
SELECT f(1), f('1'), f(2.5) FROM dual;
-- functions of the user with the name of one of Oracle's, which has to be called if
-- it needs fewer conversions between numbers and strings.  Some of the
-- built-in ones have OIDs above FirstNormalObjectId.
CREATE TABLE nc_mod (n NUMBER, i pg_catalog.int4, b pg_catalog.int8, d BINARY_DOUBLE, v VARCHAR2(10));
INSERT INTO nc_mod VALUES (7, 7, 7, 7.25, '7.5');
SELECT mod(v, 4) AS a, mod(v, i) AS b, mod(n, 2.5) AS c, mod(v, n) AS d FROM nc_mod;
SELECT lengthb(n) AS a, lengthb(i) AS b, lengthb(b) AS c FROM nc_mod;
-- the text of a BINARY_DOUBLE is another one
SELECT lengthb(d) FROM nc_mod;
CREATE FUNCTION mod(a NUMBER, b VARCHAR2) RETURN VARCHAR2 IS BEGIN RETURN 'user'; END;
/
SELECT mod(v, 4) AS a, mod(v, i) AS b, mod(n, 2.5) AS c, mod(v, n) AS d, mod(n, v) AS e, mod(b, v) AS f FROM nc_mod;
DROP FUNCTION mod(NUMBER, VARCHAR2);
DROP TABLE nc_mod;

-- a function with the name of one of PostgreSQL's
CREATE FUNCTION factorial(n NUMBER) RETURN NUMBER IS
BEGIN
  IF n <= 1 THEN RETURN 1; END IF;
  RETURN n * factorial(n - 1);
END;
/
SELECT factorial(5), factorial(25) FROM dual;
DECLARE n NUMBER; BEGIN n := factorial(6); RAISE NOTICE '%', n; END;
/
-- WIDTH_BUCKET with a floating-point number, and a NUMBER as the count
SELECT WIDTH_BUCKET(5d, 1, 10, CAST(3 AS NUMBER)), WIDTH_BUCKET(5, 1, 10, CAST(3 AS NUMBER)) FROM dual;

DROP TYPE numcand_t;
DROP PACKAGE numcand_p;
DROP FUNCTION factorial(NUMBER);
DROP FUNCTION numcand_f(NUMBER);
DROP FUNCTION numcand_f(VARCHAR2);
DROP FUNCTION numcand_f(BINARY_DOUBLE);
DROP FUNCTION numcand_f(DATE);
DROP FUNCTION numcand_g(NUMBER, VARCHAR2);
DROP FUNCTION numcand_g(VARCHAR2, NUMBER);
