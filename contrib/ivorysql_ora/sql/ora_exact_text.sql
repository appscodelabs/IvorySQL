--
-- ALTER TABLE ... ALTER COLUMN TYPE and DETACH PARTITION write expressions as
-- text and read them again.  They must stay the same with all settings.
--
CREATE PROCEDURE exact_formats IS
BEGIN
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_DATE_FORMAT = 'SYYYY-MM-DD HH24:MI:SS']';
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_TIMESTAMP_FORMAT = 'YYYY-MM-DD HH24:MI:SS.FF6']';
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_TIMESTAMP_TZ_FORMAT = 'YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM']';
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_NUMERIC_CHARACTERS = '.,']';
END;
/
CREATE PROCEDURE short_formats IS
BEGIN
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_DATE_FORMAT = 'DD-MON-RR']';
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_TIMESTAMP_FORMAT = 'DD-MON-RR HH24:MI']';
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_TIMESTAMP_TZ_FORMAT = 'DD-MON-RR HH24:MI']';
  EXECUTE IMMEDIATE q'[ALTER SESSION SET NLS_NUMERIC_CHARACTERS = ',.']';
END;
/

CALL exact_formats();
CREATE TYPE exact_type AS (x int4);
CREATE DOMAIN exact_domain AS exact_type
  CONSTRAINT exact_domain_c CHECK ((VALUE).x <> 2.5 AND DATE '1910-05-06' < DATE '1911-05-06');
CREATE TABLE exact_t (a int4,
  d date DEFAULT DATE '1910-05-06',
  n number DEFAULT 2.5,
  g number GENERATED ALWAYS AS (CASE WHEN d > DATE '1910-05-06' THEN 1.5 ELSE 2.5 END) STORED,
  f float8, t timestamp, z timestamp with time zone, l timestamp with local time zone,
  CONSTRAINT exact_date CHECK (a > 0 AND d <> TO_DATE('1910-05-06 13:14:15', 'YYYY-MM-DD HH24:MI:SS')
    AND d > TIMESTAMP '1910-05-06 13:14:15'::date),
  CONSTRAINT exact_timestamp CHECK (a > 0 AND t > TIMESTAMP '1910-05-06 13:14:15.123456'),
  CONSTRAINT exact_tz CHECK (a > 0 AND z > TIMESTAMP '1910-05-06 13:14:15.5 +03:00'),
  CONSTRAINT exact_ltz CHECK (a > 0 AND l > '1910-05-06 13:14:15.5'::timestamp with local time zone),
  CONSTRAINT exact_ym CHECK (a > 0 AND INTERVAL '123-04' YEAR(3) TO MONTH > INTERVAL '-5' MONTH),
  CONSTRAINT exact_ds CHECK (a > 0 AND INTERVAL '-3 04:05:06.789' DAY TO SECOND(3) < INTERVAL '0.25' SECOND),
  CONSTRAINT exact_number CHECK (a <> 1.5 AND a <> -1.5 AND n < 1234567.89),
  CONSTRAINT exact_binary CHECK (a > 0 AND 1.5d < 2.5f AND f > '0.1234567890123456'::float8));
CREATE INDEX exact_partial ON exact_t (a) WHERE d > DATE '1910-05-06' AND a <> 1.5;
CREATE INDEX exact_expression ON exact_t (a, (CASE WHEN d > DATE '1910-05-06' THEN 1.5 ELSE 2.5 END));
CREATE STATISTICS exact_statistics ON a, (CASE WHEN d > DATE '1910-05-06' THEN 1.5 ELSE 2.5 END) FROM exact_t;
SET ivorysql.enable_emptystring_to_null = off;
ALTER TABLE exact_t ADD s text, ADD CONSTRAINT exact_empty CHECK (a > 0 AND s <> '');
RESET ivorysql.enable_emptystring_to_null;

CREATE VIEW exact_definitions AS
  SELECT conname::text AS name, pg_get_constraintdef(oid)::text AS definition FROM pg_constraint
    WHERE conrelid = 'exact_t'::regclass OR conname = 'exact_domain_c'
  UNION ALL SELECT indexrelid::regclass::text, pg_get_indexdef(indexrelid) FROM pg_index
    WHERE indrelid = 'exact_t'::regclass
  UNION ALL SELECT stxname::text, pg_get_statisticsobjdef_expressions(oid)::text FROM pg_statistic_ext
    WHERE stxname = 'exact_statistics'
  UNION ALL SELECT 'column ' || adnum, pg_get_expr(adbin, adrelid) FROM pg_attrdef
    WHERE adrelid = 'exact_t'::regclass;
CREATE TABLE exact_before AS SELECT * FROM exact_definitions;
SELECT COUNT(*) FROM exact_before;

CALL short_formats();
SET extra_float_digits = 0;
ALTER TABLE exact_t ALTER a TYPE bigint, ALTER n TYPE number(12,2), ALTER s TYPE varchar2(10);
ALTER TYPE exact_type ALTER ATTRIBUTE x TYPE bigint;
RESET extra_float_digits;
-- the formats of the session are the same as before
SELECT d FROM (SELECT DATE '1910-05-06' AS d);
CALL exact_formats();
-- only what the new types change
SELECT d.name, d.definition FROM exact_definitions d
  WHERE NOT EXISTS (SELECT 1 FROM exact_before b WHERE b.name = d.name AND b.definition = d.definition)
  ORDER BY d.name COLLATE pg_catalog."C";
SELECT definition FROM exact_definitions WHERE name IN ('exact_date', 'exact_ltz', 'exact_partial')
  ORDER BY name COLLATE pg_catalog."C";
DROP VIEW exact_definitions;
DROP TABLE exact_t, exact_before;
DROP DOMAIN exact_domain;
DROP TYPE exact_type;

-- what depends on a column otherwise doesn't allow another type
CREATE TABLE exact_t (a integer, d date);
CREATE POLICY exact_policy ON exact_t USING (a > 0 AND d > DATE '1910-05-06');
ALTER TABLE exact_t ALTER a TYPE bigint;
DROP POLICY exact_policy ON exact_t;
CREATE RULE exact_rule AS ON UPDATE TO exact_t WHERE new.a > 0 AND new.d > DATE '1910-05-06' DO NOTHING;
ALTER TABLE exact_t ALTER a TYPE bigint;
DROP TABLE exact_t;

-- LIKE, ATTACH PARTITION and SPLIT PARTITION copy expressions without text
CALL short_formats();
CREATE TABLE exact_t (a integer, d date DEFAULT DATE '1910-05-06',
  CONSTRAINT exact_c CHECK (d <> DATE '1910-07-08')) PARTITION BY RANGE (d);
CREATE INDEX exact_i ON exact_t (a) WHERE d > DATE '1910-05-06';
CREATE TABLE exact_p1 (LIKE exact_t INCLUDING ALL);
ALTER TABLE exact_t ATTACH PARTITION exact_p1 FOR VALUES FROM (DATE '1910-01-01') TO (DATE '1911-01-01');
ALTER TABLE exact_t SPLIT PARTITION exact_p1 INTO
  (PARTITION exact_p1 FOR VALUES FROM (DATE '1910-01-01') TO (DATE '1910-07-01'),
   PARTITION exact_p2 FOR VALUES FROM (DATE '1910-07-01') TO (DATE '1911-01-01'));
ALTER TABLE exact_t ALTER a TYPE bigint;
CALL exact_formats();
SELECT c.relname, pg_get_expr(c.relpartbound, c.oid) AS bound, pg_get_constraintdef(k.oid) AS "check",
    pg_get_expr(i.indpred, i.indrelid) AS predicate
  FROM pg_class c JOIN pg_constraint k ON k.conrelid = c.oid AND k.contype = 'c'
    JOIN pg_index i ON i.indrelid = c.oid AND i.indpred IS NOT NULL
  WHERE c.relname IN ('exact_t', 'exact_p1', 'exact_p2') ORDER BY c.relname COLLATE pg_catalog."C";
DROP TABLE exact_t;

-- A partition can't be detached while a foreign key refers to its rows
CREATE TABLE exact_t (d date PRIMARY KEY) PARTITION BY RANGE (d);
CREATE TABLE exact_p1 PARTITION OF exact_t FOR VALUES FROM (DATE '1910-01-01') TO (DATE '1911-01-01');
CREATE TABLE exact_p2 PARTITION OF exact_t FOR VALUES FROM (DATE '2010-01-01') TO (DATE '2011-01-01');
CREATE TABLE exact_f (d date REFERENCES exact_t);
INSERT INTO exact_t VALUES (DATE '1910-05-06');
INSERT INTO exact_f VALUES (DATE '1910-05-06');
CALL short_formats();
ALTER TABLE exact_t DETACH PARTITION exact_p1;
ALTER TABLE exact_t DETACH PARTITION exact_p2;
DROP TABLE exact_f, exact_t, exact_p2;
CREATE TABLE exact_t (n number PRIMARY KEY) PARTITION BY RANGE (n);
CREATE TABLE exact_p1 PARTITION OF exact_t FOR VALUES FROM (1.5) TO (2.5);
CREATE TABLE exact_f (n number REFERENCES exact_t);
INSERT INTO exact_t VALUES (1.75);
INSERT INTO exact_f VALUES (1.75);
ALTER TABLE exact_t DETACH PARTITION exact_p1;
DROP TABLE exact_f, exact_t;

DROP PROCEDURE exact_formats, short_formats;
RESET nls_date_format;
RESET nls_timestamp_format;
RESET nls_timestamp_tz_format;
RESET nls_numeric_characters;
