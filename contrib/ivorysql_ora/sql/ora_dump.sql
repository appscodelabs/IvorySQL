--
-- DUMP, which shows the bytes that Oracle stores for a value, and ORA_HASH
--
SELECT DUMP('Kiwi') AS literal, DUMP(CAST('Kiwi' AS VARCHAR2(10))) AS v, DUMP(CAST('Kiwi' AS CHAR(6))) AS c FROM dual;
SELECT DUMP('Kiwi', 8) AS oct, DUMP('Kiwi', 10) AS dec, DUMP('Kiwi', 16) AS hex, DUMP('Ki' || CHR(9) || CHR(127), 17) AS chars FROM dual;
SELECT regexp_replace(DUMP('Kiwi', 1016), 'CharacterSet=\w+', 'CharacterSet=x') AS hex, DUMP(75, 1016) AS n,
       CASE WHEN DUMP('Kiwi', 1017) LIKE '%CharacterSet=' || SUBSTR(SYS_CONTEXT('USERENV', 'LANGUAGE'), INSTR(SYS_CONTEXT('USERENV', 'LANGUAGE'), '.') + 1) || ': K,i,w,i' THEN 'same' END AS name FROM dual;
-- a part: the length is still that of the value
SELECT DUMP('mandarin', 17, 3, 2) AS a, DUMP('mandarin', 17, 7) AS b, DUMP('mandarin', 17, -3) AS c, DUMP('mandarin', 17, 7, 10) AS d, DUMP('mandarin', 17, 20) AS e FROM dual;
SELECT DUMP('mandarin', 10, 1, -1) FROM dual;
SELECT NVL(DUMP(NULL), 'null') AS a, NVL(DUMP(''), 'null') AS b, NVL(DUMP(CAST(NULL AS NUMBER), 16), 'null') AS c, NVL(DUMP('x', NULL), 'null') AS d FROM dual;
-- numbers
SELECT n, DUMP(n) AS d FROM (SELECT 0 AS n FROM dual UNION ALL SELECT 7 FROM dual UNION ALL SELECT -7 FROM dual UNION ALL SELECT 4200 FROM dual
  UNION ALL SELECT 0.035 FROM dual UNION ALL SELECT -1234.5 FROM dual UNION ALL SELECT 1e100 FROM dual) ORDER BY n;
SELECT DUMP(42) AS i, DUMP(42.0) AS n, DUMP(CAST(42 AS NUMBER(5,2))) AS p, DUMP(42::pg_catalog.int8) AS b FROM dual;
SELECT DUMP(1/3) AS third, DUMP(CAST(42 AS NUMBER), 16) AS hex FROM dual;
SELECT DUMP(CAST(2.5 AS BINARY_FLOAT)) AS f, DUMP(CAST(-2.5 AS BINARY_FLOAT)) AS nf, DUMP(CAST(2.5 AS BINARY_DOUBLE)) AS d, DUMP(CAST(-2.5 AS BINARY_DOUBLE)) AS nd FROM dual;
SELECT DUMP(CAST(0 AS BINARY_FLOAT)) AS z, DUMP(CAST('-0' AS BINARY_FLOAT)) AS nz, DUMP(CAST('NaN' AS BINARY_DOUBLE)) AS nan FROM dual;
-- dates and intervals
SELECT DUMP(TO_DATE('2031-08-09 17:05:59', 'YYYY-MM-DD HH24:MI:SS')) AS d, DUMP(DATE '-0044-03-15') AS bc FROM dual;
SELECT DUMP(TIMESTAMP '2031-08-09 17:05:59') AS t, DUMP(TIMESTAMP '2031-08-09 17:05:59.000256') AS f FROM dual;
SELECT DUMP(TIMESTAMP '2031-08-09 17:05:59 +05:30') AS east, DUMP(TIMESTAMP '2031-08-09 17:05:59.5 -03:30') AS west FROM dual;
SELECT DUMP(CAST(TIMESTAMP '2031-08-09 17:05:59 +05:30' AS TIMESTAMP WITH LOCAL TIME ZONE)) AS ltz FROM dual;
SELECT DUMP(INTERVAL '3-4' YEAR TO MONTH) AS ym, DUMP(INTERVAL '-3-4' YEAR TO MONTH) AS nym FROM dual;
SELECT DUMP(INTERVAL '5 06:07:08.9' DAY TO SECOND) AS ds FROM dual;
SELECT DUMP(INTERVAL '-5 06:07:08.9' DAY TO SECOND) AS nds FROM dual;
-- RAW and LOBs
SELECT DUMP(HEXTORAW('00FF10')) AS r, DUMP(HEXTORAW('00FF10'), 16) AS h, DUMP(TO_CLOB('fig')) AS c FROM dual;
SELECT DUMP(TO_BLOB(HEXTORAW('00FF'))) FROM dual;
-- columns
CREATE TABLE dump_tab (id INTEGER, name VARCHAR2(20), code CHAR(3), born DATE, c CLOB);
INSERT INTO dump_tab VALUES (1, 'Lemon', 'L', DATE '2030-02-28', 'x'), (2, NULL, 'M1', NULL, NULL);
SELECT id, DUMP(name) AS name, DUMP(code) AS code, DUMP(born) AS born, DUMP(c) AS c FROM dump_tab ORDER BY id;
SELECT id FROM dump_tab WHERE DUMP(code, 16) LIKE '%20%' ORDER BY id;
DECLARE
  s VARCHAR2(10) := 'Plum';
  n NUMBER := 60;
BEGIN
  RAISE NOTICE '% / %', DUMP(s), DUMP(n);
END;
/
-- ORA_HASH: our own values, so show only what programs rely on
SELECT COUNT(*) AS n, MIN(h) AS lo, MAX(h) AS hi, COUNT(DISTINCT h) AS buckets FROM (SELECT ORA_HASH(LEVEL, 7) AS h FROM dual CONNECT BY LEVEL <= 1000);
SELECT CASE WHEN MIN(c) > 60 AND MAX(c) < 190 THEN 'even' ELSE 'uneven' END AS spread FROM (SELECT ORA_HASH('row ' || LEVEL, 7) AS h, COUNT(*) AS c FROM dual CONNECT BY LEVEL <= 1000 GROUP BY ORA_HASH('row ' || LEVEL, 7));
SELECT COUNT(DISTINCT ORA_HASH(LEVEL)) AS distinct_values FROM dual CONNECT BY LEVEL <= 1000;
-- equal values have equal hashes, also with other types of numbers
SELECT CASE WHEN ORA_HASH(5) = ORA_HASH(5.00) THEN 'ok' END AS a, CASE WHEN ORA_HASH(5) = ORA_HASH(CAST(5 AS NUMBER(9,3))) THEN 'ok' END AS b,
       CASE WHEN ORA_HASH('fig') = ORA_HASH(CAST('fig' AS VARCHAR2(9))) THEN 'ok' END AS c,
       CASE WHEN ORA_HASH('fig', 4294967295, 1) <> ORA_HASH('fig', 4294967295, 2) THEN 'ok' END AS seed,
       CASE WHEN ORA_HASH('fig') = ORA_HASH('fig', 4294967295, 0) THEN 'ok' END AS defaults,
       CASE WHEN ORA_HASH('fig', 99) = MOD(ORA_HASH('fig'), 100) THEN 'ok' END AS bucket FROM dual;
SELECT NVL(TO_CHAR(ORA_HASH(NULL)), 'null') AS a, NVL(TO_CHAR(ORA_HASH('', 9, 3)), 'null') AS b, ORA_HASH('x', 0) AS c, NVL(TO_CHAR(ORA_HASH('x', NULL)), 'null') AS d FROM dual;
SELECT COUNT(*) FROM dump_tab WHERE ORA_HASH(ROWID, 2) IN (0, 1, 2) AND NVL(ORA_HASH(born, 2), 0) <= 2 AND ORA_HASH(code) > 0;
SELECT ORA_HASH('x', -1) FROM dual;
SELECT ORA_HASH('x', 4294967296) FROM dual;
SELECT ORA_HASH('x', 9, -1) FROM dual;
SELECT ORA_HASH(c) FROM dump_tab;
SELECT DUMP(ROWID) FROM dump_tab;
SELECT ORA_HASH(CAST('123456789012345678901234567890123456789012345678901234567890' AS pg_catalog.numeric), 0) AS long FROM dual;
CREATE TYPE dump_obj AS OBJECT (a NUMBER);
SELECT ORA_HASH(dump_obj(1)) FROM dual;
SELECT DUMP(dump_obj(1)) FROM dual;
DROP TYPE dump_obj;
-- an index and a view
CREATE INDEX dump_idx ON dump_tab (ORA_HASH(name, 15));
CREATE VIEW dump_view AS SELECT id, DUMP(name, 16) AS d FROM dump_tab;
SELECT * FROM dump_view ORDER BY id;
DROP VIEW dump_view;
DROP TABLE dump_tab;
