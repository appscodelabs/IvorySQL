# Copyright (c) 2026-2027, IvorySQL Global Development Team
#
# A PL/iSQL routine can roll back to a savepoint that was set before it was
# called, and its own savepoints stay when it returns.  Check what other
# sessions, standbys, subscribers, crash recovery and foreign servers see.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 'logical');
$primary->append_conf(
	'postgresql.conf', qq(
autovacuum = off
max_prepared_transactions = 10
logical_decoding_work_mem = 64kB
));
$primary->start;
$primary->backup('backup');

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, 'backup', has_streaming => 1);
$standby->start;

$primary->safe_psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
CREATE TABLE t (a int4 PRIMARY KEY, b int4);
INSERT INTO t VALUES (-1, 0), (-2, 0);
CREATE PROCEDURE ins(x int) LANGUAGE plisql AS $$
BEGIN INSERT INTO t VALUES (x, 0); END $$;
CREATE PROCEDURE upd(x int) LANGUAGE plisql AS $$
BEGIN UPDATE t SET b = b + 1 WHERE a = x; END $$;
CREATE PROCEDURE back_a() LANGUAGE plisql AS $$
BEGIN ROLLBACK TO a; END $$;
CREATE PROCEDURE set_s(x int) LANGUAGE plisql AS $$
BEGIN
	INSERT INTO t VALUES (x, 0);
	SAVEPOINT s;
	INSERT INTO t VALUES (x + 1, 0);
END $$;
-- many(FROM): 300 savepoints with names in turn, and a rollback to the 200th.
-- What stays: the first 200 rows, and one more.
CREATE PROCEDURE many(x int) LANGUAGE plisql AS $$
BEGIN
	FOR i IN 1..300 LOOP
		INSERT INTO t VALUES (x + i, i);
		IF i = 200 THEN
			SAVEPOINT a;
		ELSIF MOD(i, 2) = 0 THEN
			SAVEPOINT b;
		ELSE
			SAVEPOINT c;
		END IF;
	END LOOP;
	back_a();
	INSERT INTO t VALUES (x + 999, 0);
END $$;
});

my $rows = q{SELECT coalesce(string_agg(a::text, ',' ORDER BY a), '') FROM t WHERE a > 0};
my $sums = q{SELECT count(*), sum(a), sum(b) FROM t};

sub session
{
	my $s = $primary->background_psql('postgres', on_error_stop => 0);
	$s->query_safe('SET ivorysql.compatible_mode = oracle');
	return $s;
}

sub standby_is
{
	my ($query, $expected, $name) = @_;
	$primary->wait_for_catchup($standby);
	is($standby->safe_psql('postgres', $query), $expected, $name);
	return;
}

my $s1 = session();
my $s2 = session();

# Row locks: another session waits for a row that was changed after the
# savepoint until the routine goes back to it, and no longer.

$s1->query_safe(q{BEGIN; UPDATE t SET b = 10 WHERE a = -1; SAVEPOINT a; CALL upd(-2)});
my $xid = $s1->query_safe(q{SELECT xmin FROM t WHERE a = -2});
$s2->query_until(
	qr/start/, q{\echo start
UPDATE t SET b = b + 100 WHERE a = -2;
\echo done
});
$primary->poll_query_until('postgres',
	q{SELECT count(*) > 0 FROM pg_locks WHERE NOT granted})
  or die "the second session does not wait";
$s1->query_safe(q{CALL back_a()});
$s2->query_until(qr/done/, '');
pass('the row is free after a rollback from inside');
is( $primary->safe_psql('postgres', "SELECT pg_xact_status('$xid'::text::xid8)"),
	'aborted', 'the transaction ID was aborted');
$primary->poll_query_until('postgres',
	q{SELECT b = 100 FROM t WHERE a = -2})
  or die "the update of the second session was lost";
$s1->query_safe(q{CALL upd(-2)});
is($primary->safe_psql('postgres', $sums),
	'2|-3|100', 'changes are not visible before the commit');
$s1->query_safe(q{COMMIT});
is($primary->safe_psql('postgres', $sums),
	'2|-3|111', 'changes are visible after the commit');

# More subtransactions than the cache in shared memory has, with readers and a
# standby while the transaction is running.

my $slot = 'decoding';
$primary->safe_psql('postgres',
	"SELECT pg_create_logical_replication_slot('$slot', 'test_decoding')");

$s1->query_safe(q{BEGIN; CALL many(1000); CALL many(2000)});
$primary->safe_psql('postgres', q{CHECKPOINT; INSERT INTO t VALUES (1, 0)});
is($primary->safe_psql('postgres', $rows), '1', 'another session sees no rows');
standby_is($rows, '1', 'nor does the standby');
is($s1->query_safe(q{ROLLBACK TO a; SELECT count(*) FROM t}),
	'404', 'the client can go back to the savepoint, too');
$s1->query_safe(q{CALL ins(5000); COMMIT});

# 2 + 1 rows, 201 and 200 of the calls, and one
my $expected = $primary->safe_psql('postgres',
	q{SELECT 3 + 201 + 200 + 1,
			 -3 + 1 + sum(1000 + i) + 1999 + sum(2000 + i) + 5000,
			 111 + 2 * sum(i) FROM generate_series(1, 200) i});
is($primary->safe_psql('postgres', $sums), $expected, 'rows after the commit');
standby_is($sums, $expected, 'the same on the standby');

# Logical decoding sends what has stayed, and nothing else
my $decoded = q{SELECT count(*), sum(substring(data FROM 'a\[integer\]:(-?\d+)')::int)
FROM pg_logical_slot_get_changes('decoding', NULL, NULL, 'include-xids', '0', 'skip-empty-xacts', '1')
WHERE data LIKE '%INSERT%'};
is( $primary->safe_psql('postgres', $decoded),
	$primary->safe_psql(
		'postgres', q{SELECT count(*), sum(a) FROM t WHERE a > 0}),
	'logical decoding');

# The position of the slot has to outlive the crash
$primary->safe_psql('postgres', 'CHECKPOINT');

# Savepoints that are open at PREPARE TRANSACTION and in a crash

$primary->safe_psql('postgres', q{DELETE FROM t WHERE a > 0});
$s1->query_safe(
	q{BEGIN; CALL set_s(10); CALL set_s(20); ROLLBACK TO s; CALL set_s(30); PREPARE TRANSACTION 'p1'});
$s2->query_safe(q{BEGIN; CALL set_s(40); ROLLBACK TO s; CALL set_s(50)});
$primary->stop('immediate');
$primary->start;
$s1->quit;
eval { $s2->quit };
is($primary->safe_psql('postgres', $rows), '', 'no rows after the crash');
$primary->safe_psql('postgres', q{COMMIT PREPARED 'p1'});
is($primary->safe_psql('postgres', $rows),
	'10,11,20,30,31', 'rows of the prepared transaction');
standby_is($rows, '10,11,20,30,31', 'the same on the standby');
is($primary->safe_psql('postgres', $decoded),
	'5|102', 'logical decoding of the prepared transaction');

# postgres_fdw has a savepoint at the foreign server for each nesting level

my $host = $primary->host;
my $port = $primary->port;
$primary->safe_psql(
	'postgres', qq{
CREATE EXTENSION postgres_fdw;
CREATE SERVER loopback FOREIGN DATA WRAPPER postgres_fdw
	OPTIONS (host '$host', port '$port', dbname 'postgres');
CREATE USER MAPPING FOR CURRENT_USER SERVER loopback;
CREATE TABLE rt (a int);
CREATE FOREIGN TABLE ft (a int) SERVER loopback OPTIONS (table_name 'rt');
});
$primary->safe_psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
CREATE PROCEDURE ft_set_s(x int) LANGUAGE plisql AS $$
BEGIN INSERT INTO ft VALUES (x); SAVEPOINT s; INSERT INTO ft VALUES (x + 1); END $$;
});

# foreign(WHAT, BODY, EXPECTED)
sub foreign_is
{
	my ($name, $sql, $expected) = @_;
	$primary->safe_psql('postgres',
		"TRUNCATE rt; SET ivorysql.compatible_mode = oracle; $sql");
	is( $primary->safe_psql(
			'postgres', q{SELECT string_agg(a::text, ',' ORDER BY a) FROM rt}),
		$expected,
		"postgres_fdw: $name");
	return;
}

foreign_is(
	'changes before and after a rollback from inside', q{
DO LANGUAGE plisql $$
BEGIN
	INSERT INTO ft VALUES (1); SAVEPOINT a; INSERT INTO ft VALUES (2);
	back_a();
	INSERT INTO ft VALUES (3);
	back_a();
	INSERT INTO ft VALUES (4);
	COMMIT;
	INSERT INTO ft VALUES (5);
END $$}, '1,4,5');
foreign_is(
	'rollback out of blocks that have changed something', q{
DO LANGUAGE plisql $$
BEGIN
	INSERT INTO ft VALUES (1); SAVEPOINT a;
	BEGIN
		INSERT INTO ft VALUES (2);
		BEGIN
			INSERT INTO ft VALUES (3);
			back_a();
			INSERT INTO ft VALUES (4);
			INSERT INTO ft VALUES (1 / 0);
		EXCEPTION WHEN division_by_zero THEN INSERT INTO ft VALUES (5);
		END;
	END;
	INSERT INTO ft VALUES (9);
END $$}, '1,4,5,9');
foreign_is(
	'connection that is first used after the savepoint', q{
DO LANGUAGE plisql $$
BEGIN
	SAVEPOINT a; INSERT INTO ft VALUES (2);
	back_a();
	INSERT INTO ft VALUES (11);
	ft_set_s(20);
	ROLLBACK TO s;
END $$}, '11,20');
foreign_is(
	'savepoints in a transaction block', q{
BEGIN; SAVEPOINT a; INSERT INTO ft VALUES (77); CALL back_a();
INSERT INTO ft VALUES (78); CALL ft_set_s(80); CALL ft_set_s(90);
ROLLBACK TO s; COMMIT}, '78,80,81,90');
foreign_is(
	'cursor loop over a foreign table', q{
DO LANGUAGE plisql $$
DECLARE
	n int := 0;
BEGIN
	INSERT INTO ft SELECT generate_series(1, 300);
	SAVEPOINT a;
	FOR r IN (SELECT a FROM ft ORDER BY a) LOOP
		n := n + r.a;
		DELETE FROM ft;
		back_a();
	END LOOP;
	DELETE FROM ft;
	INSERT INTO ft VALUES (n);
END $$}, '45150');

# The error of a routine that has set a savepoint is complete: the client sees
# where it was raised, too

$primary->safe_psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
CREATE PROCEDURE fails() LANGUAGE plisql AS $$
BEGIN INSERT INTO t VALUES (70, 0); SAVEPOINT s; RAISE EXCEPTION 'failed'; END $$;
});
for my $begin ('', 'BEGIN;')
{
	my ($ret, $stdout, $stderr) = $primary->psql(
		'postgres', qq{
\\set VERBOSITY verbose
SET ivorysql.compatible_mode = oracle;
$begin
CALL fails();
});
	like(
		$stderr,
		qr/ERROR:.*failed\n.*^LOCATION:  exec_stmt_raise, pl_exec\.c:\d+$/ms,
		"location of an error after '$begin'");
}

$standby->stop;
$primary->stop;

done_testing();
