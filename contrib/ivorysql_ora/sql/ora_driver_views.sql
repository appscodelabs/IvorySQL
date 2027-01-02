--
-- What drivers query in the dictionary
--
CREATE SCHEMA regress_dv;
SET search_path = regress_dv;
CREATE TABLE t (id NUMBER PRIMARY KEY, a NUMBER NOT NULL, b VARCHAR2(20), c DATE, d NUMBER, e NUMBER, "Mixed" NUMBER);
-- columns of triggers
CREATE TRIGGER t1 BEFORE INSERT OR UPDATE OF a, b ON t FOR EACH ROW
DECLARE
  n NUMBER;
BEGIN
  -- :NEW.c in a comment, and ':NEW.c' in a string
  n := :NEW.b; /* :OLD.c */
  n := LENGTH(':OLD.c');
  IF :OLD.d > 1 THEN :NEW.d := :NEW.d + :OLD.d; END IF;
  SELECT 1, 2 INTO :NEW.e, n FROM dual;
  :NEW."Mixed" := 1;
END;
/
CREATE TRIGGER t2 AFTER DELETE ON t REFERENCING OLD AS o NEW AS n FOR EACH ROW BEGIN INSERT INTO t (id, a) VALUES (:o.id, :o.a); END;
/
CREATE TRIGGER t3 AFTER UPDATE ON t BEGIN NULL; END;
/
SELECT trigger_owner = table_owner AS same_owner, trigger_name, table_name, column_name, column_list, column_usage FROM sys.all_trigger_cols
  WHERE table_name = 'T' AND trigger_name IN ('T1', 'T2', 'T3') ORDER BY trigger_name, column_name COLLATE "C";
SELECT count(*) FROM user_trigger_cols WHERE trigger_name = 'T1';
SELECT count(*) FROM dba_trigger_cols WHERE trigger_name = 'T1';
-- other names for the rows, with characters that mean something in patterns and lists
CREATE TABLE rn (a NUMBER, b NUMBER, größe NUMBER);
INSERT INTO rn VALUES (1, 2, 3);
CREATE TRIGGER rn1 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "a(" OLD AS "b)" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn2 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "a|b" OLD AS "a|c" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn3 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "(x)" OLD AS "(y)" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn4 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "a\" OLD AS "\1" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn5 BEFORE UPDATE OF a ON rn REFERENCING NEW AS größer OLD AS "Ältere" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn6 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "new, row" OLD AS "old, ""row""" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn7 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "New Row" OLD AS "it's -- old" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn8 BEFORE UPDATE OF a ON rn REFERENCING NEW AS "n.new" OLD AS "(a+)+$" FOR EACH ROW BEGIN NULL; END;
/
CREATE TRIGGER rn9 BEFORE UPDATE OF größe ON rn FOR EACH ROW DECLARE r rn%ROWTYPE; "x new.b" NUMBER; BEGIN r.a := 1; "x new.b" := :new . a; r.größe := :OLD.größe; END;
/
SELECT trigger_name, column_name, column_usage FROM all_trigger_cols WHERE table_name = 'RN' ORDER BY trigger_name, column_name COLLATE "C";
SELECT trigger_name, referencing_names FROM all_triggers WHERE table_name = 'RN' OR trigger_name = 'T2' ORDER BY trigger_name;
UPDATE rn SET a = 1;
-- the time doesn't grow faster than the source
SET statement_timeout = '20s';
SELECT count(*) AS n FROM generate_series(1, 7) i, LATERAL sys._ora_trigger_columns(
  repeat((ARRAY['/*', '"', 'into a,', 'a.', 'a ', '''"', 'new.a'||chr(9)])[i], 20000), ARRAY['NEW', 'OLD']);
RESET statement_timeout;
-- sources with such names
SELECT n.source, c.* FROM (VALUES (1, ':"a(".a := :"b)".b', ARRAY['A(', 'B)']), (2, ':"a|b".a := :"a|c".b + :a.b', ARRAY['A|B', 'A|C']),
    (3, ':"a\".a := :"\1".b', ARRAY['A\', '\1']), (4, ':größer.a := :"Ältere".größe', ARRAY['GRÖßER', 'Ältere']),
    (5, 'SELECT :"it''s -- old".b, 1 INTO :"new, row" . a, n FROM dual', ARRAY['NEW, ROW', 'IT''S -- OLD']),
    (6, '"x new.b" := '':new.c'' || pkg.new.d -- :new.e
      || /* :new.f * / */ :new.g', ARRAY['NEW', 'OLD'])) n (source, text, names), sys._ora_trigger_columns(n.text, n.names) c
  ORDER BY n.source, c.column_name COLLATE "C";
DROP TABLE rn;
-- these are empty
SELECT * FROM all_java_classes;
SELECT * FROM all_xml_schemas;
SELECT x.owner, SYS.XMLTYPE.GETCLOBVAL(x.schema) FROM all_xml_schemas x;
SELECT table_name, column_name, data_type FROM all_tab_columns WHERE owner = 'SYS' AND (table_name = 'ALL_XML_SCHEMAS' OR (table_name = 'ALL_JAVA_CLASSES' AND column_name IN ('MAJOR', 'OUTER'))) ORDER BY table_name, column_id;
-- OUTER is only a keyword in joins
SELECT owner, name, major, minor, kind, outer FROM all_java_classes WHERE (owner = 'X' OR 'X' IS NULL);
CREATE TABLE ou (outer NUMBER, a NUMBER);
INSERT INTO ou VALUES (1, 2);
SELECT outer, x.outer + 1 AS y, x.a outer FROM ou x WHERE outer = 1 AND x.outer IS NOT NULL;
SELECT x.a, y.outer FROM ou x LEFT OUTER JOIN ou y ON x.outer = y.a FULL OUTER JOIN ou z ON z.outer = x.outer;
UPDATE ou SET outer = 3;
-- arguments with integers
CREATE PROCEDURE ar (a PLS_INTEGER, b IN OUT BINARY_INTEGER, c INTEGER) IS BEGIN NULL; END;
/
CREATE PACKAGE arp IS FUNCTION f (a PLS_INTEGER, c INTEGER, d NUMBER) RETURN INTEGER; END;
/
SELECT object_name, argument_name, data_type, pls_type, data_length, data_precision, data_scale, radix FROM user_arguments
  WHERE object_name = 'AR' OR package_name = 'ARP' ORDER BY object_name, sequence;
-- prepared transactions of the gateway, only the own ones
CREATE ROLE regress_dv_user;
CREATE VIEW pending AS SELECT formatid, rawtohex(globalid) AS globalid, rawtohex(branchid) AS branchid FROM SYS.DBA_PENDING_TRANSACTIONS;
START TRANSACTION;
PREPARE TRANSACTION 'ora.ffffffff.-_8.AQI';
SELECT formatid, globalid, branchid FROM SYS.DBA_PENDING_TRANSACTIONS;
SELECT * FROM pending;
SET ROLE regress_dv_user;
SELECT count(*) FROM SYS.DBA_PENDING_TRANSACTIONS;
START TRANSACTION;
PREPARE TRANSACTION 'ora.1.AQIDBA.';
SELECT formatid, rawtohex(globalid) AS globalid, rawtohex(branchid) AS branchid FROM SYS.DBA_PENDING_TRANSACTIONS;
ROLLBACK PREPARED 'ora.1.AQIDBA.';
RESET ROLE;
ROLLBACK PREPARED 'ora.ffffffff.-_8.AQI';
-- names that are not base64, or of somebody else
START TRANSACTION;
PREPARE TRANSACTION 'ora.1.AAAAA.';
START TRANSACTION;
PREPARE TRANSACTION 'regress_dv ora.1.AQID.';
SELECT count(*) FROM SYS.DBA_PENDING_TRANSACTIONS;
ROLLBACK PREPARED 'ora.1.AAAAA.';
ROLLBACK PREPARED 'regress_dv ora.1.AQID.';
DROP ROLE regress_dv_user;
-- a method of XMLTYPE with the object as an argument
SELECT SYS.XMLTYPE.GETCLOBVAL(XMLTYPE('<a>1</a>')) AS c, XMLTYPE.GETSTRINGVAL(XMLTYPE('<b/>')) AS s,
  XMLTYPE.EXTRACT(XMLTYPE('<a><b>2</b></a>'), '/a/b').GETSTRINGVAL() AS e FROM dual;
SELECT XMLTYPE.GETCLOBVAL('<a/>') FROM dual;
-- defaults as they were written
CREATE TABLE def (a DATE DEFAULT SYSDATE, b DATE DEFAULT SYSDATE + 1, c TIMESTAMP DEFAULT SYSTIMESTAMP, d VARCHAR2(30) DEFAULT 'SYSDATE()', e NUMBER DEFAULT -1);
SELECT column_name, data_default FROM user_tab_columns WHERE table_name = 'DEF' ORDER BY column_id;
-- columns of views
CREATE VIEW v1 AS SELECT id, a, b, a + 1 AS expr FROM t;
CREATE VIEW v2 AS SELECT v.id, v.a, v.b, x.a AS xa FROM v1 v LEFT JOIN t x ON x.id = v.id;
CREATE VIEW v3 AS SELECT a, count(*) AS n FROM (SELECT a FROM t) s GROUP BY a;
CREATE VIEW v4 AS SELECT a FROM t UNION ALL SELECT a FROM t;
CREATE VIEW v5 AS SELECT t.a, u.a AS ua FROM t JOIN t u USING (id);
CREATE VIEW v6 AS SELECT a, id FROM t GROUP BY ROLLUP (a, id);
SELECT table_name, column_name, nullable FROM user_tab_columns WHERE table_name ~ '^V[1-6]$' ORDER BY table_name, column_id;
SELECT DISTINCT table_name, data_type FROM all_tab_columns WHERE owner = 'SYS' AND column_name = 'ORIGIN_CON_ID' AND data_type <> 'NUMBER' ORDER BY 1;
SET client_min_messages = warning;
DROP SCHEMA regress_dv CASCADE;
RESET client_min_messages;
RESET search_path;
