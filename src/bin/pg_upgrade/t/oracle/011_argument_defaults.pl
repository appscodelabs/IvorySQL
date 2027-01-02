# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Procedures in which OUT arguments follow an argument with a default.  Servers
# of older versions print these defaults for other arguments, so pg_dump must put
# them on the right ones, also for pg_upgrade.
#
# The old cluster can be one of an older version: set oldinstall to the path of
# its installation.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $mode = $ENV{PG_TEST_PG_UPGRADE_MODE} || '--copy';
my $tempdir = PostgreSQL::Test::Utils::tempdir;

my $old = PostgreSQL::Test::Cluster->new('old',
	defined $ENV{oldinstall} ? (install_path => $ENV{oldinstall}) : ());
$old->init(extra => [ '-m', 'oracle', '-C', 'normal' ]);
$old->start;
$old->safe_psql('postgres', 'CREATE DATABASE src');
$old->safe_psql(
	'src', q{
CREATE PROCEDURE one (a IN NUMBER, d VARCHAR2 DEFAULT 'x, y) DEFAULT (1', e OUT NUMBER) IS BEGIN e := a * 100 + LENGTH(d); END;
/
CREATE PROCEDURE io (a IN NUMBER, b OUT VARCHAR2, c IN OUT NUMBER, d NUMBER DEFAULT 5, e OUT NUMBER) IS BEGIN e := a * 10 + d; END;
/
CREATE PROCEDURE two (a IN NUMBER, c NUMBER DEFAULT 1, d NUMBER DEFAULT 2, e OUT NUMBER) IS BEGIN e := a * 100 + c * 10 + d; END;
/
CREATE PROCEDURE many ("a, b" NUMBER DEFAULT 1, e OUT NUMBER, o1 OUT NUMBER, o2 OUT NUMBER, f NUMBER DEFAULT 7) IS BEGIN e := "a, b" * 10 + f; END;
/
CREATE FUNCTION func (a IN NUMBER, d NUMBER DEFAULT 5, e OUT NUMBER, f NUMBER DEFAULT 7) RETURN NUMBER IS BEGIN e := 0; RETURN a * 100 + d * 10 + f; END;
/
CREATE PROCEDURE simple (a IN NUMBER, d NUMBER DEFAULT 5) IS BEGIN NULL; END;
/
CREATE PROCEDURE later (d NUMBER DEFAULT 5, a IN NUMBER) IS BEGIN NULL; END;
/
CREATE PROCEDURE early (o OUT NUMBER, a IN NUMBER, d NUMBER DEFAULT 5) IS BEGIN o := a * 10 + d; END;
/
CREATE PACKAGE pack IS
  PROCEDURE p (a IN NUMBER, d NUMBER DEFAULT 5, e OUT NUMBER, f NUMBER DEFAULT 7, g OUT NUMBER);
END;
/
CREATE PACKAGE BODY pack IS
  PROCEDURE p (a IN NUMBER, d NUMBER DEFAULT 5, e OUT NUMBER, f NUMBER DEFAULT 7, g OUT NUMBER) IS BEGIN e := a * 10 + d; g := f; END;
END;
/
GRANT EXECUTE ON PROCEDURE two TO pg_monitor;
COMMENT ON PROCEDURE two IS 'a comment';
}, connect_to_oraport => 1);
$old->safe_psql('src',
	q{CREATE FUNCTION sqlfunc (a int, b int DEFAULT 2, OUT c int, INOUT d int DEFAULT 4) LANGUAGE sql AS 'SELECT a + b, d'});

my $expected = q{early(OUT o number, IN a number, IN d number DEFAULT 5)
func(a number, d number DEFAULT 5, OUT e number, f number DEFAULT 7)
io(IN a number, OUT b varchar2, INOUT c number, IN d number DEFAULT 5, OUT e number)
later(IN d number DEFAULT 5, IN a number)
many(IN "a, b" number DEFAULT 1, OUT e number, OUT o1 number, OUT o2 number, IN f number DEFAULT 7)
one(IN a number, IN d varchar2 DEFAULT 'x, y) DEFAULT (1'::varchar2, OUT e number)
simple(IN a number, IN d number DEFAULT 5)
sqlfunc(a pg_catalog.int4, b pg_catalog.int4 DEFAULT 2, OUT c pg_catalog.int4, INOUT d pg_catalog.int4 DEFAULT 4)
two(IN a number, IN c number DEFAULT 1, IN d number DEFAULT 2, OUT e number)};

# The definitions and the results of calls
sub check_routines
{
	my ($node, $db, $name) = @_;
	my $definitions = $node->safe_psql($db,
		q{SELECT proname || '(' || pg_get_function_arguments(oid) || ')' FROM pg_proc WHERE pronamespace = 'public'::regnamespace ORDER BY proname COLLATE "C"},
		connect_to_oraport => 1);
	is($definitions, $expected, "$name: definitions");
	my ($rc, $stdout, $stderr) = $node->psql(
		$db, q{
DECLARE n NUMBER; m NUMBER; c NUMBER := 1; b VARCHAR2(10);
BEGIN
  one(1, e => n); RAISE NOTICE 'one %', n;
  io(1, b, c, e => n); RAISE NOTICE 'io %', n;
  two(5, d => 9, e => n); RAISE NOTICE 'two %', n;
  two(5, e => n); RAISE NOTICE 'two %', n;
  many(e => n, o1 => m, o2 => m); RAISE NOTICE 'many %', n;
  n := func(1, e => m); RAISE NOTICE 'func %', n;
  early(n, 1); RAISE NOTICE 'early %', n;
  pack.p(1, e => n, g => m); RAISE NOTICE 'pack % %', n, m;
END;
/
}, connect_to_oraport => 1);
	my $results = join(' ', $stderr =~ /NOTICE:  (.*)$/mg);
	is($results, 'one 116 io 15 two 519 two 512 many 17 func 157 early 15 pack 15 7', "$name: calls") || diag($stderr);
}

check_routines($old, 'src', 'old cluster') if !defined $ENV{oldinstall};

my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;
my $other = PostgreSQL::Test::Cluster->new('other');
$other->init;
$other->start;

# Dumps of the old server by this pg_dump, through both ports
foreach my $port ($old->oraport, $old->port)
{
	foreach my $format ('plain', 'custom')
	{
		my $name = 'copy_' . ($port == $old->port ? 'pg' : 'ora') . "_$format";
		command_ok([ 'pg_dump', '--no-sync', '--format' => $format, '--host' => $old->host, '--port' => $port, '--file' => "$tempdir/$name", 'src' ],
			"$name: dump");
		$other->safe_psql('postgres', "CREATE DATABASE $name");
		my @to = ('--host' => $other->host, '--port' => $other->oraport, '--dbname' => $name);
		$other->command_ok(
			$format eq 'plain'
			? [ 'psql', '--no-psqlrc', '--quiet', '--set' => 'ON_ERROR_STOP=1', '--output' => "$tempdir/out", @to, '--file' => "$tempdir/$name" ]
			: [ 'pg_restore', '--exit-on-error', @to, "$tempdir/$name" ],
			"$name: restore");
		check_routines($other, $name, $name);
	}
}

# pg_dump rather stops than writes something wrong, if it can't get a default.
# That can only be the case with an older server.
$old->safe_psql(
	'src', q{
CREATE PROCEDURE hidden (a NUMBER DEFAULT 1, o1 OUT NUMBER, b NUMBER DEFAULT 2, o2 OUT NUMBER, o3 OUT NUMBER, o4 OUT NUMBER) IS BEGIN o1 := b; END;
/
CREATE PROCEDURE hidden2 (a NUMBER DEFAULT 1, o1 OUT NUMBER, b NUMBER DEFAULT 2, o2 OUT NUMBER, o3 OUT NUMBER, o4 OUT NUMBER) IS BEGIN o1 := b; END;
/
}, connect_to_oraport => 1);
if (defined $ENV{oldinstall}
	&& $old->safe_psql('src', q{SELECT pg_get_function_arguments(oid) FROM pg_proc WHERE proname = 'hidden'}) !~ /b number DEFAULT 2/)
{
	command_fails_like(
		[ 'pg_dump', '--no-sync', '--host' => $old->host, '--port' => $old->oraport, '--file' => "$tempdir/hidden", 'src' ],
		qr/could not get the defaults of some arguments from this server:\n  argument 3 of public\.hidden\(.*\n  argument 3 of public\.hidden2\(.*\n.*Nothing was dumped.*\n.*hint: Drop these procedures/,
		'defaults that the old server does not show');
	is(-s "$tempdir/hidden" // 0, 0, 'nothing is written');
}
else
{
	command_like(
		[ 'pg_dump', '--no-sync', '--host' => $old->host, '--port' => $old->oraport, 'src' ],
		qr/PROCEDURE public\.hidden\(IN a number DEFAULT 1, OUT o1 number, IN b number DEFAULT 2, OUT o2/,
		'a default between many OUT arguments');
}
$old->safe_psql('src', 'DROP PROCEDURE hidden; DROP PROCEDURE hidden2', connect_to_oraport => 1);
$old->stop;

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
check_routines($new, 'src', 'upgraded cluster');
is( $new->safe_psql('src', q{SELECT proacl::text ~ 'pg_monitor=X/' AND obj_description(oid) = 'a comment' FROM pg_proc WHERE proname = 'two'}),
	't',
	'privileges and comment');
$new->stop;
$other->stop;

done_testing();
