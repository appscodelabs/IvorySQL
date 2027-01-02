# The ROWID of a subquery that stays a subquery in the plan, in a statement that
# waited for a concurrent update
#
# Then the conditions are checked again, with a copy of the row of the subquery.

setup
{
  CREATE TABLE t (id int, v varchar2(20));
  CREATE TABLE p (id int, v varchar2(20));
  INSERT INTO t VALUES (1, 'a');
  INSERT INTO p VALUES (1, 'a');
  CREATE VIEW sorted AS SELECT id FROM p ORDER BY v;
}

teardown
{
  DROP VIEW sorted;
  DROP TABLE t, p;
}

session s1
step b1		{ BEGIN; }
step u1		{ UPDATE t SET v = v || 'x' WHERE id = 1; }
step c1		{ COMMIT; }

session s2
step sub	{ SELECT t.v, x.id, x.rowid = (SELECT rowid FROM p) AS same FROM (SELECT id FROM p ORDER BY v) x, t WHERE t.id = x.id FOR UPDATE OF t; }
step view	{ SELECT t.v, x.id, x.rowid = (SELECT rowid FROM p) AS same FROM sorted x, t WHERE t.id = x.id FOR UPDATE OF t; }
step cond	{ SELECT t.v, x.id FROM (SELECT id FROM p ORDER BY v) x, t WHERE t.id = x.id AND (x.rowid IS NOT NULL OR t.v = 'a') FOR UPDATE OF t; }
step whole	{ SELECT t.v, x, x.rowid IS NOT NULL AS has FROM (SELECT id, v FROM p ORDER BY v || 'x') x, t WHERE t.id = x.id AND (x IS NOT NULL OR t.v = 'b') FOR UPDATE OF t; }
step upd	{ UPDATE t SET v = CASE WHEN x.rowid IS NULL THEN 'null' ELSE 'found' END FROM (SELECT id FROM p ORDER BY v) x WHERE t.id = x.id RETURNING t.v; }

permutation b1 u1 sub c1
permutation b1 u1 view c1
permutation b1 u1 cond c1
# this one loses the ROWID, but must not have it in the whole row
permutation b1 u1 whole c1
permutation b1 u1 upd c1
