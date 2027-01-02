--
-- Collections of collections, and collections in records in collections
--
CREATE TYPE nc_st AS TABLE OF int;
/
CREATE TYPE nc_sst AS TABLE OF nc_st;
/
CREATE TYPE nc_so AS OBJECT (x int, c nc_st);
/
CREATE TABLE nc_e (id int, name varchar2(20));
INSERT INTO nc_e VALUES (1, 'a'), (2, 'b'), (3, 'c'), (4, 'd');
-- nested tables of nested tables, and all methods
DECLARE
  TYPE t1 IS TABLE OF int; TYPE t2 IS TABLE OF t1; TYPE t3 IS TABLE OF t2;
  a t2 := t2(t1(1, 2), t1(3)); b t1; c t3 := t3(a, t2()); d t2;
BEGIN
  RAISE NOTICE '% % % % %', a.count, a(1).count, a(1)(2), a(2)(1), a;
  a(1)(2) := 22; a(2).extend(2); a(2)(3) := 33; a.extend; a(3) := t1(7, 8, 9);
  RAISE NOTICE '% % % % %', a(1)(2), a(2).count, a(2)(3), a(3).last, a(2)(2) IS NULL;
  a(3).delete(2); RAISE NOTICE '% % % %', a(3).count, a(3).next(1), a(3).prior(3), a(3).exists(2);
  b := a(3); RAISE NOTICE '% % %', b.count, b.next(1), b.exists(2);
  -- the copies are independent
  RAISE NOTICE '% % %', c(1)(1)(2), c(1)(2).count, c(2).count;
  c(2).extend; c(2)(1) := t1(5); c(2)(1)(1) := c(2)(1)(1) + 1; RAISE NOTICE '%', c(2)(1)(1);
  d := a; d(1)(1) := 100; RAISE NOTICE '% %', a(1)(1), d(1)(1);
  d := c(1); RAISE NOTICE '% %', d(1)(2), d.count;
  a(3).extend(2, 1); RAISE NOTICE '% %', a(3).count, a(3)(5);
  a(3).delete(1, 4); RAISE NOTICE '% %', a(3).first, a(3).last;
  a(1).trim; a(1).trim(1); RAISE NOTICE '%', a(1).count; a(2).delete; a.delete(1); RAISE NOTICE '% % %', a.count, a.first, a(2).count;
  a(2) := NULL; RAISE NOTICE '% %', a(2) IS NULL, a.count;
END;
/
-- associative arrays: an inner one is there as soon as it is assigned to
DECLARE
  TYPE t1 IS TABLE OF int INDEX BY varchar2(10); TYPE t2 IS TABLE OF t1 INDEX BY varchar2(10);
  TYPE nt IS TABLE OF int; TYPE t4 IS TABLE OF nt INDEX BY PLS_INTEGER;
  a t2; k varchar2(10); w t4;
BEGIN
  a('x')('y') := 1; a('x')('z') := 2; a('b')('c') := 3;
  k := a.first;
  WHILE k IS NOT NULL LOOP
    RAISE NOTICE '% % % %', k, a(k).count, a(k).first, a(k)(a(k).last); k := a.next(k);
  END LOOP;
  BEGIN RAISE NOTICE '%', a('q')('z'); EXCEPTION WHEN no_data_found THEN RAISE NOTICE 'no data, %', a.exists('q'); END;
  -- but not a nested table
  BEGIN w(1)(1) := 5; EXCEPTION WHEN no_data_found THEN RAISE NOTICE 'no data, %', w.count; END;
  BEGIN w(1).extend; EXCEPTION WHEN no_data_found THEN RAISE NOTICE 'no data, %', w.count; END;
  w(1) := NULL;
  BEGIN w(1).extend; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN w(1)(1) := 1; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '%', SQLERRM; END;
  w(1) := nt(); w(1).extend; w(1)(1) := 5; RAISE NOTICE '%', w(1)(1);
  a('x').delete('y'); RAISE NOTICE '%', a('x').count; a('n').delete; RAISE NOTICE '%', a.count;
END;
/
-- records on any level
DECLARE
  TYPE n IS TABLE OF int; TYPE r1 IS RECORD (c n, x int); TYPE t1 IS TABLE OF r1; TYPE r2 IS RECORD (t t1, y r1); v r2; w r2;
  TYPE ar IS TABLE OF r2 INDEX BY PLS_INTEGER; q ar;
BEGIN
  v.t := t1(); v.t.extend; v.t(1).c := n(1, 2, 3); v.t(1).c(2) := 9; v.t(1).c.extend; v.t(1).c(4) := 8;
  v.y.c := n(5); v.y.c.extend; v.y.c(2) := 6; v.y.x := 3;
  RAISE NOTICE '% % % % %', v.t.count, v.t(1).c.count, v.t(1).c(2), v.y.c(2), v.y.c.count;
  w := v; w.t(1).c(1) := 77; RAISE NOTICE '% %', v.t(1).c(1), w.t(1).c(1);
  FOR i IN v.t(1).c.first .. v.t(1).c.last LOOP RAISE NOTICE '%', v.t(1).c(i); END LOOP;
  q(5) := v; q(5).t(1).c.delete(1); q(5).y.c(1) := q(5).y.c(1) * 2; q(6).y.x := 1;
  RAISE NOTICE '% % % %', q(5).t(1).c.first, q(5).y.c(1), q(6).y.x, q(6).y.c IS NULL;
END;
/
-- a record variable with a collection
DECLARE
  TYPE t IS TABLE OF int; TYPE r IS RECORD (c t, d t, x int); v r; w r; n int; z t;
  PROCEDURE ch IS BEGIN v.c := t(9, 9, 9); END;
  FUNCTION f RETURN int IS BEGIN v.c(1) := v.c(1) + 100; RETURN 1; END;
  FUNCTION g RETURN int IS BEGIN v := NULL; RETURN 1; END;
BEGIN
  v.c := t(1, 2, 3); v.d := t(4); RAISE NOTICE '% % % %', v.c(1), v.d(1), v.c.count, v.c.last;
  v.x := 1; RAISE NOTICE '% %', v.c(1), v.d(1);
  v.c(1) := 5; RAISE NOTICE '% % %', v.c(1), v.c, v.d(1);
  v.d.extend; v.d(2) := 8; RAISE NOTICE '% % %', v.c(1), v.d(2), v;
  w := v; w.c(1) := 6; RAISE NOTICE '% %', v.c(1), w.c(1);
  ch; RAISE NOTICE '% %', v.c(1), v.d(2);
  RAISE NOTICE '%', v.c(1) + f() + v.c(1);
  RAISE NOTICE '%', v.c(f());
  SELECT t(3, 4), t(5), 1 INTO v FROM dual; RAISE NOTICE '% %', v.c(2), v.d(1);
  SELECT t(3, 5) INTO v.c FROM dual; RAISE NOTICE '% %', v.c(2), v.d(1);
  z := v.c; z(1) := 77; RAISE NOTICE '%', v.c(1); v.c := z; RAISE NOTICE '%', v.c(1);
  v.c.delete(1); RAISE NOTICE '% % %', v.c.exists(1), v.c.first, v.c.count; w := v; RAISE NOTICE '% %', w.c.first, w.c.exists(1);
  BEGIN v.c(1) := 3; v.c(7) := 1; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '% %', SQLERRM, v.c; END;
  BEGIN v.c(1) := 'x'; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '% %', SQLERRM, v.c; END;
  v := NULL;
  BEGIN RAISE NOTICE '%', v.c(1); EXCEPTION WHEN collection_is_null THEN RAISE NOTICE 'null'; END;
  BEGIN v.c(1) := 1; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE 'null'; END;
  BEGIN v.c.extend; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE 'null'; END;
  v.c := t(1, 2);
  BEGIN n := v.c(g()); RAISE NOTICE '%', n; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE 'null'; END;
END;
/
-- schema types, objects and %ROWTYPE
CREATE TABLE nc_t (a nc_st, b nc_sst, c nc_so);
DECLARE
  a nc_st := nc_st(1, 2, 3); b nc_sst; c nc_so; v nc_sst := nc_sst(nc_st(1, 2), nc_st(3)); x nc_t%ROWTYPE;
BEGIN
  v(1)(2) := 20; v(2).extend; v(2)(2) := 4; RAISE NOTICE '% % % %', v, v(2).count, v(1).last, v(1)(2);
  -- no gaps in a table
  a.delete(2); b := nc_sst(a, nc_st(5)); c := nc_so(1, a); RAISE NOTICE '% % %', b(1).exists(2), b(1)(3), c.c.last;
  INSERT INTO nc_t VALUES (a, b, c); b.delete(2); INSERT INTO nc_t VALUES (NULL, b, NULL);
  SELECT * INTO x FROM nc_t q WHERE q.a IS NOT NULL;
  RAISE NOTICE '% % % %', x.a.last, x.b(1).last, x.c.c.last, x.b(1)(2);
  x.b(1)(2) := 4; x.c.c(1) := 2; x.c.c.extend; x.a.trim; RAISE NOTICE '%', x;
  FOR r IN (SELECT * FROM nc_t q WHERE q.a IS NOT NULL) LOOP RAISE NOTICE '% % % %', r.a(2), r.b(1)(1), r.b.count, r.c.c(1); END LOOP;
END;
/
SELECT * FROM nc_t;
SELECT b.column_value FROM nc_t t, TABLE(t.b) b WHERE t.a IS NULL;
-- the rows of a trigger
CREATE TRIGGER nc_tr BEFORE INSERT OR UPDATE ON nc_t FOR EACH ROW WHEN (new.a IS NOT NULL) DECLARE n int; BEGIN
  n := :new.a(1); RAISE NOTICE '% % % %', n, :new.a.count, :new.b(1)(1), :new.c.c.last;
  :new.a.extend; :new.a(:new.a.last) := :new.a(1) + 10; :new.b(1)(2) := 0; SELECT 77 INTO :new.c.c(1) FROM dual;
  IF updating THEN RAISE NOTICE '%', :old.a(2); END IF;
END;
/
INSERT INTO nc_t VALUES (nc_st(1, 2), nc_sst(nc_st(3, 4)), nc_so(5, nc_st(6, 7, 8)));
UPDATE nc_t t SET a = nc_st(5) WHERE (t.c).x = 5;
SELECT * FROM nc_t t WHERE (t.c).x = 5;
CREATE TRIGGER nc_tr2 BEFORE DELETE ON nc_t FOR EACH ROW BEGIN :old.a(1) := 1; END;
/
DROP TRIGGER nc_tr ON nc_t;
-- the variables of a compound trigger stay
CREATE TRIGGER nc_ctr FOR INSERT ON nc_t COMPOUND TRIGGER
  TYPE t IS TABLE OF int; TYPE tt IS TABLE OF t; g tt := tt();
  BEFORE EACH ROW IS BEGIN
    g.extend; g(g.last) := t(:new.a(1)); g(g.last).extend; SELECT :new.a.count INTO g(g.last)(2) FROM dual;
    :new.a(1) := :new.a(1) + 1;
  END BEFORE EACH ROW;
  AFTER STATEMENT IS BEGIN RAISE NOTICE '% %', g, g(g.last)(1); END AFTER STATEMENT;
END;
/
INSERT INTO nc_t(a) SELECT nc_st(i, i) FROM generate_series(1, 3) i;
SELECT t.a FROM nc_t t WHERE t.b IS NULL;
-- BULK COLLECT and FORALL
DECLARE
  TYPE t1 IS TABLE OF PLS_INTEGER; TYPE t2 IS TABLE OF t1; TYPE r IS RECORD (c t1, d t1); TYPE ta IS TABLE OF r INDEX BY PLS_INTEGER;
  TYPE ts IS TABLE OF nc_st;
  a t2 := t2(NULL, t1()); v r; w ta; s ts;
BEGIN
  SELECT id BULK COLLECT INTO a(1) FROM nc_e; RAISE NOTICE '% %', a(1).count, a(2).count;
  SELECT id, id * 2 BULK COLLECT INTO v.c, v.d FROM nc_e; RAISE NOTICE '% %', v.c, v.d;
  SELECT id BULK COLLECT INTO w(7).d FROM nc_e; RAISE NOTICE '% %', w(7).d.count, w(7).c IS NULL;
  SELECT nc_st(id, 5) BULK COLLECT INTO s FROM nc_e; RAISE NOTICE '% %', s.count, s(2)(1);
  FORALL i IN 1 .. v.c.count
    UPDATE nc_e SET name = v.c(i) || '-' || a(1)(i) WHERE id = v.c(i) RETURNING id BULK COLLECT INTO a(2);
  RAISE NOTICE '%', a(2);
  a(2).delete(2);
  FORALL i IN INDICES OF a(2) UPDATE nc_e SET name = 'u' WHERE id = a(2)(i);
  RAISE NOTICE '%', SQL%ROWCOUNT;
  w(7).d.trim(2);
  FORALL i IN VALUES OF w(7).d UPDATE nc_e SET name = 'w' WHERE id = v.c(i);
  RAISE NOTICE '%', SQL%ROWCOUNT;
  a(1).delete;
  BEGIN FORALL i IN INDICES OF a(1) DELETE FROM nc_e WHERE id = a(1)(i); RAISE NOTICE '%', SQL%ROWCOUNT; END;
END;
/
SELECT * FROM nc_e ORDER BY id;
-- packages
CREATE PACKAGE nc_pk IS
  TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; TYPE va IS VARRAY(5) OF t2;
  TYPE tt IS TABLE OF t INDEX BY varchar2(5); TYPE r IS RECORD (x int, c t, m tt); TYPE tr IS TABLE OF r INDEX BY PLS_INTEGER;
  v r; a tt; l tr; cst CONSTANT t := t(1, 2);
  PROCEDURE p(x IN OUT tt);
  FUNCTION f(i int) RETURN r;
  FUNCTION g(n int) RETURN t2;
  FUNCTION h(x t2, i int, j int) RETURN int;
END;
/
CREATE PACKAGE BODY nc_pk IS
  priv tr;
  PROCEDURE p(x IN OUT tt) IS BEGIN x('a')(1) := 55; x('z') := t(7); END;
  FUNCTION f(i int) RETURN r IS BEGIN priv(i).c := t(i, i + 1); RETURN priv(i); END;
  FUNCTION g(n int) RETURN t2 IS
    r t2 := t2();
  BEGIN
    FOR i IN 1..n LOOP
      r.extend; r(i) := t();
      FOR j IN 1..i LOOP r(i).extend; r(i)(j) := i * j; END LOOP;
    END LOOP;
    RETURN r;
  END;
  FUNCTION h(x t2, i int, j int) RETURN int IS BEGIN RETURN x(i)(j); END;
END;
/
DECLARE q nc_pk.tt; z nc_pk.r; BEGIN
  nc_pk.v.c := nc_pk.t(1, 2); nc_pk.v.c(2) := 3; nc_pk.v.c.extend; RAISE NOTICE '% % %', nc_pk.v.c.count, nc_pk.v.c(2), nc_pk.v.c.last;
  nc_pk.a('a') := nc_pk.t(5); nc_pk.a('a')(1) := 6; RAISE NOTICE '% %', nc_pk.a('a')(1), nc_pk.a.first;
  nc_pk.p(nc_pk.a); RAISE NOTICE '% %', nc_pk.a('a')(1), nc_pk.a('z').count;
  q := nc_pk.a; q.delete('a'); RAISE NOTICE '% %', q.count, nc_pk.a.count;
  nc_pk.l(3).c := nc_pk.t(1); nc_pk.l(3).m('k') := nc_pk.t(2, 3); RAISE NOTICE '% %', nc_pk.l(3).m('k')(2), nc_pk.l(3).m.first;
  z := nc_pk.f(4); RAISE NOTICE '%', z.c(2);
END;
/
DECLARE x nc_pk.t2 := nc_pk.g(4); v nc_pk.va := nc_pk.va(x, nc_pk.g(2)); BEGIN
  RAISE NOTICE '% % %', x(4)(3), nc_pk.h(x, 3, 3), nc_pk.h(nc_pk.g(3), 3, 2);
  RAISE NOTICE '% % %', v(2).count, v(1)(4)(4), x;
END;
/
BEGIN RAISE NOTICE '% %', nc_pk.v.c(2), nc_pk.a('a')(1); nc_pk.cst(1) := 4; END;
/
SELECT nc_pk.g(2) FROM dual;
-- the result of a function
CREATE FUNCTION nc_f RETURN nc_st IS BEGIN RETURN nc_st(7, 8); END;
/
CREATE FUNCTION nc_fo RETURN nc_so IS BEGIN RETURN nc_so(1, nc_st(4, 5, 6)); END;
/
BEGIN
  RAISE NOTICE '% % %', nc_f()(2), nc_f().count, nc_f().next(1);
  RAISE NOTICE '% % %', nc_fo().c(2), nc_fo().c.count, nc_fo().x;
  RAISE NOTICE '% % %', nc_pk.g(3)(2)(1), nc_pk.g(3)(3).count, nc_pk.g(2).last;
END;
/
-- this is not the aggregate
SELECT nc_f().count FROM dual;
BEGIN RAISE NOTICE '%', nc_pk.f(1).c.count; END;
/
SELECT abs(1)(2) FROM dual;
-- queries
DECLARE
  TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1, 2), t(3, 4)); x int; y int;
  CURSOR c(n int) IS SELECT a(n)(2) AS v, a(1).count AS k FROM dual;
BEGIN
  OPEN c(2); FETCH c INTO x, y; RAISE NOTICE '% %', x, y; CLOSE c;
  FOR q IN c(1) LOOP RAISE NOTICE '%', q.v; END LOOP;
  FOR q IN (SELECT column_value v FROM TABLE(a(2)) ORDER BY 1) LOOP RAISE NOTICE '%', q.v; END LOOP;
  SELECT count(*) INTO x FROM nc_e WHERE id MEMBER OF a(2); RAISE NOTICE '%', x;
END;
/
-- constraints
DECLARE TYPE va IS VARRAY(2) OF int NOT NULL; TYPE t IS TABLE OF va; a t := t(va(1, 2)); BEGIN
  BEGIN a(1).extend; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN a(1)(1) := NULL; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN a(1)(3) := 1; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN a(NULL)(1) := 1; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN a(1)(NULL) := 1; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN a(7)(1) := 1; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  RAISE NOTICE '% %', a(1).limit, a;
END;
/
DECLARE
  SUBTYPE s IS PLS_INTEGER RANGE 1..5; TYPE i IS TABLE OF s INDEX BY s; TYPE o IS TABLE OF i INDEX BY PLS_INTEGER; a o;
  TYPE rd IS RECORD (x int := 7, y int NOT NULL := 8); TYPE td IS TABLE OF rd; TYPE ttd IS TABLE OF td; d ttd := ttd(td());
BEGIN
  a(1)(2) := 3; RAISE NOTICE '%', a(1)(2);
  BEGIN a(1)(2) := 6; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN a(1)(7) := 3; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', SQLERRM; END;
  RAISE NOTICE '% %', a(1)(2), a(1).count;
  d(1).extend; RAISE NOTICE '%', d(1)(1).x;
  BEGIN d(1)(1).y := NULL; EXCEPTION WHEN OTHERS THEN RAISE NOTICE '% %', SQLERRM, d(1)(1).y; END;
END;
/
-- comparisons: the order of the elements doesn't matter
DECLARE
  TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t := t(1, 2); b t := t(2, 1); z t := t(1, NULL); c t2 := t2(t(1, 2)); d t2;
BEGIN
  RAISE NOTICE '% % % % %', a = b, a <> b, a IN (t(3), b), a = z, t(1) = a;
  RAISE NOTICE '%', c(1) = b; d := c MULTISET UNION c; RAISE NOTICE '%', d;
  RAISE NOTICE '%', c = d;
END;
/
DECLARE TYPE t IS TABLE OF int INDEX BY int; c t; BEGIN RAISE NOTICE '%', c = c; END;
/
DECLARE TYPE t IS TABLE OF int; c t := t(1); BEGIN RAISE NOTICE '%', c < c; END;
/
DECLARE TYPE t IS VARRAY(3) OF int; c t := t(1); BEGIN RAISE NOTICE '%', c = t(1); END;
/
SELECT 1 FROM dual WHERE nc_sst(nc_st(1, 2)) = nc_sst(nc_st(2, 1));
-- errors
DECLARE TYPE t IS TABLE OF int; a t; BEGIN a(1)(2) := 1; END;
/
DECLARE TYPE t IS TABLE OF int; a t := t(1); BEGIN RAISE NOTICE '%', a(1)(2); END;
/
DECLARE TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); BEGIN RAISE NOTICE '%', a(1).foo; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); BEGIN a(1).foo := 2; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); BEGIN a(1).count := 2; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); BEGIN a().extend; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE u IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); BEGIN a(1) := u(1); END;
/
DECLARE TYPE t IS TABLE OF int; TYPE u IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); b u; BEGIN b := a(1); END;
/
DECLARE TYPE t IS TABLE OF int; TYPE u IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(t(1)); b u; BEGIN SELECT a(1) INTO b FROM dual; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE u IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2 := t2(u(1)); BEGIN NULL; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2; BEGIN SELECT nc_st(id) BULK COLLECT INTO a FROM nc_e; END;
/
DECLARE TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; a t2; BEGIN a(1)(1) := 1; END;
/
CREATE PACKAGE nc_pp IS TYPE t IS TABLE OF int; TYPE t2 IS TABLE OF t; FUNCTION f RETURN t2 PIPELINED; END;
/
-- a changed type
CREATE TABLE nc_c (a nc_so, b int);
CREATE PROCEDURE nc_ch(alt boolean) IS v nc_c%ROWTYPE; BEGIN
  v.a.x := 1; v.a.c := nc_st(1); RAISE NOTICE '%', v;
  IF alt THEN EXECUTE IMMEDIATE 'DROP TABLE nc_c'; EXECUTE IMMEDIATE 'CREATE TABLE nc_c (a int, b int)'; END IF;
END;
/
CALL nc_ch(false); CALL nc_ch(true); CALL nc_ch(false);
DROP PROCEDURE nc_ch;
-- A deleted element stays deleted if the elements have a length or a precision.
-- Only a query and a table number the elements again.
CREATE TYPE cc_nt AS TABLE OF NUMBER(5,2);
CREATE TYPE cc_va AS VARRAY(5) OF VARCHAR2(5);
CREATE TYPE cc_ob AS OBJECT (k NUMBER(3), c cc_nt);
/
CREATE TABLE cc_tab (id NUMBER, c cc_nt) NESTED TABLE c STORE AS cc_tab_c;
CREATE PACKAGE cc IS
  TYPE t IS TABLE OF NUMBER(5,2); TYPE tt IS TABLE OF t; TYPE vs IS TABLE OF VARCHAR2(3); TYPE vl IS TABLE OF VARCHAR2(10); TYPE aa IS TABLE OF NUMBER(5,2) INDEX BY PLS_INTEGER; TYPE ast IS TABLE OF VARCHAR2(5) INDEX BY VARCHAR2(5);
  PROCEDURE show(n VARCHAR2, x t); PROCEDURE i(x IN t); PROCEDURE o(x OUT t); PROCEDURE io(x IN OUT t);
  PROCEDURE no(x IN OUT NOCOPY t);
END;
/
CREATE PACKAGE BODY cc IS
  PROCEDURE show(n VARCHAR2, x t) IS
  BEGIN RAISE NOTICE '%: count % first % next(1) % last % exists(2) % exists(3) %', n, x.COUNT, x.FIRST, x.NEXT(1), x.LAST, x.EXISTS(2), x.EXISTS(3); END;
  PROCEDURE i(x IN t) IS y t := x; BEGIN show('in', x); show('copy of in', y); END;
  PROCEDURE o(x OUT t) IS BEGIN x := t(1, 2, 3, 4); x.DELETE(2); x.DELETE(4); END;
  PROCEDURE io(x IN OUT t) IS BEGIN show('in out', x); x.DELETE(1); END;
  PROCEDURE no(x IN OUT NOCOPY t) IS BEGIN x.DELETE(3); END;
END;
/
DECLARE a cc.t := cc.t(1, 2, 3); b cc.t; n cc.tt := cc.tt(cc.t(1, 2, 3), cc.t(4)); m cc.tt; BEGIN
  a.DELETE(2); b := a; cc.show('b := a', b); a := b; cc.show('a := b', a);
  b(3) := 7; cc.show('a after change of b', a); RAISE NOTICE '% %', a(3), b(3);
  a := cc.t(1, 2, 3); a.DELETE(3); b := a; cc.show('last deleted', b); b.EXTEND; b(b.LAST) := 9; RAISE NOTICE 'extended: last % %', b.LAST, b.COUNT;
  n(1).DELETE(2); m := n; cc.show('nested', m(1)); m(2) := m(1); cc.show('nested element', m(2)); n.DELETE(1); m := n; RAISE NOTICE 'outer: % % %', m.COUNT, m.FIRST, m.EXISTS(1);
  a := cc.t(1, 2, 3); a.DELETE; b := a; RAISE NOTICE 'empty: % %', b.COUNT, b.FIRST;
END;
/
DECLARE a cc.t := cc.t(1, 2, 3); b cc.t; BEGIN a.DELETE(2); cc.i(a); cc.o(b); cc.show('out', b); cc.io(a); cc.show('after in out', a); cc.no(a); cc.show('after nocopy', a);
  BEGIN RAISE NOTICE '%', b(2); EXCEPTION WHEN NO_DATA_FOUND THEN RAISE NOTICE 'no data found'; END; END;
/
DECLARE v cc_va := cc_va('a', 'b', 'c'); w cc_va; a cc.aa; b cc.aa; s cc.ast; s2 cc.ast; BEGIN
  w := v; w.TRIM; w.EXTEND(2); RAISE NOTICE 'varray % % %', w.COUNT, w.LAST, v.COUNT;
  BEGIN v.DELETE(2); EXCEPTION WHEN OTHERS THEN RAISE NOTICE 'varray delete: %', SQLERRM; END;
  a(10) := 1; a(20) := 2; a(30) := 3; a.DELETE(20); b := a; RAISE NOTICE 'assoc % % % %', b.COUNT, b.FIRST, b.NEXT(10), b.EXISTS(20);
  s('x') := 'one'; s('y') := 'two'; s.DELETE('x'); s2 := s; RAISE NOTICE 'assoc string % %', s2.COUNT, s2.FIRST; END;
/
DECLARE x cc_nt := cc_nt(1, 2, 3); y cc_nt; o cc_ob; p cc_ob; BEGIN
  x.DELETE(2); y := x; RAISE NOTICE 'schema type % % %', y.COUNT, y.NEXT(1), y.EXISTS(2);
  o := cc_ob(1, x); RAISE NOTICE 'object % % %', o.c.COUNT, o.c.NEXT(1), o.c.EXISTS(2); p := o; RAISE NOTICE 'object copy % % %', p.c.COUNT, p.c.NEXT(1), p.c.EXISTS(2);
  o.c.DELETE(1); p := o; RAISE NOTICE 'object delete % % %', p.c.COUNT, p.c.FIRST, p.c.EXISTS(3);
  INSERT INTO cc_tab VALUES (1, x); SELECT c INTO y FROM cc_tab WHERE id = 1; RAISE NOTICE 'from the table % % % %', y.COUNT, y.NEXT(1), y.LAST, y(2);
  UPDATE cc_tab SET c = x WHERE id = 1 RETURNING c INTO y; RAISE NOTICE 'returning % % %', y.COUNT, y.NEXT(1), y.LAST;
  SELECT CAST(x AS cc_nt) INTO y FROM dual; RAISE NOTICE 'through a query % % %', y.COUNT, y.NEXT(1), y.LAST;
  SELECT COUNT(*) INTO o.k FROM TABLE(x); RAISE NOTICE 'TABLE() %', o.k; END;
/
DECLARE c SYS_REFCURSOR; b cc.vs; l cc.vl := cc.vl('abc', 'de'); n cc.t; CURSOR k IS SELECT LEVEL / 3 FROM dual CONNECT BY LEVEL <= 4; BEGIN
  OPEN k; FETCH k BULK COLLECT INTO n LIMIT 3; CLOSE k; RAISE NOTICE 'bulk %', n; n.DELETE(2); cc.show('bulk', n);
  OPEN c FOR SELECT 'abcd' FROM dual; BEGIN FETCH c BULK COLLECT INTO b; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE 'bulk too long: % %', SQLCODE, SQLERRM; END; CLOSE c;
  BEGIN SELECT 1000 * LEVEL BULK COLLECT INTO n FROM dual CONNECT BY LEVEL <= 2; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE 'bulk number: %', SQLERRM; END; END;
/
-- a conversion that fails doesn't change the target
DECLARE a cc.vs := cc.vs('a', 'b', 'c'); q cc.t := cc.t(1, 2, 3); BEGIN
  a.DELETE(2); BEGIN a := cc.vs('x', 'toolong', 'z'); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE 'constructor: % %', SQLCODE, SQLERRM; END; RAISE NOTICE '% % %', a, a.COUNT, a.EXISTS(2);
  q.DELETE(2); BEGIN q := cc.t(1, 99999, 3); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE 'number: % %', SQLCODE, SQLERRM; END; RAISE NOTICE '% % %', q, q.COUNT, q.EXISTS(2);
  BEGIN a(1) := 'toolong'; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE 'element: %', SQLERRM; END; RAISE NOTICE '% %', a(1), a.EXISTS(2); END;
/
-- another type with the same elements is an error
DECLARE a cc.vs := cc.vs('a'); l cc.vl; BEGIN l := a; RAISE NOTICE 'accepted %', l; END;
/
DROP PACKAGE cc;
DROP TABLE cc_tab;
DROP TYPE cc_ob;
DROP TYPE cc_nt;
DROP TYPE cc_va;
DROP TABLE nc_c, nc_t, nc_e;
DROP FUNCTION nc_f; DROP FUNCTION nc_fo;
DROP PACKAGE nc_pk;
DROP TYPE nc_so; DROP TYPE nc_sst; DROP TYPE nc_st;
