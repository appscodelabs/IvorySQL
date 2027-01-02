--
-- Aggregate functions of aggregate functions
--
CREATE TABLE na_emp (dept VARCHAR2(10), job VARCHAR2(10), pay NUMBER, mgr NUMBER, id NUMBER);
INSERT INTO na_emp VALUES ('a', 'x', 10, NULL, 1);
INSERT INTO na_emp VALUES ('a', 'y', 20, 1, 2);
INSERT INTO na_emp VALUES ('b', 'x', 50, 1, 3);
INSERT INTO na_emp VALUES ('c', 'x', 5, 3, 4);

SELECT MAX(SUM(pay)) FROM na_emp GROUP BY dept;
-- the other functions see the groups, too
SELECT MAX(SUM(pay)), COUNT(*), MIN(COUNT(*)), MAX(dept), 1 AS one, AVG(SUM(pay)) * 3 AS a FROM na_emp GROUP BY dept;
SELECT COUNT(COUNT(*)), COUNT(DISTINCT COUNT(*)) FROM na_emp GROUP BY dept;
SELECT MAX(SUM(pay) + LENGTH(dept)), MAX(CASE WHEN dept = 'a' THEN SUM(pay) END), MAX(SUM(pay)) + MIN(SUM(pay)) * 2 AS x
  FROM na_emp GROUP BY dept;
SELECT NVL(MAX(SUM(pay)), 0) AS m, CASE WHEN MAX(SUM(pay)) > 1 THEN 'yes' END AS c FROM na_emp GROUP BY dept, job;
SELECT MAX(UPPER(job || '-') || COUNT(*)) FROM na_emp GROUP BY UPPER(job || '-');
SELECT LISTAGG(dept || SUM(pay), ',') WITHIN GROUP (ORDER BY SUM(pay) DESC) AS l FROM na_emp GROUP BY dept;
SELECT SUM(MAX(pay)) KEEP (DENSE_RANK FIRST ORDER BY COUNT(*)) AS k FROM na_emp GROUP BY dept;
SELECT MEDIAN(SUM(pay)), ROUND(STDDEV(SUM(pay)), 3) AS s FROM na_emp GROUP BY dept;
-- clauses
SELECT MAX(SUM(pay)) FROM na_emp WHERE job = 'x' GROUP BY dept HAVING SUM(pay) < 50;
SELECT MAX(SUM(pay)) FROM na_emp GROUP BY dept HAVING dept > 'b';
SELECT MAX(SUM(pay)) FROM na_emp WHERE 1 = 0 GROUP BY dept;
SELECT COUNT(SUM(pay)) FROM na_emp WHERE 1 = 0 GROUP BY dept;
SELECT MAX(SUM(pay)) AS m FROM na_emp GROUP BY dept ORDER BY MAX(SUM(pay));
SELECT MAX(SUM(pay)) AS m FROM na_emp GROUP BY dept ORDER BY m, dept DESC;
SELECT COUNT(*) FROM na_emp GROUP BY dept ORDER BY MAX(SUM(pay));
SELECT DISTINCT MAX(SUM(pay)) AS m, MIN(COUNT(*)) AS n FROM na_emp GROUP BY dept ORDER BY 2, 1;
SELECT MAX(SUM(pay)) FROM na_emp GROUP BY dept FETCH FIRST 1 ROW ONLY;
SELECT MAX(SUM(pay)) FROM na_emp GROUP BY dept OFFSET 1 ROW;
SELECT MAX(SUM(pay)), SUM(SUM(pay)) FROM na_emp GROUP BY ROLLUP(dept);
SELECT SUM(GROUPING(dept)) AS g, MAX(SUM(pay)) AS m FROM na_emp GROUP BY CUBE(dept, job);
SELECT MAX(SUM(pay)) FROM na_emp GROUP BY ();
SELECT MAX(SUM(e.pay * m.pay)) FROM na_emp e JOIN na_emp m ON e.mgr = m.id GROUP BY m.id;
SELECT MAX(COUNT(*)) FROM na_emp START WITH mgr IS NULL CONNECT BY PRIOR id = mgr GROUP BY LEVEL;
SELECT MAX(SUM(pay)) FROM na_emp WHERE ROWNUM <= 2 GROUP BY dept;
-- a window function over the groups is something else
SELECT dept, MAX(SUM(pay)) OVER () AS m FROM na_emp GROUP BY dept ORDER BY dept;
SELECT MAX(SUM(pay)) AS m, SUM(MAX(SUM(pay))) OVER () AS w FROM na_emp GROUP BY dept;
-- subqueries, WITH and outer references
SELECT d.dept, (SELECT MAX(SUM(pay) + LENGTH(d.dept)) FROM na_emp e WHERE e.dept >= d.dept GROUP BY e.dept) AS m
  FROM (SELECT DISTINCT dept FROM na_emp) d ORDER BY 1;
WITH w AS (SELECT * FROM na_emp WHERE pay > 5), v AS (SELECT 100 AS n FROM dual)
  SELECT MAX(SUM(pay) + (SELECT n FROM v)) AS a, (SELECT COUNT(*) FROM w) AS b FROM w
  WHERE EXISTS (SELECT 1 FROM v, w x WHERE x.id = w.id) GROUP BY dept HAVING SUM(pay) < (SELECT n FROM v);
SELECT MAX((SELECT MAX(SUM(x.pay)) FROM na_emp x GROUP BY x.dept)) AS m FROM na_emp;
SELECT MAX((SELECT SUM(e.pay) + n FROM (SELECT 1 AS n FROM dual))) AS m FROM na_emp e GROUP BY dept;
SELECT (SELECT MAX(SUM(e.pay) + n) FROM (SELECT 1 AS n FROM dual) x) AS m FROM na_emp e GROUP BY dept;
SELECT (SELECT MAX(SUM(e.pay)) FROM dual) AS m, (SELECT COUNT(e.dept) + n FROM (SELECT 1 AS n FROM dual)) AS c FROM na_emp e GROUP BY dept;
SELECT dept FROM na_emp GROUP BY dept HAVING SUM(pay) = (SELECT MAX(SUM(pay)) FROM na_emp GROUP BY dept);
SELECT MAX(SUM(pay)) AS m FROM na_emp GROUP BY dept UNION ALL SELECT MIN(COUNT(*)) FROM na_emp GROUP BY job ORDER BY 1;
CREATE TABLE na_t AS SELECT MAX(SUM(pay)) AS m, COUNT(*) AS n, MAX(LENGTH(dept)) AS l FROM na_emp GROUP BY dept ORDER BY 1;
SELECT t.*, pg_typeof(n) AS tn, pg_typeof(l) AS tl FROM na_t t;
DROP TABLE na_t;
EXPLAIN (COSTS OFF, VERBOSE) SELECT MAX(SUM(pay)), COUNT(*) FROM na_emp WHERE job = 'x' GROUP BY dept;
-- a view shows the query that it stands for
CREATE VIEW na_v AS SELECT MAX(SUM(pay)) AS m, COUNT(*) AS n FROM na_emp GROUP BY dept;
SELECT pg_get_viewdef('na_v'::regclass);
SELECT * FROM na_v;
DROP VIEW na_v;
DECLARE
  m NUMBER;
  low NUMBER := 10;
BEGIN
  SELECT MAX(SUM(pay)) INTO m FROM na_emp WHERE pay > low GROUP BY dept;
  RAISE NOTICE '%', m;
  EXECUTE IMMEDIATE 'SELECT MAX(SUM(pay) + :1) FROM na_emp GROUP BY dept HAVING COUNT(*) >= :2' INTO m USING low, 2;
  RAISE NOTICE '%', m;
  FOR r IN (SELECT MIN(SUM(pay) + low) AS x FROM na_emp GROUP BY dept) LOOP RAISE NOTICE '%', r.x; END LOOP;
END;
/
-- errors
SELECT MAX(SUM(pay)) FROM na_emp;
SELECT dept, MAX(SUM(pay)) FROM na_emp GROUP BY dept;
SELECT MAX(SUM(pay)), SUM(pay) FROM na_emp GROUP BY dept;
SELECT MAX(SUM(pay) + id) FROM na_emp GROUP BY dept;
SELECT MAX(SUM(pay)) FROM na_emp GROUP BY dept ORDER BY id;
SELECT ROWNUM, MAX(SUM(pay)) FROM na_emp GROUP BY dept;
SELECT GROUPING(dept), MAX(SUM(pay)) FROM na_emp GROUP BY dept;
SELECT MAX(SUM(AVG(pay))) FROM na_emp GROUP BY dept;
SELECT COUNT(*) FROM na_emp GROUP BY dept HAVING MAX(SUM(pay)) > 1;
SELECT COUNT(*) FROM na_emp WHERE MAX(SUM(pay)) > 1 GROUP BY dept;
SELECT COUNT(*) FROM na_emp GROUP BY MAX(SUM(pay));
-- PostgreSQL mode
SET ivorysql.compatible_mode = pg;
SELECT max(sum(pay)) FROM na_emp GROUP BY dept;
SET ivorysql.compatible_mode = oracle;

DROP TABLE na_emp;
