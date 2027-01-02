# Copyright (c) 2026-2027, IvorySQL Global Development Team

# An index on NLSSORT has the number of the sort.  If the order of the sort has
# changed since the old version, pg_upgrade keeps the former number, as it keeps the
# files with the former keys, and REINDEX gives the index the present one.  The
# number 99, which stands for 100 now, is there for tests.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';

my $old = PostgreSQL::Test::Cluster->new('old');
$old->init(extra => [ '-m', 'oracle', '-C', 'normal' ]);
$old->start;
$old->safe_psql(
	'postgres', q{
CREATE TABLE words (id int, w varchar2(20));
INSERT INTO words SELECT level, CHR(96 + level) FROM dual CONNECT BY level <= 5;
CREATE UNIQUE INDEX words_u ON words (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
CREATE INDEX words_w ON words (id) WHERE NLSSORT(w, 'NLS_SORT=GENERIC_M') > HEXTORAW('00');
CREATE TABLE parts (id int, w varchar2(20)) PARTITION BY RANGE (id);
CREATE TABLE parts_1 PARTITION OF parts FOR VALUES FROM (1) TO (4);
CREATE TABLE parts_2 PARTITION OF parts FOR VALUES FROM (4) TO (20);
INSERT INTO parts SELECT * FROM words;
CREATE INDEX parts_w ON parts (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
CREATE TABLE later (id int, w varchar2(20));
INSERT INTO later SELECT * FROM words;
CREATE INDEX later_w ON later (NLSSORT(w, 'NLS_SORT=GENERIC_M'));
-- take expressions with the former number from other objects
CREATE STATISTICS former ON (sys._ora_sort_key(w, 99)), id FROM words;
CREATE TABLE former_check (id int, w varchar2(20), CONSTRAINT former CHECK (sys._ora_sort_key(w, 99) > HEXTORAW('00')));
SET allow_system_table_mods = on;
UPDATE pg_index SET indexprs = (SELECT stxexprs FROM pg_statistic_ext WHERE stxname = 'former')
  WHERE indexrelid IN ('words_u'::regclass, 'later_w'::regclass)
    OR indexrelid IN (SELECT relid FROM pg_partition_tree('parts_w'));
UPDATE pg_index SET indpred = (SELECT conbin FROM pg_constraint WHERE conname = 'former') WHERE indexrelid = 'words_w'::regclass;
DROP STATISTICS former;
DROP TABLE former_check;
}, connect_to_oraport => 1);

my $definitions = q{
SELECT string_agg(substring(pg_get_indexdef(indexrelid) FROM '_ora_sort_key\(.*?, (\d+)\)'), ' ' ORDER BY indexrelid::regclass::text) FROM pg_index
  WHERE pg_get_indexdef(indexrelid) LIKE '%_ora_sort_key(%'};
is($old->safe_psql('postgres', $definitions), '99 99 99 99 99 99', 'old cluster: former number');
$old->stop;

my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;
# pg_upgrade writes its scripts to the current directory.
chdir $PostgreSQL::Test::Utils::tmp_check;
command_ok(
	[
		'pg_upgrade', '--no-sync',
		'--old-datadir' => $old->data_dir,
		'--new-datadir' => $new->data_dir,
		'--old-bindir' => $old->config_data('--bindir'),
		'--new-bindir' => $new->config_data('--bindir'),
		'--socketdir' => $new->host,
		'--old-port' => $old->port,
		'--new-port' => $new->port,
		$mode
	],
	'pg_upgrade');
$new->start;
is($new->safe_psql('postgres', $definitions), '99 99 99 99 99 99', 'new cluster: former number');

foreach my $table ('words', 'parts', 'later')
{
	my ($rc, $stdout, $stderr) = $new->psql('postgres', "INSERT INTO $table VALUES (6, 'f')", connect_to_oraport => 1);
	like($stderr, qr/the order of sort 99 has changed/, "$table: no row with the former number");
}
$new->safe_psql('postgres', $_, connect_to_oraport => 1) foreach (
	'REINDEX TABLE words',
	'REINDEX INDEX parts_w',
	'REINDEX TABLE CONCURRENTLY later');
is($new->safe_psql('postgres', $definitions), '100 100 100 100 100 100', 'REINDEX: present number');

foreach my $table ('words', 'parts', 'later')
{
	$new->safe_psql('postgres', "INSERT INTO $table VALUES (6, 'f')", connect_to_oraport => 1);
	is( $new->safe_psql(
			'postgres', qq{
SET enable_seqscan = off;
SELECT string_agg(id::text, ' ') FROM (SELECT id FROM $table
  WHERE NLSSORT(w, 'NLS_SORT=GENERIC_M') > NLSSORT('c', 'NLS_SORT=GENERIC_M') ORDER BY NLSSORT(w, 'NLS_SORT=GENERIC_M'))},
			connect_to_oraport => 1),
		'4 5 6',
		"$table: index finds old and new rows");
}
my ($rc, $stdout, $stderr) = $new->psql('postgres', q{INSERT INTO words VALUES (7, 'f')}, connect_to_oraport => 1);
like($stderr, qr/duplicate key value violates unique constraint "words_u"/, 'words: unique index');

$new->stop;

done_testing();
