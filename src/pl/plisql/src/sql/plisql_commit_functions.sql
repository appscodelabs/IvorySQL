--
-- COMMIT, ROLLBACK and SAVEPOINT in functions that PL/iSQL calls, and in
-- blocks run by EXECUTE IMMEDIATE, as in Oracle
--
CREATE SCHEMA cf;
SET search_path = cf;
CREATE TABLE l (a int);
CREATE PROCEDURE say(s text) IS BEGIN RAISE NOTICE '%', s; END;
/
CREATE PROCEDURE ins(n int) IS BEGIN INSERT INTO l VALUES (n); END;
/
CREATE PROCEDURE rows(t text) IS r text; BEGIN SELECT string_agg(a::text, ',' ORDER BY a) INTO r FROM l; say(t || ': ' || r); END;
/
-- what is there, and what of it has been committed
CREATE PROCEDURE fin(t text) IS BEGIN rows(t); ROLLBACK; rows(t || ' rollback'); DELETE FROM l; COMMIT; END;
/
CREATE FUNCTION fc(n int) RETURN int IS BEGIN ins(n); COMMIT; RETURN n; END;
/
CREATE FUNCTION fr(n int) RETURN int IS BEGIN ROLLBACK; ins(n); RETURN n; END;
/
CREATE FUNCTION fs(n int) RETURN int IS BEGIN SAVEPOINT g; ins(n); RETURN n; END;
/
CREATE FUNCTION fe(n int) RETURN int IS BEGIN ins(n); COMMIT; ins(n + 1); RAISE no_data_found; END;
/
CREATE PROCEDURE o(a int, b OUT int, c int DEFAULT fc(60)) IS BEGIN b := a + c; COMMIT; END;
/
CREATE TABLE t (a int, b text);
ALTER TABLE t ALTER b SET STORAGE EXTERNAL;
INSERT INTO t SELECT g, repeat(md5(g::text), 200) FROM generate_series(1, 300) g;
CREATE FUNCTION ft(n int) RETURN text IS r text; BEGIN SELECT b INTO r FROM t WHERE a = n; COMMIT; RETURN r; END;
/
-- 1 everywhere in the code of a block
DECLARE
  v int; TYPE tab IS TABLE OF int INDEX BY pls_integer; x tab; s text;
  FUNCTION lo(n int) RETURN int IS BEGIN ROLLBACK; RETURN n + fc(50); END;
BEGIN
  ins(1); v := fc(2); ins(3); fin('assignment');
  ins(1); v := fr(2); fin('rollback');
  ins(1); v := 1 + fc(2) + fr(3) + length('x' || fc(4)); fin('several ' || v);
  ins(1); IF fc(2) = 2 AND fc(3) = 4 OR fc(5) = 5 THEN ins(6); END IF; fin('condition');
  ins(1); FOR i IN fc(2) .. fc(3) LOOP ins(10 + i); END LOOP; fin('bounds');
  ins(1); v := 0; WHILE fc(2) + v < 4 LOOP v := v + 1; END LOOP; fin('while ' || v);
  ins(1); x(fc(2)) := fc(3); fin('subscript ' || x.FIRST || ' ' || x(2));
  ins(1); v := CASE WHEN fc(2) = 3 THEN fc(3) ELSE fc(4) END; CASE fc(5) WHEN fc(6) THEN NULL; ELSE ins(7); END CASE; fin('case ' || v);
  ins(1); say(fc(2)); fin('argument');
  ins(1); o(lo(2), v); ins(3); fin('default ' || v);
  ins(1); o(c => lo(2), b => v, a => fc(3)); fin('named ' || v);
  ins(1); v := fs(2); ins(3); ROLLBACK TO g; fin('savepoint');
  s := ft(1) || ft(2); fin('long ' || length(s) || ' ' || md5(s));
  ins(1); RETURN;
END;
/
SELECT a FROM l;
DELETE FROM l;
-- 2 errors after COMMIT
DECLARE v int; BEGIN
  ins(1); BEGIN ins(2); v := 1 + fe(10); EXCEPTION WHEN no_data_found THEN ins(3); END; fin('caught');
  ins(1); BEGIN v := 1 / (fc(2) - 2); EXCEPTION WHEN zero_divide THEN v := fc(3); END; fin('division');
  ins(1); v := 1 + fe(20);
END;
/
SELECT a FROM l ORDER BY a;
DELETE FROM l;
-- 3 loops, recursion, packages, autonomous functions
CREATE FUNCTION rec(n int) RETURN int IS v int := n; BEGIN
  IF n = 0 THEN COMMIT; RETURN 0; END IF;
  ins(n); v := v + rec(n - 1) + v; COMMIT; RETURN v;
END;
/
CREATE PACKAGE pk IS
  TYPE r IS RECORD (a int, b varchar2(10)); v int := 300;
  FUNCTION f RETURN r; FUNCTION b RETURN boolean; FUNCTION a RETURN int;
END;
/
CREATE PACKAGE BODY pk IS
  FUNCTION f RETURN r IS x r; BEGIN COMMIT; x.a := v; x.b := 'x'; COMMIT; RETURN x; END;
  FUNCTION b RETURN boolean IS BEGIN COMMIT; RETURN true; END;
  FUNCTION a RETURN int IS PRAGMA AUTONOMOUS_TRANSACTION; BEGIN ins(2); COMMIT; RETURN fc(3); END;
END;
/
DECLARE n int := 0; m int := 0; x pk.r; c sys_refcursor; v int; BEGIN
  FOR r IN (SELECT a, b FROM t ORDER BY a) LOOP
    n := n + fc(1); m := m + length(r.b); IF n = 30 THEN DELETE FROM t WHERE a > 100; COMMIT; END IF;
  END LOOP;
  say(n || ' ' || m); DELETE FROM l; COMMIT; n := 0;
  BEGIN FOR r IN (SELECT a FROM t FOR UPDATE) LOOP n := n + fc(1); END LOOP; EXCEPTION WHEN OTHERS THEN say(n || ' ' || SQLERRM); END;
  n := 0; OPEN c FOR SELECT a FROM t ORDER BY a; LOOP FETCH c INTO v; EXIT WHEN c%NOTFOUND; n := n + fc(1); END LOOP; say(n || ' ' || c%ROWCOUNT); CLOSE c;
  DELETE FROM l; COMMIT;
  v := rec(5); fin('recursion ' || v);
  ins(1); x := pk.f; IF pk.b AND NOT pk.b THEN ins(4); END IF; fin('package ' || x.a || x.b);
  ins(1); v := pk.a; fin('autonomous ' || v);
END;
/
-- 4 blocks run by EXECUTE IMMEDIATE
CREATE PROCEDURE dy(s text) IS BEGIN ins(100); EXECUTE IMMEDIATE s; EXCEPTION WHEN no_data_found THEN say('no data found'); END;
/
DECLARE v int; BEGIN
  ins(1); EXECUTE IMMEDIATE 'begin ins(2); commit; ins(3); end;'; fin('commit');
  ins(1); EXECUTE IMMEDIATE ' -- comment
    /* /* not nested */ declare v int := fc(2); begin rollback; ins(3); end;'; fin('declare');
  ins(1); EXECUTE IMMEDIATE 'begin :x := fc(:y); end;' USING OUT v, IN 2; fin('binds ' || v);
  ins(1); EXECUTE IMMEDIATE 'call o(:a, :b, :c)' USING 1, OUT v, 2; ins(3); fin('call ' || v);
  -- an error undoes the block, but not what it has committed
  BEGIN ins(1); EXECUTE IMMEDIATE 'begin ins(2); commit; ins(3); raise no_data_found; end;'; EXCEPTION WHEN OTHERS THEN ins(4); END; fin('error 1');
  BEGIN ins(1); EXECUTE IMMEDIATE 'begin ins(3); begin ins(4); raise no_data_found; exception when no_data_found then ins(5); end; raise too_many_rows; end;'; EXCEPTION WHEN OTHERS THEN ins(6); END; fin('error 2');
  BEGIN ins(1); dy('begin ins(2); commit; dy(''begin ins(3); commit; ins(4); raise no_data_found; end;''); ins(5); raise no_data_found; end;'); END; fin('error 3');
  BEGIN ins(1); EXECUTE IMMEDIATE 'call dy(:1)' USING 'begin ins(3); rollback; ins(4); end;'; RAISE no_data_found; EXCEPTION WHEN OTHERS THEN ins(5); END; fin('error 4');
  FOR i IN 1 .. 5 LOOP
    BEGIN EXECUTE IMMEDIATE 'begin ins(:1); if :1 = 3 then raise no_data_found; end if; if :1 = 4 then commit; end if; end;' USING i; EXCEPTION WHEN no_data_found THEN NULL; END;
  END LOOP; fin('loop');
  -- savepoints stay, and the block can go back to earlier ones
  ins(1); SAVEPOINT s; ins(2); EXECUTE IMMEDIATE 'begin rollback to s; ins(3); savepoint t; ins(4); end;'; rows('savepoint 1'); ROLLBACK TO t; fin('savepoint 1');
  ins(1); SAVEPOINT s; ins(2); BEGIN ins(3); EXECUTE IMMEDIATE 'begin rollback to s; ins(4); raise no_data_found; end;'; EXCEPTION WHEN OTHERS THEN ins(5); END; fin('savepoint 2');
  BEGIN ins(1); EXECUTE IMMEDIATE 'begin ins(2); savepoint t; ins(3); end;'; ins(4); ROLLBACK TO t; ins(5); RAISE no_data_found; EXCEPTION WHEN OTHERS THEN ins(6); END; rows('savepoint 3'); ROLLBACK TO t; fin('savepoint 3');
  ins(1); dy('begin ins(2); savepoint t; dy(''begin ins(3); rollback to t; ins(4); raise no_data_found; end;''); ins(5); raise no_data_found; end;'); fin('savepoint 4');
  BEGIN EXECUTE IMMEDIATE 'begin ins(2); savepoint a; begin ins(3); commit; ins(4); savepoint b; ins(5); raise no_data_found; exception when no_data_found then rollback to b; end; ins(6); end;'; RAISE no_data_found; EXCEPTION WHEN OTHERS THEN ins(7); END; rows('savepoint 5'); ROLLBACK TO b; fin('savepoint 5');
  ins(1); SAVEPOINT s; BEGIN EXECUTE IMMEDIATE 'begin ins(2); commit; rollback to s; end;'; EXCEPTION WHEN OTHERS THEN say(SQLERRM); END; fin('savepoint 6');
END;
/
-- 5 where it is forbidden
CREATE TABLE tr (a int);
CREATE FUNCTION fd(n int) RETURN int IS BEGIN EXECUTE IMMEDIATE 'begin rollback; end;'; RETURN n; END;
/
CREATE TRIGGER trg BEFORE INSERT ON tr FOR EACH ROW DECLARE v int; BEGIN
  IF :NEW.a = 1 THEN COMMIT; ELSIF :NEW.a = 2 THEN v := fr(1); ELSIF :NEW.a = 3 THEN SAVEPOINT x; ELSIF :NEW.a = 4 THEN EXECUTE IMMEDIATE 'begin commit; end;';
  ELSE SELECT fd(1) INTO v FROM dual; END IF;
END;
/
DECLARE
  v int; CURSOR c(n int) IS SELECT n;
  PROCEDURE err(s text) IS BEGIN say(s || ' ' || SQLCODE || ' ' || SQLERRM); END;
BEGIN
  FOR i IN 1 .. 5 LOOP BEGIN INSERT INTO tr VALUES (i); EXCEPTION WHEN OTHERS THEN err('trigger ' || i); END; END LOOP;
  BEGIN SELECT fc(1) INTO v FROM dual; EXCEPTION WHEN OTHERS THEN err('SELECT'); END;
  BEGIN SELECT fd(1) INTO v FROM dual; EXCEPTION WHEN OTHERS THEN err('dynamic'); END;
  ins(1); COMMIT;
  BEGIN SELECT a INTO v FROM l WHERE a = fc(1); EXCEPTION WHEN OTHERS THEN err('WHERE'); END;
  BEGIN INSERT INTO l VALUES (fc(1)); EXCEPTION WHEN OTHERS THEN err('INSERT'); END;
  BEGIN UPDATE l SET a = fc(1); EXCEPTION WHEN OTHERS THEN err('UPDATE'); END;
  BEGIN DELETE FROM l WHERE a = fc(1); EXCEPTION WHEN OTHERS THEN err('DELETE'); END;
  BEGIN MERGE INTO l USING dual ON (1 = 1) WHEN MATCHED THEN UPDATE SET a = fr(2); EXCEPTION WHEN OTHERS THEN err('MERGE'); END;
  BEGIN FOR r IN (SELECT fc(1)) LOOP NULL; END LOOP; EXCEPTION WHEN OTHERS THEN err('loop'); END;
  BEGIN EXECUTE IMMEDIATE 'call ins(fc(1))'; EXCEPTION WHEN OTHERS THEN err('CALL'); END;
  fin('forbidden');
END;
/
-- also through functions that PL/iSQL calls
CREATE FUNCTION f2(n int) RETURN int IS BEGIN RETURN 1 + fc(n); END;
/
SELECT f2(1);
SELECT fc(1);
CALL ins(fc(1));
SELECT count(*) FROM l;
-- the initialization of a package
CREATE PACKAGE pi IS v int := fc(5); END;
/
BEGIN say(pi.v); END;
/
-- a transaction of the client ends, as in procedures
BEGIN;
DECLARE v int; BEGIN v := fc(1); END;
/
ROLLBACK;
-- like procedures, functions with a SET clause can't do it
CREATE FUNCTION fset RETURN int IS BEGIN COMMIT; RETURN 1; END;
/
ALTER FUNCTION fset() SET work_mem = '1MB';
DECLARE v int; BEGIN v := fset; END;
/
SELECT count(*) FROM l;
-- 6 the client can go on with the savepoints
BEGIN;
SAVEPOINT c;
CALL ins(1);
BEGIN EXECUTE IMMEDIATE 'begin rollback to c; ins(2); savepoint d; ins(3); end;'; END;
/
ROLLBACK TO d;
SELECT a FROM l;
BEGIN EXECUTE IMMEDIATE 'begin ins(2); commit; end;'; END;
/
ROLLBACK;
-- a savepoint that a failing block has set again is where that block began
CREATE PROCEDURE again(tag text, src text) AUTHID CURRENT_USER IS
  FUNCTION rows RETURN text IS r text; BEGIN SELECT string_agg(a::text, ',' ORDER BY a) INTO r FROM l; RETURN r; END;
  PROCEDURE back(name text) IS
  BEGIN
    IF name = 'a' THEN ROLLBACK TO a; ELSE ROLLBACK TO b; END IF; say(tag || ', back to ' || name || ': ' || rows());
  EXCEPTION WHEN OTHERS THEN say(tag || ', back to ' || name || ': ' || SQLCODE);
  END;
BEGIN
  DELETE FROM l; ins(1); SAVEPOINT b; ins(2); SAVEPOINT a; ins(3);
  BEGIN EXECUTE IMMEDIATE src; EXCEPTION WHEN no_data_found THEN say(tag || ': ' || rows()); END;
  ins(9); back('a'); back('b'); ROLLBACK;
END;
/
BEGIN
  again('not set', 'BEGIN ins(4); RAISE no_data_found; END;');
  again('a', 'BEGIN ins(4); SAVEPOINT a; ins(5); RAISE no_data_found; END;');
  again('a and b', 'BEGIN SAVEPOINT a; ins(4); SAVEPOINT b; ins(5); RAISE no_data_found; END;');
  again('a, back to b', 'BEGIN SAVEPOINT a; ins(4); ROLLBACK TO b; ins(5); RAISE no_data_found; END;');
  again('back to b, a', 'BEGIN ins(4); ROLLBACK TO b; SAVEPOINT a; ins(5); RAISE no_data_found; END;');
  again('nested', 'BEGIN ins(4); BEGIN EXECUTE IMMEDIATE ''BEGIN SAVEPOINT a; ins(5); RAISE no_data_found; END;''; EXCEPTION WHEN no_data_found THEN ins(6); END; ins(7); END;');
  again('COMMIT, a', 'BEGIN ins(4); COMMIT; SAVEPOINT a; ins(5); RAISE no_data_found; END;');
END;
/
BEGIN; DELETE FROM l; INSERT INTO l VALUES (1); SAVEPOINT a; INSERT INTO l VALUES (2);
BEGIN BEGIN EXECUTE IMMEDIATE 'BEGIN ins(3); SAVEPOINT a; ins(4); RAISE no_data_found; END;'; EXCEPTION WHEN no_data_found THEN NULL; END; ins(5); ROLLBACK TO a; END;
/
SELECT a FROM l ORDER BY a; ROLLBACK;
-- also if it had gone back to a savepoint of the client before that one
CREATE PROCEDURE later(tag text, stmt text) IS r text; BEGIN
  BEGIN EXECUTE IMMEDIATE stmt; EXCEPTION WHEN no_data_found THEN NULL; END;
  ins(5); ROLLBACK TO b; SELECT string_agg(a::text, ',' ORDER BY a) INTO r FROM l; RAISE NOTICE '%: %', tag, r;
EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%: %', tag, SQLERRM;
END;
/
BEGIN; DELETE FROM l; INSERT INTO l VALUES (1); SAVEPOINT a; INSERT INTO l VALUES (2); SAVEPOINT b; INSERT INTO l VALUES (3);
CALL later('set again', 'BEGIN ROLLBACK TO a; SAVEPOINT b; ins(4); RAISE no_data_found; END;'); ROLLBACK;
BEGIN; DELETE FROM l; INSERT INTO l VALUES (1); SAVEPOINT a; INSERT INTO l VALUES (2); SAVEPOINT b; INSERT INTO l VALUES (3);
CALL later('not set again', 'BEGIN ROLLBACK TO a; ins(4); RAISE no_data_found; END;'); ROLLBACK;
BEGIN; DELETE FROM l; INSERT INTO l VALUES (1);
BEGIN SAVEPOINT a; ins(2); SAVEPOINT b; ins(3); END;
/
CALL later('of another block', 'BEGIN ROLLBACK TO a; SAVEPOINT b; ins(4); RAISE no_data_found; END;'); ROLLBACK;
BEGIN; DELETE FROM l; INSERT INTO l VALUES (1); SAVEPOINT a; INSERT INTO l VALUES (2);
CALL later('never there', 'BEGIN ROLLBACK TO a; SAVEPOINT b; ins(4); RAISE no_data_found; END;'); ROLLBACK;
-- 7 rights: the user is the right one after COMMIT, and after errors
CREATE ROLE regress_cf1;
CREATE ROLE regress_cf2;
GRANT USAGE ON SCHEMA cf TO regress_cf1, regress_cf2;
CREATE SCHEMA cf1 AUTHORIZATION regress_cf1;
GRANT USAGE ON SCHEMA cf1 TO regress_cf2;
SET ROLE regress_cf1;
CREATE TABLE cf1.l (a int, u text);
CREATE FUNCTION cf1.fd(n int) RETURN text AUTHID DEFINER IS BEGIN
  INSERT INTO cf1.l VALUES (n, current_user); COMMIT; INSERT INTO cf1.l VALUES (n + 1, current_user); RETURN current_user;
END;
/
CREATE FUNCTION cf1.fi RETURN text AUTHID CURRENT_USER IS BEGIN COMMIT; RETURN current_user; END;
/
CREATE PROCEDURE cf1.pd(n int) AUTHID DEFINER IS x text; BEGIN
  x := cf1.fi() || ' ' || cf1.fd(n); cf.say('pd ' || x || ' ' || current_user); COMMIT; cf.say('pd ' || current_user);
END;
/
CREATE FUNCTION cf1.fe(n int) RETURN text AUTHID DEFINER IS BEGIN INSERT INTO cf1.l VALUES (n, current_user); COMMIT; RAISE no_data_found; END;
/
RESET ROLE;
SET ROLE regress_cf2;
DECLARE x text; BEGIN
  x := cf1.fd(1) || ' ' || current_user || ' ' || cf1.fi(); say(x); COMMIT; say(current_user);
  cf1.pd(10); say(current_user);
  BEGIN x := cf1.fe(20); EXCEPTION WHEN no_data_found THEN say('caught ' || current_user); END;
  EXECUTE IMMEDIATE 'begin :x := cf1.fd(30); commit; end;' USING OUT x; say(x || ' ' || current_user);
  BEGIN EXECUTE IMMEDIATE 'begin :x := cf1.fe(40); end;' USING OUT x; EXCEPTION WHEN no_data_found THEN say('caught ' || current_user); END;
  COMMIT; say(current_user);
  INSERT INTO cf1.l VALUES (1, 'not allowed');
END;
/
SELECT current_user;
RESET ROLE;
SELECT * FROM cf1.l ORDER BY a;
-- 8 PL/pgSQL is as before
CREATE FUNCTION pg_f() RETURNS int LANGUAGE plpgsql AS $$ BEGIN COMMIT; RETURN 1; END $$;
/
DO LANGUAGE plpgsql $$ DECLARE v int; BEGIN v := cf.pg_f(); END $$;
/
DO LANGUAGE plpgsql $$ BEGIN EXECUTE 'DO LANGUAGE plpgsql $x$ BEGIN COMMIT; END $x$'; END $$;
/
DECLARE v int; BEGIN v := pg_f(); END;
/
RESET search_path;
SET client_min_messages = warning;
DROP SCHEMA cf, cf1 CASCADE;
DROP ROLE regress_cf1, regress_cf2;
