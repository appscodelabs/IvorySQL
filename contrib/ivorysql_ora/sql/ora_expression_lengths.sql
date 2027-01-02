--
-- Types and lengths of expressions, as clients and CREATE TABLE AS see them
--
CREATE TABLE el_t (id int, r raw(10), r2 raw(4), v varchar2(7), c clob, nc nclob, ts timestamp(3));
INSERT INTO el_t VALUES (1, hextoraw('0102'), hextoraw('03'), 'short', 'a clob', 'an nclob', timestamp '2026-01-01 10:10:10.5');
INSERT INTO el_t VALUES (2, NULL, NULL, NULL, rpad('x', 5000, 'x'), NULL, NULL);

CREATE FUNCTION el_columns(tab varchar2) RETURN varchar2 IS
  res varchar2(1000);
BEGIN
  SELECT listagg(attname || ' ' || format_type(atttypid, atttypmod), ', ') WITHIN GROUP (ORDER BY attnum)
    INTO res FROM pg_attribute WHERE attrelid = tab::regclass AND attnum > 0;
  RETURN res;
END;
/

-- the result has the type of the first argument of NVL, also beside a CLOB
CREATE TABLE el_1 AS SELECT nvl(v, c) a, nvl(c, v) b, nvl(c, 'none') c, nvl('x', c) d, nvl(NULL, c) e, nvl(nc, v) f FROM el_t;
SELECT el_columns('el_1') FROM dual;
CREATE TABLE el_2 AS SELECT nvl2(id, v, c) a, nvl2(id, c, v) b, decode(id, 1, v, c) c, decode(id, 1, c, v) d, decode(id, 7, NULL, 1, v, c) e FROM el_t;
SELECT el_columns('el_2') FROM dual;
-- COALESCE and CASE return a CLOB if there is one
CREATE TABLE el_3 AS SELECT coalesce(v, c) a, CASE WHEN id = 1 THEN v ELSE c END b FROM el_t;
SELECT el_columns('el_3') FROM dual;
-- nothing is cut off
SELECT length(a) AS a, length(b) AS b, length(c) AS c FROM el_1 ORDER BY length(b);
SELECT id, length(nvl(v, c)) AS a, length(decode(id, 1, v, c)) AS b, length(nvl2(v, v, c)) AS c FROM el_t ORDER BY id;

-- a RAW has the largest length of the arguments, and NULL doesn't count
CREATE TABLE el_4 AS SELECT CASE WHEN id = 1 THEN r END a, CASE WHEN id = 1 THEN r ELSE NULL END b, decode(id, 1, r, 2, NULL) c,
  nvl(r2, r) d, nvl(r, hextoraw('FF')) e, coalesce(r2, r, NULL) f, nullif(r, r2) g, greatest(r, r2) h, nvl2(id, r2, r) i FROM el_t;
SELECT el_columns('el_4') FROM dual;
CREATE TABLE el_5 AS SELECT hextoraw('0102') a, hextoraw('010203') b, sys_guid() c, nvl(r2, sys_guid()) d, hextoraw(v) e, nvl(r, hextoraw(v)) f FROM el_t WHERE id = 3;
SELECT el_columns('el_5') FROM dual;
CREATE TABLE el_6 AS SELECT max(r) a, min(r2) b, nullif(max(r), hextoraw('00')) c, nvl(max(r2), sys_guid()) d, any_value(r) e, max(hextoraw(v)) f FROM el_t WHERE id = 3;
SELECT el_columns('el_6') FROM dual;
CREATE TABLE el_7 AS SELECT max(r) OVER () a, first_value(r) OVER (ORDER BY id) b, last_value(r2) OVER (ORDER BY id) c,
  lag(r2, 1, r) OVER (ORDER BY id) d, nth_value(r, 2) OVER (ORDER BY id) e FROM el_t;
SELECT el_columns('el_7') FROM dual;
-- an aggregate beside or in a window function
CREATE TABLE el_7a AS SELECT id, max(r) a, nullif(min(r2), hextoraw('00')) b, row_number() OVER (ORDER BY id) c,
  lag(max(r2)) OVER (ORDER BY id) d, nvl(max(r2), max(r)) e FROM el_t GROUP BY id;
SELECT el_columns('el_7a') FROM dual;
CREATE TABLE el_8 AS SELECT r2 a, r b FROM el_t UNION SELECT r, hextoraw('77') FROM el_t;
SELECT el_columns('el_8') FROM dual;
-- with an index, MIN and MAX have the same length
CREATE INDEX el_i ON el_t (r);
SET enable_seqscan = off;
CREATE TABLE el_9 AS SELECT max(r) a, min(r) b FROM el_t;
RESET enable_seqscan;
SELECT el_columns('el_9') FROM dual;
SELECT a, b FROM el_9;

-- the same in a view, and when its text is read again
CREATE VIEW el_v AS SELECT max(r) a, nvl(max(r2), sys_guid()) b, nullif(max(r), hextoraw('00')) c, hextoraw('0102') d,
  CASE WHEN max(id) = 1 THEN max(r2) END e, nvl(max(v), 'x') f FROM el_t;
SELECT el_columns('el_v') FROM dual;
DECLARE
  txt varchar2(4000) := pg_get_viewdef('el_v'::regclass);
BEGIN
  EXECUTE IMMEDIATE 'CREATE OR REPLACE VIEW el_v AS ' || rtrim(txt, ';');
END;
/
SELECT el_columns('el_v') FROM dual;

-- rows of a recursive query can be longer than the first ones
WITH RECURSIVE q(s, r, t, n) AS (
  SELECT v, r2, ts, 1 FROM el_t WHERE id = 1
  UNION ALL
  SELECT s || '-longer', hextoraw('0102030405'), t + INTERVAL '0.123456' SECOND, n + 1 FROM q WHERE n < 3)
SELECT s, r, t, n FROM q ORDER BY n;
-- columns keep their length if all rows have it, also if others depend on them
CREATE TABLE el_10 AS WITH RECURSIVE q(a, b, c, d, n) AS (
  SELECT r, r2, r2, ts, 1 FROM el_t WHERE id = 1
  UNION ALL
  SELECT a, a, b, d, n + 1 FROM q WHERE n < 3)
SELECT a, b, c, d, n FROM q;
SELECT el_columns('el_10') FROM dual;
SELECT a, b, c, d FROM el_10 ORDER BY n;
-- lengths that go from column to column
CREATE TABLE el_11 AS WITH RECURSIVE q(a, b, c, d, e, f, g, h, n) AS (
  SELECT r2, r2, r2, r2, r2, r2, r2, v, 1 FROM el_t WHERE id = 1
  UNION ALL
  SELECT b, c, d, e, f, g, hextoraw('0102030405060708'), h || n, n + 1 FROM q WHERE n < 9)
SELECT a, b, g, h, n FROM q;
SELECT el_columns('el_11') FROM dual;
SELECT a, b, g, h FROM el_11 ORDER BY n;

DROP VIEW el_v;
DROP TABLE el_1, el_2, el_3, el_4, el_5, el_6, el_7, el_8, el_9, el_10, el_11, el_t;
DROP FUNCTION el_columns;
