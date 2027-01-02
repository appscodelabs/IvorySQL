--
-- Strings that the JSON functions make
--
CREATE TABLE js (id NUMBER, j JSON, v VARCHAR2(100));
INSERT INTO js VALUES (1, '{"a":true,"n":1.5}', '{"a" : false}');
INSERT INTO js VALUES (2, '{"a":false,"n":null}', '{"a" : "t"}');
-- booleans
SELECT id, JSON_VALUE(j, '$.a') AS a, JSON_VALUE(j, '$.a' RETURNING VARCHAR2(10)) AS v, JSON_VALUE(j, '$.a' RETURNING CHAR(6)) || '|' AS c,
  JSON_VALUE(j, '$.a' RETURNING CLOB) AS l, JSON_VALUE(v, '$.a') AS va, JSON_VALUE(j, '$.n') AS n FROM js ORDER BY id;
-- too long, no number
SELECT JSON_VALUE('{"a":true}', '$.a' RETURNING VARCHAR2(3)) AS v, JSON_VALUE('{"a":true}', '$.a' RETURNING NUMBER) AS n FROM dual;
SELECT JSON_VALUE('{"a":true}', '$.a' RETURNING VARCHAR2(3) ERROR ON ERROR) AS v FROM dual;
SELECT JSON_VALUE('{"a":"word"}', '$.a' RETURNING CHAR(3)) AS a, JSON_VALUE('{"a":"word"}', '$.a' RETURNING VARCHAR2(3 CHAR)) AS b,
  JSON_VALUE('{"a":"word"}', '$.a' RETURNING CHAR(3 CHAR)) AS c, JSON_VALUE('{"a":"word"}', '$.a' RETURNING VARCHAR2(3) DEFAULT '?' ON ERROR) AS d FROM dual;
SELECT t.* FROM JSON_TABLE('[{"a":"word"},{"a":"x"}]', '$[*]' COLUMNS (a VARCHAR2(3) PATH '$.a')) t;
-- PostgreSQL's types as before
SELECT JSON_VALUE('{"a":true}', '$.a' RETURNING text) AS t, JSON_VALUE('{"a":true}', '$.a' RETURNING pg_catalog.bool) AS b,
  JSON_VALUE('{"a":true}', '$.a' RETURNING JSON) AS j FROM dual;
SELECT t.* FROM js, JSON_TABLE(j, '$' COLUMNS (a VARCHAR2(5) PATH '$.a', b CLOB PATH '$.a', c text PATH '$.a', e VARCHAR2(5) EXISTS PATH '$.a')) t ORDER BY js.id;
DECLARE
  s VARCHAR2(10);
BEGIN
  s := JSON_VALUE('{"a":true}', '$.a');
  RAISE NOTICE '% %', s, JSON_OBJECT('b' VALUE s, 'c' VALUE 1);
  IF JSON_VALUE('{"a":false}', '$.a') = 'false' THEN
    RAISE NOTICE 'false';
  END IF;
END;
/
-- blanks
SELECT JSON_OBJECT('a' VALUE 1, 'b : c' VALUE 'x, "y" : \ z', 'd' VALUE NULL) AS o, JSON_ARRAY(1, ' a , b ', 3) AS a FROM dual;
SELECT JSON_OBJECTAGG(('k ' || id) VALUE v) AS o, JSON_ARRAYAGG(id ORDER BY id) AS a, JSON_ARRAYAGG(v ORDER BY id RETURNING CLOB) AS c FROM js;
SELECT JSON_OBJECT('a' VALUE JSON_ARRAY(1, 2, JSON_OBJECT('b' VALUE 3)), 'c' VALUE JSON_ARRAY(SELECT id FROM js ORDER BY id) RETURNING VARCHAR2(100)) AS nested FROM dual;
SELECT id, JSON_ARRAYAGG(id) OVER (ORDER BY id) AS w FROM js ORDER BY id;
SELECT JSON_OBJECT() AS o, JSON_ARRAY() AS a, JSON_OBJECT('a' VALUE 1 RETURNING JSON) AS j FROM dual;
-- JSON of the user stays as it is
SELECT JSON_OBJECT('a' VALUE v FORMAT JSON, 'b' VALUE '[1, 2]' FORMAT JSON) AS o, JSON_ARRAY(v FORMAT JSON, j) AS a FROM js ORDER BY id;
-- JSON_QUERY returns a string without any blanks
SELECT JSON_QUERY('{"a": [1, {"b": "x, y : z"}]}', '$.a') AS q, JSON_QUERY('{"a": [1, {"b": "x, y : z"}]}', '$.a' RETURNING VARCHAR2(40)) AS v,
  JSON_QUERY('{"a": [1, {"b": "x, y : z"}]}', '$.a' RETURNING CLOB) AS c, JSON_QUERY('{"a": [1, {"b": "x, y : z"}]}', '$.a' RETURNING JSON) AS j FROM dual;
SELECT JSON_QUERY('{"a": "b : c"}', '$.a') AS a, JSON_QUERY('{"a": "b : c"}', '$.a' OMIT QUOTES) AS b, JSON_QUERY('{"a": "b : c"}', '$.a' WITH WRAPPER) AS c,
  JSON_QUERY('{"a": [1, 2]}', '$.a' OMIT QUOTES) AS d, JSON_QUERY('{"a": [1, 2]}', '$.b' EMPTY ARRAY ON EMPTY) AS e, JSON_QUERY('{"a": [1, 2]}', '$.b') AS f,
  JSON_QUERY('{"a": [1, 2]}', '$.a' RETURNING VARCHAR2(3)) AS g, JSON_QUERY('{"a": [1, 2]}', '$.a' RETURNING VARCHAR2(5) ERROR ON ERROR) AS h FROM dual;
SELECT LENGTH(JSON_QUERY('{"a": [1, 2]}', '$.a')) AS l, JSON_QUERY('{"a": [1, 2]}', '$.a') || '!' AS c FROM dual WHERE JSON_QUERY('{"a": [1, 2]}', '$.a') = '[1,2]';
SELECT t.* FROM JSON_TABLE('{"a": [1, {"b": 2}]}', '$' COLUMNS (v VARCHAR2(40) FORMAT JSON PATH '$.a', c CLOB FORMAT JSON PATH '$.a', j JSON PATH '$.a', jf JSON FORMAT JSON PATH '$.a',
  t text FORMAT JSON PATH '$.a', w VARCHAR2(40) FORMAT JSON PATH '$.a[*]' WITH WRAPPER)) t;
-- what these functions make is JSON for the other ones, also if it is a string
SELECT JSON_OBJECT('a' VALUE JSON_QUERY('{"x": [1, 2]}', '$.x'), 'b' VALUE JSON_QUERY('{"x": [1, 2]}', '$.x' RETURNING VARCHAR2(20)),
  'c' VALUE JSON_ARRAY(1, 2 RETURNING VARCHAR2(20)), 'd' VALUE JSON_OBJECT('e' VALUE 1 RETURNING CLOB)) AS o FROM dual;
SELECT JSON_ARRAY(JSON_SERIALIZE('{"a":1}'), JSON_VALUE('{"a":"[1]"}', '$.a')) AS a, JSON_ARRAYAGG(JSON_OBJECT('i' VALUE id RETURNING VARCHAR2(20)) ORDER BY id) AS g FROM js;
CREATE TABLE js_into (j JSON, b JSONB, v VARCHAR2(40));
INSERT INTO js_into VALUES (JSON_QUERY('{"x": [1, 2]}', '$.x'), JSON_QUERY('{"x": [1, 2]}', '$.x'), JSON_QUERY('{"x": [1, 2]}', '$.x'));
INSERT INTO js_into SELECT v, v, v FROM js WHERE id = 1;
INSERT INTO js_into (j) SELECT '{' || v FROM js;
UPDATE js_into SET b = JSON_VALUE('{"a":"[3, 4]"}', '$.a' RETURNING CLOB) WHERE v = '[1,2]';
SELECT * FROM js_into ORDER BY v;
DROP TABLE js_into;
-- EXISTS, WRAPPER before PATH, and any expression as key
SELECT t.* FROM js, JSON_TABLE(j, '$' COLUMNS (e NUMBER EXISTS PATH '$.a', f NUMBER(1) EXISTS PATH '$.b', g INTEGER EXISTS PATH '$.a', h VARCHAR2(5) EXISTS PATH '$.b', i NUMBER EXISTS PATH 'lax $.a.size()')) t ORDER BY js.id;
SELECT SUM(e) AS s FROM js, JSON_TABLE(j, '$' COLUMNS (e NUMBER EXISTS PATH '$.a ? (@ == true)')) t;
SELECT t.* FROM JSON_TABLE('{"a":[1,2],"b":3}', '$' COLUMNS (w VARCHAR2(20) FORMAT JSON WITH WRAPPER PATH '$.a[*]', x VARCHAR2(20) FORMAT JSON PATH '$.a[*]' WITH ARRAY WRAPPER, y JSON WITH CONDITIONAL WRAPPER PATH '$.b',
  z VARCHAR2(20) FORMAT JSON WITHOUT WRAPPER PATH '$.b', b VARCHAR2(20) FORMAT JSON WITH WRAPPER, n VARCHAR2(20) FORMAT JSON WITH WRAPPER PATH '$.c' NULL ON EMPTY)) t;
SELECT JSON_OBJECTAGG('k' || id VALUE v) AS a, JSON_OBJECTAGG(id + 1 VALUE id) AS b FROM js;
SELECT JSON_OBJECT('a' || 'b' VALUE 1, UPPER('c') VALUE 2, 'd' : 3, 4 * 2 VALUE 5, CASE WHEN 1 = 1 THEN 'x' END VALUE 6) AS o FROM dual;
CREATE VIEW js_more AS SELECT t.*, JSON_OBJECT('a' || js.id VALUE 1) AS o FROM js, JSON_TABLE(j, '$' COLUMNS (e NUMBER EXISTS PATH '$.a', w VARCHAR2(20) FORMAT JSON WITH WRAPPER PATH '$.n')) t;
SELECT * FROM js_more ORDER BY w;
SELECT pg_get_viewdef('js_more'::regclass);
DROP VIEW js_more;
-- PostgreSQL's way
SELECT JSON_QUERY('{"a": [1, 2]}', '$.a' RETURNING text) AS t, JSON_QUERY('{"a": [1, 2]}', '$.a' RETURNING JSONB) AS b, JSON_QUERY('{"a": [1, 2]}', '$.a' RETURNING JSON FORMAT JSON) AS j FROM dual;
SELECT JSON_OBJECT('a' VALUE 1 RETURNING text) AS t, JSON_OBJECT('a' VALUE 1 RETURNING JSONB) AS b, JSON_ARRAY(1, 2 RETURNING JSON FORMAT JSON) AS j FROM dual;
SELECT JSON_BUILD_OBJECT('a', 1), JSON_SERIALIZE('{"a" : 1}') AS s FROM dual;
-- what a view does is decided when it is created
CREATE VIEW js_ora AS SELECT id, JSON_VALUE(j, '$.a') AS v, JSON_VALUE(j, '$.a' RETURNING VARCHAR2(5)) AS s, JSON_VALUE(j, '$.a' RETURNING text) AS t,
  JSON_OBJECT('a' VALUE id) AS o, JSON_ARRAY(id, 2 RETURNING CLOB) AS a FROM js;
CREATE VIEW js_agg AS SELECT JSON_ARRAYAGG(id ORDER BY id) AS a, JSON_ARRAY(SELECT id FROM js ORDER BY id) AS q FROM js;
SET ivorysql.compatible_mode = pg;
CREATE VIEW js_pg AS SELECT id, JSON_VALUE(j, '$.a') AS v, JSON_VALUE(j, '$.a' RETURNING varchar(5)) AS s,
  JSON_OBJECT('a' VALUE id) AS o, JSON_ARRAY(id, 2 RETURNING text) AS a FROM js;
CREATE VIEW js_pg_agg AS SELECT JSON_ARRAYAGG(id ORDER BY id) AS a, JSON_ARRAY(SELECT id FROM js ORDER BY id) AS q FROM js;
SELECT * FROM js_ora ORDER BY id;
SELECT * FROM js_agg;
SELECT * FROM js_pg ORDER BY id;
SELECT * FROM js_pg_agg;
SET ivorysql.compatible_mode = oracle;
SELECT * FROM js_pg ORDER BY id;
SELECT * FROM js_pg_agg;
-- and its definition means the same
CREATE VIEW js_query AS SELECT JSON_QUERY(j, '$') AS q, JSON_QUERY(j, '$' RETURNING VARCHAR2(40)) AS v, JSON_QUERY(j, '$' RETURNING JSON) AS j,
  JSON_OBJECT('a' VALUE JSON_QUERY(j, '$')) AS o FROM js;
CREATE VIEW js_table AS SELECT t.* FROM js, JSON_TABLE(j, '$' COLUMNS (v VARCHAR2(40) FORMAT JSON PATH '$', t text FORMAT JSON PATH '$', j JSON PATH '$')) t;
SET ivorysql.compatible_mode = pg;
CREATE VIEW js_pg_query AS SELECT JSON_QUERY(j, '$') AS q, JSON_QUERY(j, '$' RETURNING text) AS v, JSON_QUERY(j, '$' RETURNING json) AS j FROM js;
CREATE VIEW js_pg_table AS SELECT t.* FROM js, JSON_TABLE(j, '$' COLUMNS (t text FORMAT JSON PATH '$', j json PATH '$')) t;
SELECT * FROM js_query;
SELECT * FROM js_table;
SET ivorysql.compatible_mode = oracle;
SELECT * FROM js_pg_query;
SELECT * FROM js_pg_table;
SELECT viewname, definition FROM pg_views WHERE viewname LIKE 'js\_%' ESCAPE '\' ORDER BY viewname;
-- an index only fits the expressions that mean the same
CREATE INDEX js_i ON js (JSON_VALUE(j, '$.a'));
SET ivorysql.compatible_mode = pg;
CREATE INDEX js_i_pg ON js (JSON_VALUE(j, '$.a'));
SET enable_seqscan = off;
EXPLAIN (COSTS OFF) SELECT id FROM js WHERE JSON_VALUE(j, '$.a') = 't';
SELECT id FROM js WHERE JSON_VALUE(j, '$.a') = 't';
SET ivorysql.compatible_mode = oracle;
EXPLAIN (COSTS OFF) SELECT id FROM js WHERE JSON_VALUE(j, '$.a') = 'true';
SELECT id FROM js WHERE JSON_VALUE(j, '$.a') = 'true';
RESET enable_seqscan;
DROP VIEW js_ora, js_agg, js_pg, js_pg_agg, js_query, js_table, js_pg_query, js_pg_table;
DROP TABLE js;
