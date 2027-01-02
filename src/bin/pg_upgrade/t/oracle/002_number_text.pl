# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Strings made of numbers have changed from 0.5 to .5 in Oracle mode.  Check
# that pg_upgrade finds what depends on them, and that its script repairs it.
#
# To test this with an old installation that still writes 0.5, set oldinstall to
# its path.  Without it, the old cluster is made to look like one.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';
my $oldinstall = $ENV{oldinstall};

my $old =
  PostgreSQL::Test::Cluster->new('old', install_path => $oldinstall);
$old->init(
	defined($oldinstall) ? (extra => [ '-m', 'oracle', '-C', 'normal' ]) : ());
$old->start;
my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;

# An old version writes 0.5 in both modes, the current one in PostgreSQL mode.
my @ora = defined($oldinstall) ? (connect_to_oraport => 1) : ();
my $string = defined($oldinstall) ? '.5' : '0.5';

$old->safe_psql('postgres', $_)
  foreach ('CREATE DATABASE "num ""text"', 'CREATE DATABASE part',
	'CREATE DATABASE unaffected');

$old->safe_psql(
	'num "text', q{
CREATE FUNCTION plain(n sys.number) RETURNS pg_catalog.text
  LANGUAGE plpgsql IMMUTABLE AS 'BEGIN RETURN n::pg_catalog.text; END';
});
$old->safe_psql(
	'num "text', q{
CREATE DOMAIN half AS sys.number CONSTRAINT half_check CHECK (value::text <> '7.77');
CREATE TABLE "Num t" (id int, n sys.number, v text, h half, b pg_catalog.float8,
  "G" text GENERATED ALWAYS AS ((n::text)) STORED,
  other int GENERATED ALWAYS AS (id + 1) STORED,
  CONSTRAINT text_check CHECK (n::text <> '7.77'),
  CONSTRAINT other_check CHECK (id > 0 AND id::text <> '{COERCEVIAIO :arg {VAR :vartype 1700} :resulttype 25}'));
INSERT INTO "Num t" (id, n, v, h, b)
  SELECT g, g - 0.5, 'X' || g, g - 0.5, g - 0.5 FROM generate_series(1, 1000) g;
CREATE INDEX i_cast ON "Num t" ((n::text));
CREATE INDEX i_partial ON "Num t" (id) WHERE substr(n::text, 1, 3) = '0.5';
CREATE INDEX i_nested ON "Num t" (lower(CASE WHEN id > 0 THEN v || (b::text) END));
CREATE INDEX i_domain ON "Num t" ((h::text));
CREATE INDEX i_function ON "Num t" (plain(n));
CREATE INDEX "Ok int" ON "Num t" ((id::text));
CREATE INDEX ok_lower ON "Num t" (lower(v));
CREATE INDEX ok_number ON "Num t" ((n + 1));
CREATE INDEX ok_generated ON "Num t" ("G");
CREATE STATISTICS stat ON (n::text), (id + 1) FROM "Num t";
CREATE MATERIALIZED VIEW mat AS SELECT n::text AS t FROM "Num t";
CREATE TABLE parted (id int, n sys.number) PARTITION BY RANGE (plain(n));
}, @ora);
$old->safe_psql(
	'part', q{
CREATE TABLE p (n sys.number) PARTITION BY LIST ((n::text));
CREATE TABLE p_half PARTITION OF p FOR VALUES IN ('0.5');
CREATE TABLE ok (n int) PARTITION BY LIST ((n::text));
INSERT INTO p VALUES (0.5);
}, @ora);
$old->safe_psql('unaffected', 'CREATE TABLE t (id int, n sys.number)', @ora);

if (defined($oldinstall))
{
	$old->safe_psql(
		'num "text', q{
CREATE TABLE o (id int, n number, i interval day to second);
INSERT INTO o SELECT level, level - 0.5, NUMTODSINTERVAL(level, 'HOUR') FROM dual CONNECT BY level <= 100;
CREATE INDEX o_to_char ON o (TO_CHAR(n));
CREATE INDEX o_interval ON o (TO_CHAR(i));
CREATE INDEX o_ok_date ON o (TO_CHAR(DATE '2026-01-01' + id, 'DD.MM.YYYY'));
CREATE TABLE c (c char(5), i interval day to second, y interval year to month, n int);
CREATE INDEX c_char ON c (c);
CREATE INDEX c_interval ON c (n, i);
CREATE INDEX c_brin ON c USING brin (i);
CREATE INDEX c_brin_year ON c USING brin (y);
CREATE INDEX c_ok_hash ON c USING hash (i);
CREATE INDEX c_ok_int ON c (n);
}, connect_to_oraport => 1);
}
else
{
	# an old version doesn't have this function
	$old->safe_psql($_, q{
SET allow_system_table_mods = on;
UPDATE pg_proc SET proname = 'hidden' WHERE proname = 'ora_number_to_text'})
	  foreach ('template1');
}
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
	[ @pg_upgrade, '--check' ],
	0,
	[qr/you will be given a script/],
	[qr/^$/],
	'--check reports the other objects');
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

# Does an index scan find the same rows as a sequential scan?
sub compare_scans
{
	my ($table, $expression, $value, $index) = @_;
	my $query = "SELECT count(*) FROM $table WHERE $expression = '$value'";
	my $plan = $new->safe_psql('num "text',
		"SET enable_seqscan = off; SET enable_bitmapscan = off; EXPLAIN $query", @ora);
	like($plan, qr/Index.* using $index /, "$index is used");
	is( $new->safe_psql('num "text',
			"SET enable_seqscan = off; SET enable_bitmapscan = off; $query", @ora),
		"1", "$index has the row");
}

# The order of intervals has changed as well, which matters for all indexes that
# have one.
if (defined($oldinstall))
{
	my @reindex = slurp_file('reindex_char.sql') =~ /^REINDEX INDEX (.*);$/mg;
	is( "@reindex",
		'"public"."c_brin" "public"."c_brin_year" "public"."c_char" "public"."c_interval"',
		'script for indexes on character and interval columns');
}

$new->start;
is( $new->safe_psql('num "text', $invalid_query),
	(defined($oldinstall) ? 'i_cast i_domain i_function i_nested i_partial o_interval o_to_char'
		: 'i_cast i_domain i_function i_nested i_partial')
	. "\nhalf_check text_check",
	'invalid indexes and constraints');

my $script = slurp_file('rebuild_number_text.sql');
unlike($script, qr/ok_|Ok int|other|unaffected/, 'script has only affected objects');
like($script, qr/^-- REFRESH MATERIALIZED VIEW "public"."mat";$/m, 'materialized view');
like($script, qr/^-- TABLE "public"."parted";$/m, 'partition key with a function');

$new->command_ok(
	[
		'psql', '-X', '-v', 'ON_ERROR_STOP=1',
		'--port' => $new->port, '--dbname' => 'postgres',
		'--file' => 'rebuild_number_text.sql'
	],
	'run the script');
is($new->safe_psql('num "text', $invalid_query), "\n", 'everything is valid');
is( $new->safe_psql('num "text', 'SELECT "G" FROM "Num t" WHERE id = 1'),
	$string, 'generated column');
compare_scans('"Num t"', '"G"', $string, 'ok_generated');
compare_scans('"Num t"', 'n::text', $string, 'i_cast');
compare_scans('"Num t"', 'h::text', $string, 'i_domain');
if (defined($oldinstall))
{
	compare_scans('o', 'TO_CHAR(n)', '.5', 'o_to_char');
	compare_scans('o', 'TO_CHAR(i)', '+00 05:00:00.000000', 'o_interval');
}
$new->stop;

done_testing();
