--
-- Use the objects of objects.sql and show their definitions.  The output must
-- be the same in a copy of the database.  This changes the database.
--
SET nls_length_semantics = byte;
SET nls_date_format = 'YYYY-MM-DD HH24:MI:SS';
SET search_path = app;
SELECT * FROM dept ORDER BY id;
SELECT * FROM ident_def ORDER BY id;
SELECT * FROM ident_null;
SELECT * FROM pg_ident;
SELECT id, name, mgr, dept_id, hired, sal, note, (rowid).rowno FROM emp ORDER BY id;
SELECT id, p, a, pe.p.full_name() FROM people pe;
SELECT person.hello(4) FROM dual;
SELECT * FROM with_coll ORDER BY id;
SELECT * FROM coll_view ORDER BY 2;
SELECT a, b, c, d, pg_typeof(b) FROM constr_view;
SELECT aa_coll_fn(), aa_c_nested(c_nums(1)) FROM dual;
SELECT * FROM TABLE(aa_coll_fn(c_nums(7)));
SELECT typname, typcollkind, typcolllimit, typcollnotnull, typacl, obj_description(oid, 'pg_type'),
  format_type(typbasetype, typtypmod) FROM pg_type WHERE typcollkind <> 'n' ORDER BY 1, 7;
SELECT c_names('a', 'b', 'c', 'd') FROM dual;
SELECT c_names(NULL) FROM dual;
SELECT pkg.get_name(2), pkg_s.get_name(3), pkg.get_row(1) FROM dual;
SELECT aa_types.f(3) FROM dual;
SELECT aa_fn(3), aa_pkgfn('x') FROM dual;
SELECT * FROM uses_pkg ORDER BY id;
SELECT nested(), nested(4) FROM dual;
SELECT * FROM uses_coll;
SELECT aa_count(), colls.join_names(aa_coll(colls.some_names(3))) FROM dual;
SELECT * FROM TABLE(aa_pipe);
SELECT * FROM TABLE(aa_pipe_pkg);
SELECT * FROM TABLE(aa_pipe_small(2));
SELECT * FROM TABLE(aa_pipe_small(3));
SELECT * FROM aa_pipe_v;
SELECT * FROM aa_pipe_v2;
SELECT * FROM aa_pipe_v3;
SELECT a, b, c, n, pg_typeof(a), pg_typeof(b), pg_typeof(c) FROM aa_conv_v;
SELECT pg_get_functiondef('aa_pipe'::regproc), pg_get_functiondef('aa_pipe_pkg'::regproc) FROM dual;
BEGIN;
CALL colls.copy_all();
SELECT count(*), max(id) FROM zz_late;
ROLLBACK;
SELECT tableoid::regclass, * FROM part_r ORDER BY id;
SELECT tableoid::regclass, * FROM part_l ORDER BY id;
SELECT tableoid::regclass, * FROM part_h ORDER BY id;
SELECT * FROM hier ORDER BY id;
SELECT * FROM top2;
SELECT * FROM dates ORDER BY id;
SELECT * FROM decoded ORDER BY id;
SELECT * FROM conv_v ORDER BY id;
INSERT INTO conv_log VALUES (2), (3);
INSERT INTO conv (id, s) VALUES (3, NULL);
SELECT id, s, c, LENGTH(g) FROM conv ORDER BY id;
SELECT * FROM mv ORDER BY id;
SELECT * FROM rounded ORDER BY id;
SELECT * FROM converted ORDER BY id;
SELECT id FROM emp WHERE ROUND(sal) = 2850 AND ABS(sal) = 2850;
SELECT indexdef FROM pg_indexes WHERE indexname IN ('sal_round', 'sal_abs') ORDER BY indexname;
SELECT * FROM via_syn ORDER BY id;
SELECT id FROM emp_pub ORDER BY id;
SELECT pgfn(1), sqlfn(2);
DECLARE c SYS_REFCURSOR := open_dept(1); BEGIN refcursors.p(c); refcursors.p(c); END;
/
CALL refcursors.log();
DECLARE c refcursors.strong; d dept%ROWTYPE;
BEGIN
  c := aa_strong(NULL); FETCH c INTO d; RAISE NOTICE '%', d; CLOSE c;
  c := refcursors.dyn(1); FETCH c INTO d; RAISE NOTICE '%', d; CLOSE c;
END;
/
DECLARE r cursor_rows.c%ROWTYPE;
BEGIN
  r.id := 1; r := aa_cursor_row(r); RAISE NOTICE '% %', r, r.dbl; RAISE NOTICE '%', cursor_rows.last.name;
END;
/
\df aa_cursor_row
DECLARE r decls.rec; l decls.names := decls.names('a');
BEGIN
  RAISE NOTICE '% %', r, aa_small(2, 'long name');
  FOR i IN decls.c(n => 'y') LOOP RAISE NOTICE '%', i; END LOOP;
  BEGIN l(1) := NULL; EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  BEGIN r.a := aa_small(6, 'a'); EXCEPTION WHEN VALUE_ERROR THEN RAISE NOTICE '%', SQLERRM; END;
  r.a := aa_small(1, NULL);
END;
/
\df aa_small
\d with_cursor
SELECT count(*) FROM ALL_SYNONYMS WHERE synonym_name IN ('EMP_S','PKG_S','MISSING_S','EMP_PUB');
SELECT synname, synnamespace::regnamespace, synobjschema, synobjname FROM pg_synonym ORDER BY 1;
SELECT obj_description(oid, 'pg_package'), pkgname, COALESCE(pkgacl, acldefault('P', pkgowner)) AS acl FROM pg_package WHERE pkgname IN ('pkg', 'aa_types', 'colls') ORDER BY 2;
SELECT typname, typacl, define_invok FROM pg_type t JOIN pg_package p ON p.pkgtypeoid = t.oid ORDER BY 1;
BEGIN;
INSERT INTO dept (name) VALUES ('new') RETURNING id;
INSERT INTO ident_def (id2) VALUES (9) RETURNING id;
INSERT INTO ident_null VALUES (NULL, 'z') RETURNING id;
INSERT INTO emp VALUES (9, 'low', 1, 1, NULL, 1, NULL) RETURNING name, (rowid).rowno;
INSERT INTO part_l (r) VALUES ('b') RETURNING id;
SELECT seq.nextval FROM dual;
SELECT * FROM log;
INSERT INTO ro (name) VALUES ('x');
ROLLBACK;
SELECT c.relname, attname, format_type(atttypid, atttypmod), attidentity, attnotnull, REPLACE(pg_get_expr(adbin, adrelid), 'varchar2(4000)', 'varchar2') AS expr FROM pg_class c JOIN pg_attribute a ON attrelid = c.oid LEFT JOIN pg_attrdef d ON adrelid = c.oid AND adnum = attnum WHERE relnamespace = 'app'::regnamespace AND attnum > 0 AND relkind IN ('r','p','v','m') AND NOT attisdropped ORDER BY 1, attnum;
SELECT * FROM pg_sequences WHERE schemaname = 'app' AND sequencename NOT LIKE '%rowid_seq%' ORDER BY 2;

INSERT INTO app.rw_ren VALUES (4,'new');
SELECT 'ren', (rowid).rowno, a, t FROM app.rw_ren ORDER BY a;
SELECT 'old', (rowid).rowno, a FROM app.rw_old ORDER BY a;
SELECT 'alt', (rowid).rowno, a FROM app.rw_alt ORDER BY a;
SELECT 'part', (rowid).rowno, a FROM app.rw_part ORDER BY a;
SELECT 'otab', (rowid).rowno, id, name FROM app.o_tab ORDER BY id;
SELECT 'rid', length(rid), v FROM app.rid_v ORDER BY v;
SELECT 'saved', id, r, u = s FROM app.rid_saved ORDER BY id;
SELECT o.relname, count(*) FROM pg_class o JOIN pg_depend d ON d.refclassid = 'pg_class'::regclass AND d.refobjid = o.oid JOIN pg_class s ON d.classid = 'pg_class'::regclass AND s.oid = d.objid AND s.relkind = 'S' AND s.relhasrowid WHERE o.relnamespace = 'app'::regnamespace GROUP BY 1 ORDER BY 1;

INSERT INTO app.has_seq_default (n) VALUES (app.seq_default.NEXTVAL);
SELECT 'seqdef', id, cur, n FROM app.has_seq_default ORDER BY id;
SELECT 'seqdep', count(*) FROM pg_depend WHERE classid = 'pg_attrdef'::regclass AND refobjid = 'app.seq_default'::regclass;

-- Schemas of users
SELECT nspname, nspowner::regrole AS owner FROM pg_namespace WHERE nspname ILIKE 'ora_user' ORDER BY 1;
SELECT relname, relowner::regrole AS owner FROM pg_class WHERE relnamespace = 'ora_user'::regnamespace ORDER BY 1;
SELECT proname, proowner::regrole AS owner FROM pg_proc WHERE pronamespace = 'ora_user'::regnamespace
  UNION ALL SELECT pkgname, pkgowner::regrole FROM pg_package WHERE pkgnamespace = 'ora_user'::regnamespace ORDER BY 1;
SET ROLE ora_user;
SET search_path = "$user";
SELECT id FROM own_table;
CALL own_proc();
CREATE TABLE fires (a int);
COMMENT ON TABLE fires IS 'not allowed';
DROP TABLE fires;
RESET ROLE;
SELECT stgname, stgowner::regrole, pg_get_system_triggerdef(oid) FROM pg_system_trigger ORDER BY 1;
SELECT trigger_name, trigger_type, triggering_event, base_object_type, status FROM dba_triggers
 WHERE table_name IS NULL ORDER BY 1;
SET search_path = app, public;

-- USER and the dictionary
SELECT count(*) FROM who WHERE u = user;
INSERT INTO audited (id) VALUES (1);
SELECT id FROM audited WHERE by_user = user;
SELECT pg_get_function_arguments('out_default'::regproc);
SELECT object_name, subobject_name, object_type, status FROM dba_objects o WHERE owner <> 'SYS' AND object_name NOT LIKE '%ROWID%' ORDER BY 1, 2, 3;
SELECT table_name, column_name, data_type, data_length, data_precision, data_scale, nullable, data_default
  FROM dba_tab_columns WHERE owner <> 'SYS' ORDER BY 1, column_id;
SELECT constraint_name, constraint_type, table_name, r_constraint_name FROM dba_constraints WHERE owner <> 'SYS' ORDER BY 3, 1;
SELECT name, type, line, text FROM dba_source WHERE owner <> 'SYS' AND type <> 'TYPE' ORDER BY 1, 2, 3;
SELECT object_name, package_name, overload, argument_name, sequence, data_type, in_out, defaulted
  FROM dba_arguments WHERE owner <> 'SYS' ORDER BY 2, 1, 3, 5;
SELECT grantee, table_name, privilege, grantable, type FROM dba_tab_privs WHERE owner <> 'SYS' ORDER BY 5, 2, 1, 3;
SELECT count(*) FROM dict WHERE table_name = 'USER_TABLES';

INSERT INTO app.raws (id, v) VALUES (4, 'AB');
INSERT INTO app.raws (id, r) VALUES (5, 'DEAD');
INSERT INTO app.raws (id, r) VALUES (5, 'BEEF');
SELECT * FROM app.raws ORDER BY id;
SELECT * FROM app.raws_view ORDER BY id;
SELECT tableoid::regclass, r FROM app.raws_part;
SELECT app.raw_arg(), app.raw_arg('ab') FROM dual;
SELECT indexdef FROM pg_indexes WHERE schemaname = 'app' AND tablename = 'raws' ORDER BY indexname;

-- Collections of collections
DECLARE r nested_colls.by_key; n varchar2(10); t aa_lists_t%ROWTYPE;
BEGIN
  r := aa_nested(nested_colls.v, n); RAISE NOTICE '% % % %', n, r('k').l(1)(3), r('k').l.count, aa_lists(3)(1)(1);
  SELECT * INTO t FROM aa_lists_t; t.a(2).extend; t.a(2)(1) := 5; RAISE NOTICE '% %', t, t.a(1).count;
END;
/
SELECT * FROM aa_lists_v;
\df aa_nested

-- Conditional compilation, and default values in packages
SELECT cc_func(7) FROM dual;
INSERT INTO cc_tab VALUES (1);
SELECT * FROM cc_tab;
SELECT * FROM cc_view;
SELECT pg_get_viewdef('cc_view'::regclass);
SELECT pg_get_viewdef('agg_view'::regclass), pg_get_viewdef('agg_window_view'::regclass);
SELECT * FROM agg_view ORDER BY d;
SELECT pg_get_viewdef('pivot_view'::regclass), pg_get_viewdef('unpivot_view'::regclass);
SELECT * FROM pivot_view ORDER BY d;
SELECT * FROM unpivot_view ORDER BY id, n COLLATE "C";
SELECT * FROM agg_window_view ORDER BY id;
DECLARE o cc_type := cc_type(1); BEGIN RAISE NOTICE '% %', o.m(), cc_pkg.f(2, 'x'); END;
/

-- Each type of column in a table WITH ROWID
SELECT (rowid).rowno, id, n, n1, n2, vb, vc, nv, ch, nc, r, dt, ts, tstz, tsltz, iy, ids, bf, bd FROM rk ORDER BY id;
SELECT (rowid).rowno, id, o, nt, va, arr, gs, gv, ident, def, added FROM rk ORDER BY id;
SELECT id, length(cl), md5(cl::text), length(cl_ext), md5(cl_ext::text), cl_plain, md5(bl::text), md5(bl_ext::text),
	md5(r_ext::text) FROM rk ORDER BY id;
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'rk' AND indexname LIKE 'rk%' AND indexname NOT LIKE '%rowid_idx' ORDER BY 1;
SET enable_seqscan = off;
SELECT count(*) FROM rk a WHERE id = (SELECT id FROM rk b WHERE b.rowid = a.rowid);
SELECT id FROM rk WHERE upper(vb) LIKE 'AB%' AND id > 2 ORDER BY id;
RESET enable_seqscan;
SELECT tableoid::regclass, (rowid).rowno, a, b, length(c), md5(c::text) FROM rk_part ORDER BY a;
SELECT (rowid).rowno, id, length(t) FROM rk_log ORDER BY 1;
SELECT (rowid).rowno, id FROM rk_logged ORDER BY 1;
-- new rows never get a number that is in use
INSERT INTO rk (id) SELECT i FROM generate_series(101, 150) i;
INSERT INTO rk_part SELECT mod(i, 20), 'new', NULL FROM generate_series(0, 39) i;
INSERT INTO rk_logged SELECT i, NULL FROM generate_series(101, 150) i;
SELECT count(*), count(DISTINCT rowid), min((rowid).rowno) FROM rk;
SELECT tableoid::regclass, count(*), count(DISTINCT rowid), min((rowid).rowno) FROM rk_part GROUP BY 1 ORDER BY 1;
SELECT count(*), count(DISTINCT rowid), min((rowid).rowno) FROM rk_logged;
SELECT count(*), count(DISTINCT rowid), min((rowid).rowno) FROM rk_log;

-- Contexts
SELECT * FROM dba_context ORDER BY namespace;
SELECT ctxname, pg_get_userbyid(ctxowner) = current_user AS mine, obj_description(oid, 'pg_context') FROM pg_context ORDER BY 1;
CALL ctx_pkg.login('ann');
SELECT * FROM ctx_view;
CALL DBMS_SESSION.SET_CONTEXT('app_ctx', 'who', 'bob');
-- States of constraints
SELECT conname, conenforced, convalidated, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'ddl_state'::regclass ORDER BY conname COLLATE "C";
SELECT * FROM ddl_state;
SELECT * FROM ddl_null_view;

-- Strings made by JSON functions
SELECT * FROM json_text;
SELECT * FROM json_text_ora;
SELECT * FROM json_text_pg;
SELECT * FROM json_text_pg_agg;
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'json_text' ORDER BY indexname;

-- Strings made of numbers
SELECT * FROM number_text;
SELECT * FROM number_text_ora;
SELECT * FROM number_text_pg;

-- Privileges on packages of the extension
SELECT p.pkgname, EXISTS (SELECT 1 FROM aclexplode(p.pkgacl) a WHERE a.grantee = 0) AS public
	FROM pg_package p WHERE p.pkgname IN ('dbms_session', 'dbms_application_info') ORDER BY p.pkgname COLLATE "C";

-- Dates in JSON
SELECT id, TO_CHAR(a, 'YYYY-MM-DD HH24:MI:SS') AS a, o FROM json_dates;
SELECT id, TO_CHAR(day, 'YYYY-MM-DD HH24:MI:SS') AS day, TO_CHAR(a, 'YYYY-MM-DD HH24:MI:SS') AS a FROM json_dates_v;
SELECT pg_get_indexdef('json_dates_idx'::regclass);

-- Years BC
SELECT to_char(d, 'SYYYY-MM-DD'), to_char(t, 'SYYYY-MM-DD HH24:MI:SS.FF'), to_char(z, 'SYYYY-MM-DD HH24:MI:SS.FF'), to_char(l, 'SYYYY-MM-DD HH24:MI:SS.FF'), p
  FROM year_bc ORDER BY d;
SELECT count(*) FROM year_bc_view;

-- Which tables number their rows, and have the index
SELECT c.relname, c.relkind, c.relhasrowid,
       (SELECT count(*) FROM pg_index i JOIN pg_depend d ON d.objid = i.indexrelid AND d.refobjid = c.oid AND d.deptype = 'i'
         WHERE i.indrelid = c.oid AND i.indkey::text = '-7' AND i.indisunique AND i.indisvalid
           AND d.classid = 'pg_class'::regclass AND d.refclassid = 'pg_class'::regclass) AS indexes
  FROM pg_class c WHERE c.relnamespace = 'app'::regnamespace AND c.relkind IN ('r', 'p', 'm') ORDER BY 1;
SELECT tableoid::regclass, id, rowno(rowid) FROM rd_def WHERE id < 7 ORDER BY id;
SELECT tableoid::regclass, id, CASE WHEN tableoid = 'rd_part_a'::regclass THEN rowno(rowid) END FROM rd_part ORDER BY id;
SELECT id, rowno(rowid) FROM rd_noindex ORDER BY id;
SELECT id, rowno(rowid) FROM rd_later ORDER BY id;
SELECT id, rowno(rid), rowno(rowid), v FROM rd_view2 WHERE id < 7 ORDER BY id;
SELECT x.id FROM rd_view3 x, rd_part p WHERE p.rowid = x.rid AND p.rowid = x.rowid AND p.id = x.id ORDER BY 1;
SELECT id FROM rd_view4 ORDER BY id;
SELECT pg_get_viewdef('rd_view2'::regclass), pg_get_viewdef('rd_view3'::regclass), pg_get_viewdef('rd_view4'::regclass);

-- EXTRACT from intervals
SELECT * FROM interval_fields;
SELECT * FROM interval_fields_v;
SELECT pg_get_indexdef('interval_fields_day'::regclass);

-- Interval partitioning, which goes on where it was
SELECT p.relname, p.reloptions, c.relname, c.reloptions, pg_get_expr(c.relpartbound, c.oid)
  FROM pg_class p JOIN pg_inherits i ON i.inhparent = p.oid JOIN pg_class c ON c.oid = i.inhrelid
  WHERE p.relname LIKE 'iv@_%' ESCAPE '@' AND p.relkind = 'p' ORDER BY p.relname, c.relname;
SELECT tableoid::regclass, * FROM iv_num ORDER BY b;
SELECT tableoid::regclass, * FROM iv_date ORDER BY a;
SELECT tableoid::regclass, * FROM iv_time ORDER BY a;
BEGIN;
INSERT INTO iv_num VALUES (36, 6), (44, 7), (-5, 8);
INSERT INTO iv_date VALUES (DATE '2024-06-30', 2), (DATE '2024-07-01', 1);
INSERT INTO iv_time VALUES (TIMESTAMP '2024-01-01 00:00:03');
SELECT tableoid::regclass, * FROM iv_num WHERE b > 5 ORDER BY b;
SELECT tableoid::regclass, * FROM iv_date WHERE a BETWEEN DATE '2024-06-01' AND DATE '2024-12-31' ORDER BY a;
SELECT tableoid::regclass, * FROM iv_time ORDER BY a;
ROLLBACK;

-- Linguistic sorts
START TRANSACTION;
SET LOCAL enable_seqscan = off;
SET LOCAL enable_sort = off;
EXPLAIN (COSTS OFF) SELECT id, v FROM ling ORDER BY NLSSORT(v, 'NLS_SORT=GERMAN');
SELECT id, v FROM ling ORDER BY NLSSORT(v, 'NLS_SORT=GERMAN');
EXPLAIN (COSTS OFF) SELECT id, c FROM ling ORDER BY NLSSORT(c, 'NLS_SORT=XSPANISH_CI');
SELECT id, c FROM ling ORDER BY NLSSORT(c, 'NLS_SORT=XSPANISH_CI');
EXPLAIN (COSTS OFF) SELECT id, n FROM ling ORDER BY NLSSORT(n, 'NLS_SORT=FRENCH_AI'), id;
SELECT id, n FROM ling ORDER BY NLSSORT(n, 'NLS_SORT=FRENCH_AI'), id;
ALTER SESSION SET NLS_SORT = GERMAN;
EXPLAIN (COSTS OFF) SELECT id, v FROM ling ORDER BY v;
SELECT id, v FROM ling ORDER BY v;
ROLLBACK;
ALTER SESSION SET NLS_SORT = BINARY;
-- A type with the name of one in the schema sys
SELECT * FROM sl_lists ORDER BY id;
SELECT id, s, c, sl_first(s) AS first FROM sl_before ORDER BY id;
SELECT id, o, n, f FROM sl_after ORDER BY id;
SELECT id, sl_sum(o) AS sum FROM sl_lists WHERE id = 2;
SELECT pg_get_viewdef('sl_before'::regclass), pg_get_viewdef('sl_after'::regclass) FROM dual;
SELECT pg_get_function_arguments('sl_first'::regproc) AS first, pg_get_function_arguments('sl_sum'::regproc) AS sum FROM dual;
SELECT attname, format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 'sl_lists'::regclass AND attnum > 0 ORDER BY attnum;
INSERT INTO sl_lists (id, s, o) VALUES (3, sys.ora_name_list_t('h'), ora_name_list_t(3, 4));
SELECT * FROM sl_lists WHERE id = 3;

-- Global temporary tables
SELECT c.relname, c.relkind, c.relpersistence, c.reloptions FROM pg_class c WHERE c.relname LIKE 'gt\_%' ESCAPE '\' ORDER BY c.relname COLLATE "C";
SELECT count(*) FROM gt_keep;
INSERT INTO gt_keep VALUES (1, 'one');
INSERT INTO gt_keep VALUES (-1, 'two');
START TRANSACTION;
INSERT INTO gt_del (c) VALUES (rpad('c', 9000, 'd'));
SELECT id > 0 AS has_id, v, length(c) FROM gt_del;
COMMIT;
SELECT count(*) FROM gt_del;
SELECT gt_pkg.first() FROM dual;

-- Recursive queries
SELECT * FROM rwith_v ORDER BY ord;
SELECT * FROM rwith_name;
SELECT SUM(n) FROM rwith_mv;
REFRESH MATERIALIZED VIEW rwith_mv;
SELECT SUM(n) FROM rwith_mv;
SELECT SUM(n) FROM rwith_pg;
SELECT rwith_sum(10) FROM dual;
\d+ rwith_v
\d+ rwith_name
\d+ rwith_pg
SELECT id, v FROM app.ia ORDER BY id;
SELECT a, b, c, pg_typeof(a), pg_typeof(c) FROM app.ia_number_v ORDER BY a;
SELECT a, pg_typeof(a), pg_typeof(c) FROM app.ia_integer_v WHERE b = -5;
SELECT a, pg_typeof(a) FROM app.ia_number_mv ORDER BY a;
SELECT a, pg_typeof(a) FROM app.ia_integer_mv ORDER BY a;
SELECT pg_get_indexdef('app.ia_number'::regclass), pg_get_indexdef('app.ia_integer'::regclass) FROM dual;
SELECT pg_get_viewdef('app.ia_number_v'::regclass), pg_get_viewdef('app.ia_integer_v'::regclass) FROM dual;
SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'app.ia'::regclass;
SET enable_seqscan = off;
SELECT id FROM app.ia WHERE id + 1 = 2147483648;
SELECT id FROM app.ia WHERE v * 2 = 10;
RESET enable_seqscan;

-- References, and arrays of types of the schema sys
SELECT id, name, parent, s FROM rf_view ORDER BY id;
SELECT id, CASE WHEN r IS DANGLING THEN 'dangling' WHEN r IS NULL THEN 'null' ELSE 'there' END AS r, CASE WHEN s IS DANGLING THEN 'dangling' END AS s FROM rf_links ORDER BY id;
SELECT l.id, l.h.n, l.h.r.name AS h, l.r = l.h.r AS same, CARDINALITY(l.l) AS refs, CARDINALITY(l.xs) AS xmls FROM rf_links l WHERE l.h IS NOT NULL ORDER BY l.id;
SELECT l.id, DEREF(e.COLUMN_VALUE).name AS name FROM rf_links l, TABLE(l.l) e ORDER BY l.id, name;
SELECT l.id, DEREF(e.COLUMN_VALUE).name AS name FROM rf_links l, TABLE(l.v) e ORDER BY l.id, name;
SELECT l.id, l.x.getStringVal() AS x, e.COLUMN_VALUE.getStringVal() AS e FROM rf_links l, TABLE(l.xs) e ORDER BY l.id, e;
SELECT l.id, n.name FROM rf_links l JOIN rf_nodes n ON REF(n) = l.r ORDER BY l.id;
SELECT id, name, r IS NULL AS n FROM rf_elements ORDER BY id, n;
CALL rf_pkg.keep(2);
SELECT rf_pkg.name_of() FROM dual;
CALL rf_pkg.keep(3);
SELECT rf_pkg.name_of() FROM dual;
INSERT INTO rf_nodes SELECT 6, 'new', REF(n) FROM rf_nodes n WHERE n.id = 2;
INSERT INTO rf_links (id, r, s) SELECT 6, REF(n), REF(n) FROM rf_nodes n WHERE n.id = 6;
SELECT id, name, parent, s FROM rf_view WHERE id IN (3, 6) ORDER BY id;

-- Pipelined functions as collections
SELECT * FROM pipe_tab ORDER BY id;
SELECT * FROM pipe_view ORDER BY id, v;
REFRESH MATERIALIZED VIEW pipe_mv;
SELECT * FROM pipe_mv;
INSERT INTO pipe_tab (id) VALUES (4) RETURNING l;
\d+ pipe_view

-- Defaults of arguments before OUT arguments
SELECT proname, pg_get_function_arguments(oid) FROM pg_proc WHERE proname LIKE 'defaults_%' ORDER BY proname;
DECLARE n NUMBER; m NUMBER; BEGIN app.defaults_out(5, d => 9, e => n); RAISE NOTICE '%', n; n := app.defaults_func(5, m, p => m, d => 9); RAISE NOTICE '%', n; END;
/

-- Jobs of DBMS_SCHEDULER
SELECT program_owner, program_name, program_action, enabled, comments FROM sys.scheduler_programs ORDER BY program_name;
SELECT schedule_owner, schedule_name, start_date, repeat_interval, comments FROM sys.scheduler_schedules ORDER BY schedule_name;
SELECT job_owner, job_name, job_id, program_name, schedule_name, enabled, state, run_count FROM sys.scheduler_jobs ORDER BY job_name;
SELECT log_id, job_owner, job_name, job_id, status FROM sys.scheduler_job_run_details ORDER BY log_id;

\d app.int_number
\df app.int_number_f
SELECT i, s, d, app.int_number_f(s, s), pg_typeof(app.int_number_f(s, s)), app.int_number_pk.f(s), pg_typeof(app.int_number_pk.f(s)), app.int_number_o(s).f(s), pg_typeof(app.int_number_o(s).f(s)) FROM app.int_number;
SELECT v.*, pg_typeof(i) AS ti, pg_typeof(p) AS tp, pg_typeof(f) AS tf, pg_typeof(o) AS t_o, pg_typeof(c) AS tc FROM app.int_number_v v;
SELECT pg_get_viewdef('app.int_number_v'::regclass) FROM dual;
SELECT app.int_number_pk.f(2147483647) FROM dual;
SELECT app.int_number_o(2147483647).f(1) FROM dual;
SELECT app.int_number_l(1, 2147483648) FROM dual;
\d app.int_int4
\df app.int_int4_f
SELECT i, s, d, app.int_int4_f(s, s), pg_typeof(app.int_int4_f(s, s)), app.int_int4_pk.f(s), pg_typeof(app.int_int4_pk.f(s)), app.int_int4_o(s).f(s), pg_typeof(app.int_int4_o(s).f(s)) FROM app.int_int4;
SELECT v.*, pg_typeof(i) AS ti, pg_typeof(p) AS tp, pg_typeof(f) AS tf, pg_typeof(o) AS t_o, pg_typeof(c) AS tc FROM app.int_int4_v v;
SELECT pg_get_viewdef('app.int_int4_v'::regclass) FROM dual;
SELECT app.int_int4_pk.f(2147483647) FROM dual;
SELECT app.int_int4_o(2147483647).f(1) FROM dual;
SELECT app.int_int4_l(1, 2147483648) FROM dual;
\d app.int_fk
INSERT INTO app.int_fk VALUES (2, 1);

\d+ app.col_number
\d+ app.col_number_union
\d+ app.col_number_on
\d+ app.col_number_mat
\d+ app.col_integer
\d+ app.col_integer_union
SELECT * FROM app.col_number_on ORDER BY a;
SELECT * FROM app.col_number_mat ORDER BY total;
REFRESH MATERIALIZED VIEW app.col_number_mat;
