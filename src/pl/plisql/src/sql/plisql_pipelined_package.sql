--
-- Pipelined functions with collection types of packages, outside of FROM
--
CREATE TYPE pp_obj AS OBJECT (a NUMBER, b VARCHAR2(5));
/
CREATE TABLE pp_tab (x NUMBER, y VARCHAR2(5));
INSERT INTO pp_tab VALUES (1, 'p'), (2, 'q');
CREATE PACKAGE pp IS
  TYPE rec IS RECORD (a NUMBER, b VARCHAR2(5));
  TYPE nums IS TABLE OF NUMBER;
  TYPE nums2 IS TABLE OF NUMBER;
  TYPE strs IS TABLE OF VARCHAR2(3) NOT NULL;
  TYPE few IS VARRAY(2) OF NUMBER;
  TYPE recs IS TABLE OF rec;
  TYPE objs IS TABLE OF pp_obj;
  TYPE tabs IS TABLE OF pp_tab%ROWTYPE;
  TYPE lists IS TABLE OF nums;
  FUNCTION n(c NUMBER) RETURN nums PIPELINED;
  FUNCTION s(v VARCHAR2) RETURN strs PIPELINED;
  FUNCTION f(c NUMBER) RETURN few PIPELINED;
  FUNCTION r(c NUMBER) RETURN recs PIPELINED;
  FUNCTION o RETURN objs PIPELINED;
  FUNCTION t RETURN tabs PIPELINED;
  FUNCTION cnt(c nums) RETURN NUMBER;
  FUNCTION cnt_r(c recs) RETURN VARCHAR2;
  FUNCTION own RETURN VARCHAR2;
END;
/
CREATE PACKAGE BODY pp IS
  FUNCTION n(c NUMBER) RETURN nums PIPELINED IS BEGIN FOR i IN 1..c LOOP PIPE ROW(i * 1.5); END LOOP; END;
  FUNCTION s(v VARCHAR2) RETURN strs PIPELINED IS BEGIN PIPE ROW('a'); PIPE ROW(v); END;
  FUNCTION f(c NUMBER) RETURN few PIPELINED IS BEGIN FOR i IN 1..c LOOP PIPE ROW(i); END LOOP; END;
  FUNCTION r(c NUMBER) RETURN recs PIPELINED IS
    v rec;
  BEGIN
    FOR i IN 1..c LOOP v.a := i; v.b := 'r' || i; PIPE ROW(v); END LOOP;
    IF c > 2 THEN PIPE ROW(NULL); END IF;
  END;
  FUNCTION o RETURN objs PIPELINED IS BEGIN PIPE ROW(pp_obj(1, 'x')); PIPE ROW(NULL); END;
  FUNCTION t RETURN tabs PIPELINED IS BEGIN FOR i IN (SELECT * FROM pp_tab ORDER BY x) LOOP PIPE ROW(i); END LOOP; END;
  FUNCTION cnt(c nums) RETURN NUMBER IS BEGIN RETURN c.COUNT; END;
  FUNCTION cnt_r(c recs) RETURN VARCHAR2 IS BEGIN RETURN c.COUNT || c(1).b; END;
  FUNCTION own RETURN VARCHAR2 IS
    v nums;
  BEGIN
    v := n(3);
    RETURN v.COUNT || ' ' || v(3) || ' ' || cnt(n(4)) || ' ' || cnt_r(r(2));
  END;
END;
/
SELECT pp.n(3) AS n, pp.n(0) AS none, pp.s('b') AS s, pp.f(2) AS f, pp.r(3) AS r, pp.o() AS o, pp.t() AS t FROM dual;
SELECT pp.cnt(pp.n(5)) AS c, pp.cnt_r(pp.r(2)) AS r, CARDINALITY(pp.n(4)) AS card, pp.own() AS own FROM dual;
SELECT x, pp.n(x) AS n FROM pp_tab ORDER BY x;
SELECT x FROM pp_tab WHERE pp.cnt(pp.n(x)) = 2;
-- in FROM as before
SELECT * FROM TABLE(pp.n(2));
SELECT * FROM TABLE(pp.r(2));
SELECT * FROM TABLE(CAST(pp.n(2) AS pp_obj));

-- the constraints of the types
SELECT pp.s('long') AS s FROM dual;
SELECT pp.s(NULL) AS s FROM dual;
SELECT pp.f(3) AS f FROM dual;

-- in PL/iSQL
DECLARE
  a pp.nums := pp.n(2);
  b pp.recs;
  c pp.tabs;
  d pp.objs;
BEGIN
  RAISE NOTICE '% %', a.COUNT, a(2);
  b := pp.r(2);
  RAISE NOTICE '% %', b.COUNT, b(2).b;
  SELECT pp.r(1) INTO b FROM dual;
  RAISE NOTICE '% %', b.COUNT, b(1).b;
  c := pp.t();
  RAISE NOTICE '% %', c.COUNT, c(2).y;
  d := pp.o();
  RAISE NOTICE '% %', d.COUNT, d(1).b;
  RAISE NOTICE '%', pp.cnt(pp.n(6));
END;
/
DECLARE a pp.nums2; BEGIN a := pp.n(2); END;
/

-- functions of their own with the types
CREATE FUNCTION pp_n(c NUMBER) RETURN pp.nums PIPELINED IS BEGIN FOR i IN 1..c LOOP PIPE ROW(i); END LOOP; END;
/
CREATE FUNCTION pp_r RETURN pp.recs PIPELINED IS v pp.rec; BEGIN v.a := 7; PIPE ROW(v); PIPE ROW(NULL); END;
/
CREATE FUNCTION pp_f(c NUMBER) RETURN pp.few PIPELINED IS BEGIN FOR i IN 1..c LOOP PIPE ROW(i); END LOOP; END;
/
SELECT pp_n(2) AS n, pp_r() AS r, pp_f(2) AS f, pp.cnt(pp_n(3)) AS c FROM dual;
SELECT * FROM TABLE(pp_n(2));
SELECT * FROM TABLE(CAST(pp_n(2) AS pp_obj));
SELECT pp_f(3) AS f FROM dual;
DECLARE
  a pp.nums := pp_n(2);
  b pp.recs;
BEGIN
  SELECT pp_r() INTO b FROM dual;
  RAISE NOTICE '% % %', a.COUNT, b.COUNT, b(1).a;
  b := pp_r();
  RAISE NOTICE '% %', pp.cnt(pp_n(4)), b.COUNT;
END;
/
DROP FUNCTION pp_r, pp_f;
CREATE VIEW pp_view2 AS SELECT pp_n(2) AS n FROM dual;
SELECT * FROM pp_view2;

-- a package that is created again between two calls of a prepared statement
CREATE VIEW pp_view AS SELECT pp.n(2) AS n FROM dual;
SELECT * FROM pp_view;
SELECT pp.n($1) AS n FROM dual \parse pp_stmt
\bind_named pp_stmt 2 \g
SELECT pp.r(1) AS r FROM dual \parse pp_stmt2
\bind_named pp_stmt2 \g
CREATE OR REPLACE PACKAGE BODY pp IS
  FUNCTION n(c NUMBER) RETURN nums PIPELINED IS BEGIN PIPE ROW(c * 100); END;
  FUNCTION s(v VARCHAR2) RETURN strs PIPELINED IS BEGIN NULL; END;
  FUNCTION f(c NUMBER) RETURN few PIPELINED IS BEGIN NULL; END;
  FUNCTION r(c NUMBER) RETURN recs PIPELINED IS BEGIN NULL; END;
  FUNCTION o RETURN objs PIPELINED IS BEGIN NULL; END;
  FUNCTION t RETURN tabs PIPELINED IS BEGIN NULL; END;
  FUNCTION cnt(c nums) RETURN NUMBER IS BEGIN RETURN 0; END;
  FUNCTION cnt_r(c recs) RETURN VARCHAR2 IS BEGIN RETURN ''; END;
  FUNCTION own RETURN VARCHAR2 IS BEGIN RETURN ''; END;
END;
/
\bind_named pp_stmt 2 \g
\bind_named pp_stmt2 \g
SELECT * FROM pp_view;
-- with another element type, as a function that isn't pipelined, and without it
CREATE OR REPLACE PACKAGE pp IS TYPE nums IS TABLE OF VARCHAR2(9); FUNCTION n(c NUMBER) RETURN nums PIPELINED; END;
/
CREATE OR REPLACE PACKAGE BODY pp IS FUNCTION n(c NUMBER) RETURN nums PIPELINED IS BEGIN PIPE ROW('n' || c); END; END;
/
\bind_named pp_stmt 2 \g
\bind_named pp_stmt2 \g
SELECT * FROM pp_view;
SELECT pp.n(2) AS n FROM dual;
SELECT * FROM pp_view2;
SELECT pp_n(2) AS n FROM dual;
CREATE OR REPLACE PACKAGE pp IS TYPE nums IS TABLE OF NUMBER; FUNCTION n(c NUMBER) RETURN nums; END;
/
CREATE OR REPLACE PACKAGE BODY pp IS FUNCTION n(c NUMBER) RETURN nums IS BEGIN RETURN nums(c, c); END; END;
/
\bind_named pp_stmt 2 \g
SELECT * FROM pp_view;
SELECT * FROM pp_view2;
DROP PACKAGE pp;
\bind_named pp_stmt 2 \g
SELECT * FROM pp_view;
SELECT * FROM pp_view2;
CREATE PACKAGE pp IS TYPE nums IS TABLE OF NUMBER; FUNCTION n(c NUMBER) RETURN nums PIPELINED; END;
/
CREATE PACKAGE BODY pp IS FUNCTION n(c NUMBER) RETURN nums PIPELINED IS BEGIN PIPE ROW(c); PIPE ROW(-c); END; END;
/
SELECT * FROM pp_view;

-- functions of packages are not parallel safe
SET debug_parallel_query = on;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
EXPLAIN (COSTS OFF) SELECT x, pp.n(x) AS n FROM pp_tab;
SELECT x, pp.n(x) AS n FROM pp_tab ORDER BY x;
SELECT SUM(CARDINALITY(pp.n(x))) AS s FROM pp_tab;
RESET debug_parallel_query;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;

DROP VIEW pp_view, pp_view2;
DROP FUNCTION pp_n;
DROP PACKAGE pp;
DROP TABLE pp_tab;
DROP TYPE pp_obj;

-- PARALLEL_ENABLE has no effect
CREATE PACKAGE pk_parallel AS
  TYPE nums IS TABLE OF NUMBER;
  FUNCTION f (a NUMBER) RETURN NUMBER PARALLEL_ENABLE;
  FUNCTION g (a NUMBER) RETURN NUMBER DETERMINISTIC PARALLEL_ENABLE;
  FUNCTION p_any (c SYS_REFCURSOR) RETURN nums PIPELINED PARALLEL_ENABLE (PARTITION c BY ANY);
  FUNCTION p_value (c SYS_REFCURSOR) RETURN nums PARALLEL_ENABLE (PARTITION c BY VALUE (a)) PIPELINED;
  FUNCTION p_hash (c SYS_REFCURSOR) RETURN nums PIPELINED PARALLEL_ENABLE (PARTITION c BY HASH (a, b) CLUSTER c BY (a));
  FUNCTION p_range (c SYS_REFCURSOR) RETURN nums PIPELINED PARALLEL_ENABLE (PARTITION "C" BY RANGE (a) ORDER c BY (a, "B"));
  parallel_enable NUMBER := 7;	-- still a name
END;
/
CREATE PACKAGE BODY pk_parallel AS
  FUNCTION f (a NUMBER) RETURN NUMBER PARALLEL_ENABLE IS BEGIN RETURN a + 1; END;
  FUNCTION g (a NUMBER) RETURN NUMBER DETERMINISTIC IS BEGIN RETURN a + parallel_enable; END;
  FUNCTION p_any (c SYS_REFCURSOR) RETURN nums PIPELINED PARALLEL_ENABLE (PARTITION c BY ANY) IS
    n NUMBER;
  BEGIN
    LOOP FETCH c INTO n; EXIT WHEN c%NOTFOUND; PIPE ROW (n * 10); END LOOP;
    RETURN;
  END;
  FUNCTION p_value (c SYS_REFCURSOR) RETURN nums PIPELINED IS BEGIN PIPE ROW (1); RETURN; END;
  FUNCTION p_hash (c SYS_REFCURSOR) RETURN nums PARALLEL_ENABLE (PARTITION c BY HASH (a, b) CLUSTER c BY (a)) PIPELINED IS
  BEGIN PIPE ROW (2); RETURN; END;
  FUNCTION p_range (c SYS_REFCURSOR) RETURN nums PIPELINED PARALLEL_ENABLE (PARTITION c BY RANGE (a) ORDER c BY (a, b)) IS
  BEGIN PIPE ROW (3); RETURN; END;
  FUNCTION own RETURN NUMBER PARALLEL_ENABLE IS BEGIN RETURN 5; END;
END;
/
SELECT pk_parallel.f(1), pk_parallel.g(1) FROM dual;
SELECT * FROM TABLE(pk_parallel.p_any(CURSOR(SELECT level FROM dual CONNECT BY level <= 3)));
SELECT * FROM TABLE(pk_parallel.p_range(CURSOR(SELECT 1 FROM dual)));
DROP PACKAGE pk_parallel;
-- errors
CREATE PACKAGE pk_parallel AS
  FUNCTION f (a NUMBER) RETURN NUMBER PARALLEL_ENABLE PARALLEL_ENABLE;
END;
/
CREATE PACKAGE pk_parallel AS
  FUNCTION f (c SYS_REFCURSOR) RETURN NUMBER PARALLEL_ENABLE (PARTITION c BY LIST (a));
END;
/
CREATE PACKAGE pk_parallel AS
  FUNCTION f (c SYS_REFCURSOR) RETURN NUMBER PARALLEL_ENABLE (PARTITION c BY VALUE (a, b));
END;
/
CREATE PACKAGE pk_parallel AS
  FUNCTION f (c SYS_REFCURSOR) RETURN NUMBER PARALLEL_ENABLE (PARTITION c BY ANY ORDER c BY (a));
END;
/
DROP PACKAGE IF EXISTS pk_parallel;
