# Copyright (c) 2026, IvorySQL Global Development Team

# In Oracle mode the quotient of two integers is a NUMBER.  Stored expressions
# keep the division that they were created with, whichever port is used to dump
# and to restore them, and in an upgrade of the extension.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('division');
$node->init(extra => [ '-m', 'oracle', '-C', 'interchange' ]);
$node->start;

sub ora_sql
{
	my ($sql, $db) = @_;
	return $node->safe_psql($db // 'postgres', $sql, connect_to_oraport => 1);
}

# Rebuild the extension at the old version, whose quotients of NUMBERs and
# differences of DATEs had fewer digits.
ora_sql(q{
	DROP EXTENSION ivorysql_ora CASCADE;
	CREATE EXTENSION ivorysql_ora VERSION '1.1';
	CREATE TABLE old_t (id int4, a number, d1 date, d2 date);
	INSERT INTO old_t SELECT g, g, to_date('2026-03-01', 'yyyy-mm-dd') + g / 86400.0::number,
		to_date('2026-03-01', 'yyyy-mm-dd') FROM generate_series(1, 1000) g;
	CREATE INDEX old_div ON old_t ((a / 7::number));
	CREATE INDEX old_mi ON old_t ((d1 - d2));
	CREATE VIEW old_v AS SELECT id, id / 2 AS h, a / 8::number AS n FROM old_t WHERE id < 4;
});
my $old_view = ora_sql('SELECT id, h, trim_scale(n) FROM old_v ORDER BY id');
is($old_view, "1|0|0.125\n2|1|0.25\n3|1|0.375", 'view of the old version');

ora_sql('ALTER EXTENSION ivorysql_ora UPDATE');
is(ora_sql('SELECT id, h, trim_scale(n) FROM old_v ORDER BY id'),
	$old_view, 'the upgrade keeps the division of a view');
foreach my $cond ('a / 7::number = 10::number / 7::number',
	"d1 - d2 = 10 / 86400")
{
	foreach my $seqscan ('on', 'off')
	{
		is( ora_sql(
				"SET enable_seqscan = $seqscan; SET enable_bitmapscan = off; SELECT id FROM old_t WHERE $cond"
			),
			'10',
			"$cond, enable_seqscan = $seqscan");
	}
}

# Objects made through each of the ports
my $objects = q{
	CREATE VIEW %1$s_v AS SELECT i, i / 2 AS h, i / b AS ib, n / 3 AS n3 FROM t;
	CREATE INDEX %1$s_i ON t ((i / 2));
	CREATE TABLE %1$s_g (i int, g pg_catalog.numeric GENERATED ALWAYS AS (i / 2) STORED, CHECK (i / 2 < 50));
	INSERT INTO %1$s_g (i) VALUES (7), (99);
	CREATE VIEW %1$s_agg AS SELECT avg(i) AS a, stddev(i) AS s, stddev(n) AS sn FROM t;
};
ora_sql(
	'CREATE TABLE t (i int4, b bigint, n number); INSERT INTO t VALUES (7, 2, 10), (-7, 2, 1)'
);
ora_sql(sprintf($objects, 'ora'));
ora_sql('CREATE VIEW ora_l AS SELECT i FROM t ORDER BY i LIMIT 3/2');
$node->safe_psql('postgres', sprintf($objects, 'pg'));

# A default with sequence.NEXTVAL is stored as a call of nextval().
ora_sql(q{
	CREATE SEQUENCE seq NOCACHE;
	CREATE TABLE seq_t (id number DEFAULT seq.NEXTVAL, cur int DEFAULT seq.CURRVAL, n int);
	INSERT INTO seq_t (n) VALUES (0);
});

my @queries = (
	'SELECT * FROM ora_v ORDER BY i',
	'SELECT * FROM pg_v ORDER BY i',
	'SELECT * FROM ora_g ORDER BY i',
	'SELECT * FROM pg_g ORDER BY i',
	'SELECT * FROM ora_agg',
	'SELECT * FROM pg_agg',
	'SELECT * FROM ora_l',
	'SELECT * FROM old_v ORDER BY id',
	q{SELECT c.relname, pg_get_viewdef(c.oid) FROM pg_class c WHERE c.relname ~ '^(ora|pg|old)_(v|agg|l)$' ORDER BY 1},
	q{SELECT c.relname, pg_get_indexdef(c.oid) FROM pg_class c WHERE c.relname ~ '^(ora|pg)_i$|^old_(div|mi)$' ORDER BY 1},
	q{SELECT conrelid::regclass, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'c' AND conrelid::regclass::text ~ '^(ora|pg)_g$' ORDER BY 1},
	q{SELECT column_name, column_default FROM information_schema.columns WHERE table_name = 'seq_t' ORDER BY 1},
	q{SELECT count(*) FROM pg_depend WHERE classid = 'pg_attrdef'::regclass AND refobjid = 'seq'::regclass}
);
my %before = map { $_ => ora_sql($_) } @queries;
is($before{ $queries[0] },
	"-7|-3.5|-3.5|0.3333333333333333333333333333333333333333\n7|3.5|3.5|3.33333333333333333333333333333333333333",
	'view of the Oracle port');
like($before{ $queries[1] }, qr/^-7\|-3\|-3\|.*\n7\|3\|3\|/,
	'view of the PostgreSQL port');
is($before{ $queries[2] }, "7|3.5\n99|49.5", 'column of the Oracle port');
is($before{ $queries[3] }, "7|3\n99|49", 'column of the PostgreSQL port');
is($before{ $queries[-1] }, '2', 'the defaults depend on the sequence');
is($before{'SELECT * FROM ora_l'}, '-7', 'LIMIT ignores the fraction');

my %port = (pg => $node->port, ora => $node->oraport);
foreach my $dump_port ('pg', 'ora')
{
	my $dump = $node->basedir . "/dump_$dump_port.sql";
	$node->command_ok(
		[
			'pg_dump', '--no-sync',
			'--file' => $dump,
			'--port' => $port{$dump_port},
			'postgres'
		],
		"pg_dump through the port $dump_port");

	foreach my $restore_port ('pg', 'ora')
	{
		my $db = "r_${dump_port}_$restore_port";
		$node->safe_psql('postgres', "CREATE DATABASE $db");
		$node->command_ok(
			[
				'psql', '--no-psqlrc', '--quiet',
				'--set' => 'ON_ERROR_STOP=1',
				'--file' => $dump,
				'--port' => $port{$restore_port},
				$db
			],
			"restore of $dump_port through the port $restore_port");
		is(ora_sql($_, $db), $before{$_}, "$db: $_") foreach @queries;
		is( ora_sql(
				'INSERT INTO seq_t (n) VALUES (seq.NEXTVAL); SELECT id, cur, n FROM seq_t ORDER BY id',
				$db),
			"1|1|0
2|2|2",
			"$db: default with a sequence");
	}
}

$node->stop;
done_testing();
