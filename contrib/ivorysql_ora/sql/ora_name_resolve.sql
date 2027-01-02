--
-- DBMS_UTILITY.NAME_RESOLVE, which drivers use to describe routines
--
CREATE USER regress_nr_own;
CREATE USER regress_nr_other;
CREATE PROCEDURE resolve(name VARCHAR2, context NUMBER DEFAULT 1) AUTHID CURRENT_USER IS
  s VARCHAR2(128); p1 VARCHAR2(128); p2 VARCHAR2(128); l VARCHAR2(128); t NUMBER; o NUMBER;
BEGIN
  DBMS_UTILITY.NAME_RESOLVE(name, context, s, p1, p2, l, t, o);
  RAISE NOTICE '% (%): % | % | % | % | %, %', name, context, s, p1, p2, l, t, CASE WHEN o IS NULL THEN 'no number' ELSE 'number' END;
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE '% (%): % %', name, context, SQLCODE, SQLERRM;
END;
/
GRANT EXECUTE ON PROCEDURE resolve(varchar2, number) TO PUBLIC;
GRANT USAGE ON SCHEMA public TO PUBLIC;
SET SESSION AUTHORIZATION regress_nr_own;
CREATE PACKAGE pkg IS PROCEDURE p(a NUMBER); END;
/
CREATE PROCEDURE top(a NUMBER) IS BEGIN NULL; END;
/
CREATE FUNCTION fn(a NUMBER) RETURN NUMBER IS BEGIN RETURN 1; END;
/
CREATE PROCEDURE "MixedCase" IS BEGIN NULL; END;
/
CREATE TABLE t (c NUMBER PRIMARY KEY);
CREATE VIEW v AS SELECT c FROM t;
CREATE SEQUENCE sq;
CREATE INDEX ix ON t (c, c);
CREATE TYPE ot AS OBJECT (a NUMBER);
/
CREATE TRIGGER tg BEFORE INSERT ON t FOR EACH ROW BEGIN NULL; END;
/
CREATE SYNONYM syn FOR pkg;
CREATE SYNONYM syn2 FOR syn;
CREATE SYNONYM gone FOR nothing;
RESET SESSION AUTHORIZATION;
CREATE PUBLIC SYNONYM regress_nr_top FOR regress_nr_own.top;
SET SESSION AUTHORIZATION regress_nr_own;
-- PL/SQL
DECLARE
  names VARCHAR2(4000)[] := ARRAY['PKG', 'pkg.p', 'PKG.NOPE', 'regress_nr_own.pkg.p', 'TOP', 'fn', 'regress_nr_own.top', 'regress_nr_own.nope',
    'nope', 'nope.nope', 'nope.nope.nope', 'syn', 'syn.p', 'syn2.p', 'regress_nr_top', 'gone', '"MixedCase"', 'MixedCase',
    ' pkg . p ', 't', 'v', 'sq', 'ot', 'a.b.c.d', 'pkg.', '.p', '1x', 'pkg p', '"pkg', 'top@link', 'pkg.p@link.world', 'dbms_output.put_line', 'sys.dbms_output'];
BEGIN
  FOR i IN 1 .. array_length(names, 1) LOOP
    public.resolve(names[i]);
  END LOOP;
  public.resolve(NULL);
END;
/
-- other contexts
BEGIN
  public.resolve('t', 0); public.resolve('v', 0); public.resolve('regress_nr_own.t', 0); public.resolve('t.c', 0); public.resolve('regress_nr_own.t.c', 0);
  public.resolve('top', 0); public.resolve('syn', 0); public.resolve('nope', 0);
  public.resolve('sq', 2); public.resolve('t', 2); public.resolve('tg', 3); public.resolve('t', 3); public.resolve('ot', 7); public.resolve('t', 7);
  public.resolve('ix', 9); public.resolve('t', 9); public.resolve('pkg', 4); public.resolve('ot', 6); public.resolve('top', 10); public.resolve('top', NULL);
  public.resolve('top', 11); public.resolve('top', -1); public.resolve('top', 1.4);
END;
/
-- what a driver does then
DECLARE
  s VARCHAR2(128); p1 VARCHAR2(128); p2 VARCHAR2(128); l VARCHAR2(128); t NUMBER; o NUMBER; n NUMBER;
BEGIN
  DBMS_UTILITY.NAME_RESOLVE('pkg.p', 1, s, p1, p2, l, t, o);
  SELECT count(*) INTO n FROM all_arguments WHERE owner = s AND package_name = p1 AND object_name = p2 AND object_id = o;
  RAISE NOTICE 'arguments of pkg.p: %', n;
  DBMS_UTILITY.NAME_RESOLVE('regress_nr_top', 1, s, p1, p2, l, t, o);
  SELECT count(*) INTO n FROM all_arguments WHERE owner = s AND package_name IS NULL AND object_name = p2 AND object_id = o;
  RAISE NOTICE 'arguments of top: %', n;
END;
/
-- another user only gets what that user may use
SET SESSION AUTHORIZATION regress_nr_other;
BEGIN
  public.resolve('regress_nr_own.pkg.p'); public.resolve('regress_nr_own.top'); public.resolve('regress_nr_top');
  public.resolve('regress_nr_own.t', 0);
END;
/
SET SESSION AUTHORIZATION regress_nr_own;
GRANT USAGE ON SCHEMA regress_nr_own TO regress_nr_other;
GRANT EXECUTE ON PACKAGE pkg TO regress_nr_other;
GRANT EXECUTE ON PROCEDURE top(number) TO regress_nr_other;
SET SESSION AUTHORIZATION regress_nr_other;
BEGIN
  public.resolve('regress_nr_own.pkg.p'); public.resolve('regress_nr_own.top'); public.resolve('regress_nr_top');
  public.resolve('regress_nr_own.t', 0);
END;
/
RESET SESSION AUTHORIZATION;
DROP PUBLIC SYNONYM regress_nr_top;
DROP PROCEDURE resolve(varchar2, number);
SET client_min_messages = warning;
DROP USER regress_nr_own CASCADE;
DROP USER regress_nr_other CASCADE;
RESET client_min_messages;
