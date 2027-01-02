--
-- SUBTYPE, default values and NOT NULL for the fields of records and the
-- elements of collections, default values for the parameters of cursors
--
CREATE TABLE decl_emp (id int, name varchar2(10));
INSERT INTO decl_emp VALUES (1, 'ann'), (2, 'bob'), (20, 'cy');
--
-- SUBTYPE
--
DECLARE
  SUBTYPE amount IS number(5,2);
  SUBTYPE txt IS varchar2;
  SUBTYPE code IS varchar2(4);
  SUBTYPE small IS pls_integer RANGE -5..5;
  SUBTYPE req IS small NOT NULL;
  SUBTYPE few IS pls_integer RANGE 1..10 NOT NULL;
  a amount := 1.239;
  t txt(3) := 'abc';
  c code;
  s small := 3;
  r req := 1;
  f few DEFAULT 2;
  rt r%TYPE := 4;
BEGIN
  RAISE NOTICE '% % % % %', a, t, s, r, f;
  BEGIN s := 6; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN s := -6; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN r := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN rt := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN c := 'abcde'; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN t := 'abcd'; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN SELECT 7 INTO s FROM dual; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN EXECUTE IMMEDIATE 'SELECT 17 FROM dual' INTO s; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  s := NULL;
  RAISE NOTICE '% % %', s, c, t;
END;
/
-- of records, %TYPE, %ROWTYPE, collections and cursor variables
DECLARE
  SUBTYPE emp IS decl_emp%ROWTYPE;
  SUBTYPE nm IS decl_emp.name%TYPE;
  CURSOR cu IS SELECT * FROM decl_emp;
  SUBTYPE cu_row IS cu%ROWTYPE;
  TYPE ints IS TABLE OF int;
  SUBTYPE ints2 IS ints;
  TYPE rc IS REF CURSOR;
  SUBTYPE rc2 IS rc;
  e emp;
  c cu_row;
  i ints2 := ints2(1, 2);
  n nm;
  v rc2;
BEGIN
  SELECT * INTO e FROM decl_emp WHERE id = 1;
  c := e;
  n := c.name;
  i.EXTEND;
  i(3) := 9;
  OPEN v FOR SELECT id FROM decl_emp WHERE name = n;
  FETCH v INTO e.id;
  CLOSE v;
  RAISE NOTICE '% % % %', c, e, n, i;
END;
/
-- an inner declaration hides the outer one, which needs its label then
<<l>>
DECLARE
  SUBTYPE s IS pls_integer RANGE 1..3;
BEGIN
  DECLARE
    SUBTYPE s IS varchar2(3);
    a l.s := 3;
    b s := 'abc';
  BEGIN
    RAISE NOTICE '% %', a, b;
    a := 4;
  END;
END;
/
-- a range without a subtype, and names that are not reserved
DECLARE
  x pls_integer RANGE 1..3 := 2;
  range int := 7;
  SUBTYPE int IS varchar2(3);
  i int := 'abc';
BEGIN
  RAISE NOTICE '% % %', x, range, i;
  x := 0;
END;
/
-- the subtypes of package STANDARD
DECLARE
  n natural;
  p positive := 1;
  nn naturaln := 0;
  pn positiven := 1;
  sg signtype := -1;
  si simple_integer := -2147483648;
BEGIN
  RAISE NOTICE '% % % % % %', n, p, nn, pn, sg, si;
  BEGIN n := -1; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN p := 0; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN nn := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN sg := 2; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  si := NULL;
END;
/
-- errors
DECLARE SUBTYPE c IS varchar2(4); x c(3); BEGIN NULL; END;
/
DECLARE SUBTYPE n IS pls_integer RANGE 1..3; x n(1); BEGIN NULL; END;
/
DECLARE SUBTYPE n IS pls_integer NOT NULL; x n; BEGIN NULL; END;
/
DECLARE x positiven; BEGIN NULL; END;
/
DECLARE SUBTYPE n IS varchar2(3) RANGE 1..3; BEGIN NULL; END;
/
DECLARE SUBTYPE n IS pls_integer RANGE 5..3; BEGIN NULL; END;
/
DECLARE SUBTYPE n IS pls_integer RANGE 1..3; SUBTYPE m IS n RANGE 0..2; BEGIN NULL; END;
/
DECLARE SUBTYPE n IS pls_integer RANGE 1..a; BEGIN NULL; END;
/
DECLARE SUBTYPE n IS pls_integer RANGE 1..3; x n := 4; BEGIN NULL; END;
/
DECLARE SUBTYPE n IS no_such_type; BEGIN NULL; END;
/
-- Parameters and results have the range and NOT NULL of a subtype, but not its
-- length, precision and scale.
DECLARE
  SUBTYPE few IS pls_integer RANGE 1..5;
  SUBTYPE req IS varchar2(3) NOT NULL;
  x int;
  y int;
  FUNCTION f(a few, b req) RETURN few IS BEGIN RETURN a * length(b); END;
  PROCEDURE p(a IN OUT few, b OUT few) IS BEGIN b := a; a := a + 1; END;
  FUNCTION long RETURN req IS BEGIN RETURN 'longer'; END;
  FUNCTION nothing RETURN req IS BEGIN RETURN NULL; END;
BEGIN
  RAISE NOTICE '% %', f(1, 'long'), long;
  BEGIN x := f(3, 'ab'); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN x := f(7, 'a'); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN x := f(1, NULL); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN x := nothing; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  y := 4;
  p(y, x);
  RAISE NOTICE '% %', x, y;
  p(y, x);
END;
/
--
-- Records
--
DECLARE
  TYPE inner_t IS RECORD (x int := 1, y int NOT NULL DEFAULT 2);
  TYPE outer_t IS RECORD (p inner_t, q varchar2(3) DEFAULT 'q', s signtype);
  TYPE plain_t IS RECORD (a int := 1, b int);
  o outer_t;
  o2 outer_t;
  i inner_t;
  p plain_t;
  p2 plain_t;
BEGIN
  RAISE NOTICE '% % %', o, i, p;
  i.x := 5;
  o.p := i;
  o2 := o;
  RAISE NOTICE '%', o2;
  BEGIN i.y := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN i := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN o := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN o.s := 3; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN SELECT 3, NULL INTO i FROM dual; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  RAISE NOTICE '% %', o, i;
  -- NULL is not the same as the default values
  p := NULL;
  RAISE NOTICE '% %', p.a, p.b;
  p := p2;
  RAISE NOTICE '%', p;
END;
/
-- default values are evaluated each time, where the type is declared
DECLARE
  n int := 1;
  TYPE rec IS RECORD (f int := n);
  PROCEDURE p IS
    n int := 50;
    r rec;
  BEGIN
    RAISE NOTICE '% %', n, r;
  END;
BEGIN
  FOR i IN 1..2 LOOP
    n := n + i;
    p;
  END LOOP;
END;
/
DECLARE
  FUNCTION f(n int) RETURN int IS
    TYPE r IS RECORD (a int := f(n - 1) + 1);
  BEGIN
    IF n = 0 THEN RETURN 0; END IF;
    DECLARE x r; BEGIN RETURN x.a; END;
  END;
BEGIN
  RAISE NOTICE '%', f(4);
END;
/
DECLARE
  TYPE r IS RECORD (a int := 1/0);
BEGIN
  DECLARE x r; BEGIN NULL; END;
EXCEPTION WHEN ZERO_DIVIDE THEN
  RAISE NOTICE '%', SQLERRM;
END;
/
DECLARE TYPE r IS RECORD (a int NOT NULL); BEGIN NULL; END;
/
DECLARE TYPE r IS RECORD (a int := 1, b int := a); x r; BEGIN NULL; END;
/
--
-- Collections
--
DECLARE
  TYPE req_t IS TABLE OF pls_integer NOT NULL;
  TYPE few_t IS TABLE OF positive;
  TYPE rec IS RECORD (a int := 1, b varchar2(5) := 'b', c signtype);
  TYPE recs IS TABLE OF rec;
  TYPE recs_by IS TABLE OF rec INDEX BY pls_integer;
  TYPE by_few IS TABLE OF int INDEX BY positive;
  n req_t := req_t(1, 2);
  m few_t := few_t(1, NULL, 5);
  r recs := recs();
  rb recs_by;
  b by_few;
BEGIN
  BEGIN n(1) := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN n.EXTEND; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN n := req_t(1, NULL); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  n.EXTEND(2, 1);
  RAISE NOTICE '%', n;
  BEGIN m(1) := 0; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN SELECT LEVEL - 3 BULK COLLECT INTO m FROM dual CONNECT BY LEVEL < 8; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  RAISE NOTICE '%', m;
  -- a new record has the default values
  r.EXTEND(2);
  r(1).b := 'x';
  RAISE NOTICE '% % %', r(1).a, r(1).b, r(2).b;
  rb(3).a := 7;
  RAISE NOTICE '% %', rb(3).a, rb(3).b;
  BEGIN rb(4).c := 9; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN SELECT 1, 'x', 2 BULK COLLECT INTO r FROM dual; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  b(3) := 1;
  BEGIN b(0) := 1; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  RAISE NOTICE '% % %', r.COUNT, rb.COUNT, b.COUNT;
END;
/
--
-- Cursor parameters
--
DECLARE
  n int := 3;
  CURSOR c(a int := n, b positive DEFAULT n * 2, c varchar2 := 'z') IS SELECT a, b, c FROM dual;
  CURSOR d(a int := 1) IS SELECT a FROM dual;
  r c%ROWTYPE;
BEGIN
  OPEN c; FETCH c INTO r; CLOSE c;
  RAISE NOTICE '%', r;
  n := 10;
  OPEN c(c => 'named'); FETCH c INTO r; CLOSE c;
  RAISE NOTICE '%', r;
  OPEN c(1, c => 'mixed'); FETCH c INTO r; CLOSE c;
  RAISE NOTICE '%', r;
  FOR i IN c(b => 5) LOOP RAISE NOTICE '%', i; END LOOP;
  FOR i IN d LOOP RAISE NOTICE '%', i; END LOOP;
  FOR i IN d() LOOP RAISE NOTICE '%', i; END LOOP;
  FOR i IN d(2) LOOP RAISE NOTICE '%', i; END LOOP;
  n := -1;
  OPEN c;
END;
/
DECLARE CURSOR c(a int, b int := 1) IS SELECT a, b FROM dual; BEGIN OPEN c; END;
/
DECLARE CURSOR c(a int, b int := 1) IS SELECT a, b FROM dual; BEGIN OPEN c(b => 2); END;
/
DECLARE CURSOR c(a int, b int := 1) IS SELECT a, b FROM dual; BEGIN OPEN c(1, 2, 3); END;
/
DECLARE CURSOR c(a int, b int := 1) IS SELECT a, b FROM dual; BEGIN OPEN c(a => 1, 2); END;
/
DECLARE CURSOR c(a int, b int := a) IS SELECT a, b FROM dual; BEGIN OPEN c(1); END;
/
--
-- All of this in packages
--
CREATE PACKAGE decl_pkg AS
  SUBTYPE small IS pls_integer RANGE 1..10;
  SUBTYPE nm IS varchar2(5);
  SUBTYPE txt IS varchar2;
  SUBTYPE req IS int NOT NULL;
  cnt small := 5;
  FUNCTION dflt RETURN int;
  TYPE rec IS RECORD (a small := cnt, b varchar2(10) NOT NULL := 'dflt', c int := dflt());
  SUBTYPE rec2 IS rec;
  TYPE recs IS TABLE OF rec;
  TYPE names IS TABLE OF nm NOT NULL INDEX BY nm;
  last_rec rec;
  CURSOR c(lo int := cnt - 3, hi small DEFAULT 9) IS
    SELECT id, name FROM decl_emp WHERE id BETWEEN lo AND hi ORDER BY id;
  FUNCTION f(x small) RETURN nm;
END;
/
CREATE PACKAGE BODY decl_pkg AS
  FUNCTION dflt RETURN int IS BEGIN RETURN 77; END;
  FUNCTION f(x small) RETURN nm IS
    r rec;
  BEGIN
    RETURN r.b || x;
  END;
END;
/
DECLARE
  s decl_pkg.small := 3;
  t decl_pkg.txt(3);
  q decl_pkg.req := 1;
  r decl_pkg.rec;
  r2 decl_pkg.rec2;
  rt decl_pkg.last_rec%TYPE;
  l decl_pkg.recs := decl_pkg.recs();
  n decl_pkg.names;
BEGIN
  RAISE NOTICE '% % % %', r, r2, rt, decl_pkg.last_rec;
  RAISE NOTICE '%', decl_pkg.f(4);
  BEGIN s := 11; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN t := 'four'; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN q := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN r.a := 11; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN r := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN decl_pkg.cnt := 0; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN decl_pkg.last_rec.b := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN s := length(decl_pkg.f(11)); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN n('a') := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN n('a') := 'toolong'; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN SELECT id, name, 1 BULK COLLECT INTO l FROM decl_emp; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  l.EXTEND;
  RAISE NOTICE '% %', l(1).a, l(1).b;
  FOR i IN decl_pkg.c LOOP RAISE NOTICE '%', i; END LOOP;
  FOR i IN decl_pkg.c(1) LOOP RAISE NOTICE '%', i; END LOOP;
  FOR i IN decl_pkg.c(hi => 1, lo => 0) LOOP RAISE NOTICE '%', i; END LOOP;
  decl_pkg.cnt := 1;
  OPEN decl_pkg.c;
  FETCH decl_pkg.c INTO s, t;
  CLOSE decl_pkg.c;
  RAISE NOTICE '% %', s, t;
  OPEN decl_pkg.c(1, 20);
END;
/
DECLARE x decl_pkg.req; BEGIN NULL; END;
/
DECLARE x decl_pkg.small(3); BEGIN NULL; END;
/
-- the types of variables of a package, and the row type of a cursor variable
CREATE PACKAGE decl_pkg2 AS
  s decl_pkg.cnt%TYPE := 1;
  q decl_pkg.req := 1;
  q2 q%TYPE := 2;
  TYPE rc IS REF CURSOR RETURN decl_pkg.rec;
END;
/
DECLARE
  q decl_pkg2.q%TYPE := 1;
  c decl_pkg2.rc;
  r c%ROWTYPE;
BEGIN
  decl_pkg2.s := 2;
  RAISE NOTICE '% % %', q, r.b, decl_pkg2.q2;
  BEGIN q := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN decl_pkg2.q2 := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  decl_pkg2.s := 20;
END;
/
DROP PACKAGE decl_pkg2;
-- functions outside of the package
CREATE FUNCTION decl_f(x decl_pkg.small, y decl_pkg.req) RETURN decl_pkg.nm IS
BEGIN
  RETURN 'longer' || x || y;
END;
/
SELECT decl_f(1, 2) FROM dual;
SELECT decl_f(11, 2) FROM dual;
SELECT decl_f(1, NULL) FROM dual;
CREATE FUNCTION decl_ret(x int) RETURN decl_pkg.small IS BEGIN RETURN x; END;
/
SELECT decl_ret(1) FROM dual;
SELECT decl_ret(0) FROM dual;
-- an OUT parameter starts with the default values of its type
CREATE FUNCTION decl_out(r OUT decl_pkg.rec) RETURN int IS BEGIN r.c := 1; RETURN 5; END;
/
DECLARE
  r decl_pkg.rec;
  x int;
BEGIN
  r.b := 'before';
  x := decl_out(r);
  RAISE NOTICE '% %', x, r;
END;
/
-- default values are evaluated with the rights of the package
CREATE USER regress_decl1;
CREATE USER regress_decl2;
CREATE PACKAGE decl_own AS
  TYPE r IS RECORD (w varchar2(30) := current_user);
  CURSOR c(x varchar2 := current_user) IS SELECT x w FROM dual;
END;
/
CREATE PACKAGE decl_inv AUTHID CURRENT_USER AS
  TYPE r IS RECORD (w varchar2(30) := current_user);
END;
/
GRANT CREATE ON SCHEMA public TO regress_decl1;
ALTER PACKAGE decl_own OWNER TO regress_decl1;
GRANT EXECUTE ON PACKAGE decl_inv TO regress_decl2;
GRANT EXECUTE ON PACKAGE decl_own TO regress_decl2;
SET SESSION AUTHORIZATION regress_decl2;
DECLARE
  o decl_own.r;
  i decl_inv.r;
BEGIN
  RAISE NOTICE '% %', o, i;
  FOR x IN decl_own.c LOOP RAISE NOTICE '%', x; END LOOP;
  RAISE NOTICE '%', current_user;
END;
/
RESET SESSION AUTHORIZATION;
DROP PACKAGE decl_own;
DROP PACKAGE decl_inv;
REVOKE CREATE ON SCHEMA public FROM regress_decl1;
DROP USER regress_decl1;
DROP USER regress_decl2;
-- a new default value or constraint is used at once
CREATE PACKAGE decl_new AS TYPE r IS RECORD (a int := 1); SUBTYPE s IS pls_integer RANGE 1..2; END;
/
CREATE FUNCTION decl_use RETURN int IS x decl_new.r; y decl_new.s := 2; BEGIN RETURN x.a; END;
/
SELECT decl_use() FROM dual;
CREATE OR REPLACE PACKAGE decl_new AS TYPE r IS RECORD (a int := 2); SUBTYPE s IS pls_integer RANGE 1..5; END;
/
SELECT decl_use() FROM dual;
CREATE OR REPLACE PACKAGE decl_new AS TYPE r IS RECORD (a int := 2); SUBTYPE s IS pls_integer RANGE 1..1; END;
/
SELECT decl_use() FROM dual;
DROP FUNCTION decl_use;
DROP FUNCTION decl_out;
DROP FUNCTION decl_ret;
DROP FUNCTION decl_f;
DROP PACKAGE decl_new;
DROP PACKAGE decl_pkg;
DROP TABLE decl_emp;
--
-- Together with collection types made by CREATE TYPE
--
CREATE SCHEMA dsc;
SET search_path = dsc;
CREATE TYPE nt AS TABLE OF NUMBER;
/
CREATE TYPE nn AS TABLE OF NUMBER NOT NULL;
/
CREATE TYPE va AS VARRAY(3) OF VARCHAR2(5) NOT NULL;
/
CREATE TYPE ob AS OBJECT (a NUMBER, b VARCHAR2(10));
/
CREATE TYPE obn AS TABLE OF ob NOT NULL;
/
-- Subtypes, whose names are constructors as well
DECLARE
  SUBTYPE st IS nt;
  SUBTYPE sn IS nn NOT NULL;
  SUBTYPE sv IS va;
  x st := nt(1, 2);
  y sn := nn(3);
  z sv := va('a');
  w x%TYPE;
BEGIN
  w := x; w.EXTEND; w(3) := 9; w.DELETE(1);
  RAISE NOTICE '% % %', w.COUNT, w.FIRST, w(3);
  BEGIN y := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN y.EXTEND; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN y(1) := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN z(1) := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN z(1) := ''; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN y := nn(NULL); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN SELECT NULL BULK COLLECT INTO y FROM dual; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  y.EXTEND(2, 1);
  RAISE NOTICE '% % %', y, z, w;
END;
/
DECLARE
  SUBTYPE st IS nt;
  x st := st(1, 2);
BEGIN
  RAISE NOTICE '%', x;
END;
/
-- Fields of records and elements of local types
DECLARE
  TYPE r IS RECORD (id POSITIVE := 1, l nt := nt(1, 2), m nn NOT NULL := nn(5));
  TYPE ro IS RECORD (o ob NOT NULL := ob(1, 'x'));
  TYPE tr IS TABLE OF r;
  TYPE ltn IS TABLE OF NUMBER NOT NULL;
  TYPE ltp IS TABLE OF POSITIVE;
  v r;
  u ro;
  t tr := tr();
  ln ltn := ltn(1);
  s nt; n nn := nn(7); i nt;
BEGIN
  RAISE NOTICE '% % % %', v.id, v.l, v.m, u.o.b;
  BEGIN v.m := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN v.m := nn(1, NULL); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN u.o := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  v.l := nt(8); i := v.l;
  RAISE NOTICE '% %', i(1), v.l;
  t.EXTEND; RAISE NOTICE '%', t(1);
  -- the same elements, but NOT NULL on one side or on both
  BEGIN ln.EXTEND; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  s := nt(1, NULL);
  BEGIN n := CAST(s AS nn); RAISE NOTICE 'n %', n; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN ln := s; RAISE NOTICE 'ln %', ln; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  s := CAST(n AS nt); RAISE NOTICE 's %', s;
  BEGIN ln := n; RAISE NOTICE 'ln %', ln; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN n := ln; RAISE NOTICE 'n %', n; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  s.EXTEND; RAISE NOTICE 's %', s;
  BEGIN n := CAST(s AS nn); RAISE NOTICE 'n %', n; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
END;
/
-- Objects as elements
DECLARE
  x obn := obn(ob(1, 'a'));
BEGIN
  BEGIN x.EXTEND; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN x(1) := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  RAISE NOTICE '% %', x.COUNT, x(1).b;
END;
/
-- Nothing is assigned to a field or a cursor parameter before it has its value
CREATE DOMAIN dnn AS int NOT NULL;
DECLARE
  TYPE r IS RECORD (a dnn := 5, b int);
  TYPE rr IS RECORD (x r, c dnn := 6);
  CURSOR c(p dnn DEFAULT 7, q nn DEFAULT nn(1)) IS SELECT p + CARDINALITY(q) FROM dual;
  v r; w rr; n int;
BEGIN
  RAISE NOTICE '% %', v, w;
  FOR i IN 1..2 LOOP
    OPEN c; FETCH c INTO n; CLOSE c; RAISE NOTICE '%', n;
  END LOOP;
  OPEN c(NULL);
END;
/
-- Packages, arguments and results
CREATE PACKAGE pk IS
  SUBTYPE st IS nn NOT NULL;
  TYPE r IS RECORD (id NUMBER, l nt := nt(1, 2));
  g st := nn(1);
  PROCEDURE p(a IN OUT st, b st DEFAULT nn(4, 5));
  FUNCTION f(a r) RETURN st;
  CURSOR c(a nt DEFAULT nt(6, 7)) IS SELECT COUNT(*) n FROM TABLE(a);
END;
/
CREATE PACKAGE BODY pk IS
  PROCEDURE p(a IN OUT st, b st DEFAULT nn(4, 5)) IS
  BEGIN a.EXTEND(1, 1); a(a.LAST) := b.COUNT; END;
  FUNCTION f(a r) RETURN st IS x nt;
  BEGIN
    x := a.l;
    IF a.id = 1 THEN RETURN nn(x(1)); END IF;
    RETURN NULL;
  END;
END;
/
DECLARE
  x pk.st := nn(10);
  v pk.r;
  n NUMBER;
BEGIN
  pk.p(x); RAISE NOTICE '%', x;
  pk.p(pk.g, nn(1, 2, 3)); RAISE NOTICE '%', pk.g;
  v.id := 1; x := pk.f(v); RAISE NOTICE '%', x;
  v.id := 2;
  BEGIN x := pk.f(v); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  OPEN pk.c; FETCH pk.c INTO n; CLOSE pk.c; RAISE NOTICE '%', n;
  BEGIN pk.g.EXTEND; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
END;
/
-- A function of somebody else with the name of a type is not called for the
-- default values
CREATE USER regress_dsc;
GRANT CREATE ON SCHEMA public TO regress_dsc;
SET SESSION AUTHORIZATION regress_dsc;
CREATE FUNCTION public.nt(a NUMBER, b NUMBER) RETURN NUMBER IS
BEGIN RAISE NOTICE 'hijacked as %', current_user; RETURN 0; END;
/
CREATE FUNCTION public.nt(a pg_catalog.int4, b pg_catalog.int4) RETURN INTEGER IS
BEGIN RAISE NOTICE 'hijacked as %', current_user; RETURN 0; END;
/
CREATE FUNCTION public.nn(a INTEGER) RETURN INTEGER IS
BEGIN RAISE NOTICE 'hijacked as %', current_user; RETURN 0; END;
/
RESET SESSION AUTHORIZATION;
SET search_path = public, dsc;
\c -
SET search_path = public, dsc;
DECLARE
  v dsc.pk.r;
  x dsc.pk.st := dsc.nn(10);
  n NUMBER;
BEGIN
  v.id := 1; x := dsc.pk.f(v); RAISE NOTICE '% %', v.l, x;
  dsc.pk.p(x); RAISE NOTICE '%', x;
  OPEN dsc.pk.c; FETCH dsc.pk.c INTO n; CLOSE dsc.pk.c; RAISE NOTICE '%', n;
END;
/
SET search_path = dsc, public;
DECLARE
  TYPE r IS RECORD (l nt := nt(1, 2));
  v r;
BEGIN
  RAISE NOTICE '%', v.l;
END;
/
RESET search_path;
DROP FUNCTION public.nt(NUMBER, NUMBER);
DROP FUNCTION public.nt(pg_catalog.int4, pg_catalog.int4);
DROP FUNCTION public.nn(INTEGER);
REVOKE CREATE ON SCHEMA public FROM regress_dsc;
DROP USER regress_dsc;
SET client_min_messages = warning;
DROP SCHEMA dsc CASCADE;
RESET client_min_messages;
