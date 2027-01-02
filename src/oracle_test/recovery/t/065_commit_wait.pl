# Copyright (c) 2027, IvorySQL Global Development Team

# ivorysql.commit_wait: commits of PL/iSQL wait for the disk and for standbys once,
# before the session tells anybody about them.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 'logical', extra => [ '-m', 'oracle' ]);

# Nobody else should write the log to the disk.  fsync is on to count it.
$node->append_conf(
	'postgresql.conf', qq{
fsync = on
wal_writer_delay = 10s
wal_writer_flush_after = 1GB
autovacuum = off
checkpoint_timeout = 1h
track_wal_io_timing = on
});
$node->start;
my $connstr =
  'port=' . $node->oraport . ' host=' . $node->host . ' dbname=postgres';

sub query
{
	return $node->safe_psql('postgres', $_[0], connstr => $connstr);
}

my $other =
  'host=' . $node->host . ' port=' . $node->port . ' dbname=postgres';
$node->safe_psql(
	'postgres', qq{
CREATE EXTENSION dblink;
CREATE EXTENSION postgres_fdw;
CREATE SERVER loop FOREIGN DATA WRAPPER postgres_fdw
  OPTIONS (host '${\$node->host}', port '${\$node->port}', dbname 'postgres');
CREATE USER MAPPING FOR PUBLIC SERVER loop;
CREATE TABLE remote (a int);
SELECT lo_from_bytea(7777, 'x');
CREATE FOREIGN TABLE remote_f (a int) SERVER loop OPTIONS (table_name 'remote');
});

my $dir = PostgreSQL::Test::Utils::tempdir;

# waits(stmt) commits, runs the statement, and says whether the commit is on the
# disk then.  waits(NULL) is the same without a statement.  As the WAL writer could
# have done it by chance, this is repeated until the answer is no.
query(
	q{
CREATE TABLE t (a NUMBER);
CREATE TABLE u (a NUMBER);
CREATE PROCEDURE waits(stmt VARCHAR2, tries NUMBER DEFAULT 1) IS
  lsn pg_lsn;
  flushed boolean;
BEGIN
  FOR i IN 1..tries LOOP
    INSERT INTO t VALUES (0);
    COMMIT;
    lsn := pg_current_wal_insert_lsn();
    IF stmt IS NOT NULL THEN
      EXECUTE IMMEDIATE stmt;
    END IF;
    flushed := pg_current_wal_flush_lsn() >= lsn;
    EXIT WHEN NOT flushed;
  END LOOP;
  RAISE NOTICE 'flushed: %', flushed;
END;
/
CREATE PROCEDURE fill(n NUMBER, what VARCHAR2 DEFAULT 'end') IS
BEGIN
  DELETE FROM t;
  FOR i IN 1..n LOOP
    INSERT INTO t VALUES (i);
    COMMIT;
  END LOOP;
  IF what = 'error' THEN
    RAISE_APPLICATION_ERROR(-20001, 'after ' || n);
  ELSIF what = 'terminate' THEN
    PERFORM pg_terminate_backend(pg_backend_pid());
    PERFORM pg_sleep(60);
  ELSIF what = 'sleep' THEN
    RAISE NOTICE 'sleeping';
    PERFORM pg_sleep(600);
  END IF;
END;
/
CREATE PROCEDURE auto_ins IS
  PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN
  INSERT INTO t VALUES (0);
  COMMIT;
END;
/
});

sub flushed
{
	my ($stmt, $tries, $before) = @_;
	my ($out, $err);

	$stmt = defined $stmt ? "q'[$stmt]'" : 'NULL';
	$before = '' unless defined $before;
	$node->psql('postgres', "$before\nCALL waits($stmt, $tries);",
		connstr => $connstr, stdout => \$out, stderr => \$err);
	return $1 if $err =~ /flushed: (\w+)/;
	return $err;
}

like(flushed(undef, 50), qr/^f/, 'COMMIT does not wait');
like(flushed("BEGIN RAISE NOTICE 'x'; END;", 50),
	qr/^f/, 'nor does a notice');
like(flushed(undef, 1, 'SET ivorysql.commit_wait = each;'),
	qr/^t/, 'COMMIT waits with "each"');
like(flushed(undef, 1, "ALTER SESSION SET COMMIT_WAIT = 'WAIT';"),
	qr/^t/, 'COMMIT waits with COMMIT_WAIT');
like(flushed("SELECT count(*) FROM t", 50),
	qr/^f/, 'a query does not wait');

# What others can see outside of this server
my %waits = (
	'dblink' => "SELECT * FROM dblink('$other', 'SELECT 1') AS x(a int)",
	'postgres_fdw' => 'SELECT count(*) FROM remote_f',
	'COPY TO a file' => "COPY t TO '$dir/copy'",
	'COPY FROM a program' => "COPY u FROM PROGRAM 'echo 1'",
	'lo_export' => "SELECT lo_export(7777, '$dir/lo')",
	'the end of an autonomous transaction before a remote commit' =>
	  "BEGIN INSERT INTO remote_f VALUES (1); auto_ins(); COMMIT; END;",
	'NOTIFY' => 'BEGIN NOTIFY x; COMMIT; END;',
	'COMMIT WRITE' => 'BEGIN INSERT INTO t VALUES (0); COMMIT WRITE; END;',
	'COMMIT WRITE WAIT' =>
	  'BEGIN INSERT INTO t VALUES (0); COMMIT WORK WRITE BATCH WAIT; END;',
	'a dropped table' =>
	  "BEGIN EXECUTE IMMEDIATE 'DROP TABLE dropped'; COMMIT; END;");
query('CREATE TABLE dropped (a NUMBER)');
like(flushed($waits{$_}, 1), qr/^t/, "$_ waits") foreach sort keys %waits;

# UTL_FILE: reading a file doesn't wait
query(
	qq{
INSERT INTO sys.utl_file_directory(dirname, dir) VALUES ('cw', '$dir');
DECLARE
  f UTL_FILE.FILE_TYPE;
  line VARCHAR2(100);
  lsn pg_lsn;
  flushed boolean;
BEGIN
  f := UTL_FILE.FOPEN('cw', 'utl', 'w');
  INSERT INTO t VALUES (0);
  COMMIT;
  lsn := pg_current_wal_insert_lsn();
  UTL_FILE.PUT_LINE(f, 'x');
  INSERT INTO u SELECT 100 WHERE pg_current_wal_flush_lsn() >= lsn;
  UTL_FILE.FCLOSE(f);
  FOR i IN 1..50 LOOP
    f := UTL_FILE.FOPEN('cw', 'utl', 'r');
    INSERT INTO t VALUES (0);
    COMMIT;
    lsn := pg_current_wal_insert_lsn();
    UTL_FILE.GET_LINE(f, line);
    flushed := pg_current_wal_flush_lsn() >= lsn;
    UTL_FILE.FCLOSE(f);
    EXIT WHEN NOT flushed;
  END LOOP;
  IF NOT flushed THEN
    INSERT INTO u VALUES (200);
  END IF;
END;
/
});
is(query('SELECT a FROM u WHERE a >= 100 ORDER BY a'),
	"100\n200", 'UTL_FILE waits before it writes');

# One wait for a call
sub fsyncs
{
	my ($sql) = @_;
	my $result = query(
		qq{
$sql
SELECT pg_stat_force_next_flush();
SELECT 'fsyncs:' || COALESCE(sum(fsyncs), 0) FROM pg_stat_get_backend_io(pg_backend_pid()) WHERE object = 'wal';
});
	return $result =~ /fsyncs:(\d+)/ ? $1 : "none in $result";
}

my $one = fsyncs('CALL fill(200);');
my $each = fsyncs("SET ivorysql.commit_wait = each;\nCALL fill(200);");
cmp_ok($one, '<', 20, 'a call with 200 commits waits once');
cmp_ok($each, '>=', 200, 'or 200 times');

my $nowait = fsyncs(
	q{SET ivorysql.commit_wait = each;
BEGIN FOR i IN 1..200 LOOP INSERT INTO t VALUES (i); COMMIT WRITE NOWAIT; END LOOP; END;
/});
cmp_ok($nowait, '<', 20, 'COMMIT WRITE NOWAIT does not wait');
$nowait = fsyncs("BEGIN;\nINSERT INTO t VALUES (1);\nCOMMIT WRITE IMMEDIATE NOWAIT;\n" x 50);
cmp_ok($nowait, '<', 20, 'nor as a statement of the client');
my $wait = fsyncs("SET synchronous_commit = off;\n"
	  . "BEGIN;\nINSERT INTO t VALUES (1);\nCOMMIT WRITE;\n" x 50);
cmp_ok($wait, '>=', 50, 'COMMIT WRITE always waits');

# Rows that are sent before the query has ended: one wait for each time that the
# buffer is sent
query(
	q{
CREATE FUNCTION auto_f(n NUMBER) RETURN VARCHAR2 IS
  PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN
  INSERT INTO t VALUES (n);
  COMMIT;
  RETURN RPAD('x', 1000, 'x');
END;
/
});
my $rows =
  fsyncs('SELECT auto_f(LEVEL) FROM dual CONNECT BY LEVEL <= 200;');
cmp_ok($rows, '>', 5, 'rows wait for the commits before them');
cmp_ok($rows, '<', 100, 'but not one by one');

# After a crash of the server, all is there that the client knows of.  Only a crash
# of the machine would need fsync, and without it this is much faster.
$node->append_conf('postgresql.conf', 'fsync = off');
$node->restart;

sub crash
{
	$node->stop('immediate');
	$node->start;
	return $node->safe_psql('postgres', 'SELECT count(*), max(a) FROM t');
}

sub after
{
	my ($n, $what) = @_;
	my ($out, $err);

	$node->psql('postgres', "CALL fill($n, '$what');",
		connstr => $connstr, stdout => \$out, stderr => \$err);
	return $err;
}

after(101, 'end');
is(crash(), '101|101', 'rows after the end of the call');
like(after(102, 'error'), qr/after 102/, 'error after commits');
is(crash(), '102|102', 'rows after an error');
like(after(103, 'terminate'), qr/terminating connection/, 'FATAL after commits');
is(crash(), '103|103', 'rows after the end of the session');
$node->safe_psql(
	'postgres', qq{
SET ivorysql.compatible_mode = oracle;
BEGIN;
CALL fill(104);
COMMIT;
}, connstr => $connstr);
is(crash(), '104|104', 'rows after a call in a transaction block');

# While the call runs, only the last commits can be missing
my $session = $node->background_psql('postgres', connstr => $connstr,
	on_error_stop => 0);
$session->query_until(qr/sleeping/, "\\echo sleeping\nCALL fill(3000, 'sleep');\n");
$node->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_stat_activity WHERE wait_event = 'PgSleep'");
my ($count, $max) = split /\|/, crash() =~ s/\|$/|0/r;
cmp_ok($count, '==', $max, "no gap between the commits ($count are there)");
eval { $session->quit; };

# The same at random moments: a client executes calls with different numbers of
# commits and ends, one after the other, and writes down what it has an answer for.
query(
	q{
CREATE PROCEDURE range(a NUMBER, b NUMBER, what VARCHAR2) IS
BEGIN
  FOR i IN a..b LOOP
    IF MOD(i, 5) = 0 THEN
      DECLARE
        r VARCHAR2(1000) := auto_f(i);
      BEGIN
        NULL;
      END;
    ELSE
      INSERT INTO t VALUES (i);
      COMMIT;
    END IF;
  END LOOP;
  IF what = 'error' THEN
    RAISE_APPLICATION_ERROR(-20001, 'error');
  END IF;
END;
/
});
foreach my $protocol ('simple', 'extended')
{
	my $end = $protocol eq 'simple' ? ';' : ' \bind \g';
	my $failed = '';

	foreach my $run (1 .. 5)
	{
		my $calls = '';
		my $next = 1;
		my $answers = '';

		foreach (1 .. 2000)
		{
			my $last = $next + int(rand(3)) * int(rand(200));
			my $what = ('end', 'error')[ rand 2 ];

			$calls .= "CALL range($next, $last, '$what')$end\n\\echo answer $last\n";
			$next = $last + 1;
		}
		unlink "$dir/calls";
		append_to_file("$dir/calls", $calls);
		query('DELETE FROM t');
		my $client = IPC::Run::start(
			[
				'psql', '--no-psqlrc',
				'--file' => "$dir/calls",
				'--dbname' => $connstr
			],
			'<' => \undef,
			'>' => \$answers,
			'2>' => '/dev/null');
		my $until = Time::HiRes::time() + 0.1 + rand(0.5);
		while (Time::HiRes::time() < $until)
		{
			$client->pump_nb;
			usleep(1000);
		}
		my $result = crash();
		$client->finish;
		my ($known) = $answers =~ /.*^answer (\d+)$/ms;
		($count, $max) = split /\|/, $result =~ s/\|$/|0/r;
		note "client: " . ($known // 0) . ", server: $max";
		$failed .= " $known/$count/$max"
		  if $count != $max || $max < ($known // 0);
	}
	is($failed, '', "crashes at random moments, $protocol protocol");
}

# The client gets an error also if it only sends Flush after it
my ($out, $err);
$node->psql(
	'postgres', q{
\startpipeline
CALL fill(5, 'error') \bind \sendpipeline
\flushrequest
\getresults
\echo got it
\endpipeline
}, connstr => $connstr, on_error_stop => 0, stdout => \$out, stderr => \$err,
	timeout => $PostgreSQL::Test::Utils::timeout_default);
like($err, qr/after 5/, 'an error arrives without Sync');
like($out, qr/got it/, 'and the client can go on');

# A synchronous standby
$node->backup('b');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($node, 'b', has_streaming => 1);
$standby->start;
$node->wait_for_catchup($standby);
$node->append_conf('postgresql.conf',
	"synchronous_standby_names = 'standby'");
$node->reload;
$node->poll_query_until('postgres',
	"SELECT sync_state = 'sync' FROM pg_stat_replication");
after(10, 'end');
is($standby->safe_psql('postgres', 'SELECT count(*) FROM t'),
	'10', 'the standby has the rows');
$standby->stop;

$session = $node->background_psql('postgres', connstr => $connstr,
	on_error_stop => 0);
$session->query_until(qr/start/, "\\echo start\nCALL fill(20);\n\\echo the end\n");
ok( $node->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_stat_activity WHERE wait_event = 'SyncRep' AND state = 'active' AND query LIKE 'CALL fill(20)%'"
	),
	'the session waits for the standby');
is($node->safe_psql('postgres', 'SELECT count(*) FROM t'),
	'20', 'after all commits');
$standby->start;
$session->query_until(qr/the end/, '');
pass('and goes on with it');
$session->quit;

# It doesn't wait for standbys when it is terminated
$standby->stop;
$node->psql('postgres', "CALL fill(30, 'terminate');", connstr => $connstr);
is($node->safe_psql('postgres', 'SELECT count(*) FROM t'),
	'30', 'a session can be terminated without the standby');

done_testing();
