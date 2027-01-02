--
-- Errors with the names of columns and tables
--
-- Values that don't fit into a column: ORA-12899 and ORA-01438 in INSERT, UPDATE
-- and MERGE, but ORA-06502 in PL/iSQL
CREATE SCHEMA vl;
SET search_path = vl;
CREATE TABLE t (id number PRIMARY KEY, a varchar2(5 byte), b varchar2(5 char), c char(3), r raw(2), n number(4,1), nv nvarchar2(3), "Mixed" varchar2(2), nn varchar2(3) NOT NULL);
CREATE TABLE src (x varchar2(100), y number);
INSERT INTO src VALUES ('abcdefghij', 123456);
CREATE VIEW v AS SELECT id AS vid, a AS va, nn AS vnn FROM t;
CREATE VIEW vv AS SELECT va AS vva, vid AS vvid, vnn AS vvnn FROM v;
INSERT INTO t (id, a, nn) VALUES (1, 'a', 'n');
-- the name of the column, and the sizes in bytes or characters like its type
INSERT INTO t (id, a, nn) VALUES (2, 'abcdef', 'n');
INSERT INTO t (id, a, nn) SELECT 2, x, 'n' FROM src;
INSERT INTO t (id, nn, a) VALUES (2, 'x', 'y'), (3, 'x', 'abcdef');
UPDATE t SET a = 'abcdefg';
UPDATE t SET b = unistr('\00e4\00e4\00e4\00e4\00e4\00e4');
UPDATE t SET a = unistr('\00e4\00e4\00e4');
UPDATE t SET c = 'abcd';
UPDATE t SET r = hextoraw('010203');
UPDATE t SET nv = 'abcd';
UPDATE t SET "Mixed" = 'abcd';
UPDATE t SET a = 1234567;
UPDATE t SET nn = 'abcdef', a = 'abcdefg';
UPDATE t SET n = 12345;
UPDATE t SET n = (SELECT y FROM src);
UPDATE t SET n = -99999.75;
MERGE INTO t USING src s ON (t.id = 1) WHEN MATCHED THEN UPDATE SET t.a = s.x;
MERGE INTO t USING src s ON (t.id = 9) WHEN NOT MATCHED THEN INSERT (id, a, nn) VALUES (9, s.x, 'n');
INSERT ALL INTO t (id, a, nn) VALUES (7, x, 'n') INTO src (y) VALUES (1) SELECT x FROM src;
-- trailing blanks count
UPDATE t SET a = 'abc      ';
-- views: the column of the table
INSERT INTO v VALUES (2, 'abcdef', 'n');
UPDATE v SET va = 'abcdef';
UPDATE vv SET vva = 'abcdef';
INSERT INTO vv (vvid, vvnn, vva) VALUES (2, 'x', 'y'), (3, 'x', 'abcdef');
UPDATE (SELECT a AS z FROM t) SET z = 'abcdef';
-- defaults
CREATE TABLE d (id number, b varchar2(3) DEFAULT 'a' || rpad('x', 5), c number(3) DEFAULT 1000 + length('abc'));
INSERT INTO d (id) VALUES (1);
INSERT INTO d VALUES (1, 'a', DEFAULT);
-- without the right to read the column, nothing about the value
CREATE TABLE g (id number, secret varchar2(20), pin number, s varchar2(4) GENERATED ALWAYS AS (secret || id) STORED, p number(4) GENERATED ALWAYS AS (pin * id) STORED, v varchar2(3), w number(2) DEFAULT 1234);
INSERT INTO g (id, secret, pin, w) VALUES (1, 'abc', 4711, 1);
CREATE VIEW gv AS SELECT v AS gvv, w AS gvw FROM g;
CREATE RULE gr AS ON INSERT TO src DO ALSO INSERT INTO g (v, w) SELECT 'x', pin FROM g;
CREATE ROLE regress_vl_user;
GRANT USAGE ON SCHEMA vl TO regress_vl_user;
GRANT INSERT, UPDATE, SELECT (id) ON g TO regress_vl_user;
GRANT INSERT ON gv, src TO regress_vl_user;
UPDATE g SET id = 10;
UPDATE g SET id = 10, secret = 'a';
SET ROLE regress_vl_user;
UPDATE g SET id = 10;
UPDATE g SET id = 10, secret = 'a';
INSERT INTO g (id) VALUES (1);
INSERT INTO g (id, v) VALUES (1, 'abcd');
INSERT INTO gv (gvv) VALUES ('abcd');
INSERT INTO gv (gvw) VALUES (4712);
INSERT INTO src VALUES ('x', 1);
RESET ROLE;
-- and with it, also for one column
GRANT SELECT (s, p) ON g TO regress_vl_user;
SET ROLE regress_vl_user;
UPDATE g SET id = 10;
UPDATE g SET id = 10, secret = 'a';
RESET ROLE;
-- but not if policies hide rows
ALTER TABLE g ENABLE ROW LEVEL SECURITY;
CREATE POLICY gp ON g USING (true);
SET ROLE regress_vl_user;
UPDATE g SET id = 10;
UPDATE g SET id = 10, secret = 'a';
RESET ROLE;
DROP RULE gr ON src;
DROP TABLE g CASCADE;
DROP OWNED BY regress_vl_user;
DROP ROLE regress_vl_user;
-- the cast is the same expression as without a column: the sorted one is used
CREATE TABLE e (n number(4,1));
SET enable_hashjoin = off; SET enable_nestloop = off;
EXPLAIN (COSTS OFF, VERBOSE) UPDATE e SET n = src.y FROM src WHERE CAST(src.y AS number(4,1)) = e.n;
RESET enable_hashjoin; RESET enable_nestloop;
DROP TABLE e;
-- a cast of the user, and what doesn't go to a column
UPDATE t SET a = CAST('abcdefgh' AS varchar2(3)) WHERE id = 1;
SELECT a FROM t;
UPDATE t SET n = CAST(12345 AS number(4,1));
SELECT CAST(12345 AS number(4,1)) FROM dual;
-- SQLCODE, also in dynamic statements; VALUE_ERROR is for PL/iSQL itself
CREATE TRIGGER tr BEFORE INSERT ON t FOR EACH ROW BEGIN IF :new.id = 50 THEN :new.a := 'abcdefgh'; ELSIF :new.id = 51 THEN :new.n := 123456; END IF; END;
/
DECLARE
  v varchar2(50) := 'abcdefghij'; w varchar2(3); k number(3); rec t%ROWTYPE;
  TYPE vl IS TABLE OF varchar2(50); l vl := vl('a', 'abcdefg', 'b', 'abcdefgh');
  too_long EXCEPTION; PRAGMA EXCEPTION_INIT(too_long, -12899);
  PROCEDURE e(tag varchar2) IS BEGIN RAISE NOTICE '%: % %', tag, sqlcode, sqlerrm; END;
  FUNCTION f RETURN varchar2 IS z varchar2(2); BEGIN z := 'abc'; RETURN z; END;
BEGIN
  BEGIN UPDATE t SET a = v; EXCEPTION WHEN VALUE_ERROR THEN e('wrong'); WHEN too_long THEN e('variable'); END;
  BEGIN EXECUTE IMMEDIATE 'UPDATE t SET a = :1' USING v; EXCEPTION WHEN VALUE_ERROR THEN e('wrong'); WHEN too_long THEN e('dynamic'); END;
  BEGIN UPDATE t SET n = 12345; EXCEPTION WHEN VALUE_ERROR THEN e('wrong'); WHEN OTHERS THEN e('number'); END;
  BEGIN w := v; EXCEPTION WHEN VALUE_ERROR THEN e('assignment'); END;
  BEGIN k := 12345; EXCEPTION WHEN VALUE_ERROR THEN e('number'); END;
  BEGIN SELECT x INTO w FROM src; EXCEPTION WHEN VALUE_ERROR THEN e('SELECT INTO'); END;
  BEGIN rec.a := v; EXCEPTION WHEN VALUE_ERROR THEN e('%ROWTYPE'); END;
  BEGIN UPDATE t SET a = f(); EXCEPTION WHEN VALUE_ERROR THEN e('in a function'); END;
  BEGIN INSERT INTO t (id, a, nn) VALUES (50, 'a', 'n'); EXCEPTION WHEN VALUE_ERROR THEN e(':new'); END;
  BEGIN INSERT INTO t (id, a, nn) VALUES (51, 'a', 'n'); EXCEPTION WHEN VALUE_ERROR THEN e(':new'); END;
  BEGIN
    FORALL i IN 1..4 SAVE EXCEPTIONS INSERT INTO t (id, a, nn) VALUES (100 + i, l(i), 'n');
  EXCEPTION WHEN OTHERS THEN
    FOR i IN 1 .. sql%bulk_exceptions.count LOOP RAISE NOTICE 'row %: %', sql%bulk_exceptions(i).error_index, sql%bulk_exceptions(i).error_code; END LOOP;
  END;
  BEGIN EXECUTE IMMEDIATE 'SELECT nocol FROM t'; EXCEPTION WHEN OTHERS THEN e('no column'); END;
END;
/
-- kept in functions, renamed
CREATE FUNCTION fs(x varchar2) RETURNS int LANGUAGE sql BEGIN ATOMIC UPDATE t SET a = x; SELECT 1; END;
/
ALTER TABLE t RENAME a TO renamed;
ALTER TABLE t RENAME TO t2;
SELECT fs('abcdefgh') FROM dual;
-- Tables and other objects that don't exist
SELECT * FROM nix;
SELECT * FROM vl.nix;
SELECT * FROM nos."Mixed";
INSERT INTO nix VALUES (1);
UPDATE nix SET a = 1;
DELETE FROM vl.nix;
TRUNCATE TABLE nix;
ALTER TABLE nix ADD b number;
LOCK TABLE nix IN EXCLUSIVE MODE;
WITH w AS (SELECT * FROM w2), w2 AS (SELECT 1 FROM dual) SELECT * FROM w;
SELECT nix.nextval FROM dual;
SELECT vl.nix.currval FROM dual;
DROP TABLE nix;
DROP TABLE vl.nix;
DROP TABLE IF EXISTS nix;
DROP VIEW nix;
DROP MATERIALIZED VIEW nix;
DROP SEQUENCE nix;
DROP INDEX nix;
DECLARE
  TYPE l IS TABLE OF varchar2(200);
  s l := l('SELECT * FROM nix', 'DROP TABLE nix', 'DROP SEQUENCE nix', 'DROP INDEX nix', 'DROP MATERIALIZED VIEW nix', 'SELECT nix.nextval FROM dual');
BEGIN
  FOR i IN 1 .. s.count LOOP
    BEGIN EXECUTE IMMEDIATE s(i); EXCEPTION WHEN OTHERS THEN RAISE NOTICE '% => % %', s(i), sqlcode, sqlerrm; END;
  END LOOP;
END;
/
-- PostgreSQL mode
SET ivorysql.compatible_mode = pg;
UPDATE vl.t2 SET renamed = 'abcdefg';
UPDATE vl.t2 SET n = 12345;
UPDATE vl.t2 SET nn = NULL;
SELECT * FROM nix;
SELECT * FROM vl.nix;
DROP TABLE nix;
DROP SEQUENCE nix;
RESET ivorysql.compatible_mode;
SET client_min_messages = warning;
DROP SCHEMA vl CASCADE;
RESET client_min_messages;
RESET search_path;
