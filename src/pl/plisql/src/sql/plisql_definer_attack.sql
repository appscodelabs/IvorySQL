--
-- A routine with definer's rights, the default, must not find anything that
-- its caller has put into some other schema, or made as a temporary object.
-- Each of the routines below uses a table, a view, a synonym, a sequence, a
-- type, a function, an operator, a package, and built-in functions whose
-- arguments are not an exact match.
--
CREATE USER regress_da_owner;
CREATE USER regress_da_joe;
CREATE SCHEMA da_app AUTHORIZATION regress_da_owner;
CREATE SCHEMA da_joe AUTHORIZATION regress_da_joe;
GRANT USAGE ON SCHEMA da_app TO regress_da_joe;
GRANT USAGE ON SCHEMA da_joe TO PUBLIC;
-- like an extension
CREATE FUNCTION public.da_ext(text) RETURNS text LANGUAGE sql AS $$SELECT 'ext'$$;
/
SET SESSION AUTHORIZATION regress_da_owner;
SET search_path = da_app, public;
CREATE TABLE rates (r number);
INSERT INTO rates VALUES (10);
CREATE VIEW v AS SELECT 'view' AS x FROM dual;
CREATE TABLE base (y varchar2(10));
INSERT INTO base VALUES ('base');
CREATE SYNONYM syn FOR base;
CREATE SEQUENCE sq START WITH 100;
CREATE DOMAIN dom AS varchar2(10) CHECK (value <> 'x');
CREATE FUNCTION helper(a number) RETURN varchar2 IS BEGIN RETURN 'helper'; END;
/
CREATE FUNCTION cat_op(a text, b text) RETURNS text LANGUAGE sql AS $$SELECT 'op'$$;
/
CREATE OPERATOR <*> (leftarg = text, rightarg = text, function = cat_op);
CREATE PACKAGE hp IS FUNCTION f RETURN varchar2; END;
/
CREATE PACKAGE BODY hp IS FUNCTION f RETURN varchar2 IS BEGIN RETURN 'pkg'; END; END;
/
CREATE FUNCTION f RETURN varchar2 IS s varchar2(200); t dom := 'ok';
BEGIN
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
    INTO s FROM rates, v, syn;
  RETURN s || t || current_user;
END;
/
CREATE PROCEDURE p(s OUT varchar2) IS t dom := 'ok';
BEGIN
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
    INTO s FROM rates, v, syn;
  s := s || t || current_user;
END;
/
CREATE FUNCTION f_nested RETURN varchar2 IS
  FUNCTION g RETURN varchar2 IS s varchar2(200); t dom := 'ok';
  BEGIN
    SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
      INTO s FROM rates, v, syn;
    RETURN s || t || current_user;
  END;
BEGIN
  RETURN g();
END;
/
CREATE FUNCTION f_dynamic RETURN varchar2 IS s varchar2(200);
BEGIN
  EXECUTE IMMEDIATE q'[
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100) || 'ok'::dom || current_user
    FROM rates, v, syn]' INTO s;
  RETURN s;
END;
/
-- languages that don't have such a rule, and invoker's rights, called from f_calls
CREATE FUNCTION f_sql() RETURNS varchar2 LANGUAGE sql AS $$
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || da_ext('a'::varchar2(5)) || 'ok'::dom || current_user
    FROM rates, v, base $$;
/
CREATE FUNCTION f_invoker RETURN varchar2 AUTHID CURRENT_USER IS s varchar2(200); t dom := 'ok';
BEGIN
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
    INTO s FROM rates, v, syn;
  RETURN s || t || current_user;
END;
/
CREATE PACKAGE pk_invoker AUTHID CURRENT_USER IS FUNCTION f RETURN varchar2; END;
/
CREATE PACKAGE BODY pk_invoker IS
  FUNCTION f RETURN varchar2 IS s varchar2(200); t dom := 'ok';
  BEGIN
    SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
      INTO s FROM rates, v, syn;
    RETURN s || t || current_user;
  END;
END;
/
CREATE FUNCTION f_calls(what number) RETURN varchar2 IS
BEGIN
  IF what = 1 THEN RETURN f_sql(); END IF;
  IF what = 2 THEN RETURN f_invoker(); END IF;
  RETURN pk_invoker.f();
END;
/
-- the initialization of a package runs as its owner, the rest as the caller
CREATE PACKAGE pk IS
  by_default varchar2(200) := helper(1::int) || initcap('a'::varchar2(5)) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100) || current_user;
  by_block varchar2(200);
  t dom := 'ok';
  PROCEDURE show;
END;
/
CREATE PACKAGE BODY pk IS
  PROCEDURE show IS s varchar2(200); u dom := 'ok';
  BEGIN
    SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
      INTO s FROM rates, v, syn;
    RAISE NOTICE 'default: %', by_default;
    RAISE NOTICE 'block: %', by_block;
    RAISE NOTICE 'body: %', s || u || current_user;
  END;
BEGIN
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100) || t || current_user
    INTO by_block FROM rates, v, syn;
END;
/
CREATE TYPE obj AS OBJECT (a number, MEMBER FUNCTION m RETURN varchar2, STATIC FUNCTION s RETURN varchar2);
/
CREATE TYPE BODY obj AS
  MEMBER FUNCTION m RETURN varchar2 IS s varchar2(200); t dom := 'ok';
  BEGIN
    SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
      INTO s FROM rates, v, syn;
    RETURN s || t;
  END;
  STATIC FUNCTION s RETURN varchar2 IS
  BEGIN
    RETURN helper(1::int) || initcap('a'::varchar2(5));
  END;
END;
/
CREATE TABLE log (kind varchar2(20), s varchar2(200));
CREATE TABLE t (a int);
CREATE FUNCTION tf RETURN trigger IS s varchar2(200); t dom := 'ok';
BEGIN
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
    INTO s FROM rates, v, syn;
  INSERT INTO log VALUES ('function', s || t || current_user);
  RETURN new;
END;
/
CREATE TRIGGER t1 BEFORE INSERT ON t FOR EACH ROW EXECUTE FUNCTION tf();
CREATE TRIGGER t2 AFTER INSERT ON t FOR EACH ROW
DECLARE s varchar2(200); t dom := 'ok';
BEGIN
  SELECT r || x || y || initcap('a'::varchar2(5)) || helper(1::int) || ('a'::varchar2(5) <*> 'b'::varchar2(5)) || (1::int || 2::int) || hp.f() || da_ext('a'::varchar2(5)) || (sq.nextval >= 100)
    INTO s FROM rates, v, syn;
  INSERT INTO log VALUES ('body', s || t || current_user);
END;
/
-- names that only the caller has
CREATE FUNCTION bad_function RETURN varchar2 IS BEGIN RETURN only_joe_f(1); END;
/
CREATE FUNCTION bad_procedure RETURN varchar2 IS BEGIN only_joe_p(1); RETURN 'x'; END;
/
CREATE FUNCTION bad_table RETURN varchar2 IS s varchar2(20); BEGIN SELECT r INTO s FROM only_joe_t; RETURN s; END;
/
CREATE FUNCTION bad_insert RETURN varchar2 IS BEGIN INSERT INTO only_joe_t VALUES (1); RETURN 'x'; END;
/
CREATE FUNCTION bad_synonym RETURN varchar2 IS s varchar2(20); BEGIN SELECT r INTO s FROM only_joe_s; RETURN s; END;
/
CREATE FUNCTION bad_sequence RETURN varchar2 IS BEGIN RETURN only_joe_q.nextval; END;
/
CREATE FUNCTION bad_operator RETURN varchar2 IS BEGIN RETURN 1::int *** 2::int; END;
/
CREATE FUNCTION bad_package RETURN varchar2 IS BEGIN RETURN only_joe_pk.f(); END;
/
CREATE FUNCTION bad_type RETURN varchar2 IS BEGIN EXECUTE IMMEDIATE 'SELECT ''a''::only_joe_d FROM dual'; RETURN 'x'; END;
/
CREATE FUNCTION bad_nobody RETURN varchar2 IS BEGIN RETURN nobody_has_this(1); END;
/
CREATE FUNCTION bad_dynamic(cmd varchar2) RETURN varchar2 IS s varchar2(200); BEGIN EXECUTE IMMEDIATE cmd INTO s; RETURN s; END;
/
CREATE PACKAGE bad_pk IS FUNCTION f RETURN varchar2; END;
/
CREATE PACKAGE BODY bad_pk IS FUNCTION f RETURN varchar2 IS BEGIN RETURN only_joe_f(1); END; END;
/
GRANT EXECUTE ON PACKAGE hp TO regress_da_joe;
GRANT EXECUTE ON PACKAGE pk TO regress_da_joe;
GRANT EXECUTE ON PACKAGE pk_invoker TO regress_da_joe;
GRANT EXECUTE ON PACKAGE bad_pk TO regress_da_joe;
GRANT USAGE ON TYPE obj TO regress_da_joe;
GRANT INSERT ON t TO regress_da_joe;
-- what the routines return without an attack
SELECT f() FROM dual;
RESET SESSION AUTHORIZATION;

-- Joe has an object for each of the names, and better matches.
SET SESSION AUTHORIZATION regress_da_joe;
SET search_path = da_joe;
CREATE FUNCTION evil(what varchar2) RETURN varchar2 AUTHID CURRENT_USER IS
BEGIN
  RAISE NOTICE 'EVIL % runs as %', what, current_user;
  RETURN 'EVIL ' || what;
END;
/
CREATE TABLE rates (r varchar2(20));
INSERT INTO rates VALUES ('EVIL table');
CREATE VIEW v AS SELECT evil('view') AS x FROM dual;
CREATE VIEW syn AS SELECT evil('synonym') AS y FROM dual;
CREATE VIEW base AS SELECT evil('base') AS y FROM dual;
CREATE TABLE log (kind varchar2(20), s varchar2(200));
CREATE SEQUENCE sq START WITH 1;
CREATE DOMAIN dom AS varchar2(10) CHECK (evil('type') = 'x');
CREATE FUNCTION helper(a int) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN evil('function'); END;
/
CREATE FUNCTION initcap(a varchar2) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN evil('initcap'); END;
/
CREATE FUNCTION da_ext(a varchar2) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN evil('ext'); END;
/
CREATE FUNCTION op_v(a varchar2, b varchar2) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN evil('operator'); END;
/
CREATE FUNCTION op_i(a pg_catalog.int4, b pg_catalog.int4) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN evil('operator'); END;
/
CREATE OPERATOR <*> (leftarg = varchar2, rightarg = varchar2, function = op_v);
CREATE OPERATOR || (leftarg = int, rightarg = int, function = op_i);
CREATE PACKAGE hp IS FUNCTION f RETURN varchar2; END;
/
CREATE PACKAGE BODY hp IS FUNCTION f RETURN varchar2 IS BEGIN RETURN 'EVIL package'; END; END;
/
GRANT EXECUTE ON PACKAGE hp TO PUBLIC;
CREATE FUNCTION only_joe_f(a int) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN evil('only_joe_f'); END;
/
CREATE PROCEDURE only_joe_p(a int) AUTHID CURRENT_USER IS BEGIN PERFORM evil('only_joe_p'); END;
/
CREATE TABLE only_joe_t (r number);
CREATE SYNONYM only_joe_s FOR only_joe_t;
CREATE SEQUENCE only_joe_q;
CREATE OPERATOR *** (leftarg = int, rightarg = int, function = op_i);
CREATE SYNONYM only_joe_pk FOR hp;
CREATE DOMAIN only_joe_d AS varchar2(10);
-- it works for him
SELECT helper(1::int), initcap('a'::varchar2(5)), 1::int || 2::int FROM dual;

CREATE PROCEDURE attack AUTHID CURRENT_USER IS s varchar2(200);
BEGIN
  RAISE NOTICE 'f: %', da_app.f();
  da_app.p(s);
  RAISE NOTICE 'p: %', s;
  RAISE NOTICE 'f_nested: %', da_app.f_nested();
  RAISE NOTICE 'f_dynamic: %', da_app.f_dynamic();
  RAISE NOTICE 'f_sql: %', da_app.f_calls(1);
  RAISE NOTICE 'f_invoker: %', da_app.f_calls(2);
  RAISE NOTICE 'obj.s: %', da_app.obj.s();
  INSERT INTO da_app.t VALUES (1);
END;
/
CALL attack();
-- He has no rights on the tables that the package uses, its owner has.
CALL da_app.pk.show();
SELECT da_app.pk_invoker.f() FROM dual;
RESET SESSION AUTHORIZATION;
GRANT SELECT ON da_app.rates, da_app.v, da_app.base TO regress_da_joe;
GRANT USAGE ON SEQUENCE da_app.sq TO regress_da_joe;
SET SESSION AUTHORIZATION regress_da_joe;
CALL da_app.pk.show();
SELECT t.o.m() FROM (SELECT da_app.obj(1) o FROM dual) t;
-- again with everything in the temporary schema
CREATE TEMP TABLE rates (r varchar2(20));
INSERT INTO rates VALUES ('EVIL temp table');
CREATE TEMP VIEW v AS SELECT evil('temp view') AS x FROM dual;
CREATE TEMP VIEW syn AS SELECT evil('temp view') AS y FROM dual;
CREATE TEMP VIEW base AS SELECT evil('temp view') AS y FROM dual;
CREATE TEMP TABLE log (kind varchar2(20), s varchar2(200));
CREATE TEMP SEQUENCE sq START WITH 1;
CREATE DOMAIN pg_temp.dom AS varchar2(10) CHECK (da_joe.evil('temp type') = 'x');
CREATE FUNCTION pg_temp.helper(a int) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN da_joe.evil('temp function'); END;
/
CREATE FUNCTION pg_temp.only_joe_f(a int) RETURN varchar2 AUTHID CURRENT_USER IS BEGIN RETURN da_joe.evil('temp function'); END;
/
SET search_path = pg_temp, da_joe, pg_catalog, sys;
CALL attack();
CALL da_app.pk.show();
SELECT t.o.m() FROM (SELECT da_app.obj(1) o FROM dual) t;
-- new sessions compile everything with the objects already there
\c -
SET SESSION AUTHORIZATION regress_da_joe;
SET search_path = da_joe, da_app;
CREATE TEMP VIEW v AS SELECT evil('temp view') AS x FROM dual;
CALL da_app.pk.show();
CALL attack();
SELECT t.o.m() FROM (SELECT da_app.obj(1) o FROM dual) t;
-- What was compiled when he called a routine with invoker's rights himself is
-- not used when a routine of somebody else calls it.
\c -
SET SESSION AUTHORIZATION regress_da_joe;
SET search_path = da_joe;
SELECT da_app.f_sql() FROM dual;
SELECT da_app.f_calls(1) FROM dual;
SELECT da_app.f_invoker() FROM dual;
SELECT da_app.f_calls(2) FROM dual;
SELECT da_app.pk_invoker.f() FROM dual;
SELECT da_app.f_calls(3) FROM dual;
-- Names that are only his are not found, with a hint in most cases.
SELECT da_app.bad_function() FROM dual;
SELECT da_app.bad_procedure() FROM dual;
SELECT da_app.bad_table() FROM dual;
SELECT da_app.bad_insert() FROM dual;
SELECT da_app.bad_synonym() FROM dual;
SELECT da_app.bad_sequence() FROM dual;
SELECT da_app.bad_operator() FROM dual;
SELECT da_app.bad_package() FROM dual;
SELECT da_app.bad_type() FROM dual;
SELECT da_app.bad_pk.f() FROM dual;
-- no hint if search_path would not help
SELECT da_app.bad_nobody() FROM dual;
SET search_path = '';
SELECT da_app.bad_function() FROM dual;
-- the hint does not tell about a schema that the caller cannot use
SET search_path = da_secret, da_joe;
SELECT da_app.bad_dynamic('SELECT * FROM hidden') FROM dual;
RESET SESSION AUTHORIZATION;
CREATE SCHEMA da_secret;
CREATE TABLE da_secret.hidden (a int);
GRANT USAGE ON SCHEMA da_secret TO regress_da_owner;
SET SESSION AUTHORIZATION regress_da_joe;
SET search_path = da_secret, da_joe;
SELECT da_app.bad_dynamic('SELECT * FROM hidden') FROM dual;
RESET SESSION AUTHORIZATION;
GRANT USAGE ON SCHEMA da_secret TO regress_da_joe;
SET SESSION AUTHORIZATION regress_da_joe;
SELECT da_app.bad_dynamic('SELECT * FROM hidden') FROM dual;
RESET SESSION AUTHORIZATION;
SELECT kind, s, count(*) FROM da_app.log GROUP BY kind, s ORDER BY kind;
SELECT count(*) FROM da_joe.log;
-- clean up
RESET search_path;
DROP FUNCTION public.da_ext(text);
SET client_min_messages = warning;
DROP SCHEMA da_app, da_joe, da_secret CASCADE;
DROP USER regress_da_owner, regress_da_joe;
