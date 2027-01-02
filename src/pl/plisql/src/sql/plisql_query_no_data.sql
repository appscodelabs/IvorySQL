--
-- A function that a query calls and that ends with NO_DATA_FOUND returns NULL
--
CREATE TABLE qn_tab (id NUMBER, name VARCHAR2(20));
INSERT INTO qn_tab VALUES (1, 'one'), (2, 'two');
CREATE TABLE qn_ask (id NUMBER);
INSERT INTO qn_ask VALUES (1), (2), (3);
CREATE FUNCTION qn_name (i NUMBER) RETURN VARCHAR2 IS
  n VARCHAR2(20);
BEGIN
  SELECT name INTO n FROM qn_tab WHERE id = i;
  RETURN n;
END;
/
SELECT id, qn_name(id) AS name FROM qn_ask ORDER BY id;
SELECT id FROM qn_ask WHERE qn_name(id) IS NULL;
SELECT id FROM qn_ask WHERE NVL(qn_name(id), 'none') <> 'two' ORDER BY id;
SELECT COUNT(qn_name(id)) AS c, MAX(qn_name(id)) AS m FROM qn_ask;
SELECT (SELECT qn_name(3) FROM dual) AS a, CASE WHEN qn_name(3) = 'x' THEN 1 ELSE 2 END AS b FROM dual;
-- all ways to raise it
CREATE PROCEDURE qn_raise IS BEGIN RAISE NO_DATA_FOUND; END;
/
CREATE FUNCTION qn_how (how VARCHAR2) RETURN NUMBER IS
  TYPE numbers IS TABLE OF NUMBER INDEX BY PLS_INTEGER;
  own EXCEPTION;
  PRAGMA EXCEPTION_INIT(own, 100);
  l numbers;
  s VARCHAR2(20);
  n NUMBER := 5;
BEGIN
  CASE how
    WHEN 'raise' THEN RAISE NO_DATA_FOUND;
    WHEN 'own' THEN RAISE own;
    WHEN 'element' THEN n := l(7);
    WHEN 'dynamic' THEN EXECUTE IMMEDIATE 'SELECT 1 FROM dual WHERE 1 = 2' INTO n;
    WHEN 'procedure' THEN qn_raise;
    WHEN 'function' THEN s := qn_name(7);
    WHEN 'query' THEN SELECT qn_name(7) INTO s FROM dual; n := 6;
    WHEN 'handler' THEN BEGIN n := 1 / 0; EXCEPTION WHEN OTHERS THEN RAISE NO_DATA_FOUND; END;
    WHEN 'handled' THEN BEGIN qn_raise; EXCEPTION WHEN NO_DATA_FOUND THEN n := 7; END;
    WHEN 'many' THEN SELECT id INTO n FROM qn_tab;
    WHEN 'zero' THEN n := 1 / 0;
    WHEN 'application' THEN RAISE_APPLICATION_ERROR(-20001, 'mine');
    WHEN 'no return' THEN n := 1;
    ELSE NULL;
  END CASE;
  IF how <> 'no return' THEN RETURN n; END IF;
END;
/
SELECT qn_how('none') AS none, qn_how('raise') AS raise, qn_how('own') AS own, qn_how('element') AS element, qn_how('dynamic') AS dynamic,
  qn_how('procedure') AS procedure, qn_how('function') AS function, qn_how('query') AS query, qn_how('handler') AS handler, qn_how('handled') AS handled FROM dual;
SELECT qn_how('many') FROM dual;
SELECT qn_how('zero') FROM dual;
SELECT qn_how('application') FROM dual;
SELECT qn_how('no return') FROM dual;
-- PL/iSQL gets the exception, except from its queries
DECLARE
  s VARCHAR2(20);
  n NUMBER;
BEGIN
  SELECT qn_name(3) INTO s FROM dual;
  RAISE NOTICE 'query: %', NVL(s, 'null');
  FOR r IN (SELECT id, qn_name(id) AS name FROM qn_ask ORDER BY id) LOOP
    RAISE NOTICE 'loop: % %', r.id, NVL(r.name, 'null');
  END LOOP;
  EXECUTE IMMEDIATE 'SELECT qn_name(:i) FROM dual' INTO s USING 3;
  RAISE NOTICE 'dynamic: %', NVL(s, 'null');
  BEGIN s := qn_name(3); EXCEPTION WHEN NO_DATA_FOUND THEN RAISE NOTICE 'assignment: %', SQLCODE; END;
  BEGIN IF qn_name(3) IS NULL THEN NULL; END IF; EXCEPTION WHEN NO_DATA_FOUND THEN RAISE NOTICE 'condition: %', SQLCODE; END;
  BEGIN s := UPPER(qn_name(3)) || 'x'; EXCEPTION WHEN NO_DATA_FOUND THEN RAISE NOTICE 'expression: %', SQLCODE; END;
  BEGIN EXECUTE IMMEDIATE 'BEGIN :s := qn_name(3); END;' USING OUT s; EXCEPTION WHEN NO_DATA_FOUND THEN RAISE NOTICE 'block: %', SQLCODE; END;
  BEGIN qn_raise; EXCEPTION WHEN NO_DATA_FOUND THEN RAISE NOTICE 'procedure: %', SQLCODE; END;
  s := qn_name(4);
END;
/
CALL qn_raise();
-- other statements
CREATE TABLE qn_new (id NUMBER, name VARCHAR2(20) DEFAULT 'default');
INSERT INTO qn_new VALUES (1, qn_name(1));
INSERT INTO qn_new VALUES (3, qn_name(3));
INSERT INTO qn_new SELECT id + 10, qn_name(id) FROM qn_ask;
UPDATE qn_new SET name = qn_name(5) WHERE id = 11;
DELETE FROM qn_new WHERE qn_name(id) = 'one';
SELECT * FROM qn_new ORDER BY id;
MERGE INTO qn_new n USING qn_ask a ON (n.id = a.id) WHEN MATCHED THEN UPDATE SET name = NVL(qn_name(9), 'merged') WHEN NOT MATCHED THEN INSERT VALUES (a.id, qn_name(a.id));
SELECT * FROM qn_new ORDER BY id;
-- what the function has done before the exception stays, like what a handler sees
CREATE TABLE qn_log (line VARCHAR2(20));
CREATE FUNCTION qn_writes (i NUMBER) RETURN NUMBER IS
  n NUMBER;
BEGIN
  INSERT INTO qn_log VALUES ('call ' || i);
  SELECT id INTO n FROM qn_tab WHERE id = i;
  RETURN n;
END;
/
INSERT INTO qn_new VALUES (qn_writes(3), 'log');
SELECT * FROM qn_log;
SELECT id, name FROM qn_new WHERE id IS NULL;
-- an autonomous one
CREATE FUNCTION qn_auto (i NUMBER, c NUMBER) RETURN NUMBER IS
  PRAGMA AUTONOMOUS_TRANSACTION;
  n NUMBER;
BEGIN
  INSERT INTO qn_log VALUES ('auto ' || i);
  IF c = 1 THEN COMMIT; END IF;
  SELECT id INTO n FROM qn_tab WHERE id = i;
  COMMIT;
  RETURN n;
END;
/
SELECT qn_auto(1, 0) AS a, qn_auto(3, 1) AS b, qn_auto(4, 0) AS c FROM dual;
SELECT * FROM qn_log ORDER BY line;
-- other results, and functions of packages, nested ones and those of WITH
CREATE TYPE qn_obj AS OBJECT (a NUMBER, b NUMBER);
/
CREATE TYPE qn_list AS TABLE OF NUMBER;
/
CREATE PACKAGE qn_pkg IS
  FUNCTION f (i NUMBER) RETURN VARCHAR2;
  FUNCTION outer_f (i NUMBER) RETURN VARCHAR2;
  FUNCTION b (i NUMBER) RETURN BOOLEAN;
  FUNCTION o RETURN qn_obj;
  FUNCTION l RETURN qn_list;
  FUNCTION c RETURN CLOB;
END;
/
CREATE PACKAGE BODY qn_pkg IS
  FUNCTION f (i NUMBER) RETURN VARCHAR2 IS n VARCHAR2(20); BEGIN SELECT name INTO n FROM qn_tab WHERE id = i; RETURN n; END;
  FUNCTION outer_f (i NUMBER) RETURN VARCHAR2 IS
    FUNCTION inner_f RETURN VARCHAR2 IS BEGIN RETURN f(i); END;
  BEGIN
    RETURN inner_f();
  EXCEPTION WHEN NO_DATA_FOUND THEN RETURN 'handled';
  END;
  FUNCTION b (i NUMBER) RETURN BOOLEAN IS BEGIN RETURN f(i) = 'one'; END;
  FUNCTION o RETURN qn_obj IS BEGIN RAISE NO_DATA_FOUND; END;
  FUNCTION l RETURN qn_list IS BEGIN RAISE NO_DATA_FOUND; END;
  FUNCTION c RETURN CLOB IS BEGIN RAISE NO_DATA_FOUND; END;
END;
/
SELECT id, qn_pkg.f(id) AS f, qn_pkg.outer_f(id) AS o FROM qn_ask ORDER BY id;
SELECT id FROM qn_ask WHERE qn_pkg.b(id);
SELECT qn_pkg.o() IS NULL AS o, qn_pkg.l() IS NULL AS l, qn_pkg.c() IS NULL AS c FROM dual;
WITH FUNCTION w (i NUMBER) RETURN VARCHAR2 IS BEGIN RETURN qn_pkg.f(i); END;
SELECT id, w(id) AS w FROM qn_ask ORDER BY id;
/
-- OUT parameters, for PL/iSQL only
CREATE FUNCTION qn_out (i NUMBER, o OUT NUMBER) RETURN NUMBER IS BEGIN o := 1; RAISE NO_DATA_FOUND; END;
/
DECLARE
  o NUMBER;
  n NUMBER;
BEGIN
  n := qn_out(1, o);
EXCEPTION WHEN NO_DATA_FOUND THEN
  RAISE NOTICE 'out: %', SQLCODE;
END;
/
-- a trigger isn't a function that a query calls
CREATE TRIGGER qn_trigger BEFORE INSERT ON qn_ask FOR EACH ROW BEGIN qn_raise; END;
/
INSERT INTO qn_ask VALUES (4);
DROP TRIGGER qn_trigger ON qn_ask;
-- DETERMINISTIC, in an index
CREATE FUNCTION qn_det (i NUMBER) RETURN NUMBER DETERMINISTIC IS BEGIN IF i = 3 THEN RAISE NO_DATA_FOUND; END IF; RETURN i; END;
/
CREATE INDEX qn_i ON qn_ask (qn_det(id));
SET enable_seqscan = off;
SELECT id FROM qn_ask WHERE qn_det(id) IS NULL;
SELECT id FROM qn_ask WHERE qn_det(id) = 2;
RESET enable_seqscan;
-- with constants, it is called when the query is planned
SELECT qn_det(3) AS a, qn_det(2) AS b FROM dual;
DECLARE
  n NUMBER := 9;
  CURSOR c IS SELECT qn_det(3) AS a FROM dual;
BEGIN
  SELECT qn_det(3) INTO n FROM dual;
  RAISE NOTICE 'query: %', NVL(n, -1);
  FOR r IN (SELECT qn_det(3) AS a FROM dual) LOOP RAISE NOTICE 'loop: %', NVL(r.a, -1); END LOOP;
  FOR r IN c LOOP RAISE NOTICE 'cursor: %', NVL(r.a, -1); END LOOP;
  n := 9;
  OPEN c;
  FETCH c INTO n;
  CLOSE c;
  RAISE NOTICE 'fetch: %', NVL(n, -1);
  EXECUTE IMMEDIATE 'SELECT qn_det(3) FROM dual' INTO n;
  RAISE NOTICE 'dynamic: %', NVL(n, -1);
  UPDATE qn_ask SET id = 30 WHERE qn_det(3) IS NULL AND id = 3;
  RAISE NOTICE 'update: %', SQL%ROWCOUNT;
  ROLLBACK;
  n := qn_det(3);
END;
/
SELECT id FROM qn_ask ORDER BY id;
-- in FROM, as client programs call functions, it is an error
SELECT * FROM qn_name(3);
SELECT * FROM qn_name(2) AS result;
-- a message tells which functions these are
SET client_min_messages = debug1;
SELECT qn_name(3) FROM dual;
RESET client_min_messages;
-- many calls, and a transaction
BEGIN;
SELECT COUNT(*) AS n, COUNT(qn_name(level)) AS found FROM dual CONNECT BY level <= 1000;
SAVEPOINT s;
SELECT qn_how('zero') FROM dual;
ROLLBACK TO s;
SELECT qn_name(3) AS n FROM dual;
COMMIT;
-- the functions of PL/pgSQL are as in PostgreSQL
CREATE FUNCTION qn_pg () RETURNS integer LANGUAGE plpgsql AS $$ BEGIN RAISE no_data_found; END $$;
/
SELECT qn_pg();
DROP FUNCTION qn_pg();
DROP FUNCTION qn_out(NUMBER, NUMBER);
DROP PACKAGE qn_pkg;
DROP TABLE qn_ask, qn_new, qn_log;
DROP FUNCTION qn_det, qn_auto, qn_writes, qn_how, qn_name;
DROP PROCEDURE qn_raise;
DROP TABLE qn_tab;
DROP TYPE qn_list, qn_obj;
-- in parallel workers, too
CREATE TABLE nd_many (id NUMBER, k NUMBER);
INSERT INTO nd_many SELECT LEVEL, MOD(LEVEL, 4) FROM dual CONNECT BY LEVEL <= 2000;
CREATE TABLE nd_names (k NUMBER, name VARCHAR2(10));
INSERT INTO nd_names VALUES (0, 'zero'), (1, 'one'), (2, 'two');
CREATE FUNCTION nd_name(p NUMBER) RETURN VARCHAR2 PARALLEL_ENABLE IS
  v VARCHAR2(10);
BEGIN
  SELECT name INTO v FROM nd_names WHERE k = p;
  RETURN v;
END;
/
CREATE FUNCTION nd_ratio(p NUMBER) RETURN NUMBER PARALLEL_ENABLE IS
BEGIN
  RETURN 1 / p;
END;
/
SET debug_parallel_query = on;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
EXPLAIN (COSTS OFF) SELECT k, COUNT(nd_name(k)) FROM nd_many GROUP BY k;
SELECT k, COUNT(*) AS n, COUNT(nd_name(k)) AS names FROM nd_many GROUP BY k ORDER BY k;
-- also if the transaction has changes and a savepoint
BEGIN;
INSERT INTO nd_many VALUES (-1, 3);
SAVEPOINT a;
INSERT INTO nd_many VALUES (-2, 3);
SELECT COUNT(*) AS n FROM nd_many WHERE nd_name(k) IS NULL;
ROLLBACK;
-- other errors arrive
SELECT COUNT(*) FROM nd_many WHERE nd_ratio(k) > 0;
RESET debug_parallel_query;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
DROP FUNCTION nd_name(NUMBER);
DROP FUNCTION nd_ratio(NUMBER);
DROP TABLE nd_many, nd_names;
