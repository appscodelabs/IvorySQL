# Copyright (c) 2027, IvorySQL Global Development Team

# ivorysql.ddl_commit, if it is set for a database:  programs of the server that
# need transactions with DDL statements have to switch it off.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $tempdir = PostgreSQL::Test::Utils::tempdir;
my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 'logical', extra => [ '-m', 'oracle' ]);
$node->append_conf('postgresql.conf', 'max_prepared_transactions = 2');
$node->start;

$node->safe_psql('postgres', "CREATE DATABASE $_") for ('d1', 'd2');
$node->safe_psql('postgres',
	"ALTER DATABASE $_ SET ivorysql.ddl_commit = on")
  for ('d1', 'd2');

# Connect to the port for Oracle mode
my %connstr =
  map { $_ => 'port=' . $node->oraport . ' host=' . $node->host . " dbname=$_" }
  ('d1', 'd2');

sub tables
{
	return $node->safe_psql($_[0],
		"SELECT string_agg(relname::text, ' ' ORDER BY relname) FROM pg_class WHERE relkind = 'r' AND relnamespace = 'public'::regnamespace"
	);
}

# A prepared transaction only has what was done after the statement
$node->safe_psql(
	'd2', q{
	SET ivorysql.compatible_mode = oracle;
	CREATE TABLE p (a NUMBER);
	BEGIN;
	INSERT INTO p VALUES (1);
	CREATE TABLE q (a NUMBER);
	INSERT INTO p VALUES (2);
	PREPARE TRANSACTION 'after_ddl';
});
is($node->safe_psql('d2', 'SELECT a FROM p'),
	'1', 'what was done before the statement is committed');
$node->safe_psql('d2', "COMMIT PREPARED 'after_ddl'");
is($node->safe_psql('d2', 'SELECT a FROM p ORDER BY a'),
	"1\n2", 'the rest is in the prepared transaction');
$node->safe_psql('d2', 'DROP TABLE p, q');

# psql
my $script = "$tempdir/script.sql";
append_to_file($script,
	"SHOW ivorysql.ddl_commit;\nCREATE TABLE t1 (a NUMBER);\nINSERT INTO t1 VALUES (1);\nCREATE TABLE t2 (a NUMBER);\nSELECT 1/0 FROM dual;\n"
);
my @psql = (
	'psql', '--no-psqlrc', '--set' => 'ON_ERROR_STOP=1',
	'--file' => $script, '--dbname' => $connstr{d1});
my ($stdout, $stderr);
$node->run_log([ @psql, '--single-transaction' ], '>' => \$stdout,
	'2>' => \$stderr);
like($stdout, qr/^ off$/m, 'psql --single-transaction switches it off');
like($stderr, qr/division by zero|divisor is equal to zero/,
	'the script fails');
is(tables('d1'), '', 'the whole script was undone');
$node->run_log(\@psql, '>' => \$stdout, '2>' => \$stderr);
like($stdout, qr/^ on$/m, 'psql without that option keeps the setting');
is(tables('d1'), 't1 t2', 'its statements are committed');

# pg_restore
my $dump = "$tempdir/d1.dump";
$node->safe_psql('d1',
	'ALTER TABLE t2 ADD PRIMARY KEY (a); INSERT INTO t2 VALUES (1)');
$node->command_ok(
	[
		'pg_dump',
		'--format' => 'custom',
		'--file' => $dump,
		'--dbname' => $connstr{d1}
	],
	'dump');
$node->safe_psql('d2', 'CREATE TABLE t2 (x int)');
$node->command_fails(
	[
		'pg_restore', '--single-transaction',
		'--dbname' => $connstr{d2},
		$dump
	],
	'pg_restore fails because there is a table');
is(tables('d2'), 't2', 'pg_restore --single-transaction was undone');
$node->safe_psql('d2', 'DROP TABLE t2');
$node->command_ok(
	[
		'pg_restore', '--single-transaction',
		'--dbname' => $connstr{d2},
		$dump
	],
	'pg_restore --single-transaction');
is(tables('d2'), 't1 t2', 'the tables are restored');
$node->command_ok(
	[
		'pg_restore', '--clean',
		'--transaction-size' => 2,
		'--dbname' => $connstr{d2},
		$dump
	],
	'pg_restore --transaction-size');
is($node->safe_psql('d2', 'SELECT a FROM t1'), '1', 'the rows are restored');

# TRUNCATE of a foreign table in the transaction that postgres_fdw has begun
my ($host, $port) = ($node->host, $node->oraport);
$node->safe_psql(
	'd1', qq{
	CREATE EXTENSION postgres_fdw;
	CREATE SERVER other FOREIGN DATA WRAPPER postgres_fdw
		OPTIONS (host '$host', port '$port', dbname 'd2');
	CREATE USER MAPPING FOR CURRENT_USER SERVER other;
	CREATE FOREIGN TABLE ft (a numeric) SERVER other OPTIONS (table_name 't1');
});
$node->safe_psql(
	'd1', q{
	BEGIN;
	INSERT INTO ft VALUES (5);
	TRUNCATE ft;
	ROLLBACK;
});
is($node->safe_psql('d1', 'SELECT a FROM ft'),
	'1', 'TRUNCATE of a foreign table can be undone');
$node->safe_psql('d1', 'DROP EXTENSION postgres_fdw CASCADE');

# The output of pg_dump doesn't decide about it
my ($text) = run_command([ 'pg_dump', '--dbname' => $connstr{d1} ]);
unlike($text, qr/ddl_commit/, 'pg_dump writes nothing about it');

# The worker of a subscription, where a trigger executes a DDL statement
$node->safe_psql(
	'd2', q{
	DELETE FROM t1;
	CREATE FUNCTION log_f() RETURNS trigger LANGUAGE plisql AS $$
	BEGIN
	  EXECUTE IMMEDIATE 'CREATE TABLE public.made_by_trigger (a NUMBER)';
	  RETURN NEW;
	END $$;
	CREATE TRIGGER trg BEFORE INSERT ON t1 FOR EACH ROW WHEN (NEW.a = 2) EXECUTE FUNCTION log_f();
	ALTER TABLE t1 ENABLE ALWAYS TRIGGER trg;
});
$node->safe_psql('d1', 'CREATE PUBLICATION pub FOR TABLE t1');
$node->safe_psql('d1',
	"SELECT pg_create_logical_replication_slot('sub', 'pgoutput')");
$node->safe_psql('d2',
		'CREATE SUBSCRIPTION sub CONNECTION $$'
	  . $node->connstr('d1')
	  . "\$\$ PUBLICATION pub WITH (create_slot = false)");
$node->wait_for_subscription_sync($node, 'sub', 'd2');
$node->safe_psql('d1', 'INSERT INTO t1 VALUES (2)');
$node->wait_for_catchup('sub');
is($node->safe_psql('d2', 'SELECT a FROM t1 ORDER BY a'),
	"1\n2", 'the rows are replicated');
like(tables('d2'), qr/made_by_trigger/, 'the trigger could execute DDL');

$node->safe_psql('d2', 'DROP SUBSCRIPTION sub');
$node->stop;

done_testing();
