--
-- The columns of CREATE TABLE AS, views and cursors are NUMBERs in Oracle
--
SET ivorysql.integer_types = oracle;
CREATE SCHEMA ora_number_columns;
SET search_path = ora_number_columns, public;

CREATE TABLE nc (id int4 PRIMARY KEY, b bigint, s SMALLINT, i INTEGER, n NUMBER(5,2), v VARCHAR2(10), d numeric(5,2));
INSERT INTO nc VALUES (1, 10, 2, 3, 1.5, 'abc', 2.5);
INSERT INTO nc VALUES (2, 20, 3, 4, 2.5, 'de', 3.5);
CREATE SEQUENCE nc_seq;
CREATE FUNCTION nc_pls RETURN PLS_INTEGER IS BEGIN RETURN 7; END;
/
CREATE TYPE nc_obj AS OBJECT (a int4, b INTEGER);
/

-- expressions are NUMBERs
CREATE TABLE nc1 AS SELECT 0 AS total, COUNT(*) AS n, -1 AS neg, 2.50 AS dec, LENGTH('abc') AS len, SUM(id) AS su,
  MAX(id) AS mx, AVG(id) AS av, nc_pls() AS pls, CASE WHEN 1 = 1 THEN 0 ELSE 1 END AS ca,
  (SELECT COUNT(*) FROM nc) AS sub, NVL(NULL, 0) AS nv, INSTR('abc', 'c') AS ins FROM nc;
\d nc1
UPDATE nc1 SET total = 0.4, n = 2.5;
SELECT total, n, dec FROM nc1;
CREATE TABLE nc2 AS SELECT ROWNUM AS rn, LEVEL AS lv, nc_seq.NEXTVAL AS nv, ROW_NUMBER() OVER (ORDER BY LEVEL) AS ro
  FROM dual CONNECT BY LEVEL <= 2;
\d nc2
-- what has a declared type keeps it
CREATE TABLE nc3 AS SELECT id, b, s, i, n, d, CAST(0 AS int4) AS c1, 1::bigint AS c2, '2'::int4 AS c3, id::bigint AS c4,
  CAST(0 AS INTEGER) AS c5, (SELECT id FROM nc x WHERE x.id = 1) AS c6, nc_obj(1, 2).a AS c7, nc_obj(1, 2).b AS c8 FROM nc;
\d nc3
CREATE TABLE nc4 AS SELECT * FROM nc;
\d nc4
-- through subqueries, WITH, joins and groups
CREATE TABLE nc5 AS
  WITH w AS (SELECT id, 0 AS zero, 1::int4 AS one FROM nc), w2 AS (SELECT w.*, COUNT(*) OVER () AS cnt FROM w)
  SELECT s.id, s.zero, s.one, w2.id AS id2, w2.cnt, w2.one AS one2, g.id AS id3, g.n AS n3
  FROM (SELECT * FROM w) s JOIN w2 ON s.id = w2.id JOIN (SELECT id, COUNT(*) AS n FROM nc GROUP BY id) g ON g.id = s.id;
\d nc5
CREATE TABLE nc6 AS SELECT id, a.b, c FROM nc a JOIN (SELECT id, 1 AS c FROM nc) x USING (id);
\d nc6
CREATE TABLE nc7 AS SELECT id, c FROM nc a JOIN (SELECT LENGTH(v) AS id, 1 AS c FROM nc) x USING (id);
\d nc7
CREATE TABLE nc8 AS SELECT * FROM JSON_TABLE('[1,2]', '$[*]' COLUMNS (o FOR ORDINALITY, a int4 PATH '$', c NUMBER PATH '$'));
\d nc8
-- set operations
CREATE TABLE nc9 AS SELECT 0 AS a, id AS c, id AS d, 0::int4 AS e, 'x' AS f, NULL AS g, COUNT(*) AS h FROM nc GROUP BY id
  UNION SELECT 1, 5, id, 1::int4, 'y', 1, 2.5 FROM nc UNION ALL SELECT 2, id, id, 2::int4, 'z', 2, 1 FROM nc ORDER BY 1, 2, 3;
\d nc9
SELECT * FROM nc9 ORDER BY a, c, d;
-- DISTINCT, GROUP BY and ORDER BY refer to the converted columns
CREATE TABLE nc10 AS SELECT DISTINCT LENGTH(v) AS l, id FROM nc ORDER BY LENGTH(v) DESC, id;
SELECT * FROM nc10;
CREATE TABLE nc11 AS SELECT LENGTH(v) AS l, COUNT(*) AS n, LENGTH(v) + 1 AS l1 FROM nc GROUP BY LENGTH(v)
  HAVING COUNT(*) > 0 ORDER BY COUNT(*), LENGTH(v) DESC;
\d nc11
SELECT * FROM nc11;
CREATE TABLE nc12 AS SELECT DISTINCT LENGTH(v) AS l, COUNT(*) AS n FROM nc GROUP BY LENGTH(v), id ORDER BY l DESC, n;
SELECT * FROM nc12;
CREATE TABLE nc13 AS SELECT LENGTH(v) AS l, GROUPING(LENGTH(v)) AS g, COUNT(*) AS n FROM nc
  GROUP BY ROLLUP(LENGTH(v)) ORDER BY LENGTH(v) NULLS FIRST;
SELECT * FROM nc13;
CREATE TABLE nc14 AS SELECT LENGTH(v) AS l, RANK() OVER (ORDER BY LENGTH(v)) AS r FROM nc ORDER BY 1;
SELECT * FROM nc14;
CREATE TABLE nc15 AS SELECT DISTINCT ON (LENGTH(v)) LENGTH(v) AS l, id FROM nc ORDER BY LENGTH(v), id;
SELECT * FROM nc15;

CREATE TABLE nc16 AS SELECT 0 AS total, COUNT(*) AS n FROM nc WITH NO DATA;
\d nc16
SELECT * FROM nc16;
CREATE MATERIALIZED VIEW nc_mv AS SELECT COUNT(*) AS n, 0 AS zero FROM nc;
\d nc_mv
INSERT INTO nc (id) VALUES (3);
REFRESH MATERIALIZED VIEW nc_mv;
SELECT * FROM nc_mv;
DELETE FROM nc WHERE id = 3;
-- with a bind variable
CREATE TABLE nc17 AS SELECT 0 AS total, $1 AS p, COUNT(*) AS n FROM nc \bind 5 \g
\d nc17

-- these don't define a column
SELECT pg_typeof(0) AS a, pg_typeof(COUNT(*)) AS b, pg_typeof(x.z) AS c FROM (SELECT 0 AS z FROM dual) x GROUP BY x.z;
CREATE TABLE nc18 (a int4, b INTEGER);
EXPLAIN (VERBOSE, COSTS OFF) INSERT INTO nc18 SELECT 0, 1 FROM nc;

-- views
CREATE VIEW nc_v AS SELECT 0 AS total, COUNT(*) AS n, id FROM nc GROUP BY id;
\d+ nc_v
CREATE VIEW nc_v2 AS SELECT total, n, id, LENGTH('x') AS l FROM nc_v;
\d+ nc_v2
CREATE VIEW nc_v3 AS SELECT id AS a FROM nc UNION ALL SELECT 0 FROM dual;
\d+ nc_v3
CREATE VIEW nc_v5 AS SELECT LENGTH(v) AS a, 1 AS b, id AS c, 2.5 AS d FROM nc GROUP BY LENGTH(v), id
  UNION SELECT DISTINCT id, 2.5, 7, 1 FROM nc INTERSECT SELECT 1, NULL, id, n FROM nc ORDER BY 1, 2;
\d+ nc_v5
CREATE VIEW nc_v4 AS SELECT DISTINCT LENGTH(v) AS l FROM nc ORDER BY LENGTH(v);
\d+ nc_v4
SELECT * FROM nc_v4;
SELECT total, n, id FROM nc_v WHERE n = 1 ORDER BY id;
-- a second time
CREATE OR REPLACE VIEW nc_v AS SELECT 0 AS total, COUNT(*) AS n, id FROM nc GROUP BY id;
-- an INSTEAD OF trigger gets what was written
CREATE TRIGGER nc_ins INSTEAD OF INSERT ON nc_v FOR EACH ROW BEGIN RAISE NOTICE 'total %, n %', :new.total, :new.n; END;
/
INSERT INTO nc_v (total, n) VALUES (0.4, 2.5);
DROP TRIGGER nc_ins ON nc_v;
-- shows whether the text of a view defines the same view
CREATE PROCEDURE nc_copy(name VARCHAR2) AS
  old VARCHAR2(4000) := pg_get_viewdef(name::regclass);
  new VARCHAR2(4000);
BEGIN
  EXECUTE IMMEDIATE 'CREATE VIEW nc_copied AS ' || RTRIM(old, ';');
  new := pg_get_viewdef('nc_copied'::regclass);
  FOR r IN (SELECT COUNT(*) AS n FROM pg_attribute a JOIN pg_attribute c ON a.attnum = c.attnum
      WHERE a.attrelid = name::regclass AND c.attrelid = 'nc_copied'::regclass AND a.atttypid = c.atttypid) LOOP
    RAISE NOTICE '%: %, % columns', name, CASE WHEN old = new THEN 'same' ELSE new END, r.n;
  END LOOP;
  EXECUTE IMMEDIATE 'DROP VIEW nc_copied';
END;
/
-- a view from a time without this rule keeps its types
SET ivorysql.integer_types = postgres;
CREATE VIEW nc_old AS SELECT 0 AS total, COUNT(*) AS n, 2.5 AS d, id FROM nc GROUP BY id;
CREATE VIEW nc_old2 AS SELECT 0 AS a FROM dual UNION SELECT LENGTH('x') FROM dual;
SELECT pg_get_viewdef('nc_old'::regclass);
SELECT pg_get_viewdef('nc_v'::regclass);
SELECT pg_get_viewdef('nc_v3'::regclass);
CALL nc_copy('nc_v');
CALL nc_copy('nc_v3');
CALL nc_copy('nc_v4');
CALL nc_copy('nc_v5');
SET ivorysql.integer_types = oracle;
\d+ nc_old
\d+ nc_old2
CREATE VIEW nc_on_old AS SELECT total, n FROM nc_old;
\d nc_on_old
CREATE OR REPLACE VIEW nc_old AS SELECT 0 AS total, COUNT(*) AS n, 2.5 AS d, id, COUNT(*) AS n2 FROM nc GROUP BY id;
\d nc_old
CREATE OR REPLACE VIEW nc_old2 AS SELECT 5 AS a FROM dual UNION SELECT LENGTH('x') FROM dual;
\d nc_old2
-- the text defines the same views
CALL nc_copy('nc_v');
CALL nc_copy('nc_v2');
CALL nc_copy('nc_v3');
CALL nc_copy('nc_v4');
CALL nc_copy('nc_v5');
CALL nc_copy('nc_old');
CALL nc_copy('nc_old2');
-- also through PostgreSQL's port
SET ivorysql.compatible_mode = pg;
SELECT pg_get_viewdef('nc_v'::regclass);
SET ivorysql.compatible_mode = oracle;

-- a view that is compiled again follows the type of a function
CREATE FUNCTION nc_f RETURN PLS_INTEGER IS BEGIN RETURN 7; END;
/
CREATE VIEW nc_vf AS SELECT nc_f() AS a, 1 AS b FROM dual UNION ALL SELECT nc_f(), 2 FROM dual;
CREATE VIEW nc_vg AS SELECT nc_f() AS a, 1 AS b FROM dual;
\d nc_vg
DROP FUNCTION nc_f;
CREATE FUNCTION nc_f RETURN VARCHAR2 IS BEGIN RETURN 'seven'; END;
/
SELECT * FROM nc_vf;
SELECT * FROM nc_vg;
\d nc_vg
-- and doesn't depend on the setting of the session that does this
DROP FUNCTION nc_f;
CREATE FUNCTION nc_f RETURN PLS_INTEGER IS BEGIN RETURN 8; END;
/
SET ivorysql.integer_types = postgres;
SELECT * FROM nc_vg;
\d nc_vg
SET ivorysql.integer_types = oracle;

-- PL/iSQL
CREATE PACKAGE nc_pk IS CURSOR pc IS SELECT 0 AS z, COUNT(*) AS n FROM nc; r pc%ROWTYPE; END;
/
DECLARE
  CURSOR c(p NUMBER) IS SELECT 0 AS z, COUNT(*) AS n, MAX(id) AS m FROM nc WHERE id <= p;
  CURSOR u IS SELECT id AS a FROM nc UNION SELECT 0 FROM dual ORDER BY 1;
  r c%ROWTYPE;
  ur u%ROWTYPE;
  TYPE tt IS TABLE OF c%ROWTYPE;
  x tt;
  t nc_v.total%TYPE;
  rc SYS_REFCURSOR;
  TYPE rt IS REF CURSOR RETURN nc_v%ROWTYPE;
  rv nc_v%ROWTYPE;
  nr nc1%ROWTYPE;
BEGIN
  r.z := 2.5; r.n := 0.4; t := 1.5;
  RAISE NOTICE 'rowtype % %, %', r.z, r.n, t;
  OPEN c(1); FETCH c INTO r; CLOSE c;
  RAISE NOTICE 'fetch % % %', r.z, r.n, r.m;
  OPEN c(2); FETCH c BULK COLLECT INTO x; CLOSE c;
  x(1).z := 2.5; x(1).m := x(1).m / 4;
  RAISE NOTICE 'bulk % % %', x(1).z, x(1).n, x(1).m;
  FOR q IN c(2) LOOP q.z := 2.5; q.n := q.n / 4; RAISE NOTICE 'cursor loop % %', q.z, q.n; END LOOP;
  FOR q IN (SELECT 0 AS z, id, id AS m FROM nc ORDER BY id) LOOP
    q.z := 2.5; q.id := 2.5; RAISE NOTICE 'loop % %', q.z, q.id;
  END LOOP;
  OPEN u; FETCH u INTO ur; ur.a := 0.5; CLOSE u; RAISE NOTICE 'union %', ur.a;
  OPEN rc FOR SELECT 0, COUNT(*), 5 FROM nc; FETCH rc INTO rv; CLOSE rc;
  rv.total := 0.5; RAISE NOTICE 'ref cursor % % %', rv.total, rv.n, rv.id;
  nc_pk.r.z := 2.5; OPEN nc_pk.pc; RAISE NOTICE 'package %', nc_pk.r.z;
  FETCH nc_pk.pc INTO nc_pk.r; CLOSE nc_pk.pc; RAISE NOTICE 'package %', nc_pk.r.n;
  SELECT * INTO nr FROM nc1; nr.len := 1.5; RAISE NOTICE 'select into % %', nr.total, nr.len;
  UPDATE nc1 SET total = total + 0.1 RETURNING total INTO t; RAISE NOTICE 'returning %', t;
  FOR q IN 1 .. 2 LOOP RAISE NOTICE 'integer loop %', q; END LOOP;
END;
/

-- a comparison with an integer column can use the index
INSERT INTO nc (id) SELECT LEVEL + 10 FROM dual CONNECT BY LEVEL <= 2000;
ANALYZE nc;
CREATE VIEW nc_one AS SELECT COUNT(*) AS n FROM dual;
EXPLAIN (COSTS OFF) SELECT * FROM nc JOIN nc_one ON nc.id = nc_one.n;
EXPLAIN (COSTS OFF) SELECT * FROM nc WHERE id = (SELECT n FROM nc_one);
-- a condition on the number of a row can still stop early
CREATE VIEW nc_rows AS SELECT id, ROW_NUMBER() OVER (ORDER BY id) AS rn FROM nc;
EXPLAIN (COSTS OFF) SELECT id FROM nc_rows WHERE rn <= 2;
SELECT id, rn FROM nc_rows WHERE rn <= 2 ORDER BY id;
EXPLAIN (COSTS OFF) SELECT id FROM nc_rows WHERE 2.5 > rn;
SELECT id, rn FROM nc_rows WHERE 2.5 > rn ORDER BY id;
SELECT id, rn FROM nc_rows WHERE rn < 2 ORDER BY id;
SELECT id, rn FROM nc_rows WHERE rn BETWEEN 2 AND 3 ORDER BY id;
SELECT COUNT(*) FROM nc_rows WHERE rn = 2.5;
SELECT COUNT(*) FROM nc_rows WHERE rn < 1E30;
SELECT COUNT(*) FROM nc_rows WHERE rn > 2000;
CREATE VIEW nc_rows2 AS SELECT id, n, RANK() OVER (ORDER BY id DESC) AS r, ROW_NUMBER() OVER (ORDER BY id) AS rn, COUNT(*) OVER () AS c FROM nc;
EXPLAIN (COSTS OFF) SELECT c, r FROM nc_rows2 WHERE rn <= 3 AND rn > 1 AND r >= 5 ORDER BY r;
SELECT c, r FROM nc_rows2 WHERE rn <= 3 AND rn > 1 AND r >= 5 ORDER BY r;
PREPARE nc_page(NUMBER) AS SELECT id FROM (SELECT id, ROW_NUMBER() OVER (ORDER BY id) AS rn FROM nc) WHERE rn <= $1;
SET plan_cache_mode = force_generic_plan;
EXPLAIN (COSTS OFF) EXECUTE nc_page(2);
EXPLAIN (COSTS OFF, ANALYZE, TIMING OFF, SUMMARY OFF, BUFFERS OFF) EXECUTE nc_page(2);
RESET plan_cache_mode;
DEALLOCATE nc_page;

SET client_min_messages = warning;
DROP SCHEMA ora_number_columns CASCADE;
