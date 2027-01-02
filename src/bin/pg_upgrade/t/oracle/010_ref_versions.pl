# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Stored references (REF) contain the version of the type sys.object_ref, which
# initdb makes.  Upgrade a cluster in which this type has other versions than in
# the new one, and in which they differ between the databases, and do that again
# with the result.
#
# The old cluster can be one of an older version: set oldinstall to the path of
# its installation.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';

my $old = PostgreSQL::Test::Cluster->new('old',
	defined $ENV{oldinstall} ? (install_path => $ENV{oldinstall}) : ());
$old->init(extra => [ '-m', 'oracle', '-C', 'normal' ]);
$old->start;

my $versions = q{SELECT string_agg(attoptions::text, ' ' ORDER BY attnum) FROM pg_attribute
  WHERE attrelid = 'sys.object_ref'::regclass AND attnum > 0};
my $objects = q{
CREATE TYPE node AS OBJECT (id NUMBER, name VARCHAR2(10), parent REF node);
/
CREATE TYPE node_list AS TABLE OF REF node;
CREATE TYPE holder AS OBJECT (n NUMBER, r REF node);
/
CREATE TABLE nodes OF node;
INSERT INTO nodes VALUES (1, 'root', NULL);
INSERT INTO nodes SELECT 2, 'leaf', REF(n) FROM nodes n WHERE n.id = 1;
CREATE TABLE links (id NUMBER, r REF node, h holder, l node_list) NESTED TABLE l STORE AS links_l;
INSERT INTO links SELECT n.id, REF(n), holder(n.id, REF(n)), node_list(REF(n), NULL) FROM nodes n;
CREATE INDEX links_r ON links (r);
CREATE TABLE big AS SELECT n AS id, r FROM links, generate_series(1, 500) n WHERE links.id = 2;
CREATE VIEW names AS SELECT l.id, l.r.name AS name, l.r.parent.name AS parent FROM links l;
CREATE MATERIALIZED VIEW refs AS SELECT id, r FROM links;
};
my $query = q{
SELECT id, name, parent FROM names ORDER BY id;
SELECT l.id, l.h.r.name, l.r = l.h.r, CARDINALITY(l.l) FROM links l ORDER BY l.id;
SELECT l.id, DEREF(e.COLUMN_VALUE).name FROM links l, TABLE(l.l) e ORDER BY l.id, 2;
SELECT l.id, n.name FROM links l JOIN nodes n ON REF(n) = l.r ORDER BY l.id;
SELECT count(*), min(DEREF(r).name) FROM big;
SELECT id, DEREF(r).name FROM refs ORDER BY id;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT id FROM links WHERE r = (SELECT r FROM big WHERE id = 1);
};
my $expected = "1|root|\n2|leaf|root\n1|root|t|2\n2|leaf|t|2\n1|root\n1|\n2|leaf\n2|\n1|root\n2|leaf\n500|leaf\n1|root\n2|leaf\n2";

sub upgrade
{
	my ($from, $to) = @_;
	command_ok(
		[
			'pg_upgrade', '--no-sync',
			'--old-datadir' => $from->data_dir,
			'--new-datadir' => $to->data_dir,
			'--old-bindir' => $from->config_data('--bindir'),
			'--new-bindir' => $to->config_data('--bindir'),
			'--socketdir' => $to->host,
			'--old-port' => $from->port,
			'--new-port' => $to->port,
			$mode
		],
		'pg_upgrade of the ' . $from->name . ' cluster');
}

# A new version of the type: change an attribute, and change it back.
my %old_versions;
foreach my $db ('postgres', 'one', 'two')
{
	$old->safe_psql('postgres', "CREATE DATABASE $db") if $db ne 'postgres';
	$old->safe_psql($db, $_) foreach (
		'ALTER TYPE sys.object_ref ALTER ATTRIBUTE rowno TYPE int',
		'ALTER TYPE sys.object_ref ALTER ATTRIBUTE rowno TYPE bigint');
	$old->safe_psql($db, $objects, connect_to_oraport => 1);
	is($old->safe_psql($db, $query, connect_to_oraport => 1), $expected, "old cluster, $db: references");
	$old_versions{$db} = $old->safe_psql($db, $versions);
}
isnt($old_versions{one}, $old_versions{two}, 'versions differ between databases');
$old->stop;

# pg_upgrade writes its scripts to the current directory.
chdir $PostgreSQL::Test::Utils::tmp_check;

my $from = $old;
foreach my $name ('new', 'newer')
{
	my $to = PostgreSQL::Test::Cluster->new($name);
	$to->init;
	upgrade($from, $to);
	$to->start;
	foreach my $db ('postgres', 'one', 'two')
	{
		is($to->safe_psql($db, $versions), $old_versions{$db}, "$name cluster, $db: versions are kept");
		is($to->safe_psql($db, $query, connect_to_oraport => 1), $expected, "$name cluster, $db: references");
		is($to->safe_psql($db, q{SELECT bt_index_check('links_r', true)}), '', "$name cluster, $db: index")
		  if $to->safe_psql($db, 'CREATE EXTENSION IF NOT EXISTS amcheck; SELECT 1');
		# old and new references beside each other
		$to->safe_psql(
			$db, q{
UPDATE links SET r = (SELECT REF(n) FROM nodes n WHERE n.id = 1) WHERE id = 2;
UPDATE links SET r = (SELECT REF(n) FROM nodes n WHERE n.id = 2) WHERE id = 2;
REFRESH MATERIALIZED VIEW refs;
REINDEX TABLE links;
VACUUM FULL links;
ANALYZE links (id, r);
}, connect_to_oraport => 1);
		is($to->safe_psql($db, $query, connect_to_oraport => 1), $expected, "$name cluster, $db: changed references");

		my $file = $PostgreSQL::Test::Utils::tmp_check . "/$name.$db.dump";
		$to->command_ok([ 'pg_dump', '--format' => 'custom', '--no-sync', '--port' => $to->oraport, '--file' => $file, $db ],
			"$name cluster, $db: dump");
		$to->safe_psql('postgres', "CREATE DATABASE copy_$db");
		$to->command_ok([ 'pg_restore', '--exit-on-error', '--port' => $to->oraport, '--dbname' => "copy_$db", $file ],
			"$name cluster, $db: restore");
		is($to->safe_psql("copy_$db", $query, connect_to_oraport => 1), $expected, "$name cluster, $db: references in the copy");
		$to->safe_psql('postgres', "DROP DATABASE copy_$db");
	}
	$to->safe_psql('postgres', 'CREATE DATABASE fresh');
	$to->safe_psql('fresh', $objects, connect_to_oraport => 1);
	is($to->safe_psql('fresh', $query, connect_to_oraport => 1), $expected, "$name cluster: references in a new database");
	$to->safe_psql('postgres', 'DROP DATABASE fresh');
	$to->stop;
	$from = $to;
}

# Another definition of the type: the values could not be read.
my $odd = PostgreSQL::Test::Cluster->new('odd');
$odd->init;
$odd->start;
$odd->safe_psql('postgres', 'ALTER TYPE sys.object_ref ALTER ATTRIBUTE rowno TYPE int');
$odd->safe_psql('postgres', 'CREATE TABLE has_ref (id int, r sys.object_ref)');
$odd->stop;
my $target = PostgreSQL::Test::Cluster->new('target');
$target->init;
command_checks_all(
	[
		'pg_upgrade', '--no-sync', '--check',
		'--old-datadir' => $odd->data_dir,
		'--new-datadir' => $target->data_dir,
		'--old-bindir' => $odd->config_data('--bindir'),
		'--new-bindir' => $target->config_data('--bindir'),
		'--socketdir' => $target->host,
		'--old-port' => $odd->port,
		'--new-port' => $target->port,
	],
	1,
	[qr/Your installation contains references \(REF\)/],
	[qr/^$/],
	'--check refuses another definition of the type');
my ($list) = glob($target->data_dir . '/pg_upgrade_output.d/*/tables_using_old_type_oids.txt');
like(defined $list ? slurp_file($list) : '', qr/^  public\.has_ref\.r$/m, 'the column is listed');

done_testing();
