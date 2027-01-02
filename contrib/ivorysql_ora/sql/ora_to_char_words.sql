--
-- Numbers in words in the formats of dates: YEAR, SYEAR, SCC, SP, and ordinal numbers
--
CREATE TABLE tw (id NUMBER, d DATE);
INSERT INTO tw SELECT level, ADD_MONTHS(DATE '2026-01-01', 12 * (CASE level WHEN 1 THEN 0 WHEN 2 THEN -17 WHEN 3 THEN -26 WHEN 4 THEN -27 WHEN 5 THEN -54 WHEN 6 THEN -126 WHEN 7 THEN -121
  WHEN 8 THEN -1027 WHEN 9 THEN -1026 WHEN 10 THEN -1939 WHEN 11 THEN -2017 WHEN 12 THEN 7973 WHEN 13 THEN -116 END)) FROM dual CONNECT BY level <= 13;
SELECT TO_CHAR(d, 'YYYY') AS y, TO_CHAR(d, 'YEAR') AS year FROM tw ORDER BY d;
SELECT TO_CHAR(d, 'YEAR') AS a, TO_CHAR(d, 'Year') AS b, TO_CHAR(d, 'year') AS c, TO_CHAR(d, 'YEar') AS d, TO_CHAR(d, 'yEAR') AS e, '[' || TO_CHAR(d, 'fmSYEAR') || ']' AS s, '[' || TO_CHAR(d, 'SCC') || ']' AS scc,
  '[' || TO_CHAR(d, 'CC') || ']' AS cc FROM tw WHERE id = 5;
SELECT '[' || TO_CHAR(d, 'SYEAR') || ']' AS year, '[' || TO_CHAR(d, 'YEAR') || ']' AS year, '[' || TO_CHAR(d, 'SCC') || ']' AS scc, '[' || TO_CHAR(d, 'fmSCC') || ']' AS fm
  FROM (SELECT TO_DATE('-0087-03-15', 'SYYYY-MM-DD') AS d FROM dual UNION ALL SELECT TO_DATE('-1999-01-01', 'SYYYY-MM-DD') FROM dual UNION ALL SELECT DATE '0045-01-01' FROM dual);
-- the formats with an S have a place for the sign, those without have none
SELECT '[' || TO_CHAR(d, 'SYYYY') || ']' AS s, '[' || TO_CHAR(d, 'FMSYYYY') || ']' AS f, '[' || TO_CHAR(d, 'DD SYYYY') || ']' AS b, '[' || TO_CHAR(d, 'DDFMSYYYY') || ']' AS m, '[' || TO_CHAR(d, 'SY,YYY') || ']' AS c,
  '[' || TO_CHAR(d, 'FMSY,YYY') || ']' AS fc, '[' || TO_CHAR(d, 'Y,YYY') || ']' AS y, '[' || TO_CHAR(d, 'FMY,YYY') || ']' AS fy, '[' || TO_CHAR(d, 'CC') || ']' AS cc, '[' || TO_CHAR(d, 'YYYY') || ']' AS yy
  FROM (SELECT TO_DATE('-0044-03-15', 'SYYYY-MM-DD') AS d FROM dual UNION ALL SELECT TO_DATE('-1999-01-01', 'SYYYY-MM-DD') FROM dual UNION ALL SELECT DATE '0045-01-01' FROM dual UNION ALL SELECT DATE '2026-01-01' FROM dual);
-- and can be read with and without the blank
ALTER SESSION SET nls_date_format = 'SYYYY-MM-DD';
SELECT TO_DATE(' 2026-01-02', 'SYYYY-MM-DD') AS a, TO_DATE('2026-01-02', 'SYYYY-MM-DD') AS b, TO_DATE('-0044-01-02', 'SYYYY-MM-DD') AS c, TO_DATE(' 2026-01-02', 'FXSYYYY-MM-DD') AS d, TO_DATE('02  2026', 'DD SYYYY') AS e,
  TO_DATE('02 -0044', 'DD SYYYY') AS f, TO_DATE(' 2,026', 'SY,YYY') AS g, TO_DATE('-0,044', 'SY,YYY') AS h, TO_DATE('02 -1,044', 'DD SY,YYY') AS i, CAST(' 2026-01-02' AS DATE) AS j, CAST('2026-01-02' AS DATE) AS k FROM
  (SELECT 1 FROM dual) x;
SELECT TO_DATE(TO_CHAR(d), nls.value) - d AS same FROM tw, (SELECT value FROM nls_session_parameters WHERE parameter = 'NLS_DATE_FORMAT') nls WHERE id < 3;
CREATE VIEW tw_view AS SELECT id FROM tw WHERE d > DATE '2000-01-01' AND d < TO_DATE('-0044-01-01', 'SYYYY-MM-DD');
SELECT pg_get_viewdef('tw_view'::regclass);
DROP VIEW tw_view;
RESET nls_date_format;
-- spelled and ordinal numbers; the case is that of the element
SELECT TO_CHAR(d, 'DDSP') AS a, TO_CHAR(d, 'Ddsp') AS b, TO_CHAR(d, 'ddSP') AS c, TO_CHAR(d, 'DDSPTH') AS e, TO_CHAR(d, 'Ddthsp') AS f, TO_CHAR(d, 'ddspth') AS g, TO_CHAR(d, 'DDth') AS h, TO_CHAR(d, 'Ddth') AS i,
  TO_CHAR(d, 'ddTH') AS j, TO_CHAR(d, 'fmDDth') AS k FROM (SELECT DATE '2026-08-01' AS d FROM dual UNION ALL SELECT DATE '2026-08-12' FROM dual UNION ALL SELECT DATE '2026-08-20' FROM dual UNION ALL SELECT DATE '2026-08-31' FROM dual);
SELECT TO_CHAR(t, 'YYYYSP') AS y, TO_CHAR(t, 'DDDSP') AS ddd, TO_CHAR(t, 'MMSP') AS mm, TO_CHAR(t, 'HH24SP') AS hh, TO_CHAR(t, 'MISP') AS mi, TO_CHAR(t, 'SSSP') AS ss, TO_CHAR(t, 'Y,YYYsp') AS yc,
  TO_CHAR(t, 'Qspth') AS q, TO_CHAR(t, 'W"-"Dth') AS d, TO_CHAR(t, 'WWth') AS ww FROM (SELECT TIMESTAMP '2026-10-29 00:05:59' AS t FROM dual);
SELECT TO_CHAR(DATE '2030-12-30', 'CCTHSP "Century"') AS a, TO_CHAR(DATE '2030-12-30', 'Ccth "Century"') AS b, TO_CHAR(DATE '2030-12-30', 'Ccsp') AS c FROM dual;
-- a number in words by way of a Julian day
SELECT n, TO_CHAR(TO_DATE(n, 'J'), 'JSP') AS upper, TO_CHAR(TO_DATE(n, 'J'), 'Jsp') AS mixed, TO_CHAR(TO_DATE(n, 'J'), 'jspth') AS lower
  FROM (SELECT 1 AS n FROM dual UNION ALL SELECT 13 FROM dual UNION ALL SELECT 100 FROM dual UNION ALL SELECT 1001 FROM dual UNION ALL SELECT 40000 FROM dual UNION ALL SELECT 1234567 FROM dual UNION ALL
        SELECT 3377377 FROM dual UNION ALL SELECT 5373484 FROM dual UNION ALL SELECT 5000000 FROM dual) ORDER BY n;
-- the language doesn't matter, and what isn't a number has no suffix
SELECT '[' || TO_CHAR(DATE '2026-03-03', 'SCC CC SYYYY SY,YYY YEAR DDth', 'NLS_CALENDAR=''THAI BUDDHA''') || ']' AS thai FROM dual;
ALTER SESSION SET nls_language = 'GERMAN';
SELECT TO_CHAR(DATE '2026-03-03', 'Ddspth month YEAR') AS a, TO_CHAR(DATE '2026-03-03', 'DAYSP') AS b FROM dual;
ALTER SESSION SET nls_language = 'AMERICAN';
SELECT TO_CHAR(DATE '2026-03-03', 'fmDay, "the" ddspth "of" Month, Year') AS long FROM dual;
SELECT TO_CHAR(TIMESTAMP '2026-03-03 10:20:30.123456789', 'FF3SP') AS ff FROM dual;
SELECT LENGTH(TO_CHAR(DATE '2026-03-03', RPAD('JSP', 120, 'JSP'))) AS many, LENGTH(TO_CHAR(TO_DATE(3377377, 'J'), RPAD('JSPTH', 500, 'JSPTH'))) AS more FROM dual;
SELECT TO_DATE(1, 'J') - TO_DATE(100, 'J') AS days FROM dual;
SELECT TO_DATE(0, 'J') FROM dual;
-- not for input
SELECT TO_DATE('TWO', 'DDSP') FROM dual;
SELECT TO_DATE('TWENTY TWENTY-SIX', 'YEAR') FROM dual;
SELECT TO_DATE('21', 'SCC') FROM dual;
SELECT TO_CHAR(DATE '2026-03-03', 'YEARS') FROM dual;
-- PostgreSQL mode as before
SET ivorysql.compatible_mode = pg;
SELECT to_char(pg_catalog.date '2026-03-03', 'DDth DDTH ddTH') AS th, to_char(pg_catalog.date '2026-03-03', 'DDSP') AS sp, to_char(pg_catalog.date '2026-03-03', 'YEAR') AS year, to_char(pg_catalog.date '2026-03-03', 'SCC') AS scc,
  to_char(pg_catalog.date '2026-03-03', 'SYYYY SY,YYY CC') AS s, to_char(pg_catalog.date '0044-03-15 BC', 'YYYY CC Y,YYY') AS bc;
SET ivorysql.compatible_mode = oracle;
DROP TABLE tw;
