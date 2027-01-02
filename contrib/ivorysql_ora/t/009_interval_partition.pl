# Copyright (c) 2026, IvorySQL Global Development Team

# Interval partitioning with logical replication: the subscriber creates the
# partitions that it needs.  Also, a standby gets them like any other table.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my %ora = (connect_to_oraport => 1);

my $publisher = PostgreSQL::Test::Cluster->new('publisher');
$publisher->init(
	allows_streaming => 'logical',
	extra => [ '-m', 'oracle', '-C', 'interchange' ]);
$publisher->start;
$publisher->backup('b');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($publisher, 'b', has_streaming => 1);
$standby->start;
my $subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$subscriber->init(extra => [ '-m', 'oracle', '-C', 'interchange' ]);
$subscriber->start;

my $table = "CREATE TABLE t (a int PRIMARY KEY, b text) PARTITION BY RANGE (a) %s
	(PARTITION p0 VALUES LESS THAN (0))";
$publisher->safe_psql('postgres',
	sprintf($table, 'INTERVAL (10)'), %ora);
$subscriber->safe_psql('postgres',
	sprintf($table, 'INTERVAL (100)'), %ora);

# rows that are there at the start, and ones that come later
$publisher->safe_psql('postgres', "INSERT INTO t SELECT i, 'x' FROM generate_series(-5, 25, 10) i");
$publisher->safe_psql('postgres',
	"CREATE PUBLICATION p FOR TABLE t WITH (publish_via_partition_root = true)");
my $connstr = $publisher->connstr . ' dbname=postgres';
$subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION s CONNECTION '$connstr' PUBLICATION p");
$subscriber->wait_for_subscription_sync($publisher, 's');
$publisher->safe_psql(
	'postgres', "INSERT INTO t VALUES (150, 'new');
	UPDATE t SET a = 1000 WHERE a = 5;
	UPDATE t SET b = 'changed' WHERE a = 15;
	DELETE FROM t WHERE a = -5;");
$publisher->wait_for_catchup('s');

my $rows = "SELECT a, b FROM t ORDER BY a";
my $bounds = "SELECT pg_get_expr(relpartbound, oid) FROM pg_class
	WHERE relispartition AND relkind = 'r'
	ORDER BY pg_get_expr(relpartbound, oid) COLLATE \"C\"";
my $expected = $publisher->safe_psql('postgres', $rows);
is($expected, "15|changed\n25|x\n150|new\n1000|x", 'rows of the publisher');
is($subscriber->safe_psql('postgres', $rows), $expected, 'rows of the subscriber');
is( $subscriber->safe_psql('postgres', $bounds),
	"FOR VALUES FROM ('0') TO ('100')\nFOR VALUES FROM ('100') TO ('200')\n"
	  . "FOR VALUES FROM ('1000') TO ('1100')\nFOR VALUES FROM (MINVALUE) TO ('0')",
	'partitions of the subscriber');

$publisher->wait_for_catchup($standby);
is($standby->safe_psql('postgres', $rows), $expected, 'rows of the standby');
is( $standby->safe_psql('postgres', $bounds),
	$publisher->safe_psql('postgres', $bounds),
	'partitions of the standby');

# The standby goes on after a promotion
$standby->promote;
$standby->safe_psql('postgres', "INSERT INTO t VALUES (3000, 'promoted')");
is( $standby->safe_psql('postgres', "SELECT count(*) FROM t WHERE a = 3000"),
	'1', 'new partition after promotion');

# Partitions and rows survive a crash
$publisher->safe_psql('postgres', "INSERT INTO t VALUES (2000, 'crash')");
$publisher->stop('immediate');
$publisher->start;
is( $publisher->safe_psql('postgres', "SELECT tableoid::regclass, b FROM t WHERE a = 2000"),
	't_sys_p6|crash', 'new partition after a crash');

$subscriber->stop;
$standby->stop;
$publisher->stop;

done_testing();
