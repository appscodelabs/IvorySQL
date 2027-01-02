# Copyright (c) 2026-2027, IvorySQL Global Development Team

# In Oracle mode, initdb allows as many prepared transactions as connections,
# for distributed transactions.  In PostgreSQL mode it allows none.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Utils;
use Test::More;

my $tempdir = PostgreSQL::Test::Utils::tempdir;

sub settings
{
	my ($name, @options) = @_;
	command_ok(
		[ 'initdb', '--no-sync', '--auth' => 'trust', @options, '--pgdata' => "$tempdir/$name" ],
		"initdb: $name");
	my $conf = slurp_file("$tempdir/$name/postgresql.conf");
	my ($connections) = $conf =~ /^max_connections = (\d+)\s/m;
	my ($prepared) = $conf =~ /^(#?max_prepared_transactions = \d+)\s/m;
	return ($connections, $prepared);
}

my ($connections, $prepared) = settings('oracle', '-m' => 'oracle');
cmp_ok($connections, '>', 0, 'Oracle mode: there is a number of connections');
is($prepared, "max_prepared_transactions = $connections", 'Oracle mode: as many prepared transactions');

($connections, $prepared) = settings('oracle_set', '-m' => 'oracle', '--set' => 'max_prepared_transactions=0');
is($prepared, 'max_prepared_transactions = 0', 'Oracle mode: another value with --set');

($connections, $prepared) = settings('pg', '-m' => 'pg');
is($prepared, '#max_prepared_transactions = 0', 'PostgreSQL mode: the default');

done_testing();
