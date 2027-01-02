# Copyright (c) 2026-2027, IvorySQL Global Development Team

# If JSON_VALUE returns one of Oracle's strings, a boolean has changed from "t"
# to "true", and new JSON objects have no blanks.  Check that pg_upgrade finds
# what depends on them, that its script repairs it, and that what was written in
# PostgreSQL mode keeps its meaning.
#
# To test this with an installation that still writes "t", set oldinstall to its
# path.  Without it, the old cluster is made to look like one.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';
my $oldinstall = $ENV{oldinstall};

my $old =
  PostgreSQL::Test::Cluster->new('old', install_path => $oldinstall);
$old->init;
$old->start;
my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;

my @ora = (connect_to_oraport => 1);

$old->safe_psql('postgres', 'CREATE DATABASE part');
$old->safe_psql(
	'postgres', q{
CREATE TABLE js (id NUMBER, j JSON,
  g VARCHAR2(10) GENERATED ALWAYS AS (JSON_VALUE(j, '$.a' RETURNING VARCHAR2(10))) STORED,
  ok_g NUMBER GENERATED ALWAYS AS (JSON_VALUE(j, '$.n' RETURNING NUMBER)) STORED,
  CONSTRAINT js_check CHECK (JSON_VALUE(j, '$.a' RETURNING VARCHAR2(10)) <> 'x'),
  CONSTRAINT ok_check CHECK (JSON_EXISTS(j, '$.a')));
INSERT INTO js (id, j) VALUES (1, '{"a":true,"n":5}');
INSERT INTO js (id, j) VALUES (2, '{"a":false,"n":6}');
INSERT INTO js (id, j) VALUES (3, '{"a":"word","n":7,"d":"2026-01-02"}');
CREATE INDEX i_value ON js (JSON_VALUE(j, '$.a' RETURNING VARCHAR2(10)));
CREATE INDEX i_object ON js (id) WHERE JSON_OBJECT('a' VALUE id RETURNING VARCHAR2(50)) <> 'x';
CREATE INDEX i_query ON js (JSON_QUERY(j, '$' RETURNING VARCHAR2(50)));
CREATE INDEX i_date ON js (JSON_VALUE(j, '$.d' RETURNING DATE));
CREATE INDEX ok_number ON js (JSON_VALUE(j, '$.n' RETURNING NUMBER));
CREATE INDEX ok_query ON js (id) WHERE JSON_QUERY(j, '$.a') IS NOT NULL;
CREATE MATERIALIZED VIEW mat AS SELECT JSON_ARRAYAGG(id ORDER BY id RETURNING VARCHAR2(50)) AS l FROM js;
}, @ora);
$old->safe_psql(
	'postgres', q{
CREATE INDEX ok_text ON js (JSON_VALUE(j, '$.a'));
CREATE VIEW in_pg AS SELECT id, JSON_VALUE(j, '$.a') AS v, JSON_VALUE(j, '$.a' RETURNING varchar(3)) AS s FROM js;
});
$old->safe_psql(
	'part', q{
CREATE TABLE p (j JSON) PARTITION BY LIST (JSON_VALUE(j, '$.a' RETURNING VARCHAR2(10)));
CREATE TABLE ok_p (j JSON) PARTITION BY LIST (JSON_VALUE(j, '$.a' RETURNING NUMBER));
}, @ora);

# an old version doesn't have this function
$old->safe_psql('template1', q{
SET allow_system_table_mods = on;
UPDATE pg_proc SET proname = 'hidden' WHERE proname = 'ora_json_compact'})
  if !defined($oldinstall);
$old->stop;

my @pg_upgrade = (
	'pg_upgrade', '--no-sync',
	'--old-datadir' => $old->data_dir,
	'--new-datadir' => $new->data_dir,
	'--old-bindir' => $old->config_data('--bindir'),
	'--new-bindir' => $new->config_data('--bindir'),
	'--socketdir' => $new->host,
	'--old-port' => $old->port,
	'--new-port' => $new->port,
	$mode);

# pg_upgrade writes its scripts to the current directory.
chdir $PostgreSQL::Test::Utils::tmp_check;

command_checks_all(
	[ @pg_upgrade, '--check' ],
	1,
	[qr/partition key converts\nnumbers, intervals or JSON to strings/],
	[qr/^$/],
	'--check refuses partition keys');
my ($list) = glob($new->data_dir . '/pg_upgrade_output.d/*/partitions_number_text.txt');
is(slurp_file($list), "In database: part\n  public.p\n", 'list of partitioned tables');

$old->start;
$old->safe_psql('postgres', 'DROP DATABASE part');
$old->stop;

command_checks_all(
	[@pg_upgrade], 0,
	[qr/\n    rebuild_number_text\.sql\nwhen executed/],
	[qr/^$/], 'pg_upgrade');

my $invalid_query = q{
SELECT pg_catalog.string_agg(indexrelid::regclass::text, ' ' ORDER BY indexrelid::regclass::text COLLATE "C")
  FROM pg_index WHERE NOT indisvalid
UNION ALL
SELECT pg_catalog.string_agg(conname::text, ' ' ORDER BY conname::text COLLATE "C")
  FROM pg_constraint WHERE NOT convalidated};

$new->start;
is($new->safe_psql('postgres', $invalid_query), "i_date i_object i_query i_value\njs_check",
	'invalid indexes and constraints');

my $script = slurp_file('rebuild_number_text.sql');
unlike($script, qr/ok_/, 'script has only affected objects');
like($script, qr/^-- REFRESH MATERIALIZED VIEW "public"."mat";$/m, 'materialized view');

$new->command_ok(
	[
		'psql', '-X', '-v', 'ON_ERROR_STOP=1',
		'--port' => $new->port, '--dbname' => 'postgres',
		'--file' => 'rebuild_number_text.sql'
	],
	'run the script');
is($new->safe_psql('postgres', $invalid_query), "\n", 'everything is valid');
is( $new->safe_psql('postgres', 'SELECT g, ok_g FROM js ORDER BY id', @ora),
	"true|5\nfalse|6\nword|7", 'generated columns');

my $query = q{SELECT id FROM js WHERE JSON_VALUE(j, '$.a' RETURNING VARCHAR2(10)) = 'true'};
like(
	$new->safe_psql('postgres', "SET enable_seqscan = off; EXPLAIN $query", @ora),
	qr/ i_value /, 'index is used');
is($new->safe_psql('postgres', "SET enable_seqscan = off; $query", @ora),
	'1', 'index has the row');
$query = q{SELECT id FROM js WHERE JSON_QUERY(j, '$' RETURNING VARCHAR2(50)) = '{"a":true,"n":5}'};
is($new->safe_psql('postgres', "SET enable_seqscan = off; $query", @ora),
	'1', 'index on JSON_QUERY has the row');

foreach my $settings ([], \@ora)
{
	is( $new->safe_psql('postgres', 'SELECT * FROM in_pg ORDER BY id', @$settings),
		"1|t|t\n2|f|f\n3|word|", 'view of PostgreSQL mode');
}
$query = q{SET enable_seqscan = off; SELECT id FROM js WHERE JSON_VALUE(j, '$.a') = 't'};
is($new->safe_psql('postgres', $query), '1', 'PostgreSQL mode uses "t"');
is($new->safe_psql('postgres', $query, @ora), '', 'Oracle mode does not');

$new->safe_psql('postgres', 'REFRESH MATERIALIZED VIEW mat', @ora);
is($new->safe_psql('postgres', 'SELECT l FROM mat', @ora), '[1,2,3]',
	'materialized view after the refresh');
$new->stop;

done_testing();
