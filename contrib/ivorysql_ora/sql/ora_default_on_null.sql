--
-- DEFAULT ON NULL, and virtual columns in Oracle's short form
--
CREATE SEQUENCE dn_seq START WITH 100;
CREATE TABLE dn_tab (id NUMBER, a NUMBER DEFAULT ON NULL 5, b VARCHAR2(20) DEFAULT ON NULL 'b' || 1, c NUMBER DEFAULT 7, d NUMBER DEFAULT ON NULL dn_seq.NEXTVAL, e DATE DEFAULT ON NULL DATE '2026-01-02');
INSERT INTO dn_tab (id) VALUES (1);
INSERT INTO dn_tab VALUES (2, NULL, NULL, NULL, NULL, NULL);
INSERT INTO dn_tab VALUES (3, 1, 'x', 1, 1, DATE '2000-01-01');
INSERT INTO dn_tab VALUES (4, DEFAULT, DEFAULT, DEFAULT, DEFAULT, DEFAULT), (5, NULL, '', NULL, 2, NULL), (6, 2, 'y', 3, NULL, NULL);
INSERT INTO dn_tab (id, a, b, d) SELECT 10 + level, CASE WHEN level > 1 THEN level END, CASE WHEN level < 3 THEN 'l' || level END, NULLIF(level, 2) FROM dual CONNECT BY level <= 3;
SELECT * FROM dn_tab ORDER BY id;
-- a sequence is only used if it is needed
SELECT dn_seq.CURRVAL FROM dual;
-- NOT NULL, and for INSERT only
UPDATE dn_tab SET a = NULL WHERE id = 1;
UPDATE dn_tab SET a = DEFAULT, b = 'u' WHERE id = 3;
SELECT a, b FROM dn_tab WHERE id = 3;
CREATE TABLE dn_upd (id NUMBER, a NUMBER DEFAULT ON NULL FOR INSERT AND UPDATE 5, b NUMBER DEFAULT ON NULL FOR INSERT ONLY 6);
INSERT INTO dn_upd VALUES (1, 1, 1), (2, 2, 2), (3, NULL, NULL);
UPDATE dn_upd SET a = NULL WHERE id = 1;
UPDATE dn_upd SET a = NULLIF(a, 2), b = 9;
UPDATE dn_upd SET (a, b) = (SELECT TO_NUMBER(NULL), 8 FROM dual) WHERE id = 3;
UPDATE dn_upd SET b = NULL;
SELECT * FROM dn_upd ORDER BY id;
MERGE INTO dn_upd t USING (SELECT 1 AS id, TO_NUMBER(NULL) AS a FROM dual UNION ALL SELECT 7, NULL FROM dual) s ON (t.id = s.id)
  WHEN MATCHED THEN UPDATE SET a = s.a WHEN NOT MATCHED THEN INSERT (id, a, b) VALUES (s.id, s.a, s.a);
SELECT * FROM dn_upd ORDER BY id;
-- PL/iSQL
DECLARE
  n NUMBER;
  r dn_tab%ROWTYPE;
  TYPE numbers IS TABLE OF NUMBER;
  l numbers := numbers(1, NULL, 3);
BEGIN
  INSERT INTO dn_tab (id, a) VALUES (20, n) RETURNING a INTO n;
  RAISE NOTICE 'a %', n;
  r.id := 21;
  INSERT INTO dn_tab VALUES r;
  FORALL i IN 1 .. 3 INSERT INTO dn_tab (id, a) VALUES (21 + i, l(i));
END;
/
SELECT id, a, b FROM dn_tab WHERE id >= 20 ORDER BY id;
-- a view
CREATE VIEW dn_view AS SELECT id, a, c FROM dn_tab;
INSERT INTO dn_view VALUES (30, NULL, NULL);
SELECT * FROM dn_view WHERE id = 30;
-- a trigger that sets a NULL is too late
CREATE TRIGGER dn_trigger BEFORE INSERT ON dn_tab FOR EACH ROW BEGIN IF :NEW.id = 31 THEN :NEW.a := NULL; END IF; END;
/
INSERT INTO dn_tab (id) VALUES (31);
DROP TRIGGER dn_trigger ON dn_tab;
-- changes of the table
CREATE TABLE dn_alter (id NUMBER, a NUMBER);
INSERT INTO dn_alter VALUES (1, 1);
ALTER TABLE dn_alter ADD (b NUMBER DEFAULT ON NULL 3);
ALTER TABLE dn_alter MODIFY (a DEFAULT ON NULL 4);
INSERT INTO dn_alter VALUES (2, NULL, NULL);
SELECT * FROM dn_alter ORDER BY id;
ALTER TABLE dn_alter MODIFY a DEFAULT 8;
INSERT INTO dn_alter VALUES (3, NULL, NULL);
INSERT INTO dn_alter (id) VALUES (3);
ALTER TABLE dn_alter MODIFY b NUMBER(5) DEFAULT ON NULL FOR INSERT AND UPDATE 9 NOT NULL;
UPDATE dn_alter SET b = NULL WHERE id = 1;
SELECT * FROM dn_alter ORDER BY id;
INSERT INTO dn_alter VALUES (4, NULL, 1);
ALTER TABLE dn_alter MODIFY a DEFAULT ON NULL 6;
\d dn_alter
SELECT column_name, data_default, default_on_null, nullable FROM user_tab_cols WHERE table_name = 'DN_ALTER' ORDER BY column_id;
CREATE TABLE dn_like (LIKE dn_alter INCLUDING ALL);
INSERT INTO dn_like VALUES (1, NULL, NULL);
SELECT * FROM dn_like;
CREATE TABLE dn_part (id NUMBER, a NUMBER DEFAULT ON NULL 5) PARTITION BY RANGE (id);
CREATE TABLE dn_part1 PARTITION OF dn_part FOR VALUES FROM (0) TO (10);
INSERT INTO dn_part VALUES (1, NULL);
INSERT INTO dn_part1 VALUES (2, NULL);
SELECT * FROM dn_part ORDER BY id;
-- errors
CREATE TABLE dn_error (a NUMBER DEFAULT ON NULL 5 NULL);
CREATE TABLE dn_error (a NUMBER NULL DEFAULT ON NULL 5);
CREATE TABLE dn_error (a NUMBER DEFAULT ON NULL 'word');
CREATE DOMAIN dn_domain AS NUMBER DEFAULT ON NULL 5;
-- virtual columns without GENERATED ALWAYS, and without a type
CREATE TABLE vc_tab (price NUMBER(8,2), qty NUMBER, name VARCHAR2(10), total NUMBER AS (price * qty), vat AS (ROUND(price * 0.2, 2)) VIRTUAL,
  label AS (UPPER(name) || '!'), big GENERATED ALWAYS AS (qty > 10) VIRTUAL, kept NUMBER AS (qty + 1) STORED, later AS (last_one + 1), last_one NUMBER NOT NULL,
  checked AS (price + 1) CHECK (checked < 1000));
INSERT INTO vc_tab (price, qty, name, last_one) VALUES (10.5, 20, 'pen', 1);
INSERT INTO vc_tab VALUES (1, 2, 'cup', DEFAULT, DEFAULT, DEFAULT, DEFAULT, DEFAULT, DEFAULT, 4, DEFAULT);
SELECT * FROM vc_tab ORDER BY price;
SELECT column_name, data_type, data_length, virtual_column, data_default FROM user_tab_cols WHERE table_name = 'VC_TAB' ORDER BY column_id;
ALTER TABLE vc_tab ADD (half AS (price / 2));
ALTER TABLE vc_tab ADD twice NUMBER AS (price * 2) VIRTUAL;
SELECT half, twice FROM vc_tab ORDER BY price;
INSERT INTO vc_tab (price, last_one) VALUES (2000, 1);
INSERT INTO vc_tab (total) VALUES (1);
CREATE INDEX vc_i ON vc_tab (kept);
CREATE TABLE vc_error (a NUMBER, b AS (nothing + 1));
CREATE TABLE vc_error (a NUMBER, b AS (a + 1), c AS (b + 1));
CREATE TABLE vc_error (a NUMBER, b AS (SYSDATE));
-- these words are still names
CREATE TABLE vc_names (generated NUMBER, always NUMBER, virtual NUMBER);
DROP TABLE vc_names;
-- PostgreSQL mode: the table keeps its rules
SET ivorysql.compatible_mode = pg;
INSERT INTO dn_part VALUES (3, NULL);
SELECT * FROM dn_part WHERE id = 3;
CREATE TABLE dn_error (a int DEFAULT ON NULL 5);
SET ivorysql.compatible_mode = oracle;
DROP VIEW dn_view;
DROP TABLE dn_tab, dn_upd, dn_alter, dn_like, dn_part, vc_tab;
DROP SEQUENCE dn_seq;
-- the function that stands for the clause in the catalog can't be called
CREATE TABLE dn_call (a NUMBER DEFAULT pg_catalog.ora_default_on_null(1, TRUE));
CREATE TABLE dn_call (a NUMBER DEFAULT pg_catalog.ora_default_on_null(1, random() > 0.5));
CREATE TABLE dn_call (a NUMBER DEFAULT pg_catalog.ora_default_on_null(1, NULL));
CREATE TABLE dn_call (a NUMBER, b BOOLEAN);
CREATE VIEW dn_view AS SELECT pg_catalog.ora_default_on_null(a, b) AS a FROM dn_call;
CREATE VIEW dn_view AS SELECT pg_catalog.ora_default_on_null(a, NULL) AS a FROM dn_call;
CREATE INDEX dn_idx ON dn_call (pg_catalog.ora_default_on_null(a, FALSE));
CREATE INDEX dn_idx ON dn_call (pg_catalog.ora_default_on_null(a, b));
ALTER TABLE dn_call MODIFY a DEFAULT pg_catalog.ora_default_on_null(1, FALSE);
SELECT ora_default_on_null(a, b) FROM dn_call;
SET ivorysql.compatible_mode = pg;
CREATE TABLE dn_call2 (a int DEFAULT ora_default_on_null(1, random() > 0.5));
CREATE VIEW dn_view AS SELECT ora_default_on_null(1, b) AS a FROM dn_call;
SELECT ora_default_on_null(1, NULL);
CREATE INDEX dn_idx ON dn_call ((ora_default_on_null(1, true)));
SET ivorysql.compatible_mode = oracle;
DROP TABLE dn_call;
