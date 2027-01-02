--
-- Collection variables: bounds, sparse and uninitialized collections, methods,
-- predefined exceptions, transfer between routines
--

-- every error has the SQLCODE of Oracle
DECLARE
  TYPE nt IS TABLE OF number;
  TYPE va IS VARRAY(3) OF number;
  u nt;
  e nt := nt();
  x nt := nt(10, 20, 30);
  v va := va(1, 2);
  n number;
BEGIN
  BEGIN n := u.count; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := u(1); EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN u(1) := 1; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN u.extend; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN u.delete(NULL); EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := u.limit; EXCEPTION WHEN collection_is_null THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  RAISE NOTICE 'exists on an uninitialized collection: %', u.exists(1);
  BEGIN n := e(1); EXCEPTION WHEN subscript_beyond_count THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := x(4); EXCEPTION WHEN subscript_beyond_count THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN x(4) := 1; EXCEPTION WHEN subscript_beyond_count THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN x.trim(4); EXCEPTION WHEN subscript_beyond_count THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := x(0); EXCEPTION WHEN subscript_outside_limit THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN x(-1) := 1; EXCEPTION WHEN subscript_outside_limit THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := v(4); EXCEPTION WHEN subscript_outside_limit THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN v.extend(2); EXCEPTION WHEN subscript_outside_limit THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := v(3); EXCEPTION WHEN subscript_beyond_count THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN n := x(NULL); EXCEPTION WHEN value_error THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN x(NULL) := 1; EXCEPTION WHEN value_error THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN x.extend(NULL); EXCEPTION WHEN value_error THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  BEGIN v := va(1, 2, 3, 4); EXCEPTION WHEN subscript_outside_limit THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  x.delete(2);
  BEGIN n := x(2); EXCEPTION WHEN no_data_found THEN RAISE NOTICE '% %', sqlcode, sqlerrm; END;
  RAISE NOTICE '% elements left', x.count;
END;
/

-- methods, with all their arguments
DECLARE
  TYPE nt IS TABLE OF varchar2(10);
  TYPE va IS VARRAY(5) OF int;
  x nt := nt('a', 'b', 'c');
  v va := va(1, 2);
  PROCEDURE show(what varchar2) IS
    i int := x.first;
    s varchar2(200);
  BEGIN
    WHILE i IS NOT NULL LOOP
      s := s || ' ' || i || '=' || nvl(x(i), 'null');
      i := x.next(i);
    END LOOP;
    RAISE NOTICE '%: count % first % last %:%', what, x.count, x.first, x.last, s;
  END;
BEGIN
  RAISE NOTICE 'limits % %', x.limit, v.limit;
  x.extend;            show('extend');
  x.extend(2);         show('extend(2)');
  x.extend(2, 1);      show('extend(2, 1)');
  x.extend(0);         show('extend(0)');
  x.delete(2, 4);      show('delete(2, 4)');
  x.delete(5, 4);      show('delete(5, 4)');
  x.delete(NULL);      show('delete(null)');
  x.delete(1, NULL);   show('delete(1, null)');
  x.delete(100);       show('delete(100)');
  x.delete(8);         show('delete(8)');
  x.extend;            show('extend after deleting the last');
  x(8) := 'back';      show('assigned to a deleted element');
  x(2) := x(1);        show('and another one');
  x.trim(2);           show('trim(2)');
  x.trim();            show('trim()');
  RAISE NOTICE 'next % %, prior % %', x.next(0), x.next(2), x.prior(5), x.prior(1);
  RAISE NOTICE 'exists % % %', x.exists(1), x.exists(3), x.exists(NULL);
  BEGIN x.extend(1, 3); EXCEPTION WHEN no_data_found THEN RAISE NOTICE '%', sqlerrm; END;
  x.delete;            show('delete');
  x.extend;            show('extend after delete');
  v.extend(3, 2);
  RAISE NOTICE 'varray % % %', v.count, v(5), v.limit;
  BEGIN v.delete(1); EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', sqlerrm; END;
  BEGIN v.delete(1, 2); EXCEPTION WHEN OTHERS THEN RAISE NOTICE '%', sqlerrm; END;
  v.delete;
  RAISE NOTICE 'varray %', v.count;
END;
/

DECLARE
  TYPE nt IS TABLE OF int;
  x nt := nt(1);
BEGIN
  x.trim(1, 1);
END;
/
DECLARE
  TYPE nt IS TABLE OF int;
  x CONSTANT nt := nt(1);
BEGIN
  x.extend;
END;
/

-- subscripts and values are full expressions
DECLARE
  TYPE nt IS TABLE OF number;
  x nt := nt(1, 2, 3);
  y nt;
  n number;
BEGIN
  x(x(x.first) + 1) := x(3) * (2 + x.count);
  x(2.6) := (SELECT count(*) FROM pg_class WHERE relname = 'pg_class');
  SELECT 5 INTO n FROM dual;
  x(2) := x(2) + sql%rowcount;
  y := x;
  y(1) := 100;
  RAISE NOTICE '% % %, %', x(1), x(2), x(3), y(1);
  y := CASE WHEN x.count = 3 THEN x ELSE nt() END;
  RAISE NOTICE '%', y(1);
  <<b>>
  DECLARE
    z nt := nt(5);
  BEGIN
    b.z(1) := 6;
    b.z.extend(2, 1);
    RAISE NOTICE '% % %', b.z.count, b.z(3), b.z.last;
  END;
END;
/

-- a sparse collection stays sparse when it is passed on
CREATE PACKAGE coll_ops AS
  TYPE nt IS TABLE OF number;
  TYPE va IS VARRAY(3) OF varchar2(10);
  g nt := nt(10, 20);
  gv va := va('x');
  c CONSTANT nt := nt(1);
  PROCEDURE show(p nt);
  PROCEDURE change(p IN OUT nt);
  PROCEDURE fill(p OUT nt);
  FUNCTION make RETURN nt;
END;
/
CREATE PACKAGE BODY coll_ops AS
  PROCEDURE show(p nt) IS
    s varchar2(100);
  BEGIN
    FOR i IN nvl(p.first, 1) .. nvl(p.last, 0) LOOP
      IF p.exists(i) THEN s := s || ' ' || i || '=' || p(i); END IF;
    END LOOP;
    RAISE NOTICE 'count %:%', p.count, s;
  END;
  PROCEDURE change(p IN OUT nt) IS
  BEGIN
    p.extend;
    p(p.last) := 99;
    p.delete(1);
  END;
  PROCEDURE fill(p OUT nt) IS
  BEGIN
    RAISE NOTICE 'OUT argument is null: %', p IS NULL;
    p := nt(7, 8, 9);
    p.delete(2);
  END;
  FUNCTION make RETURN nt IS
    x nt := nt(1, 2, 3);
  BEGIN
    x.delete(3);
    x.delete(1);
    RETURN x;
  END;
END;
/
DECLARE
  x coll_ops.nt := coll_ops.nt(1, 2, 3);
BEGIN
  x.delete(2);
  coll_ops.show(x);
  coll_ops.change(x);
  coll_ops.show(x);
  coll_ops.fill(x);
  coll_ops.show(x);
  x := coll_ops.make();
  coll_ops.show(x);
  x.extend;
  RAISE NOTICE 'extend goes on after the deleted last element: %', x.last;
  coll_ops.show(coll_ops.make());
END;
/
DECLARE
  x coll_ops.nt := coll_ops.nt(1, 2, 3);
BEGIN
  x.delete(2);
  EXECUTE IMMEDIATE 'CALL coll_ops.change(:1)' USING IN OUT x;
  coll_ops.show(x);
END;
/

-- package variables from outside of the package
BEGIN
  RAISE NOTICE '% % %', coll_ops.g(2), coll_ops.g.count, coll_ops.g.exists(3);
  coll_ops.g(1) := 11;
  coll_ops.g.extend(2);
  coll_ops.g(4) := coll_ops.g(1) + coll_ops.g.last;
  coll_ops.g.delete(3);
  RAISE NOTICE '% %', coll_ops.g.next(2), coll_ops.g.prior(4);
  coll_ops.gv.extend;
  coll_ops.gv(2) := 'y';
  RAISE NOTICE '% % %', coll_ops.gv.limit, coll_ops.gv(2), coll_ops.gv.count;
  IF true THEN
    coll_ops.g.trim;
  END IF;
  coll_ops.g.trim;
  coll_ops.show(coll_ops.g);
END;
/
DECLARE
  x coll_ops.nt;
BEGIN
  x := coll_ops.g;
  x(1) := 12;
  coll_ops.g := x;
  coll_ops.show(coll_ops.g);
END;
/
BEGIN
  coll_ops.c.extend;
END;
/
BEGIN
  coll_ops.c(1) := 5;
END;
/

-- IN arguments are read-only
DECLARE
  TYPE nt IS TABLE OF int;
  PROCEDURE p(a nt) IS BEGIN a(1) := 5; END;
BEGIN
  p(nt(1));
END;
/
DECLARE
  TYPE nt IS TABLE OF int;
  PROCEDURE p(a nt) IS BEGIN a.extend; END;
BEGIN
  p(nt(1));
END;
/

-- a table column or query result is always dense
CREATE TABLE coll_ops_tab(a number[]);
DECLARE
  x coll_ops.nt := coll_ops.nt(1, NULL, 3, 4);
BEGIN
  x.delete(1);
  INSERT INTO coll_ops_tab VALUES (x);
  SELECT a INTO x FROM coll_ops_tab;
  RAISE NOTICE '% % %', x.count, x.first, x.last;
  x.delete(2);
  SELECT x INTO x FROM dual;
  RAISE NOTICE '% % %', x.count, x.first, x.last;
  RAISE NOTICE '%', x;
END;
/
SELECT a, a[2], array_length(a, 1), array_append(a, 5::number),
       a = ARRAY[NULL, 3, 4]::number[] AS eq
  FROM coll_ops_tab;
DROP TABLE coll_ops_tab;

-- errors inside a loop, and an outer collection changed by a subprogram
DECLARE
  TYPE nt IS TABLE OF number;
  x nt := nt();
  n int := 0;
  PROCEDURE remove(i int) IS BEGIN x.delete(i); END;
BEGIN
  FOR i IN 1 .. 1000 LOOP
    BEGIN
      x.extend;
      x(i) := i;
      IF mod(i, 10) = 0 THEN x(i + 1) := 0; END IF;
    EXCEPTION
      WHEN subscript_beyond_count THEN n := n + 1; remove(i);
    END;
  END LOOP;
  RAISE NOTICE '% % %', x.count, n, x.last;
END;
/

-- the memory of a loop is freed
DECLARE
  TYPE nt IS TABLE OF varchar2(100);
  x nt := nt();
  n number := 0;
  m1 number;
  m2 number;
BEGIN
  x.extend(10);
  FOR i IN 1 .. 50000 LOOP
    x(mod(i, 10) + 1) := 'abc' || i;
    n := n + length(x(mod(i, 10) + 1));
    IF x.exists(3) AND x.next(3) = 4 THEN n := n + x.count; END IF;
    x.extend(1, 1);
    x.trim;
    IF i = 1000 THEN SELECT sum(total_bytes) INTO m1 FROM pg_backend_memory_contexts WHERE name <> 'CacheMemoryContext'; END IF;
  END LOOP;
  SELECT sum(total_bytes) INTO m2 FROM pg_backend_memory_contexts WHERE name <> 'CacheMemoryContext';
  RAISE NOTICE '% %', n, m2 - m1 < 200000;
END;
/

-- the functions behind the methods check their arguments
CREATE TYPE coll_ops_row AS (a text, b int);
/
SELECT pg_catalog.plisql_row_construct_internal('coll_ops_row'::regtype, 5, 6);
SELECT pg_catalog.plisql_row_construct_internal(NULL, 5, 6);
SELECT pg_catalog.plisql_coll_get_internal(1, NULL, NULL::int);
SELECT pg_catalog.plisql_coll_limit_internal(NULL);


-- collection operations in the query of a cursor
DECLARE
  TYPE nt IS TABLE OF number;
  TYPE at IS TABLE OF number INDEX BY varchar2(5);
  x nt := nt(5, 6, 7);
  a at;
  CURSOR c1 IS SELECT i, x(i) AS v, x.count AS n FROM generate_series(1, 3) i WHERE x.exists(i) ORDER BY i;
  c2 refcursor;
  v number;
  arr number[];
BEGIN
  a('k') := 9;
  x.delete(2);
  FOR r IN c1 LOOP RAISE NOTICE '% % %', r.i, r.v, r.n; END LOOP;
  FOR r IN (SELECT x(1) + i AS v FROM generate_series(1, 2) i WHERE x(3) = 7) LOOP
    RAISE NOTICE '%', r.v;
  END LOOP;
  OPEN c2 FOR SELECT a('k'), x FROM dual;
  FETCH c2 INTO v, arr;
  RAISE NOTICE '% %', v, arr;
  CLOSE c2;
END;
/

-- a table has the elements of a sparse collection, not its subscripts
CREATE PACKAGE coll_store IS
  TYPE nt IS TABLE OF number;
  FUNCTION sparse RETURN nt;
  FUNCTION show(x nt) RETURN varchar2;
END;
/
CREATE PACKAGE BODY coll_store IS
  FUNCTION sparse RETURN nt IS
    x nt := nt(10, 20, 30);
  BEGIN
    x.delete(2);
    RETURN x;
  END;
  FUNCTION show(x nt) RETURN varchar2 IS
    i number := x.first;
    r varchar2(100);
  BEGIN
    WHILE i IS NOT NULL LOOP
      r := r || i || '=' || x(i) || ' ';
      i := x.next(i);
    END LOOP;
    RETURN r;
  END;
END;
/
CREATE TABLE coll_stored(id int, c number[], t text, g number[] GENERATED ALWAYS AS (c) STORED);
SELECT coll_store.show(coll_store.sparse()) FROM dual;
INSERT INTO coll_stored VALUES (1, coll_store.sparse(), 'a'), (2, NULL, NULL), (3, '{1,NULL}', 'c');
UPDATE coll_stored SET c = coll_store.sparse() WHERE id = 2;
DECLARE
  x coll_store.nt := coll_store.sparse();
BEGIN
  INSERT INTO coll_stored VALUES (4, x, 'd');
END;
/
SELECT id, c, t, coll_store.show(c), coll_store.show(g) FROM coll_stored ORDER BY id;
CREATE TABLE coll_stored2 AS SELECT id, coll_store.sparse() AS c, t FROM coll_stored ORDER BY id;
SELECT id, c, t, coll_store.show(c) FROM coll_stored2 ORDER BY id;
DROP TABLE coll_stored, coll_stored2;
DROP PACKAGE coll_store;

DROP TYPE coll_ops_row;
DROP PACKAGE coll_ops;

-- the functions behind the methods, called with other arguments than PL/iSQL has
CREATE FUNCTION coll_of(kind VARCHAR2) RETURN pg_catalog.plisql_collection IS
BEGIN
  RETURN pg_catalog.plisql_coll_from_array_internal(pg_catalog.string_to_array('a,b', ','), kind::pg_catalog."char", 5, -1, 0::oid);
END;
/
SELECT pg_catalog.plisql_coll_first_string_internal(coll_of('n'));
SELECT pg_catalog.plisql_coll_last_string_internal(coll_of('v'));
SELECT pg_catalog.plisql_coll_next_string_internal('a', coll_of('i'));
SELECT pg_catalog.plisql_coll_prior_string_internal('a', coll_of('n'));
SELECT pg_catalog.plisql_coll_exists_string_internal('a', coll_of('n'));
SELECT pg_catalog.plisql_coll_get_string_internal('a', coll_of('n'), 'x'::pg_catalog.text);
SELECT pg_catalog.plisql_coll_first_internal(coll_of('i')) AS f, pg_catalog.plisql_coll_next_internal(1, coll_of('n')) AS n, pg_catalog.plisql_coll_get_internal(2, coll_of('v'), 'x'::pg_catalog.text) AS g;
SELECT pg_catalog.ora_multiset_op(ARRAY[1,2], ARRAY[2], 'x'::pg_catalog."char", true);
SELECT row_to_json(pg_catalog.plisql_default_argument('x'));
-- by an operator, a cast and an aggregate
CREATE OPERATOR public.#-# (RIGHTARG = pg_catalog.plisql_collection, FUNCTION = pg_catalog.plisql_coll_first_string_internal);
SELECT OPERATOR(public.#-#) coll_of('n');
DROP OPERATOR public.#-# (NONE, pg_catalog.plisql_collection);
CREATE CAST (pg_catalog.plisql_collection AS pg_catalog.text) WITH FUNCTION pg_catalog.plisql_coll_first_string_internal(pg_catalog.plisql_collection);
SELECT coll_of('n')::pg_catalog.text;
DROP CAST (pg_catalog.plisql_collection AS pg_catalog.text);
CREATE FUNCTION coll_state(a pg_catalog.plisql_collection, b pg_catalog.text) RETURN pg_catalog.plisql_collection IS
BEGIN
  RETURN coll_of(b);
END;
/
CREATE AGGREGATE coll_last(pg_catalog.text) (SFUNC = coll_state, STYPE = pg_catalog.plisql_collection, FINALFUNC = pg_catalog.plisql_coll_last_string_internal);
SELECT coll_last('v'::pg_catalog.text);
DROP AGGREGATE coll_last(pg_catalog.text);
DROP FUNCTION coll_state(pg_catalog.plisql_collection, pg_catalog.text);
CREATE PACKAGE coll_any IS
  FUNCTION f(a anyelement) RETURN NUMBER;
END;
/
CREATE VIEW coll_view AS SELECT coll_any.f(pg_catalog.plisql_default_argument(NULL)) AS a FROM dual;
DROP PACKAGE coll_any;
DROP FUNCTION coll_of(VARCHAR2);
