# Copyright (c) 2026, IvorySQL Global Development Team
#
# Blocks of PL/iSQL with exception handlers use an XID for each statement with
# a change, and hand over their work to the transaction, see
# KeepSubTransactionWork().  Check that standbys, crash recovery, prepared
# transactions, and logical decoding see exactly the work that was kept.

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

# work(FROM) inserts 300 rows one by one, and changes each of them.  The
# statements for every tenth row fail after they have changed something: one
# directly, one in a nested block, and one in a procedure.  Also, there is DDL
# that is kept, and DDL that fails.  250 is undone by a savepoint.
$primary->safe_psql(
	'postgres', q{
SET ivorysql.compatible_mode = oracle;
CREATE TABLE t (a int4 PRIMARY KEY, b int4, c text);
CREATE PROCEDURE one(x int) LANGUAGE plisql AS $$
BEGIN
	INSERT INTO t VALUES (x, 0, repeat('x', 100));
	UPDATE t SET b = 1 / (mod(x, 10)) WHERE a = x OR a = x - 1;
END $$;
CREATE PROCEDURE work(f int) LANGUAGE plisql AS $$
BEGIN
	FOR i IN f + 1 .. f + 300 LOOP
		BEGIN
			one(i);
		EXCEPTION WHEN division_by_zero THEN
			DELETE FROM t WHERE a = i;
		END;
	END LOOP;
	EXECUTE IMMEDIATE 'CREATE TABLE n' || f || ' (a int)';
	EXECUTE IMMEDIATE 'INSERT INTO n' || f || ' VALUES (1)';
	SAVEPOINT s;
	DELETE FROM t WHERE a > f;
	ROLLBACK TO s;
	EXECUTE IMMEDIATE 'CREATE TABLE f' || f || ' AS SELECT 1 / (a - 1) AS x FROM n' || f;
EXCEPTION WHEN division_by_zero THEN
	INSERT INTO t VALUES (f, 0, 'handler');
END $$;
SELECT 'init' FROM pg_create_logical_replication_slot('slot', 'test_decoding', false, true);
});

# 270 rows, each tenth is missing, and one from the handler
my $check = q{SELECT count(*), count(*) FILTER (WHERE mod(a, 10) = 0), sum(b) FROM t};
my $tables = q{SELECT string_agg(relname, ',' ORDER BY relname) FROM pg_class
	WHERE relkind = 'r' AND relname ~ '^[fn][0-9]+$'};

#
# The standby
#
my $session = $primary->background_psql('postgres');
$session->query_safe(
	'SET ivorysql.compatible_mode = oracle; BEGIN; CALL work(1000);');
is($session->query_safe($check), '271|1|30', 'rows in the same transaction');
$primary->safe_psql('postgres', 'CREATE TABLE other (a int)');
$primary->wait_for_replay_catchup($standby);

my $reader = $standby->background_psql('postgres');
$reader->query_safe('BEGIN ISOLATION LEVEL REPEATABLE READ;');
is($reader->query_safe($check), '0|0|', 'standby: nothing before COMMIT');

# Also begin a standby in the middle of the transaction.  It can't be used
# before the end of the transaction, because that has too many subtransactions
# for the list of running transactions in the WAL.
$session->query_safe('CALL work(2000);');
my $standby2 = PostgreSQL::Test::Cluster->new('standby2');
$primary->backup('backup2');
$standby2->init_from_backup($primary, 'backup2', has_streaming => 1);

$session->query_safe('COMMIT;');
# This writes a list of running transactions that it can use
$primary->safe_psql('postgres', 'CHECKPOINT');
$standby2->start;
$primary->wait_for_replay_catchup($standby);
$primary->wait_for_replay_catchup($standby2);
is($reader->query_safe($check),
	'0|0|', 'standby: an old snapshot does not see it after COMMIT');
$reader->quit;
is($standby->safe_psql('postgres', $check),
	'542|2|60', 'standby: everything after COMMIT');
is($standby2->safe_psql('postgres', $check),
	'542|2|60', 'new standby: everything after COMMIT');
is($standby->safe_psql('postgres', $tables),
	'n1000,n2000', 'standby: tables');

#
# Logical decoding, as a whole, and streamed while it is in progress
#
# What the changes add up to must be what is in the table.
#
sub decoded_rows
{
	my ($changes) = @_;
	my %rows;
	my @names;

	foreach my $line (split /\n/, $changes)
	{
		if ($line =~ /^table public\.t: (INSERT|UPDATE): (?:old-key:.* new-tuple: )?a\[integer\]:(\d+) b\[integer\]:(\d+)/)
		{
			$rows{$2} = $3;
		}
		elsif ($line =~ /^table public\.t: DELETE: a\[integer\]:(\d+)/)
		{
			delete $rows{$1};
		}
		elsif ($line =~ /^table public\.([fn]\d+): INSERT/)
		{
			push @names, $1;
		}
	}
	return join(' ', join(',', sort @names),
		map { "$_:$rows{$_}" } sort { $a <=> $b } keys %rows);
}
my $contents = q{SELECT (SELECT string_agg(relname, ',' ORDER BY relname) FROM pg_class
	WHERE relkind = 'r' AND relname ~ '^[fn][0-9]+$') || ' ' ||
	string_agg(a || ':' || b, ' ' ORDER BY a) FROM t};
my $expected = $primary->safe_psql('postgres', $contents);

my $changes = $primary->safe_psql('postgres',
	q{SELECT data FROM pg_logical_slot_peek_changes('slot', NULL, NULL, 'include-xids', '0')}
);
is(decoded_rows($changes), $expected, 'logical decoding');

$changes = $primary->safe_psql('postgres',
	q{SELECT data FROM pg_logical_slot_peek_changes('slot', NULL, NULL, 'include-xids', '0', 'stream-changes', '1')}
);
like($changes, qr/opening a streamed block/, 'changes were streamed');
# Streamed changes don't show the rows, but only what was kept is committed
my $subxacts = () = $changes =~ /aborting streamed/g;
note("$subxacts streamed subtransactions were aborted");
my $streamed = () = $changes =~ /committing streamed transaction/g;
is($streamed, 1, 'the streamed transaction was committed');

$session->query_safe('BEGIN; CALL work(3000); ROLLBACK;');
$primary->wait_for_replay_catchup($standby);
is($standby->safe_psql('postgres', $check),
	'542|2|60', 'standby: nothing after ROLLBACK');

# A subscriber applies the same, also if it gets the changes streamed
my $subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$subscriber->init;
$subscriber->start;
$subscriber->safe_psql('postgres',
	'CREATE TABLE t (a int PRIMARY KEY, b int, c text)');
$primary->safe_psql('postgres', 'CREATE PUBLICATION pub FOR TABLE t');
my $connstr = $primary->connstr . ' dbname=postgres';
foreach my $mode ('off', 'on')
{
	my $f = $mode eq 'off' ? 4000 : 5000;

	$subscriber->safe_psql('postgres',
		"CREATE SUBSCRIPTION sub_$mode CONNECTION '$connstr application_name=sub_$mode' PUBLICATION pub WITH (streaming = $mode, copy_data = off)"
	);
	$subscriber->wait_for_subscription_sync($primary, "sub_$mode");
	$primary->safe_psql('postgres',
		"SET ivorysql.compatible_mode = oracle; CALL work($f)");
	$primary->wait_for_catchup("sub_$mode");
	is( $subscriber->safe_psql(
			'postgres',
			"SELECT string_agg(a || ':' || b, ' ' ORDER BY a) FROM t WHERE a >= $f"
		),
		$primary->safe_psql(
			'postgres',
			"SELECT string_agg(a || ':' || b, ' ' ORDER BY a) FROM t WHERE a >= $f"
		),
		"subscriber with streaming = $mode");
	$subscriber->safe_psql('postgres', "DROP SUBSCRIPTION sub_$mode");
}
$subscriber->stop;

#
# Prepared transactions, and a crash
#
$session->query_safe(
	q{BEGIN; CALL work(6000); PREPARE TRANSACTION 'kept';
	BEGIN; CALL work(7000); PREPARE TRANSACTION 'undone';});
$session->query_safe('BEGIN; CALL work(8000);');
$primary->safe_psql('postgres', 'CREATE TABLE other3 (a int)');
$primary->stop('immediate');
$session->quit;
$primary->start;
is($primary->safe_psql('postgres', $check),
	'1084|4|120', 'after a crash: nothing of the open transactions');
$primary->safe_psql('postgres', q{COMMIT PREPARED 'kept'});
$primary->safe_psql('postgres', q{ROLLBACK PREPARED 'undone'});
is($primary->safe_psql('postgres', $check),
	'1355|5|150', 'prepared transactions');
is( $primary->safe_psql('postgres', $tables),
	'n1000,n2000,n4000,n5000,n6000',
	'tables of prepared transactions');
$primary->wait_for_replay_catchup($standby);
is($standby->safe_psql('postgres', $contents),
	$primary->safe_psql('postgres', $contents),
	'standby: the same');

# A standby that is promoted ends a transaction that was in progress
$session = $primary->background_psql('postgres');
$session->query_safe(
	'SET ivorysql.compatible_mode = oracle; BEGIN; CALL work(9000);');
$primary->safe_psql('postgres', 'CREATE TABLE other4 (a int)');
$primary->wait_for_replay_catchup($standby);
$expected = $primary->safe_psql('postgres', $contents);
$standby->promote;
is($standby->safe_psql('postgres', $contents),
	$expected, 'promoted standby: nothing of the open transaction');
$standby->safe_psql('postgres',
	'SET ivorysql.compatible_mode = oracle; CALL work(9000)');
is($standby->safe_psql('postgres', $check),
	'1626|6|180', 'promoted standby: new work');
$session->quit;

$standby2->stop;
$standby->stop;
$primary->stop;

done_testing();
