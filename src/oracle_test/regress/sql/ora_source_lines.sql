--
-- The numbers of lines in error messages, FORMAT_ERROR_BACKTRACE and USER_SOURCE
--
CREATE TABLE sl_t (a NUMBER);
INSERT INTO sl_t VALUES (1);
-- a function, procedure or package begins with the line that has this word
CREATE PROCEDURE sl_p1 IS
  v NUMBER;
BEGIN
  v := 1 / 0;
END;
/
CREATE OR REPLACE
  /* a
     comment */
PROCEDURE

  sl_p2
  (p NUMBER DEFAULT 0, q VARCHAR2 DEFAULT 'x')
-- another one
AS

  -- and one of the body
  v NUMBER;
BEGIN

  v := 1 / p;
END;
/
CREATE FUNCTION sl_f1 RETURN NUMBER IS BEGIN RETURN 1 / 0; END;
/
CREATE FUNCTION sl_f2
RETURN NUMBER
DETERMINISTIC
AUTHID CURRENT_USER
IS
BEGIN
  RETURN 1 / 0;
END;
/
CREATE PROCEDURE sl_p3 IS
  PROCEDURE inner_p IS
  BEGIN
    RAISE no_data_found;
  END;
BEGIN

  inner_p;
END;
/
CREATE PACKAGE
  sl_k
IS
  PROCEDURE p;
END;
/
CREATE OR REPLACE PACKAGE BODY

  sl_k IS
  PROCEDURE p IS
  BEGIN
    sl_p2;
  END;
END;
/
CREATE PACKAGE sl_i IS PROCEDURE p; END;
/
CREATE PACKAGE BODY sl_i IS
  v NUMBER;
  PROCEDURE p IS BEGIN NULL; END;
BEGIN
  v := 1 / 0;
END;
/
CREATE TYPE sl_o AS OBJECT (a NUMBER, MEMBER FUNCTION f RETURN NUMBER);
/
CREATE TYPE BODY sl_o AS
  MEMBER FUNCTION f RETURN NUMBER IS
  BEGIN
    RETURN 1 / 0;
  END;
END;
/
-- a trigger begins with its body
CREATE TRIGGER sl_t1
  BEFORE INSERT ON sl_t
  FOR EACH ROW
DECLARE
  v NUMBER;
BEGIN
  v := 1 / 0;
END;
/
CREATE TRIGGER sl_t2 BEFORE UPDATE ON sl_t
  FOR EACH ROW
  -- a comment
BEGIN
  NULL;

  RAISE no_data_found;
END;
/
CREATE TRIGGER sl_t3 FOR DELETE ON sl_t
COMPOUND TRIGGER
  n NUMBER := 0;
  BEFORE EACH ROW IS
  BEGIN
    n := 1 / n;
  END BEFORE EACH ROW;
END;
/
-- the line of each error, and what is there
CREATE PROCEDURE sl_show(tag VARCHAR2) IS
  b VARCHAR2(4000) := DBMS_UTILITY.FORMAT_ERROR_BACKTRACE;
  first VARCHAR2(200) := SUBSTR(b, 1, INSTR(b, CHR(10)) - 1);
  n VARCHAR2(100) := REGEXP_SUBSTR(b, '"public\.(\w+)', 1, 1, NULL, 1);
  l NUMBER := TO_NUMBER(REGEXP_SUBSTR(b, 'line (\d+)', 1, 1, NULL, 1));
  s VARCHAR2(4000);
BEGIN
  SELECT MAX(text) INTO s FROM user_source
  WHERE UPPER(name) = UPPER(n) AND line = l AND type NOT IN ('PACKAGE', 'TYPE', 'TRIGGER');
  RAISE NOTICE '%: %: %', tag, first, TRIM(RTRIM(s, CHR(10)));
END;
/
DECLARE
  n NUMBER;
  o sl_o := sl_o(1);
BEGIN
  BEGIN sl_p1; EXCEPTION WHEN OTHERS THEN sl_show('sl_p1'); END;
  BEGIN sl_p2; EXCEPTION WHEN OTHERS THEN sl_show('sl_p2'); END;
  BEGIN n := sl_f1; EXCEPTION WHEN OTHERS THEN sl_show('sl_f1'); END;
  BEGIN n := sl_f2; EXCEPTION WHEN OTHERS THEN sl_show('sl_f2'); END;
  BEGIN sl_p3; EXCEPTION WHEN OTHERS THEN sl_show('sl_p3'); END;
  BEGIN sl_k.p; EXCEPTION WHEN OTHERS THEN sl_show('sl_k.p'); RAISE NOTICE '%', DBMS_UTILITY.FORMAT_ERROR_BACKTRACE; END;
  BEGIN sl_i.p; EXCEPTION WHEN OTHERS THEN sl_show('sl_i'); END;
  BEGIN n := o.f(); EXCEPTION WHEN OTHERS THEN sl_show('sl_o.f'); END;
  BEGIN INSERT INTO sl_t VALUES (1); EXCEPTION WHEN OTHERS THEN sl_show('sl_t1'); END;
  BEGIN UPDATE sl_t SET a = 2; EXCEPTION WHEN OTHERS THEN sl_show('sl_t2'); END;
  BEGIN DELETE FROM sl_t; EXCEPTION WHEN OTHERS THEN sl_show('sl_t3'); END;
  -- all lines of an anonymous block count
  BEGIN
    EXECUTE IMMEDIATE '

      BEGIN
        RAISE no_data_found;
      END;';
  EXCEPTION WHEN OTHERS THEN sl_show('block');
  END;
END;
/
-- the errors of the compiler
CREATE OR REPLACE PROCEDURE
  sl_bad
IS
  v NUMBER;
BEGIN

  v := 1 +;
END;
/
CREATE TRIGGER sl_bad BEFORE INSERT ON sl_t
  FOR EACH ROW
DECLARE

  v NUMBER;
BEGIN

  v := w;
END;
/
DECLARE

  v NUMBER;

BEGIN
  nothing := 1;
END;
/
DECLARE
  v NUMBER;
BEGIN

  SELECT 1 INTO v FROM sl_nothing;
END;
/
-- what is stored
SELECT type, line, RTRIM(text, CHR(10)) AS text FROM user_source
WHERE UPPER(name) LIKE 'SL\_%' ESCAPE '\' AND UPPER(name) <> 'SL_SHOW' ORDER BY name, type, line;
SELECT pg_get_functiondef('sl_p1'::regproc) FROM dual;
SELECT pg_get_functiondef('sl_p2'::regproc) FROM dual;
SELECT pg_get_functiondef('sl_f1'::regproc) FROM dual;
SELECT pg_get_functiondef('sl_f2'::regproc) FROM dual;
\sf+ sl_f2
\sf+ sl_f1
SET ivorysql.compatible_mode = pg;
CREATE FUNCTION sl_pg(a int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN

  RETURN 1;
END $$;
/
\sf+ sl_pg
DROP FUNCTION sl_pg;
SET ivorysql.compatible_mode = oracle;
-- the definition makes the same again
CREATE TABLE sl_src AS SELECT proname, prosrc FROM pg_proc WHERE proname LIKE 'sl\_%' ESCAPE '\' AND proname NOT LIKE '%$trigger';
BEGIN
  FOR r IN (SELECT oid, proname FROM pg_proc WHERE proname IN ('sl_p1', 'sl_p2', 'sl_p3', 'sl_f1', 'sl_f2')) LOOP
    EXECUTE IMMEDIATE pg_get_functiondef(r.oid);
  END LOOP;
END;
/
SELECT p.proname, p.prosrc = s.prosrc AS same FROM pg_proc p JOIN sl_src s ON s.proname = p.proname
WHERE p.proname IN ('sl_p1', 'sl_p2', 'sl_p3', 'sl_f1', 'sl_f2') ORDER BY 1;
-- with settings of its own, and in quotes, where the line of the quote counts
ALTER FUNCTION sl_f2 SET work_mem = '1MB';
ALTER PROCEDURE sl_p1 SET work_mem = '1MB';
SELECT pg_get_functiondef('sl_p1'::regproc) FROM dual;
SELECT pg_get_functiondef('sl_f2'::regproc) FROM dual;
CREATE FUNCTION sl_q() RETURNS numeric
LANGUAGE plisql
AS $$
BEGIN
  RETURN 1 / 0;
END $$;
/
SELECT sl_q() FROM dual;
SELECT pg_get_functiondef('sl_q'::regproc) FROM dual;
DROP TABLE sl_src;
DROP TABLE sl_t;
DROP PROCEDURE sl_p1;
DROP PROCEDURE sl_p2;
DROP PROCEDURE sl_p3;
DROP PROCEDURE sl_show;
DROP PROCEDURE sl_bad;
DROP FUNCTION sl_f1;
DROP FUNCTION sl_f2;
DROP FUNCTION sl_q;
DROP PACKAGE sl_k;
DROP PACKAGE sl_i;
DROP TYPE sl_o;
