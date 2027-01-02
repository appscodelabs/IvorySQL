--
-- Lists after ANY, SOME and ALL, the operator ^=, and APPLY
--
CREATE TABLE al_dept (deptno NUMBER, dname VARCHAR2(10), code CHAR(4));
CREATE TABLE al_emp (empno NUMBER, ename VARCHAR2(10), sal NUMBER, deptno NUMBER, hired DATE);
INSERT INTO al_dept VALUES (10, 'Sales', 'A'), (20, 'Lab', 'B'), (30, 'Empty', 'C');
INSERT INTO al_emp VALUES (1, 'Ann', 100, 10, DATE '2026-01-01'), (2, 'Bob', 200, 10, DATE '2026-02-01'), (3, 'Cem', 300, 20, DATE '2026-03-01'), (4, 'Dan', NULL, NULL, NULL);
SELECT empno FROM al_emp WHERE sal = ANY (100, 300, 1000) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal = SOME (100, sal + 1, 200) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal > ALL (100, 150) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal >= ANY (250, empno * 100) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal <> ALL (100, 200) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal != ANY (100, 200) ORDER BY empno;
SELECT empno FROM al_emp WHERE NOT sal = ANY (100, 200) ORDER BY empno;
SELECT empno FROM al_emp WHERE ename LIKE ANY ('A%', '%b') ORDER BY empno;
SELECT empno FROM al_emp WHERE ename = ANY ('Ann', 'Bob') OR hired > ALL (DATE '2026-02-15', DATE '2026-02-01') ORDER BY empno;
-- NULLs
SELECT CASE WHEN 1 = ANY (2, NULL) THEN 'true' WHEN NOT 1 = ANY (2, NULL) THEN 'false' ELSE 'null' END AS a, CASE WHEN 1 = ANY (1, NULL) THEN 'true' END AS b,
  CASE WHEN 1 <> ALL (2, NULL) THEN 'true' WHEN NOT 1 <> ALL (2, NULL) THEN 'false' ELSE 'null' END AS c, CASE WHEN NOT 1 > ALL (2, NULL) THEN 'false' END AS d FROM dual;
-- a list with one member
SELECT empno FROM al_emp WHERE ename = ANY ('Ann') ORDER BY empno;
SELECT empno FROM al_emp WHERE sal = ANY (100) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal > ALL ('100') ORDER BY empno;
SELECT empno FROM al_emp WHERE sal = ANY (deptno * 10) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal = ANY (NULL) ORDER BY empno;
SELECT deptno FROM al_dept WHERE code = ANY ('A') OR code = ANY ('B', 'x') ORDER BY deptno;
-- rows, and subqueries
SELECT empno FROM al_emp WHERE (sal, deptno) = ANY ((100, 10), (300, 20), (1, 1)) ORDER BY empno;
SELECT empno FROM al_emp WHERE (sal, deptno) = ANY ((100, 10)) ORDER BY empno;
SELECT empno FROM al_emp WHERE (sal, deptno) <> ALL ((100, 10), (300, 20)) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal = ANY (SELECT sal FROM al_emp WHERE deptno = 10) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal > ALL ((SELECT MIN(sal) FROM al_emp), 150) ORDER BY empno;
-- arrays as before
SELECT empno FROM al_emp WHERE sal = ANY (ARRAY[100, 200]) ORDER BY empno;
SELECT empno FROM al_emp WHERE sal = ANY ('{100,300}') ORDER BY empno;
SELECT COUNT(*) FROM pg_index WHERE indrelid = 'pg_class'::regclass AND 1 = ANY (indkey);
SELECT empno FROM al_emp WHERE empno = ANY ($1) ORDER BY empno \bind '{1,2}' \g
SELECT empno FROM al_emp WHERE empno = ANY ($1, $2) ORDER BY empno \bind 1 3 \g
DECLARE
  n NUMBER;
BEGIN
  EXECUTE IMMEDIATE 'SELECT COUNT(*) FROM al_emp WHERE empno = ANY (:a, :b) OR empno = ANY (:c)' INTO n USING 1, 2, 3;
  RAISE NOTICE '%', n;
END;
/
-- errors
SELECT empno FROM al_emp WHERE sal = ANY (100, 'word');
SELECT empno FROM al_emp WHERE sal = ANY ('word');
SELECT empno FROM al_emp WHERE sal = ANY ();
SELECT empno FROM al_emp WHERE sal + ANY (1, 2) ORDER BY empno;
-- an index is used
CREATE INDEX al_i ON al_emp (empno);
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT ename FROM al_emp WHERE empno = ANY (1, 3);
EXPLAIN (COSTS OFF) SELECT ename FROM al_emp WHERE empno = ANY (1);
RESET enable_seqscan;
-- not equal
SELECT empno FROM al_emp WHERE empno ^= 1 AND empno^=2 AND empno != 3 ORDER BY empno;
SELECT 1 AS a FROM dual WHERE 1!=-1 AND 1^=-1 AND 1<>-1 AND 1!=+2 AND 1 ^= ALL (-1, 2);
SELECT empno FROM al_emp WHERE empno!=-empno AND empno!=-(-1) AND empno!=+"empno"+1 AND 3^=-to_number('3') ORDER BY empno;
SELECT 1 AS a FROM dual WHERE 1!=--1 comment
  2;
SELECT 1 AS a FROM dual WHERE 1^=/* comment */2;
SELECT 2 ^ 3 AS power FROM dual;
-- APPLY
SELECT d.dname, e.ename, e.sal FROM al_dept d CROSS APPLY (SELECT ename, sal FROM al_emp e WHERE e.deptno = d.deptno ORDER BY sal DESC FETCH FIRST 1 ROW ONLY) e ORDER BY d.deptno;
SELECT d.dname, e.ename FROM al_dept d OUTER APPLY (SELECT ename FROM al_emp e WHERE e.deptno = d.deptno) e ORDER BY d.deptno, e.ename;
SELECT d.dname, e.ename, s.total FROM al_dept d JOIN al_emp e ON e.deptno = d.deptno OUTER APPLY (SELECT SUM(x.sal) AS total FROM al_emp x WHERE x.deptno = d.deptno AND x.empno <> e.empno) s
  LEFT JOIN al_dept o ON o.deptno = s.total ORDER BY e.empno;
SELECT d.deptno, x.n FROM al_dept d CROSS APPLY (SELECT d.deptno + 1 AS n FROM dual) a CROSS APPLY (SELECT a.n * 2 AS n FROM dual) x WHERE d.deptno < 30 ORDER BY 1;
SELECT d.deptno, g FROM al_dept d CROSS APPLY generate_series(1, d.deptno / 10) g ORDER BY 1, 2;
SELECT d.deptno, j.a FROM al_dept d CROSS APPLY JSON_TABLE(JSON_ARRAY(d.deptno, d.deptno + 1), '$[*]' COLUMNS (a NUMBER PATH '$')) j ORDER BY 1, 2;
SELECT d.deptno, e.empno FROM al_dept d CROSS APPLY al_emp e WHERE d.deptno = e.deptno ORDER BY 2;
CREATE TYPE al_list AS TABLE OF NUMBER;
/
CREATE FUNCTION al_f (n NUMBER) RETURN al_list IS
BEGIN
  IF n = 30 THEN RETURN al_list(); END IF;
  RETURN al_list(n, n + 1);
END;
/
SELECT d.deptno, t.column_value AS v FROM al_dept d CROSS APPLY TABLE(al_f(d.deptno)) t ORDER BY 1, 2;
SELECT d.deptno, t.column_value AS v FROM al_dept d OUTER APPLY TABLE(al_f(d.deptno)) t ORDER BY 1, 2;
SELECT * FROM al_dept d CROSS APPLY (SELECT 1 AS a FROM dual WHERE nothing.deptno = 1) e;
-- a view shows them as joins and comparisons
CREATE VIEW al_v AS SELECT d.deptno, e.ename FROM al_dept d OUTER APPLY (SELECT ename FROM al_emp e WHERE e.deptno = d.deptno) e
  WHERE d.deptno = ANY (10, 20) AND d.deptno > ALL (1, 2) AND d.deptno ^= 5;
SELECT pg_get_viewdef('al_v'::regclass);
SELECT * FROM al_v ORDER BY 1, 2;
-- PL/iSQL
DECLARE
  apply NUMBER := 3;
BEGIN
  IF apply = ANY (1, 2, 3) AND apply ^= ALL (4, 5) AND apply!=-1 THEN
    RAISE NOTICE 'yes';
  END IF;
  FOR r IN (SELECT e.ename FROM al_dept d CROSS APPLY (SELECT ename FROM al_emp WHERE deptno = d.deptno AND empno = apply) e) LOOP
    RAISE NOTICE '%', r.ename;
  END LOOP;
END;
/
-- apply is still a name
CREATE TABLE apply (apply NUMBER);
INSERT INTO apply (apply) VALUES (1);
SELECT apply.apply, apply AS a, 2 apply FROM apply apply;
SELECT x.apply FROM dual CROSS JOIN apply x;
DROP TABLE apply;
CREATE FUNCTION apply (n NUMBER) RETURN NUMBER IS BEGIN RETURN n + 1; END;
/
SELECT apply(1) AS r FROM dual;
DROP FUNCTION apply;
-- PostgreSQL mode as before
SET ivorysql.compatible_mode = pg;
SELECT 1 WHERE 1 = ANY (1, 2);
SELECT 1 WHERE 1 = ANY (1);
SELECT 1 WHERE 1 ^= 2;
SET ivorysql.compatible_mode = oracle;
DROP VIEW al_v;
DROP FUNCTION al_f;
DROP TYPE al_list;
DROP TABLE al_emp, al_dept;
