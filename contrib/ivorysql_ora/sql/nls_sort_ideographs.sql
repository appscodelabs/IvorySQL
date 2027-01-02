--
-- The sorts of NLS_SORT with an order of ideographs, which are in nls_han_*.txt
--
SET client_min_messages = error;	-- not every database has a binary locale
CREATE TABLE regress_han (id int, w varchar2(40));
INSERT INTO regress_han SELECT level, REGEXP_SUBSTR('一 丁 七 上 中 中国 中國 中心 二 人 京 伽 佳 假 刻 北京 北海 口 国 國 大 山 川 广 廣 张 張 日 日本 木 本 東 东 水 火 王 王伟 王芳 王小明 李 李娜 林 陈 陳 韓 龍 龙 龟 가 각 나 韓國 한국 アイ あい abc 1', '[^ ]+', 1, level)
  FROM dual CONNECT BY level <= 57;
CREATE TABLE regress_names (id int, name varchar2(60));
INSERT INTO regress_names SELECT level, REGEXP_SUBSTR('JAPANESE_M KOREAN_M SCHINESE_PINYIN_M SCHINESE_RADICAL_M SCHINESE_STROKE_M TCHINESE_RADICAL_M TCHINESE_STROKE_M UCA1210_JAPANESE UCA1210_KOREAN UCA1210_SCHINESE UCA1210_SCHINESE1 UCA1210_SCHINESE2 UCA1210_TCHINESE UCA1210_TCHINESE1 GENERIC_M', '[^ ]+', 1, level)
  FROM dual CONNECT BY level <= 15;
SELECT name, LISTAGG(w, ' ') WITHIN GROUP (ORDER BY NLSSORT(w, 'NLS_SORT=' || name), w COLLATE "C") AS words
  FROM regress_names n CROSS JOIN regress_han GROUP BY n.id, name HAVING n.id < 8 OR n.id = 15 ORDER BY n.id;

-- those of the Unicode Collation Algorithm have the same orders
SELECT a.name, b.name AS other, COUNT(CASE WHEN a.place <> b.place THEN 1 END) AS differences
  FROM (SELECT name, w, RANK() OVER (PARTITION BY name ORDER BY NLSSORT(w, 'NLS_SORT=' || name)) AS place FROM regress_names CROSS JOIN regress_han) a
  JOIN (SELECT name, w, RANK() OVER (PARTITION BY name ORDER BY NLSSORT(w, 'NLS_SORT=' || name)) AS place FROM regress_names CROSS JOIN regress_han) b ON a.w = b.w
  WHERE (a.name, b.name) IN (('UCA1210_JAPANESE', 'JAPANESE_M'), ('UCA1210_KOREAN', 'KOREAN_M'), ('UCA1210_SCHINESE', 'SCHINESE_PINYIN_M'), ('UCA1210_SCHINESE1', 'SCHINESE_RADICAL_M'),
    ('UCA1210_SCHINESE2', 'SCHINESE_STROKE_M'), ('UCA1210_TCHINESE', 'TCHINESE_STROKE_M'), ('UCA1210_TCHINESE1', 'TCHINESE_RADICAL_M'))
  GROUP BY a.name, b.name ORDER BY a.name;

-- every ideograph has a place of its own, whether its order has it or not
CREATE TABLE regress_all AS SELECT name, c, NLSSORT(c, 'NLS_SORT=' || name) AS k
  FROM (SELECT pg_catalog.chr(i)::varchar2(4) AS c FROM pg_catalog.generate_series(13312, 210041) AS i
    WHERE i BETWEEN 13312 AND 19903 OR i BETWEEN 19968 AND 40959 OR i BETWEEN 131072 AND 191456 OR i BETWEEN 196608 AND 210041) x
  CROSS JOIN regress_names WHERE id < 6;
SELECT name, COUNT(DISTINCT k) AS keys, MIN(LENGTH(k)) AS shortest, MAX(LENGTH(k)) AS longest FROM regress_all GROUP BY name ORDER BY name;
-- the first ones of each order, and the first ones that it doesn't have, which are ordered by radicals
SELECT name, LISTAGG(CASE WHEN listed = 1 THEN c END, '') WITHIN GROUP (ORDER BY n) AS first,
    LISTAGG(CASE WHEN listed = 2 THEN c END, '') WITHIN GROUP (ORDER BY n) AS others
  FROM (SELECT name, c, listed, ROW_NUMBER() OVER (PARTITION BY name, listed ORDER BY k) AS n
    FROM (SELECT name, c, k, CASE WHEN k < HEXTORAW('FB18') THEN 1 ELSE 2 END AS listed FROM regress_all) x) y
  WHERE n <= 20 GROUP BY name ORDER BY name;
DROP TABLE regress_all;

-- a radical or an ideograph in a circle comes after the ideograph, and a compatibility character is the same one
SELECT LISTAGG(c, ' ') WITHIN GROUP (ORDER BY NLSSORT(c, 'NLS_SORT=SCHINESE_STROKE_M')) AS stroke,
    LISTAGG(c, ' ') WITHIN GROUP (ORDER BY NLSSORT(c, 'NLS_SORT=SCHINESE_PINYIN_M')) AS pinyin
  FROM (SELECT REGEXP_SUBSTR('人 一 ⼀ ㊀ ⼈ ㊁ 二 七', '[^ ]+', 1, level) AS c FROM dual CONNECT BY level <= 8) x;
SELECT CASE WHEN NLSSORT(UNISTR('\F92C'), 'NLS_SORT=SCHINESE_PINYIN_M') = NLSSORT(UNISTR('\90CE'), 'NLS_SORT=SCHINESE_PINYIN_M') THEN 1 END AS bmp,
  CASE WHEN NLSSORT(UNISTR('\D87E\DC00'), 'NLS_SORT=TCHINESE_STROKE_M') = NLSSORT(UNISTR('\4E3D'), 'NLS_SORT=TCHINESE_STROKE_M') THEN 1 END AS supplementary FROM dual;

-- Hiragana and Katakana: a length mark counts like the vowel before it, an iteration mark like the letter
CREATE TABLE regress_kana (id int, w varchar2(40));
INSERT INTO regress_kana SELECT level, REGEXP_SUBSTR('かあ カア カー ｶｰ かー かぁ カァ かい かえ キー きい きあ かか かゝ カヽ がゝ がが かが かゞ カヾ ガガ ｶﾞｶﾞ コーヒー こおひい ー あーー あああ ンー んあ つつ つっ っつ ツヽ ﾂﾂ ン', '[^ ]+', 1, level)
  FROM dual CONNECT BY level <= 35;
SELECT name, LISTAGG(w, ' ') WITHIN GROUP (ORDER BY NLSSORT(w, 'NLS_SORT=' || name), w COLLATE "C") AS words, COUNT(DISTINCT NLSSORT(w, 'NLS_SORT=' || name)) AS keys
  FROM regress_kana CROSS JOIN (SELECT 1 AS id, 'JAPANESE_M' AS name FROM dual UNION ALL SELECT 2, 'UCA1210_JAPANESE' FROM dual UNION ALL SELECT 3, 'GENERIC_M' FROM dual
    UNION ALL SELECT 4, 'JAPANESE_M_CI' FROM dual UNION ALL SELECT 5, 'JAPANESE_M_AI' FROM dual UNION ALL SELECT 6, 'UCA0700_JAPANESE_S3_VN_BN_NY_EN_FN_HY_DN_MN' FROM dual) n GROUP BY n.id, name ORDER BY n.id;
SELECT CASE WHEN NLSSORT('カー', 'NLS_SORT=JAPANESE_M_CI') = NLSSORT('かあ', 'NLS_SORT=JAPANESE_M_CI') THEN 1 END AS length,
  CASE WHEN NLSSORT('カー', 'NLS_SORT=JAPANESE_M_CI') = NLSSORT('がー', 'NLS_SORT=JAPANESE_M_CI') THEN 1 END AS voiced,
  CASE WHEN NLSSORT('カー', 'NLS_SORT=JAPANESE_M_AI') = NLSSORT('がー', 'NLS_SORT=JAPANESE_M_AI') THEN 1 END AS voiced_ai FROM dual;
-- letters of the key with a limit and of the whole one
SELECT LENGTH(NLSSORT(RPAD('カー', 4000, 'カー'), 'NLS_SORT=JAPANESE_M')) <= 4000 AS short FROM dual;

-- keys don't change
SELECT name, NLSSORT('中-国', 'NLS_SORT=' || name) AS key FROM regress_names ORDER BY id;
SELECT NLSSORT('ガーゼ', 'NLS_SORT=JAPANESE_M') AS kana, NLSSORT('ガーゼ', 'NLS_SORT=UCA1210_JAPANESE') AS uca FROM dual;

-- the sort of the session, with a key and with the operators
ALTER SESSION SET NLS_SORT = SCHINESE_PINYIN_M;
SHOW nls_sort;
SELECT LISTAGG(w, ' ') WITHIN GROUP (ORDER BY w) AS words FROM regress_han WHERE id BETWEEN 32 AND 47;
CREATE FUNCTION regress_han_f(s varchar2) RETURN varchar2 IS BEGIN RETURN s; END;
/
SELECT COUNT(*) AS differences FROM (SELECT RANK() OVER (ORDER BY w) AS a, RANK() OVER (ORDER BY regress_han_f(w)) AS b, regress_han_f(w) AS f FROM regress_han) WHERE a <> b;
CREATE INDEX regress_han_i ON regress_han (NLSSORT(w, 'NLS_SORT=SCHINESE_PINYIN_M'));
SET enable_seqscan = off;
SET enable_sort = off;
EXPLAIN (COSTS OFF) SELECT w FROM regress_han ORDER BY w;
RESET enable_seqscan;
RESET enable_sort;
ALTER SESSION SET NLS_SORT = JAPANESE_M_CI NLS_COMP = LINGUISTIC;
SELECT w FROM regress_kana WHERE w = 'こーひー' ORDER BY id;
SELECT w FROM regress_kana WHERE w LIKE 'カー%' ORDER BY id;
SELECT w FROM regress_kana WHERE REGEXP_LIKE(w, '^[あ-お]+$') ORDER BY id;
ALTER SESSION SET NLS_SORT = BINARY NLS_COMP = BINARY;

-- options that the sorts don't have
SELECT NLSSORT('a', 'NLS_SORT=UCA1210_JAPANESE_S4_VS_BN_NY_EN_FN_HN_DN_MN') FROM dual;
SELECT NLSSORT('a', 'NLS_SORT=UCA1210_KOREAN_S4_VS_BN_NY_EN_FN_HY_DN_MN') FROM dual;
SELECT NLSSORT('a', 'NLS_SORT=UCA1210_JAPANESE_IVS') FROM dual;
SELECT sys._ora_sort_key('a', 127) FROM dual;
DROP TABLE regress_han, regress_names, regress_kana;
DROP FUNCTION regress_han_f(varchar2);

--
-- If the table of a sort changes, it gets another number, and REINDEX gives it to
-- the indexes with the former one.  99 is such a number, which stands for 100 now.
--
SELECT sys._ora_sort_key('a', 99) FROM dual;
SELECT sys._ora_sort_key('a', 99 + 8192) FROM dual;
CREATE TABLE regress_renew (id int, w varchar2(20));
-- a dump of an old database
CREATE INDEX regress_renew_d ON regress_renew (sys._ora_sort_key(w, 4195)) WHERE sys._ora_sort_key(w, 99) > HEXTORAW('00');
\d regress_renew_d
-- an upgraded database: take an expression with the former number from statistics
CREATE STATISTICS regress_renew_s ON (sys._ora_sort_key(w, 99)), id FROM regress_renew;
CREATE TABLE regress_renew_c (id int, w varchar2(20), CONSTRAINT regress_renew_k CHECK (sys._ora_sort_key(w, 99) > HEXTORAW('00')));
CREATE INDEX regress_renew_1 ON regress_renew (NLSSORT(w, 'NLS_SORT=GENERIC_M')) WHERE NLSSORT(w, 'NLS_SORT=GENERIC_M') > HEXTORAW('00');
CREATE INDEX regress_renew_2 ON regress_renew (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
SET allow_system_table_mods = on;
UPDATE pg_index SET indexprs = (SELECT stxexprs FROM pg_statistic_ext WHERE stxname = 'regress_renew_s'),
    indpred = (SELECT conbin FROM pg_constraint WHERE conname = 'regress_renew_k') WHERE indexrelid = 'regress_renew_1'::regclass;
UPDATE pg_index SET indexprs = (SELECT stxexprs FROM pg_statistic_ext WHERE stxname = 'regress_renew_s') WHERE indexrelid = 'regress_renew_2'::regclass;
RESET allow_system_table_mods;
DROP STATISTICS regress_renew_s;
DROP TABLE regress_renew_c;
\d regress_renew_1
\d regress_renew_2
INSERT INTO regress_renew VALUES (1, 'b');
REINDEX INDEX regress_renew_1;
REINDEX INDEX CONCURRENTLY regress_renew_2;
\d regress_renew_1
\d regress_renew_2
INSERT INTO regress_renew VALUES (1, 'b');
INSERT INTO regress_renew VALUES (2, 'A');
ALTER SESSION SET NLS_SORT = GENERIC_M;
SET enable_seqscan = off;
SET enable_sort = off;
DROP INDEX regress_renew_1;
EXPLAIN (COSTS OFF) SELECT id FROM regress_renew ORDER BY w;
SELECT id FROM regress_renew ORDER BY w;
RESET enable_seqscan;
RESET enable_sort;
ALTER SESSION SET NLS_SORT = BINARY;
-- a partitioned index
CREATE TABLE regress_renew_p (id int, w varchar2(20)) PARTITION BY RANGE (id);
CREATE TABLE regress_renew_p1 PARTITION OF regress_renew_p FOR VALUES FROM (1) TO (10);
CREATE INDEX regress_renew_pi ON regress_renew_p (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
CREATE STATISTICS regress_renew_s ON (sys._ora_sort_key(w, 99)), id FROM regress_renew_p;
SET allow_system_table_mods = on;
UPDATE pg_index SET indexprs = (SELECT stxexprs FROM pg_statistic_ext WHERE stxname = 'regress_renew_s') WHERE indexrelid IN (SELECT relid FROM pg_partition_tree('regress_renew_pi'));
RESET allow_system_table_mods;
DROP STATISTICS regress_renew_s;
SELECT indexrelid::regclass AS index, pg_get_expr(indexprs, indrelid) AS expression FROM pg_index WHERE indexrelid IN (SELECT relid FROM pg_partition_tree('regress_renew_pi')) ORDER BY 1;
CREATE TABLE regress_renew_p2 PARTITION OF regress_renew_p FOR VALUES FROM (10) TO (20);
REINDEX INDEX regress_renew_pi;
SELECT indexrelid::regclass AS index, pg_get_expr(indexprs, indrelid) AS expression FROM pg_index WHERE indexrelid IN (SELECT relid FROM pg_partition_tree('regress_renew_pi')) ORDER BY 1;
DROP TABLE regress_renew, regress_renew_p;
-- tables with rows, in each way to build an index again
CREATE TABLE regress_renew (id int, w varchar2(20));
INSERT INTO regress_renew SELECT level, CHR(96 + level) FROM dual CONNECT BY level <= 5;
CREATE UNIQUE INDEX regress_renew_u ON regress_renew (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
CREATE INDEX regress_renew_w ON regress_renew (id) WHERE NLSSORT(w, 'NLS_SORT=GENERIC_M') > HEXTORAW('00');
CREATE TABLE regress_renew_p (id int, w varchar2(20)) PARTITION BY RANGE (id);
CREATE TABLE regress_renew_p1 PARTITION OF regress_renew_p FOR VALUES FROM (1) TO (4);
CREATE TABLE regress_renew_p2 PARTITION OF regress_renew_p FOR VALUES FROM (4) TO (20);
INSERT INTO regress_renew_p SELECT * FROM regress_renew;
CREATE INDEX regress_renew_pi ON regress_renew_p (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
CREATE STATISTICS regress_renew_s ON (sys._ora_sort_key(w, 99)), id FROM regress_renew;
CREATE TABLE regress_renew_c (id int, w varchar2(20), CONSTRAINT regress_renew_k CHECK (sys._ora_sort_key(w, 99) > HEXTORAW('00')));
CREATE PROCEDURE regress_make_former IS
BEGIN
  PERFORM set_config('allow_system_table_mods', 'on', true);
  UPDATE pg_index SET indexprs = (SELECT stxexprs FROM pg_statistic_ext WHERE stxname = 'regress_renew_s')
    WHERE indexprs IS NOT NULL AND (indexrelid = 'regress_renew_u'::regclass OR indexrelid IN (SELECT relid FROM pg_partition_tree('regress_renew_pi')));
  UPDATE pg_index SET indpred = (SELECT conbin FROM pg_constraint WHERE conname = 'regress_renew_k') WHERE indexrelid = 'regress_renew_w'::regclass;
END;
/
CREATE VIEW regress_former AS SELECT indexrelid::regclass::text AS index, pg_get_indexdef(indexrelid) LIKE '%, 99)%' AS former,
    pg_get_indexdef(indexrelid) LIKE '%, 100)%' AS present, indisvalid
  FROM pg_index WHERE indrelid IN ('regress_renew'::regclass, 'regress_renew_p'::regclass, 'regress_renew_p1'::regclass, 'regress_renew_p2'::regclass)
    AND (indexprs IS NOT NULL OR indpred IS NOT NULL);
CALL regress_make_former();
SELECT * FROM regress_former ORDER BY index;
INSERT INTO regress_renew VALUES (6, 'f');
INSERT INTO regress_renew_p VALUES (6, 'f');
REINDEX INDEX regress_renew_u;
REINDEX INDEX regress_renew_w;
REINDEX INDEX regress_renew_pi;
SELECT * FROM regress_former ORDER BY index;
INSERT INTO regress_renew VALUES (6, 'f');
INSERT INTO regress_renew VALUES (7, 'f');
INSERT INTO regress_renew_p VALUES (6, 'f');
CALL regress_make_former();
REINDEX TABLE regress_renew;
REINDEX TABLE regress_renew_p;
SELECT * FROM regress_former WHERE former OR NOT present;
CALL regress_make_former();
REINDEX TABLE CONCURRENTLY regress_renew;
REINDEX INDEX CONCURRENTLY regress_renew_pi;
SELECT * FROM regress_former WHERE former OR NOT present OR NOT indisvalid;
CALL regress_make_former();
VACUUM FULL regress_renew;
CLUSTER regress_renew_p1 USING regress_renew_p1_nlssort_idx;
TRUNCATE regress_renew_p2;
SELECT * FROM regress_former ORDER BY index;
-- the keys are right
SET enable_seqscan = off;
SELECT id FROM regress_renew WHERE NLSSORT(w, 'NLS_SORT=GENERIC_M') > NLSSORT('c', 'NLS_SORT=GENERIC_M') ORDER BY NLSSORT(w, 'NLS_SORT=GENERIC_M');
SELECT id FROM regress_renew_p WHERE NLSSORT(w, 'NLS_SORT=GENERIC_M') < NLSSORT('c', 'NLS_SORT=GENERIC_M') ORDER BY NLSSORT(w, 'NLS_SORT=GENERIC_M');
RESET enable_seqscan;
DROP VIEW regress_former;
DROP PROCEDURE regress_make_former;
DROP TABLE regress_renew, regress_renew_p, regress_renew_c;
