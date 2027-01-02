# Copyright (c) 2026-2027, IvorySQL Global Development Team
#
# A routine with PRAGMA AUTONOMOUS_TRANSACTION runs in a second transaction of
# the same backend, while the one of its caller waits.  Check what other
# sessions, standbys, subscribers and crash recovery see of the two.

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
wal_writer_delay = 2s
deadlock_timeout = 100ms
restart_after_crash = on
));
$primary->start;
$primary->backup('backup');

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, 'backup', has_streaming => 1);
$standby->start;

# auto(ID, WHERE) inserts a row and commits it, and waits for an advisory lock
# before the COMMIT (1), after it (2), or not at all (0).
$primary->safe_psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
CREATE TABLE t (a int PRIMARY KEY, b text);
CREATE PROCEDURE auto(x int, w int) LANGUAGE plisql AS $$
DECLARE
	PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN
	INSERT INTO t VALUES (x, 'autonomous');
	IF w = 1 THEN PERFORM pg_advisory_xact_lock(1); END IF;
	COMMIT;
	IF w = 2 THEN PERFORM pg_advisory_xact_lock(1); END IF;
END $$;
CREATE PROCEDURE touch(x int) LANGUAGE plisql AS $$
DECLARE
	PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN
	UPDATE t SET b = 'touched' WHERE a = x;
	COMMIT;
END $$;
});

my $rows = q{SELECT coalesce(string_agg(a::text, ',' ORDER BY a), '') FROM t};

sub session
{
	my $s = $primary->background_psql('postgres', on_error_stop => 0);
	$s->query_safe('SET ivorysql.compatible_mode = oracle');
	return $s;
}

# Wait until a backend waits for a lock of this type
sub wait_for_lock
{
	my ($type) = @_;
	$primary->poll_query_until('postgres',
		"SELECT count(*) > 0 FROM pg_locks WHERE NOT granted AND locktype = '$type'")
	  or die "nobody waits for a lock of type $type";
	return;
}

my $s1 = session();
my $s2 = session();

#
# Both transactions are running
#
$s2->query_safe('SELECT pg_advisory_lock(1)');
$s1->query_safe('BEGIN; INSERT INTO t VALUES (1)');
# More subtransactions than a PGPROC has room for, so that it overflows, too
$s1->query_safe(
	"SAVEPOINT s$_; INSERT INTO t VALUES (100 + $_); RELEASE s$_") for 1 .. 70;
my $xid = $s1->query_safe('SELECT pg_current_xact_id()');
$s1->query_until(qr/start/, "\\echo start\nCALL auto(2, 1);\n");
wait_for_lock('advisory');

is( $s2->query_safe(
		q{SELECT count(*) FROM pg_locks WHERE locktype = 'transactionid'}),
	'2', 'both transactions have an XID');
# The end of a later transaction puts them into the range of snapshots
$s2->query_safe('SELECT pg_current_xact_id()');
is( $s2->query_safe(
		q{SELECT count(*) FROM pg_snapshot_xip(pg_current_snapshot())}),
	'2', 'a snapshot has both XIDs');
is($s2->query_safe("SELECT pg_xact_status('$xid')"),
	'in progress', 'the suspended transaction is running');
is($s2->query_safe($rows), '', 'nothing is visible yet');

$s2->query_safe('SELECT pg_advisory_unlock(1)');
$s1->query_safe('SELECT 1');
is($s2->query_safe($rows), '2', 'the autonomous transaction has committed');
$primary->wait_for_catchup($standby, 'replay', $primary->lsn('insert'));
is($standby->safe_psql('postgres', $rows), '2', 'the same on the standby');
is($s1->query_safe('SELECT count(*) FROM t'), '72', 'the caller sees its own');

# What monitoring shows: one session, whose transaction began with the caller.
# backend_xid is the one of the transaction that runs now, and pg_locks has both.
$primary->safe_psql('postgres', "ALTER SYSTEM SET log_line_prefix = '%p xid=%x '");
$primary->safe_psql('postgres', "ALTER SYSTEM SET log_statement = 'none'");
$primary->safe_psql('postgres',
	'ALTER SYSTEM SET log_min_duration_statement = 0');
$primary->reload;
my $watched = session();
my $locker = session();
$locker->query_safe('SELECT pg_advisory_lock(1)');
$watched->query_safe('BEGIN');
my $watched_pid = $watched->query_safe('SELECT pg_backend_pid()');
my $watched_xid = $watched->query_safe('SELECT pg_current_xact_id()::xid');
my $watched_start = $watched->query_safe('SELECT now()');
my $activity = qq{
SELECT count(*), bool_and(xact_start = '$watched_start'),
	bool_and(backend_xid IS NOT NULL AND backend_xid::text <> '$watched_xid'),
	bool_and(age(backend_xmin) >= age('$watched_xid'::xid)), min(state), min(wait_event)
FROM pg_stat_activity WHERE pid = $watched_pid};
my $log_offset = -s $primary->logfile;
$watched->query_until(qr/start/, "\\echo start\nCALL auto(950, 1);\n");
wait_for_lock('advisory');
is($primary->safe_psql('postgres', $activity),
	'1|t|t|t|active|advisory', 'pg_stat_activity during an autonomous one');
is( $primary->safe_psql(
		'postgres', qq{
SELECT count(DISTINCT virtualtransaction), count(*) FILTER (WHERE transactionid::text = '$watched_xid'),
	count(*) FILTER (WHERE locktype = 'transactionid')
FROM pg_locks WHERE pid = $watched_pid AND granted}),
	'1|1|2', 'pg_locks has both transactions');
$locker->query_safe('SELECT pg_advisory_unlock(1)');
is($watched->query_safe('SELECT pg_current_xact_id()::xid'),
	$watched_xid, 'the caller goes on');
is( $primary->safe_psql(
		'postgres',
		"SELECT backend_xid::text = '$watched_xid', xact_start = '$watched_start' FROM pg_stat_activity WHERE pid = $watched_pid"
	),
	't|t',
	'pg_stat_activity after it');
$watched->query_safe('ROLLBACK');
ok( $primary->log_contains(
		qr/$watched_pid xid=$watched_xid LOG: +duration: .* CALL auto\(950, 1\)/,
		$log_offset),
	'the duration is logged for the statement of the caller');
$watched->quit;
$locker->quit;
$primary->safe_psql('postgres', 'DELETE FROM t WHERE a = 950');
$primary->safe_psql('postgres', 'ALTER SYSTEM RESET ALL');
$primary->reload;

# Somebody who waits for the caller must not go on before that is done
$s2->query_until(qr/start/,
	"\\echo start\nINSERT INTO t VALUES (150) ON CONFLICT DO NOTHING;\n");
wait_for_lock('transactionid');
$s1->query_safe('CALL auto(3, 0)');
is( $primary->safe_psql(
		'postgres',
		q{SELECT count(*) FROM pg_locks WHERE locktype = 'transactionid' AND NOT granted}),
	'1', 'the end of the autonomous transaction wakes up nobody');
$s1->query_safe('ROLLBACK');
$s2->query_safe('SELECT 1');
is($s2->query_safe($rows), '2,3,150', 'the caller was rolled back');

#
# The snapshot of the caller protects rows from VACUUM
#
$s1->query_safe(
	'BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT count(*) FROM t; CALL auto(4, 0)');
$s2->query_safe('DELETE FROM t');
$s2->query_safe('SELECT pg_advisory_lock(1)');
$s1->query_until(qr/start/, "\\echo start\nCALL auto(5, 2);\n");
wait_for_lock('advisory');
$s2->query_safe('VACUUM t');
$s2->query_safe('SELECT pg_advisory_unlock(1)');
$s1->query_safe('SELECT 1');
$s2->query_safe('VACUUM t');
is($s1->query_safe($rows), '2,3,150', 'VACUUM keeps what the caller needs');
$s1->query_safe('COMMIT');
$s2->query_safe('VACUUM t');
is($s2->query_safe($rows), '5', 'rows after that');

#
# The COMMIT of the caller waits until its changes are on disk, even if the
# autonomous transaction was the last to write something
#
my $lsn = $s1->query_safe(
	'BEGIN; INSERT INTO t VALUES (9); CALL auto(10, 0); SELECT pg_current_wal_insert_lsn(); COMMIT'
);
is($s1->query_safe("SELECT pg_current_wal_flush_lsn() > '$lsn'"),
	't', 'the COMMIT of the caller is on disk');

#
# Deadlocks
#
$s1->query_safe(
	"TRUNCATE t; INSERT INTO t VALUES (1, 'a'), (2, 'b'); BEGIN; UPDATE t SET b = 'c' WHERE a = 1"
);
$s1->query('CALL touch(1)');
like($s1->{stderr}, qr/deadlock detected/, 'conflict with the own caller');
$s1->{stderr} = '';
$s1->query_safe("ROLLBACK; BEGIN; UPDATE t SET b = 'c' WHERE a = 1");
$s2->query_safe("BEGIN; UPDATE t SET b = 'd' WHERE a = 2");
# The one of the two that checks last finds it
$s1->query_until(qr/start/, "\\echo start\nCALL touch(2);\n");
wait_for_lock('transactionid');
$s2->query("UPDATE t SET b = 'e' WHERE a = 1");
$s1->query('SELECT 1');
like($s1->{stderr} . $s2->{stderr},
	qr/deadlock detected/, 'deadlock with another session');
$_->{stderr} = '' for ($s1, $s2);
$s1->query_safe('ROLLBACK');
$s2->query_safe('ROLLBACK');

#
# Cancel and timeouts
#
$s2->query_safe('TRUNCATE t; SELECT pg_advisory_lock(1)');
my $pid = $s1->query_safe('SELECT pg_backend_pid()');
my $id = 10;
foreach my $where (1, 2)
{
	foreach my $how ('cancel', 'statement_timeout', 'lock_timeout')
	{
		$id++;
		$s1->query_safe("SET $how = '200ms'") if $how ne 'cancel';
		$s1->query_safe("BEGIN; INSERT INTO t VALUES ($id + 100); SAVEPOINT s");
		$s1->query_until(qr/start/, "\\echo start\nCALL auto($id, $where);\n");
		if ($how eq 'cancel')
		{
			wait_for_lock('advisory');
			$primary->safe_psql('postgres', "SELECT pg_cancel_backend($pid)");
		}
		$s1->query('SELECT 1');
		like($s1->{stderr}, qr/cancell?ing statement/, "$how in phase $where");
		$s1->{stderr} = '';
		$s1->query_safe('ROLLBACK TO s; COMMIT');
		$s1->query_safe("RESET $how") if $how ne 'cancel';
	}
}
is($s2->query_safe($rows), '14,15,16,111,112,113,114,115,116',
	'only what was committed is there');

#
# The end of the session, and of the server
#
foreach my $where (1, 2)
{
	foreach my $how ('terminate', 'transaction_timeout', 'kill9')
	{
		$id++;
		$primary->safe_psql('postgres', 'CHECKPOINT');
		my $s = session();
		$pid = $s->query_safe('SELECT pg_backend_pid()');
		$s->query_safe("SET $how = '300ms'") if $how eq 'transaction_timeout';
		# otherwise a crash during the call can undo its last commits
		$s->query_safe('SET ivorysql.commit_wait = each') if $how eq 'kill9';
		$s->query_until(qr/start/,
			"BEGIN; INSERT INTO t VALUES ($id + 100); SAVEPOINT s; \\echo start\nCALL auto($id, $where);\n"
		);
		if ($how ne 'transaction_timeout')
		{
			wait_for_lock('advisory');
			$primary->safe_psql('postgres', "SELECT pg_terminate_backend($pid)")
			  if $how eq 'terminate';
			PostgreSQL::Test::Utils::system_log('pg_ctl', 'kill', 'KILL', $pid)
			  if $how eq 'kill9';
		}
		eval { $s->{run}->finish; };
		if ($how eq 'kill9')
		{
			eval { $s2->quit; };
			$primary->poll_query_until('postgres', 'SELECT 1', '1');
			$s2 = session();
			$s2->query_safe('SELECT pg_advisory_lock(1)');
		}
		else
		{
			$primary->poll_query_until('postgres',
				"SELECT count(*) = 0 FROM pg_stat_activity WHERE pid = $pid");
		}
		my $result = $where == 1 ? 'f|f' : 't|f';
		is( $primary->safe_psql(
				'postgres',
				"SELECT EXISTS (SELECT FROM t WHERE a = $id), EXISTS (SELECT FROM t WHERE a = $id + 100)"
			),
			$result,
			"$how in phase $where");
		is( $primary->safe_psql(
				'postgres',
				q{SELECT count(*) FROM pg_locks WHERE locktype = 'transactionid'}),
			'0', 'no transaction is left');
	}
}
eval { $s1->quit; };
$s1 = session();
$s2->query_safe('SELECT pg_advisory_unlock_all()');

#
# PREPARE TRANSACTION of the caller
#
$s1->query_safe(
	"TRUNCATE t; BEGIN; INSERT INTO t VALUES (1); CALL auto(2, 0); INSERT INTO t VALUES (3); CALL auto(4, 0); PREPARE TRANSACTION 'p'"
);
is($s2->query_safe($rows), '2,4', 'prepared');
$primary->stop('immediate');
$primary->start;
eval { $_->quit; } for ($s1, $s2);
$primary->safe_psql('postgres', q{COMMIT PREPARED 'p'});
is($primary->safe_psql('postgres', $rows), '1,2,3,4', 'committed after a crash');
$primary->wait_for_catchup($standby, 'replay', $primary->lsn('insert'));
is($standby->safe_psql('postgres', $rows), '1,2,3,4', 'the same on the standby');

#
# Logical replication, with a caller that is streamed
#
my $subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$subscriber->init;
$subscriber->start;
$primary->safe_psql('postgres', 'TRUNCATE t; CREATE PUBLICATION p FOR TABLE t');
$primary->append_conf('postgresql.conf', 'logical_decoding_work_mem = 64kB');
$primary->reload;
foreach my $streaming ('off', 'on', 'parallel')
{
	$subscriber->safe_psql('postgres', 'CREATE TABLE IF NOT EXISTS t (a int PRIMARY KEY, b text)');
	$subscriber->safe_psql('postgres',
		"CREATE SUBSCRIPTION s CONNECTION '"
		  . $primary->connstr . ' dbname=postgres'
		  . "' PUBLICATION p WITH (streaming = $streaming)");
	$subscriber->wait_for_subscription_sync($primary, 's');
	foreach my $end ('ROLLBACK', 'COMMIT')
	{
		$primary->safe_psql(
			'postgres', qq{
SET ivorysql.compatible_mode = oracle;
BEGIN;
INSERT INTO t SELECT g, repeat('x', 100) FROM generate_series(1000, 4000) g;
CALL auto(1, 0);
SAVEPOINT s;
INSERT INTO t SELECT g, repeat('x', 100) FROM generate_series(5000, 8000) g;
CALL auto(2, 0);
ROLLBACK TO s;
CALL auto(3, 0);
$end;});
		$primary->wait_for_catchup('s');
		is( $subscriber->safe_psql('postgres',
				"SELECT string_agg(a::text, ',' ORDER BY a) FILTER (WHERE a < 10), count(*) FROM t"),
			'1,2,3|' . ($end eq 'COMMIT' ? 3004 : 3),
			"subscriber, streaming $streaming, $end");
		$primary->safe_psql('postgres', 'DELETE FROM t');
		$primary->wait_for_catchup('s');
	}
	$subscriber->safe_psql('postgres', 'DROP SUBSCRIPTION s; TRUNCATE t');
}

# A deferred trigger of the subscriber runs when the apply worker already has
# the position of the remote COMMIT.  That must not count as applied when only
# the autonomous transaction has committed.
$subscriber->append_conf('postgresql.conf', 'wal_retrieve_retry_interval = 100ms');
$subscriber->safe_psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
CREATE TABLE log (a int);
CREATE TABLE fail (a int);
INSERT INTO fail VALUES (1);
CREATE PROCEDURE write_log(x int) LANGUAGE plisql AS $$
DECLARE
	PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN
	INSERT INTO public.log VALUES (x);
	COMMIT;
END $$;
CREATE FUNCTION deferred() RETURNS trigger LANGUAGE plpgsql
	SET ivorysql.compatible_mode = oracle AS $$
BEGIN
	CALL public.write_log(NEW.a);
	IF EXISTS (SELECT FROM public.fail) THEN RAISE EXCEPTION 'not yet'; END IF;
	RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER deferred AFTER INSERT ON t
	DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION deferred();
ALTER TABLE t ENABLE ALWAYS TRIGGER deferred;
});
$subscriber->safe_psql('postgres',
	    "CREATE SUBSCRIPTION s CONNECTION '"
	  . $primary->connstr
	  . " dbname=postgres' PUBLICATION p");
$subscriber->wait_for_subscription_sync($primary, 's');
$primary->safe_psql('postgres', 'INSERT INTO t VALUES (1)');
$subscriber->poll_query_until('postgres', 'SELECT count(*) > 0 FROM log')
  or die 'the trigger has not run';
$subscriber->safe_psql('postgres', 'TRUNCATE fail');
$subscriber->stop('immediate');
$subscriber->start;
$primary->safe_psql('postgres', 'INSERT INTO t VALUES (2)');
$primary->wait_for_catchup('s');
is($subscriber->safe_psql('postgres', $rows),
	'1,2', 'the remote transaction is applied in the end');
$subscriber->safe_psql('postgres', 'DROP SUBSCRIPTION s');
$primary->safe_psql('postgres', 'DELETE FROM t');

# Autonomous transactions on a standby can only read
my ($ret, $out, $err) = $standby->psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
DO $$ DECLARE PRAGMA AUTONOMOUS_TRANSACTION; n int; BEGIN SELECT count(*) INTO n FROM t; RAISE NOTICE 'n = %', n; END $$ LANGUAGE plisql;
CALL auto(1, 0);});
like($err, qr/n = 0/, 'reads on a standby');
like($err, qr/cannot execute INSERT in a read-only transaction/, 'no writes there');

$primary->wait_for_catchup($standby, 'replay', $primary->lsn('insert'));
unlike($_->name . slurp_file($_->logfile), qr/TRAP:|PANIC|segmentation/i,
	'no crash of ' . $_->name)
  for ($primary, $standby, $subscriber);

done_testing();
