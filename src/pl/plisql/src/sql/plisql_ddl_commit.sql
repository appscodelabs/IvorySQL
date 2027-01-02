--
-- DDL statements that commit, as in Oracle (ivorysql.ddl_commit)
--
CREATE TABLE ddlc_t (a NUMBER, note VARCHAR2(40));
CREATE TABLE ddlc_old (a NUMBER);
CREATE PROCEDURE ddlc_show IS
BEGIN
  FOR r IN (SELECT a, note FROM ddlc_t ORDER BY a) LOOP
    RAISE NOTICE '% %', r.a, r.note;
  END LOOP;
  DELETE FROM ddlc_t;
END;
/

-- without the setting, they are part of the transaction
SHOW ivorysql.ddl_commit;
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
CREATE TABLE ddlc_u (a NUMBER);
ROLLBACK;
CALL ddlc_show();
DROP TABLE ddlc_u;

SET ivorysql.ddl_commit = on;

-- what was done before the statement, and the statement itself, are permanent
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
SAVEPOINT s;
CREATE TABLE ddlc_u (a NUMBER);
INSERT INTO ddlc_t VALUES (2, 'after');
ROLLBACK TO s;
ROLLBACK;
CALL ddlc_show();
SELECT COUNT(*) FROM ddlc_u;

-- the client can also commit or end the block without a further statement
BEGIN;
DROP TABLE ddlc_u;
INSERT INTO ddlc_t VALUES (1, 'committed');
COMMIT;
BEGIN;
CREATE TABLE ddlc_u (a NUMBER);
ROLLBACK;
CALL ddlc_show();
SELECT COUNT(*) FROM ddlc_u;

-- errors: the first COMMIT stays, except after a syntax error
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'table exists');
CREATE TABLE ddlc_u (a NUMBER);
SELECT 1 FROM dual;
ROLLBACK;
BEGIN;
INSERT INTO ddlc_t VALUES (2, 'no such table');
DROP TABLE ddlc_nix;
ROLLBACK;
BEGIN;
INSERT INTO ddlc_t VALUES (3, 'no such type');
CREATE TABLE ddlc_v (a ddlc_nix);
ROLLBACK;
BEGIN;
INSERT INTO ddlc_t VALUES (4, 'no such table in a query');
CREATE TABLE ddlc_v AS SELECT * FROM ddlc_nix;
ROLLBACK;
BEGIN;
INSERT INTO ddlc_t VALUES (5, 'syntax error, undone');
CREATE TABLE ddlc_v (a NUMBER,,);
ROLLBACK;
CALL ddlc_show();

-- with statement_rollback, the client goes on in the new transaction
SET ivorysql.statement_rollback = on;
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
CREATE TABLE ddlc_u (a NUMBER);
INSERT INTO ddlc_t VALUES (2, 'after');
ROLLBACK;
BEGIN;
INSERT INTO ddlc_t VALUES (3, 'before');
CREATE TABLE ddlc_v (a NUMBER);
INSERT INTO ddlc_t VALUES (4, 'after');
COMMIT;
CALL ddlc_show();
DROP TABLE ddlc_v;
RESET ivorysql.statement_rollback;

-- a deferred constraint fails before the statement is executed
CREATE TABLE ddlc_p (a NUMBER PRIMARY KEY);
CREATE TABLE ddlc_c (a NUMBER REFERENCES ddlc_p DEFERRABLE INITIALLY DEFERRED);
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
INSERT INTO ddlc_c VALUES (1);
CREATE TABLE ddlc_v (a NUMBER);
ROLLBACK;
CALL ddlc_show();
SELECT COUNT(*) FROM user_tables WHERE table_name = 'DDLC_V';
BEGIN
  INSERT INTO ddlc_t VALUES (1, 'undone');
  INSERT INTO ddlc_c VALUES (1);
  EXECUTE IMMEDIATE 'CREATE TABLE ddlc_v (a NUMBER)';
END;
/
CALL ddlc_show();
SELECT COUNT(*) FROM user_tables WHERE table_name = 'DDLC_V';
DROP TABLE ddlc_c;
DROP TABLE ddlc_p;

-- cursors stay open, but not those with FOR UPDATE
INSERT INTO ddlc_old SELECT level FROM dual CONNECT BY level <= 4;
BEGIN;
DECLARE c1 CURSOR FOR SELECT a FROM ddlc_old ORDER BY a;
DECLARE c2 CURSOR FOR SELECT a FROM ddlc_old ORDER BY a FOR UPDATE;
FETCH c1;
FETCH c2;
COMMENT ON TABLE ddlc_old IS 'x';
FETCH c1;
FETCH c2;
ROLLBACK;

-- the next transaction has the default modes
BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY;
SHOW transaction_isolation;
CREATE TABLE ddlc_v (a NUMBER);
SHOW transaction_isolation;
INSERT INTO ddlc_v VALUES (1);
ROLLBACK;
DROP TABLE ddlc_v;

-- which statements commit
CREATE PROCEDURE ddlc_try(stmt VARCHAR2) IS
  n NUMBER;
  res VARCHAR2(200) := 'ok';
BEGIN
  INSERT INTO ddlc_t VALUES (1, NULL);
  BEGIN
    EXECUTE IMMEDIATE stmt;
  EXCEPTION WHEN OTHERS THEN
    res := SQLERRM;
  END;
  ROLLBACK;
  SELECT COUNT(*) INTO n FROM ddlc_t;
  DELETE FROM ddlc_t;
  COMMIT;
  RAISE NOTICE '% | % | %', CASE n WHEN 1 THEN 'commits' ELSE '-' END, stmt, res;
END;
/
BEGIN
  ddlc_try('CREATE TABLE ddlc_a (a NUMBER)');
  ddlc_try('CREATE TABLE ddlc_b AS SELECT * FROM ddlc_old');
  ddlc_try('CREATE GLOBAL TEMPORARY TABLE ddlc_g (a NUMBER)');
  ddlc_try('TRUNCATE TABLE ddlc_g');
  ddlc_try('CREATE PRIVATE TEMPORARY TABLE ora$ptt_s (a NUMBER) ON COMMIT PRESERVE DEFINITION');
  ddlc_try('TRUNCATE TABLE ora$ptt_s');
  ddlc_try('DROP TABLE ora$ptt_s');
  ddlc_try('CREATE PRIVATE TEMPORARY TABLE ora$ptt_t (a NUMBER)');
  ddlc_try('TRUNCATE TABLE ddlc_a');
  ddlc_try('TRUNCATE TABLE ddlc_a, ddlc_b');
  ddlc_try('ALTER TABLE ddlc_a ADD b NUMBER');
  ddlc_try('COMMENT ON COLUMN ddlc_a.b IS ''x''');
  ddlc_try('GRANT SELECT ON ddlc_a TO PUBLIC');
  ddlc_try('REVOKE SELECT ON ddlc_a FROM PUBLIC');
  ddlc_try('ANALYZE TABLE ddlc_a COMPUTE STATISTICS');
  ddlc_try('CREATE INDEX ddlc_i ON ddlc_a (a)');
  ddlc_try('ALTER INDEX ddlc_i REBUILD');
  ddlc_try('DROP INDEX ddlc_i');
  ddlc_try('CREATE OR REPLACE VIEW ddlc_w AS SELECT a FROM ddlc_a');
  ddlc_try('CREATE MATERIALIZED VIEW ddlc_mv AS SELECT a FROM ddlc_a');
  ddlc_try('CREATE OR REPLACE PROCEDURE ddlc_pr IS BEGIN NULL; END;');
  ddlc_try('ALTER PROCEDURE ddlc_pr COMPILE');
  ddlc_try('CREATE PACKAGE ddlc_pk IS n NUMBER; END;');
  ddlc_try('CREATE PACKAGE BODY ddlc_pk IS m NUMBER; END;');
  ddlc_try('DROP PACKAGE ddlc_pk');
  ddlc_try('CREATE TYPE ddlc_ty AS OBJECT (a NUMBER)');
  ddlc_try('CREATE SYNONYM ddlc_sy FOR ddlc_a');
  ddlc_try('CREATE SEQUENCE ddlc_sq');
  ddlc_try('ALTER SEQUENCE ddlc_sq INCREMENT BY 2');
  ddlc_try('RENAME ddlc_b TO ddlc_d');
  ddlc_try('PURGE RECYCLEBIN');
  ddlc_try('BEGIN DBMS_UTILITY.EXEC_DDL_STATEMENT(''COMMENT ON TABLE ddlc_a IS NULL''); END;');
  -- these don't
  ddlc_try('ALTER SESSION SET NLS_DATE_FORMAT = ''YYYY-MM-DD''');
  ddlc_try('SET CONSTRAINTS ALL DEFERRED');
  ddlc_try('LOCK TABLE ddlc_a IN EXCLUSIVE MODE');
  ddlc_try('REINDEX TABLE ddlc_a');
  ddlc_try('REFRESH MATERIALIZED VIEW ddlc_mv');
  ddlc_try('UPDATE ddlc_a SET a = 1');
  -- errors
  ddlc_try('CREATE TABLE ddlc_a (a NUMBER)');
  ddlc_try('DROP TABLE ddlc_nix');
  ddlc_try('CREATE TABLE ddlc_x (a NUMBER');
  ddlc_try('CREATE TABLE ddlc_x (a ddlc_nix)');
  ddlc_try('CREATE TABLE ddlc_x AS SELECT 1/0 x FROM dual');
  ddlc_try('CREATE TABLE ddlc_x AS SELECT * FROM ddlc_nix');
  ddlc_try('GRANT SELECT ON ddlc_a TO ddlc_nobody');
END;
/
DROP TABLE ddlc_a, ddlc_d, ddlc_g CASCADE;
DROP PROCEDURE ddlc_pr;
DROP TYPE ddlc_ty;
DROP SYNONYM ddlc_sy;
DROP SEQUENCE ddlc_sq;

-- a temporary table that ends with the transaction can be used in it
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
CREATE PRIVATE TEMPORARY TABLE ora$ptt_t (a NUMBER);
INSERT INTO ora$ptt_t VALUES (1);
TRUNCATE TABLE ora$ptt_t;
ALTER TABLE ora$ptt_t ADD b NUMBER;
INSERT INTO ora$ptt_t VALUES (1, 2);
SELECT * FROM ora$ptt_t;
DROP TABLE ora$ptt_t;
ROLLBACK;
CALL ddlc_show();

-- the position of a syntax error
BEGIN
  EXECUTE IMMEDIATE 'CREATE TABLE ddlc_x (a NUMBER,, b NUMBER)';
END;
/

-- statements that are written in a routine itself, and SQL%ROWCOUNT
BEGIN
  INSERT INTO ddlc_t VALUES (1, 'before');
  CREATE TABLE ddlc_x (a NUMBER);
  RAISE NOTICE 'rows %', SQL%ROWCOUNT;
  INSERT INTO ddlc_t VALUES (2, 'after');
  ROLLBACK;
END;
/
CALL ddlc_show();
DROP TABLE ddlc_x;

-- in a loop over a query, with a savepoint, and a handler
DECLARE
  n NUMBER := 0;
BEGIN
  SAVEPOINT s;
  FOR r IN (SELECT a FROM ddlc_old ORDER BY a) LOOP
    INSERT INTO ddlc_t VALUES (r.a, 'loop');
    EXECUTE IMMEDIATE 'CREATE TABLE ddlc_x' || r.a || ' (a NUMBER)';
    n := n + 1;
  END LOOP;
  RAISE NOTICE '% tables', n;
  BEGIN
    INSERT INTO ddlc_t VALUES (5, 'block');
    EXECUTE IMMEDIATE 'DROP TABLE ddlc_x1';
    INSERT INTO ddlc_t VALUES (6, 'block, after it');
    EXECUTE IMMEDIATE 'DROP TABLE ddlc_x1';
  EXCEPTION WHEN OTHERS THEN
    RAISE NOTICE '%', SQLERRM;
  END;
  ROLLBACK TO s;
END;
/
CALL ddlc_show();
DROP TABLE ddlc_x2, ddlc_x3, ddlc_x4;

-- allowed where COMMIT is: not in triggers and functions of queries
CREATE TABLE ddlc_x (a NUMBER);
CREATE TRIGGER ddlc_trg BEFORE INSERT ON ddlc_x FOR EACH ROW
BEGIN
  EXECUTE IMMEDIATE 'COMMENT ON TABLE ddlc_old IS ''y''';
END;
/
INSERT INTO ddlc_x VALUES (1);
DROP TRIGGER ddlc_trg ON ddlc_x;
CREATE FUNCTION ddlc_f RETURN NUMBER IS
BEGIN
  EXECUTE IMMEDIATE 'COMMENT ON TABLE ddlc_old IS ''z''';
  RETURN 1;
END;
/
SELECT ddlc_f FROM dual;
INSERT INTO ddlc_x VALUES (ddlc_f);
DECLARE
  n NUMBER;
BEGIN
  n := ddlc_f;
  RAISE NOTICE '%', n;
END;
/
DROP TABLE ddlc_x;

-- a definer's routine, and one that can't commit because of its SET clause
CREATE PROCEDURE ddlc_def AUTHID DEFINER IS
BEGIN
  INSERT INTO ddlc_t VALUES (1, 'definer');
  EXECUTE IMMEDIATE 'COMMENT ON TABLE ddlc_old IS ''d''';
  ROLLBACK;
END;
/
CALL ddlc_def();
CALL ddlc_show();
ALTER PROCEDURE ddlc_def SET work_mem = '1MB';
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
CALL ddlc_def();
ROLLBACK;
CALL ddlc_show();
DROP PROCEDURE ddlc_def;
-- and if COMMIT in the transaction block of the client is forbidden
SET ivorysql.commit_in_transaction = off;
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
BEGIN
  EXECUTE IMMEDIATE 'COMMENT ON TABLE ddlc_old IS ''e''';
END;
/
ROLLBACK;
CALL ddlc_show();
RESET ivorysql.commit_in_transaction;

-- an autonomous transaction commits its own work
CREATE PROCEDURE ddlc_auto IS
  PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN
  INSERT INTO ddlc_t VALUES (2, 'autonomous');
  EXECUTE IMMEDIATE 'CREATE TABLE ddlc_x (a NUMBER)';
END;
/
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
CALL ddlc_auto();
ROLLBACK;
CALL ddlc_show();
DROP TABLE ddlc_x;
DROP PROCEDURE ddlc_auto;

-- PL/pgSQL and SQL functions don't commit
CREATE FUNCTION ddlc_pg() RETURNS void LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE 'CREATE TABLE ddlc_x (a int)';
END $$;
/
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
SELECT ddlc_pg();
ROLLBACK;
CALL ddlc_show();
SELECT COUNT(*) FROM user_tables WHERE table_name = 'DDLC_X';
DROP FUNCTION ddlc_pg();

-- a statement that executes others commits once
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
CREATE SCHEMA ddlc_s CREATE TABLE q (a NUMBER PRIMARY KEY) CREATE VIEW w AS SELECT a FROM q;
INSERT INTO ddlc_t VALUES (2, 'after');
ROLLBACK;
CALL ddlc_show();
SELECT COUNT(*) FROM ddlc_s.w;
DROP SCHEMA ddlc_s CASCADE;

-- several statements in one message
INSERT INTO ddlc_t VALUES (1, 'before')\; CREATE TABLE ddlc_x (a NUMBER)\; INSERT INTO ddlc_t VALUES (2, 1/0);
CALL ddlc_show();
SELECT COUNT(*) FROM ddlc_x;
DROP TABLE ddlc_x;

-- the extended protocol
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
CREATE TABLE ddlc_x AS SELECT * FROM ddlc_old \bind \g
INSERT INTO ddlc_t VALUES ($1, $2) \bind 2 after \g
ROLLBACK;
BEGIN;
INSERT INTO ddlc_t VALUES (3, 'before');
CREATE TABLE ddlc_y AS SELECT * FROM ddlc_nix \bind \g
ROLLBACK;
CALL ddlc_show();
SELECT COUNT(*) FROM ddlc_x;
-- a statement that was parsed before
CREATE TABLE ddlc_y AS SELECT * FROM ddlc_x \parse ddlc_st
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
\bind_named ddlc_st \g
ROLLBACK;
CALL ddlc_show();
DROP TABLE ddlc_y;
-- again, with another table, and without one
ALTER TABLE ddlc_x ADD later NUMBER DEFAULT 7;
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
\bind_named ddlc_st \g
ROLLBACK;
CALL ddlc_show();
SELECT * FROM ddlc_y;
DROP TABLE ddlc_x, ddlc_y;
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'before');
\bind_named ddlc_st \g
ROLLBACK;
CALL ddlc_show();
-- a pipeline
\startpipeline
INSERT INTO ddlc_t VALUES (1, 'before') \bind \sendpipeline
CREATE TABLE ddlc_x (a NUMBER) \bind \sendpipeline
INSERT INTO ddlc_t VALUES (2, 1/0) \bind \sendpipeline
\endpipeline
CALL ddlc_show();
\startpipeline
CREATE TABLE ddlc_y (a NUMBER) \bind \sendpipeline
INSERT INTO ddlc_t VALUES (2, 1/0) \bind \sendpipeline
\endpipeline
SELECT COUNT(*) FROM ddlc_y;
DROP TABLE ddlc_x, ddlc_y;

-- PostgreSQL mode
SET ivorysql.compatible_mode = pg;
BEGIN;
INSERT INTO ddlc_t VALUES (1, 'undone');
CREATE TABLE ddlc_x (a int);
ROLLBACK;
SELECT * FROM ddlc_t;
SET ivorysql.compatible_mode = oracle;

RESET ivorysql.ddl_commit;
DROP PROCEDURE ddlc_try;
DROP PROCEDURE ddlc_show;
DROP FUNCTION ddlc_f;
DROP TABLE ddlc_t, ddlc_old, ddlc_u;
