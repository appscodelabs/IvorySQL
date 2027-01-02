# Copyright (c) 2026, IvorySQL Global Development Team

# An index, a stored generated column and a partition key need functions of
# packages that are declared as DETERMINISTIC.  pg_dump warns of those that are
# not, because they can't be restored, but still writes the dump.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $tempdir = PostgreSQL::Test::Utils::tempdir;

my $node = PostgreSQL::Test::Cluster->new('package_functions');
$node->init;
$node->start;

sub ora
{
	my ($dbname, $sql) = @_;
	my $file = "$tempdir/input.sql";
	open my $fh, '>', $file or die "could not open $file: $!";
	print $fh $sql;
	close $fh;
	my ($stdout, $stderr) = run_command(
		[
			'psql', '-X', '-A', '-t', '-q', '-v', 'ON_ERROR_STOP=1',
			'--port' => $node->oraport, '--dbname' => $dbname,
			'--file' => $file
		]);
	is($stderr, '', 'no error');
	return $stdout;
}

sub dump_warnings
{
	my @options = @_;
	my ($stdout, $stderr) = run_command(
		[
			'pg_dump', '--port' => $node->oraport,
			'--file' => "$tempdir/dump.sql", @options, 'postgres'
		]);
	return $stderr;
}

# The clause in this declaration can be taken away later.  The names in comments
# and strings, and the clause there, don't count.
sub package_sql
{
	my $clause = shift;
	return qq{
CREATE OR REPLACE PACKAGE pk IS
  -- FUNCTION f(n number) RETURN number;
  /* FUNCTION g(n number) RETURN number DETERMINISTIC; */
  c varchar2(100) := 'FUNCTION f(n number) RETURN number;';
  FUNCTION f(n number) RETURN number DETERMINISTIC;
  FUNCTION g(n number DEFAULT LENGTH('; DETERMINISTIC')) RETURN number $clause;
  FUNCTION "Mixed Name"(n number) RETURN number $clause;
  FUNCTION unused(n number) RETURN number;
END;
/
CREATE OR REPLACE PACKAGE BODY pk IS
  FUNCTION f(n number) RETURN number DETERMINISTIC IS BEGIN RETURN n; END;
  FUNCTION g(n number DEFAULT LENGTH('; DETERMINISTIC')) RETURN number DETERMINISTIC IS BEGIN RETURN n; END;
  FUNCTION "Mixed Name"(n number) RETURN number DETERMINISTIC IS BEGIN RETURN n; END;
  FUNCTION unused(n number) RETURN number IS BEGIN RETURN n; END;
END;
/
};
}

ora('postgres', package_sql('DETERMINISTIC') . q{
CREATE TABLE good (a number, b number GENERATED ALWAYS AS (pk.f(a)) STORED);
CREATE INDEX good_i ON good (pk.f(a)) WHERE pk.f(a) > 1;
CREATE TABLE indexed (a number, c number DEFAULT pk.unused(1));
CREATE INDEX indexed_g ON indexed (pk.g(a));
CREATE INDEX indexed_part ON indexed (a) WHERE pk."Mixed Name"(a) > pk.g(a);
CREATE TABLE stored (a number, b number GENERATED ALWAYS AS (pk.f(a) + pk.g(a)) STORED);
CREATE TABLE parted (a number) PARTITION BY RANGE ((pk.g(a)));
CREATE TABLE parted_1 PARTITION OF parted FOR VALUES FROM (0) TO (10);
INSERT INTO indexed (a) VALUES (1);
INSERT INTO stored (a) VALUES (1);
INSERT INTO parted (a) VALUES (1);
});

is(dump_warnings(), '', 'no warning if all of them are declared');
$node->safe_psql('postgres', 'CREATE DATABASE restored');
ora('restored', slurp_file("$tempdir/dump.sql"));
is(ora('restored', 'SELECT b FROM stored;'), '2', 'the dump can be restored');

ora('postgres', package_sql(''));
my $warnings = dump_warnings();
my @found = $warnings =~ /warning: (.*), which is not declared as DETERMINISTIC/g;
is_deeply(
	[ sort @found ],
	[
		'generated column "b" of table "public.stored" uses function "g" of package "public.pk"',
		'index "indexed_g" of table "public.indexed" uses function "g" of package "public.pk"',
		'index "indexed_part" of table "public.indexed" uses function "Mixed Name" of package "public.pk"',
		'index "indexed_part" of table "public.indexed" uses function "g" of package "public.pk"',
		'partition key of table "public.parted" uses function "g" of package "public.pk"',
	],
	'each object is named');
like($warnings, qr/hint: Add DETERMINISTIC/, 'hint');
like(slurp_file("$tempdir/dump.sql"), qr/CREATE INDEX indexed_g /, 'the dump is complete');

# only for the objects in the dump
@found = dump_warnings('--table' => 'stored') =~ /(\w+) column "b"/g;
is(scalar(@found), 1, 'warning for one table');
unlike(dump_warnings('--table' => 'stored'), qr/index|partition key/,
	'no warning for other tables');
is(dump_warnings('--data-only'), '', 'no warning for data');

$node->stop;
done_testing();
