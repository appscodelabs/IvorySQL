# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Upgrade a cluster of an older version in Oracle mode.  The other tests have the
# same version on both sides, and can't find what goes wrong if the catalogs
# have changed in between.
#
# This needs an installation of the old version and its source: set oldinstall
# and oldsrc to their paths.

use strict;
use warnings FATAL => 'all';

use File::Path qw(rmtree);
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';
my $oldinstall = $ENV{oldinstall};
my $oldsrc = $ENV{oldsrc};

plan skip_all => 'oldinstall and oldsrc are not set'
  if !defined($oldinstall) || !defined($oldsrc);

# The objects that the old version's own tests use
my $sqldir = "$oldsrc/src/bin/pg_dump/t/oracle";

my $old = PostgreSQL::Test::Cluster->new('old', install_path => $oldinstall);
$old->init(extra => [ '-m', 'oracle', '-C', 'normal' ]);
$old->start;
my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;

sub check_database
{
	my ($node) = @_;
	my ($stdout, $stderr);
	IPC::Run::run(
		[
			'psql', '-X', '-a', '--host' => $node->host,
			'--port' => $node->oraport, '--dbname' => 'src',
			'--file' => "$sqldir/objects_check.sql"
		],
		'>' => \$stdout,
		'2>' => \$stderr)
	  or die "psql failed: $stderr";
	my $output = "$stdout\n$stderr";

	# Names of indexes and ROWIDs contain OIDs
	$output =~ s/_\d+_rowid_idx/_N_rowid_idx/g;
	$output =~ s/\bAAA[\w+\/]{10}(?=[\w+\/]{5}\b)/ROWID-/g;
	return $output;
}

# Name the types that INTEGER and SMALLINT were in older versions.
sub write_out_integers
{
	my ($text) = @_;
	$text =~ s/(?<!\.)\bint(eger)?\b/pg_catalog.int4/gi;
	$text =~ s/(?<!\.)\bsmallint\b/pg_catalog.int2/gi;
	return $text;
}

sub create_objects
{
	my ($node, $file) = @_;
	$node->safe_psql('postgres', 'CREATE DATABASE src');
	$node->command_ok(
		[
			'psql', '-X', '-q', '-v', 'ON_ERROR_STOP=1', '--host' => $node->host,
			'--port' => $node->oraport, '--dbname' => 'src',
			'--file' => $file // "$sqldir/objects.sql"
		],
		'create objects in the ' . $node->name . ' cluster');
}

# Older versions had no time zone in TIMESTAMP WITH TIME ZONE.
sub drop_time_zones
{
	my ($node) = @_;
	my $has_view =
	  $node->safe_psql('src', q{SELECT to_regclass('app.year_bc_view') IS NOT NULL}) eq 't';
	$node->safe_psql('src', 'DROP VIEW app.year_bc_view') if $has_view;
	$node->safe_psql(
		'src', q{
DO $$
DECLARE
  c record;
BEGIN
  FOR c IN SELECT a.attrelid::regclass AS tab, a.attname
    FROM pg_attribute a JOIN pg_class r ON r.oid = a.attrelid
    WHERE a.atttypid = 'sys.oratimestamptz'::regtype AND r.relkind IN ('r', 'p')
      AND r.oid >= 16384 AND NOT a.attisdropped
  LOOP
    EXECUTE format('ALTER TABLE %s ALTER %I TYPE sys.oratimestampltz(6)', c.tab, c.attname);
  END LOOP;
END $$;
});
	$node->safe_psql(
		'src',
		q{CREATE VIEW app.year_bc_view AS SELECT * FROM app.year_bc WHERE d = DATE '-0001-02-29'},
		connect_to_oraport => 1) if $has_view;
}

# These are the first objects after initdb, so their OIDs are the lowest ones
# that a user's object can have.
create_objects($old);
my $has_integer_types = $old->safe_psql('postgres',
	q{SELECT current_setting('ivorysql.integer_types', true) IS NOT NULL}) eq 't';
# INTEGER was int4, and columns keep their type.
my $integer_is_number = $old->safe_psql('postgres',
	q{SELECT pg_typeof(CAST(1 AS INTEGER)) = 'sys.number'::regtype},
	connect_to_oraport => 1) eq 't';
my $relations_query = q{
SELECT c.oid, c.relname FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
  WHERE n.nspname NOT IN ('pg_catalog', 'information_schema', 'sys', 'pg_toast') ORDER BY c.oid};
my $old_relations = $old->safe_psql('src', $relations_query);

# Values that contain the OID of a type of the schema sys.  Older versions took
# these OIDs from the counter, and then pg_upgrade must find the tables.
my $type_oids = q{SELECT string_agg(oid::text, ' ' ORDER BY typname) FROM pg_type
  WHERE typnamespace = 'sys'::regnamespace AND typname IN ('object_ref', 'xmltype')};
my $fixed_oids = $old->safe_psql('template1', $type_oids) eq '500999900 500999902';
my $has_refs = $old->safe_psql('template1', q{SELECT to_regtype('sys.object_ref') IS NOT NULL}) eq 't';
$old->safe_psql('postgres', 'CREATE DATABASE type_oids');
$old->safe_psql('type_oids', 'CREATE TABLE has_array (x sys.xmltype[])');
$old->safe_psql(
	'type_oids', q{
CREATE TYPE ref_person AS OBJECT (id int);
CREATE TABLE has_ref (r REF ref_person);
}, connect_to_oraport => 1) if $has_refs;
my $has_time_zones = $old->safe_psql('template1',
	q{SELECT typlen FROM pg_type WHERE oid = 'sys.oratimestamptz'::regtype}) ne '8';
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

if (!$has_time_zones)
{
	command_checks_all(
		[ @pg_upgrade, '--check' ],
		1,
		[qr/Your installation contains columns of the type TIMESTAMP WITH TIME ZONE/],
		[qr/^$/],
		'--check reports the old format of TIMESTAMP WITH TIME ZONE');
	my ($list) = glob($new->data_dir
		  . '/pg_upgrade_output.d/*/tables_using_oratimestamptz.txt');
	my $tables = defined $list ? slurp_file($list) : '';
	like($tables, qr/^  app\.year_bc\.z$/m, 'column of this type');
	unlike($tables, qr/^  sys\./m, 'no tables of the extension');
	rmtree($new->data_dir . '/pg_upgrade_output.d');

	$old->start;
	drop_time_zones($old);
	$old_relations = $old->safe_psql('src', $relations_query);
	$old->stop;
}

if (!$fixed_oids)
{
	command_checks_all(
		[ @pg_upgrade, '--check' ],
		1,
		[qr/Your installation contains references \(REF\), or arrays/],
		[qr/^$/],
		'--check reports types whose OIDs have changed');
	my ($list) = glob($new->data_dir
		  . '/pg_upgrade_output.d/*/tables_using_old_type_oids.txt');
	my $tables = defined $list ? slurp_file($list) : '';
	like($tables, qr/^  public\.has_array\.x$/m, 'table with an array');
	like($tables, qr/^  public\.has_ref\.r$/m, 'table with references') if $has_refs;

	$old->start;
	$old->safe_psql('postgres', 'DROP DATABASE type_oids');
	$old->stop;
}
command_ok([ @pg_upgrade, '--check' ], '--check');
command_ok([@pg_upgrade], 'pg_upgrade');

$new->start;
is($new->safe_psql('src', $relations_query),
	$old_relations, 'OIDs and names of relations are the same');
my $contents = check_database($new);
$new->command_ok(
	[
		'pg_dumpall', '--no-sync', '--port' => $new->oraport,
		'--file' => $PostgreSQL::Test::Utils::tmp_check . '/new.sql'
	],
	'dump of the new cluster');
$new->stop;

# Versions can show something in different ways, so compare the result with the
# same objects made by the new version.
my $fresh = PostgreSQL::Test::Cluster->new('fresh');
$fresh->init;
$fresh->start;
{
	# Stored expressions keep the arithmetic that they were made with.  If the old
	# version only had that of PostgreSQL for integers, make these in the same way.
	local $ENV{PGOPTIONS} = ($ENV{PGOPTIONS} // '')
	  . ($has_integer_types ? '' : ' -c ivorysql.integer_types=postgres');
	my $file = "$sqldir/objects.sql";
	if (!$integer_is_number)
	{
		my $objects = write_out_integers(slurp_file($file));
		$file = $PostgreSQL::Test::Utils::tmp_check . '/objects.sql';
		append_to_file($file, $objects);
	}
	create_objects($fresh, $file);
	drop_time_zones($fresh) if !$has_time_zones;
}
my $fresh_contents = check_database($fresh);
if (!$integer_is_number)
{
	# The sources of routines have them, and so other widths of the columns.
	foreach ($contents, $fresh_contents)
	{
		$_ = write_out_integers($_);
		s/ +(?=\+?$)//mg;
		s/ {2,}/ /g;
		s/-{3,}/---/g;
	}
}
is($contents, $fresh_contents,
	'the objects are as if the new version had made them');
$fresh->stop;

done_testing();
