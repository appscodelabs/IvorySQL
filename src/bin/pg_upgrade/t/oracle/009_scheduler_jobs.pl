# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Upgrade a cluster with jobs, programs and schedules of DBMS_SCHEDULER: all of
# them and the log of their runs must arrive, and no job may run while
# pg_upgrade works, although the scheduler is on in both clusters.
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
my $new = PostgreSQL::Test::Cluster->new('new');
$new->init;

# Versions write a TIMESTAMP WITH TIME ZONE in different ways, so compare the
# moments.
sub contents
{
	my ($node) = @_;
	my $moment = sub { "extract(epoch FROM $_[0]::timestamptz)" };
	return $node->safe_psql(
		'src', qq{
SELECT 'program', to_jsonb(p) FROM sys.scheduler_programs p ORDER BY program_owner, program_name;
SELECT 'argument', to_jsonb(a) FROM sys.scheduler_program_args a ORDER BY program_name, argument_position;
SELECT 'schedule', to_jsonb(s) - '{start_date,end_date}'::text[], @{[$moment->('start_date')]}, @{[$moment->('end_date')]}
  FROM sys.scheduler_schedules s ORDER BY schedule_owner, schedule_name;
SELECT 'job', to_jsonb(j) - '{start_date,end_date,next_run_date,last_start_date,last_end_date}'::text[],
  @{[$moment->('start_date')]}, @{[$moment->('end_date')]}, @{[$moment->('next_run_date')]},
  @{[$moment->('last_start_date')]}, @{[$moment->('last_end_date')]}
  FROM sys.scheduler_jobs j WHERE job_name <> 'ORPHAN' ORDER BY job_name;
SELECT 'value', to_jsonb(a) FROM sys.scheduler_job_args a ORDER BY job_name, argument_position;
SELECT 'run', log_id, job_owner, job_name, job_id, status, error_no, error_message, run_duration,
  @{[$moment->('log_date')]}, @{[$moment->('req_start_date')]}, @{[$moment->('actual_start_date')]}
  FROM sys.scheduler_job_run_details r ORDER BY log_id;
});
}

$old->safe_psql('postgres', 'CREATE ROLE regress_ann LOGIN; CREATE ROLE regress_gone; CREATE DATABASE src');
$old->safe_psql(
	'src', q{
CREATE PROCEDURE greet(p_name varchar2) IS BEGIN NULL; END;
/
SET SESSION AUTHORIZATION regress_ann;
SET client_min_messages = error;
BEGIN
  DBMS_SCHEDULER.CREATE_PROGRAM('greeting', 'STORED_PROCEDURE', 'public.greet', 1, FALSE, 'a program');
  DBMS_SCHEDULER.DEFINE_PROGRAM_ARGUMENT('greeting', 1, 'P_NAME', 'VARCHAR2', 'world');
  DBMS_SCHEDULER.ENABLE('greeting');
  DBMS_SCHEDULER.CREATE_SCHEDULE('nightly', TIMESTAMP '2090-10-25 02:30:00 +02:00', 'FREQ=DAILY; BYHOUR=2',
    TIMESTAMP '2091-10-25 02:30:00 +02:00', 'every night');
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'greet_job', program_name => 'greeting', schedule_name => 'nightly');
  DBMS_SCHEDULER.SET_JOB_ARGUMENT_VALUE('greet_job', 1, 'Ann');
  DBMS_SCHEDULER.ENABLE('greet_job');
  DBMS_SCHEDULER.RUN_JOB('greet_job');
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'disabled', job_type => 'PLSQL_BLOCK', job_action => 'BEGIN NULL; END;');
  -- this one is due all the time
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'busy', job_type => 'PLSQL_BLOCK', job_action => 'BEGIN NULL; END;',
    start_date => TIMESTAMP '2026-01-01 00:00:00 +00:00', repeat_interval => 'FREQ=SECONDLY', enabled => TRUE);
END;
/
SET SESSION AUTHORIZATION regress_gone;
BEGIN
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'orphan', job_type => 'PLSQL_BLOCK', job_action => 'BEGIN NULL; END;');
END;
/
}, connect_to_oraport => 1);
# Older versions let a user with jobs be dropped.  Nobody can have these.
my ($rc, $stdout, $stderr) = $old->psql('postgres', 'DROP ROLE regress_gone');
my $orphans = $rc == 0 ? 0 : 1;
my $contents = contents($old);
like($contents, qr/"BUSY".*"GREET_JOB".*\nrun\|/s, 'there are jobs in the old cluster');
$old->stop;

foreach my $node ($old, $new)
{
	$node->append_conf(
		'postgresql.conf', q{
ivorysql.scheduler = on
ivorysql.scheduler_databases = 'src'
ivorysql.scheduler_poll_interval = 1
log_min_messages = log
});
}

# pg_upgrade writes its scripts to the current directory.
chdir $PostgreSQL::Test::Utils::tmp_check;
command_like(
	[
		'pg_upgrade', '--no-sync', '--retain',
		'--old-datadir' => $old->data_dir,
		'--new-datadir' => $new->data_dir,
		'--old-bindir' => $old->config_data('--bindir'),
		'--new-bindir' => $new->config_data('--bindir'),
		'--socketdir' => $new->host,
		'--old-port' => $old->port,
		'--new-port' => $new->port,
		$mode
	],
	$orphans
	? qr/Checking for jobs whose owner was dropped\s+ok/
	: qr/jobs_without_owner\.txt/,
	'pg_upgrade, with a warning if there are jobs without an owner');
my $logs = '';
$logs .= slurp_file($_) foreach glob($new->data_dir . '/pg_upgrade_output.d/*/log/pg_upgrade_server.log');
like($logs, qr/database system is ready/, 'there is a log of the servers');
unlike($logs, qr/scheduler launcher started/, 'the scheduler does not start while pg_upgrade works');

# The server settings are as they were, but look at the contents first.
$new->append_conf('postgresql.conf', 'ivorysql.scheduler = off');
$new->start;
is(contents($new), $contents, 'jobs, programs, schedules and the log are the same');
is($new->safe_psql('src', q{SELECT count(*) FROM sys.scheduler_jobs WHERE job_name = 'ORPHAN'}),
	$orphans, 'jobs without an owner are left out');
is( $new->safe_psql(
		'src', q{
SELECT nextval('sys.scheduler_job_id_seq') > (SELECT max(job_id) FROM sys.scheduler_jobs),
  nextval('sys.scheduler_log_id_seq') > (SELECT max(log_id) FROM sys.scheduler_job_run_details)}),
	't|t',
	'new numbers are higher than the old ones');
$new->stop;
$new->append_conf('postgresql.conf', 'ivorysql.scheduler = on');
$new->start;
ok( $new->poll_query_until(
		'src', q{SELECT run_count > 0 AND failure_count = 0 FROM sys.scheduler_jobs WHERE job_name = 'BUSY'}),
	'the jobs run after the upgrade');
$new->stop;

done_testing();
