# Copyright (c) 2026-2027, IvorySQL Global Development Team

# TZD in TO_CHAR and TIMEZONE_ABBR in EXTRACT have GMT for UTC, and the offset for
# regions without letters, which older versions showed in another way.  Check that
# pg_upgrade finds what depends on them, and that its script repairs it.
#
# To test this with an older installation, set oldinstall to its path.  Without it,
# the old cluster is made to look like one.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';
my $oldinstall = $ENV{oldinstall};
my @ora = (connect_to_oraport => 1);

my $old = PostgreSQL::Test::Cluster->new('old', install_path => $oldinstall);
$old->init(extra => [ '-m', 'oracle', '-C', 'normal' ]);
$old->start;
my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;

$old->safe_psql('postgres', 'CREATE DATABASE part');
$old->safe_psql(
	'postgres', q{
CREATE TABLE tz (id NUMBER, t TIMESTAMP WITH TIME ZONE,
  abbr VARCHAR2(10) GENERATED ALWAYS AS (EXTRACT(TIMEZONE_ABBR FROM t)) STORED,
  ok_region VARCHAR2(40) GENERATED ALWAYS AS (EXTRACT(TIMEZONE_REGION FROM t)) STORED,
  CONSTRAINT tz_check CHECK (TO_CHAR(t, 'TZD') <> 'XYZ'),
  CONSTRAINT ok_check CHECK (TO_CHAR(t, 'TZR') <> 'XYZ'));
INSERT INTO tz (id, t) VALUES (1, TIMESTAMP '2026-07-01 12:00:00 UTC');
INSERT INTO tz (id, t) VALUES (2, TIMESTAMP '2026-07-01 12:00:00 Asia/Kathmandu');
INSERT INTO tz (id, t) VALUES (3, TIMESTAMP '2026-07-01 12:00:00 Europe/Berlin');
CREATE INDEX i_tzd ON tz (TO_CHAR(t, 'YYYY tzd'));
CREATE INDEX i_abbr ON tz (id) WHERE EXTRACT(TIMEZONE_ABBR FROM t) = 'GMT';
CREATE INDEX ok_tzr ON tz (TO_CHAR(t, 'YYYY TZR TZH:TZM'));
CREATE INDEX ok_region ON tz (EXTRACT(TIMEZONE_REGION FROM t));
CREATE INDEX ok_timestamp ON tz (TO_CHAR(CAST(t AS TIMESTAMP), 'YYYY'));
}, @ora);
$old->safe_psql(
	'part', q{
CREATE TABLE p (t TIMESTAMP WITH TIME ZONE) PARTITION BY LIST (TO_CHAR(t, 'TZD'));
CREATE TABLE ok_p (t TIMESTAMP WITH TIME ZONE) PARTITION BY LIST (TO_CHAR(t, 'TZR'));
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

command_checks_all([ @pg_upgrade, '--check' ],
	1, [qr/partition key converts/],
	[qr/^$/], '--check refuses partition keys');
my ($list) = glob($new->data_dir . '/pg_upgrade_output.d/*/partitions_number_text.txt');
is(slurp_file($list), "In database: part\n  public.p\n", 'list of partitioned tables');

$old->start;
$old->safe_psql('postgres', 'DROP DATABASE part');
$old->stop;
command_checks_all([@pg_upgrade], 0, [qr/\n    rebuild_number_text\.sql\nwhen executed/],
	[qr/^$/], 'pg_upgrade');

my $invalid_query = q{
SELECT pg_catalog.string_agg(indexrelid::regclass::text, ' ' ORDER BY indexrelid::regclass::text COLLATE "C")
  FROM pg_index WHERE NOT indisvalid
UNION ALL
SELECT pg_catalog.string_agg(conname::text, ' ' ORDER BY conname::text COLLATE "C")
  FROM pg_constraint WHERE NOT convalidated};

$new->start;
is($new->safe_psql('postgres', $invalid_query), "i_abbr i_tzd\ntz_check", 'invalid indexes and constraints');
unlike(slurp_file('rebuild_number_text.sql'), qr/ok_/, 'script has only affected objects');
$new->command_ok(
	[
		'psql', '-X', '-v', 'ON_ERROR_STOP=1',
		'--port' => $new->port, '--dbname' => 'postgres',
		'--file' => 'rebuild_number_text.sql'
	],
	'run the script');
is($new->safe_psql('postgres', $invalid_query), "\n", 'everything is valid');
is($new->safe_psql('postgres', 'SELECT id, abbr FROM tz ORDER BY id', @ora), "1|GMT\n2|+0545\n3|CEST", 'generated column');
is( $new->safe_psql(
		'postgres', q{
SET enable_seqscan = off;
SELECT id FROM tz WHERE TO_CHAR(t, 'YYYY tzd') = '2026 GMT';
SELECT id FROM tz WHERE EXTRACT(TIMEZONE_ABBR FROM t) = 'GMT';}, @ora),
	"1\n1",
	'indexes have the row');
$new->stop;

done_testing();
