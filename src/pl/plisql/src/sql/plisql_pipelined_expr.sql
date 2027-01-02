--
-- Pipelined functions in expressions, where their rows are a collection
--
CREATE TYPE px_num AS TABLE OF NUMBER;
/
CREATE TYPE px_few AS VARRAY(3) OF VARCHAR2(4) NOT NULL;
/
CREATE TYPE px_obj AS OBJECT(id NUMBER, name VARCHAR2(10));
/
CREATE TYPE px_objs AS TABLE OF px_obj;
/
CREATE TYPE px_lob AS TABLE OF CLOB;
/
CREATE TABLE px_tab(a NUMBER, b VARCHAR2(10));
INSERT INTO px_tab VALUES (1, 'x'), (2, 'y'), (3, 'z');
CREATE FUNCTION px_sq(n NUMBER) RETURN px_num PIPELINED IS
BEGIN
  FOR i IN 1..n LOOP
    PIPE ROW(i * i);
  END LOOP;
  RETURN;
END;
/
CREATE FUNCTION px_sum(l px_num) RETURN NUMBER IS
  t NUMBER := 0;
BEGIN
  IF l IS NULL THEN RETURN -1; END IF;
  FOR i IN 1..l.COUNT LOOP t := t + l(i); END LOOP;
  RETURN t;
END;
/

-- in the select list, as an argument and in conditions
SELECT px_sq(3) FROM dual;
SELECT a, px_sq(a) AS sq, px_sum(px_sq(a)) AS s, CARDINALITY(px_sq(a)) AS c FROM px_tab ORDER BY a;
SELECT a FROM px_tab WHERE px_sum(px_sq(a)) < 10 AND a MEMBER OF px_sq(a) ORDER BY a;
SELECT a FROM px_tab ORDER BY px_sum(px_sq(a)) DESC;
SELECT CASE WHEN a = 2 THEN px_sq(2) END AS c, (SELECT px_sq(1) FROM dual) AS s FROM px_tab ORDER BY a;
SELECT px_sq(2) MULTISET UNION px_sq(1) AS u FROM dual;
SELECT CAST(px_sq(2) AS px_num) AS c FROM dual;
-- no rows are an empty collection and not NULL
SELECT px_sq(0) AS e, px_sq(0) IS NULL AS n, px_sq(0) IS EMPTY AS x, px_sum(px_sq(0)) AS s FROM dual;
-- rows in FROM, and a collection in an argument there
SELECT * FROM TABLE(px_sq(px_sum(px_sq(2)))) WHERE ROWNUM < 3;
SELECT t.a, s.column_value AS c FROM px_tab t, TABLE(px_sq(CARDINALITY(px_sq(t.a)))) s WHERE t.a < 3 ORDER BY 1, 2;
SELECT * FROM TABLE(CAST(px_sq(2) AS px_num));
SELECT * FROM TABLE(px_sq(2) MULTISET UNION px_sq(1));
-- a cursor as the argument
CREATE FUNCTION px_cur(c SYS_REFCURSOR) RETURN px_objs PIPELINED IS
  a NUMBER; b VARCHAR2(10);
BEGIN
  LOOP
    FETCH c INTO a, b;
    EXIT WHEN c%NOTFOUND;
    PIPE ROW(px_obj(a, UPPER(b)));
  END LOOP;
  CLOSE c;
END;
/
SELECT * FROM TABLE(px_cur(CURSOR(SELECT a, b FROM px_tab ORDER BY a))) WHERE id > 1;
SELECT px_cur(CURSOR(SELECT a, b FROM px_tab ORDER BY a)) AS o FROM dual;

-- DML and a view
CREATE TABLE px_res(l px_num);
INSERT INTO px_res VALUES (px_sq(2));
INSERT INTO px_res SELECT px_sq(a) FROM px_tab WHERE a = 1;
UPDATE px_res SET l = px_sq(3) WHERE CARDINALITY(l) = 1;
SELECT CARDINALITY(l) AS c, l FROM px_res ORDER BY 1;
CREATE VIEW px_view AS SELECT t.a, px_sq(t.a) AS l, px_sum(px_sq(t.a)) AS s, r.column_value AS c
  FROM px_tab t, TABLE(px_sq(px_sum(px_sq(t.a)))) r WHERE ROWNUM <= 2;
SELECT * FROM px_view;
SELECT pg_get_viewdef('px_view') AS def FROM dual;

-- PL/iSQL; Oracle only allows this in SQL
DECLARE
  l px_num := px_sq(2);
  n NUMBER;
BEGIN
  RAISE INFO '% %', l.COUNT, l(2);
  l := px_sq(3);
  n := px_sum(px_sq(4));
  RAISE INFO '% %', l.COUNT, n;
  SELECT px_sq(a) INTO l FROM px_tab WHERE a = 2;
  RAISE INFO '%', l.COUNT;
END;
/

-- other element types, and their constraints
CREATE FUNCTION px_rec RETURN px_objs PIPELINED IS
  r px_tab%ROWTYPE;
  o px_obj := px_obj(7, 'obj');
BEGIN
  PIPE ROW(o);
  PIPE ROW(NULL);
  o.id := 8;
  PIPE ROW(o);
END;
/
SELECT px_rec AS o FROM dual;
SELECT o.name FROM TABLE(px_rec) o WHERE o.id = 8;
CREATE FUNCTION px_lobs RETURN px_lob PIPELINED IS
BEGIN PIPE ROW('abc'); PIPE ROW(RPAD('x', 5000, 'y')); END;
/
SELECT LENGTH(column_value) AS l FROM TABLE(px_lobs);
SELECT CARDINALITY(px_lobs) AS c FROM dual;
CREATE FUNCTION px_str(s VARCHAR2, n NUMBER) RETURN px_few PIPELINED IS
BEGIN FOR i IN 1..n LOOP PIPE ROW(s); END LOOP; END;
/
SELECT px_str('abcd', 3) AS s FROM dual;
SELECT px_str('abcde', 1) AS s FROM dual;
SELECT px_str(NULL, 1) AS s FROM dual;
SELECT px_str('a', 4) AS s FROM dual;

-- functions that end early
CREATE FUNCTION px_end(how VARCHAR2) RETURN px_num PIPELINED IS
  n NUMBER;
BEGIN
  PIPE ROW(1);
  PIPE ROW(2);
  IF how = 'no data' THEN
    SELECT a INTO n FROM px_tab WHERE a < 0;
  ELSIF how = 'needed' THEN
    RAISE NO_DATA_NEEDED;
  ELSIF how = 'zero' THEN
    n := 1 / 0;
  ELSIF how = 'handled' THEN
    BEGIN n := 1 / 0; EXCEPTION WHEN ZERO_DIVIDE THEN PIPE ROW(-1); END;
  END IF;
  PIPE ROW(3);
END;
/
SELECT px_end('handled') AS e FROM dual;
SELECT px_end('zero') AS e FROM dual;
SELECT px_end('no data') AS e FROM dual;
SELECT px_end('needed') AS e FROM dual;

-- packages
CREATE PACKAGE px_pkg IS
  TYPE own IS TABLE OF NUMBER;
  FUNCTION f(n NUMBER) RETURN px_num PIPELINED;
  FUNCTION g(n NUMBER) RETURN own PIPELINED;
  FUNCTION total(n NUMBER) RETURN NUMBER;
END;
/
CREATE PACKAGE BODY px_pkg IS
  FUNCTION f(n NUMBER) RETURN px_num PIPELINED IS
  BEGIN FOR i IN 1..n LOOP PIPE ROW(i); END LOOP; END;
  FUNCTION g(n NUMBER) RETURN own PIPELINED IS BEGIN PIPE ROW(n); END;
  FUNCTION total(n NUMBER) RETURN NUMBER IS
    t NUMBER;
  BEGIN
    SELECT px_sum(f(n)) INTO t FROM dual;
    RETURN t;
  END;
END;
/
SELECT px_pkg.f(3) AS f, px_sum(px_pkg.f(4)) AS s, px_pkg.total(5) AS t FROM dual;
SELECT * FROM TABLE(px_pkg.f(CARDINALITY(px_pkg.f(2))));
SELECT * FROM TABLE(CAST(px_pkg.f(2) AS px_num));
CREATE VIEW px_view2 AS SELECT px_pkg.f(2) AS f, r.column_value AS c FROM TABLE(px_pkg.f(2)) r;
SELECT * FROM px_view2;
-- SQL takes a type of a package as an array
SELECT px_pkg.g(1) AS g FROM dual;
SELECT * FROM TABLE(px_pkg.g(1));
SELECT * FROM TABLE(CAST(px_pkg.g(1) AS px_num));

DROP VIEW px_view, px_view2;
DROP PACKAGE px_pkg;
DROP FUNCTION px_sq, px_sum, px_cur, px_rec, px_lobs, px_str, px_end;
DROP TABLE px_tab, px_res;
DROP TYPE px_objs, px_obj, px_few, px_lob, px_num;
