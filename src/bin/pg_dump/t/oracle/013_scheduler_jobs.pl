# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Jobs, programs and schedules of DBMS_SCHEDULER, and the log of its runs, in
# dumps of an Oracle-mode cluster.  A job runs with the rights of its owner, so
# a restore must neither change the owner nor let a user make a job of another
# one.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 1);
$node->start;
my $dir = PostgreSQL::Test::Utils::tempdir;
my ($port, $host) = ($node->oraport, $node->host);
my @conn = ('--host' => $host, '--port' => $port);

# What all databases are compared with.  The numbers of jobs are not the same
# if they are taken, and a restored run has no process anymore.
my $contents = q{
SELECT 'program', to_jsonb(p) FROM sys.scheduler_programs p ORDER BY program_owner, program_name;
SELECT 'argument', to_jsonb(a) FROM sys.scheduler_program_args a ORDER BY program_owner, program_name, argument_position;
SELECT 'schedule', to_jsonb(s) FROM sys.scheduler_schedules s ORDER BY schedule_owner, schedule_name;
SELECT 'job', to_jsonb(j) FROM sys.scheduler_jobs j ORDER BY job_owner, job_name;
SELECT 'value', to_jsonb(a) FROM sys.scheduler_job_args a ORDER BY job_owner, job_name, argument_position;
SELECT 'run', to_jsonb(r) - 'worker_backend_start' FROM sys.scheduler_job_run_details r ORDER BY log_id;
};
my $jobs = q{SELECT string_agg(pg_get_userbyid(job_owner) || '.' || job_name || ' ' || enabled || ' ' || state, ', ' ORDER BY job_owner, job_name) FROM sys.scheduler_jobs};
my $runs = 'SELECT count(*) FROM sys.scheduler_job_run_details';

sub new_database
{
	my ($name, $owner) = @_;
	$node->safe_psql('postgres', "CREATE DATABASE $name" . (defined $owner ? " OWNER $owner" : ''));
}

# Run a program that may fail, and return its exit code and messages.
sub run_it
{
	my (@cmd) = @_;
	my ($out, $err) = run_command(\@cmd);
	return ($? >> 8, $err);
}

$node->safe_psql('postgres',
	'CREATE ROLE regress_ann LOGIN; CREATE ROLE regress_bob LOGIN; CREATE ROLE regress_gone LOGIN;');
new_database('src', 'regress_ann');
$node->safe_psql(
	'src', q{
CREATE PROCEDURE greet(p_name varchar2) IS BEGIN NULL; END;
/
SET SESSION AUTHORIZATION regress_ann;
SET client_min_messages = error;
BEGIN
  DBMS_SCHEDULER.CREATE_PROGRAM('greeting', 'STORED_PROCEDURE', 'public.greet', 1, FALSE, 'It''s a "test" \ text');
  DBMS_SCHEDULER.DEFINE_PROGRAM_ARGUMENT('greeting', 1, 'P_NAME', 'VARCHAR2', 'world');
  DBMS_SCHEDULER.ENABLE('greeting');
  DBMS_SCHEDULER.CREATE_SCHEDULE('nightly', TIMESTAMP '2026-10-25 02:30:00 Europe/Berlin', 'FREQ=DAILY; BYHOUR=2', NULL, 'every night');
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'greet_job', program_name => 'greeting', schedule_name => 'nightly');
  DBMS_SCHEDULER.SET_JOB_ARGUMENT_VALUE('greet_job', 1, 'Ann');
  DBMS_SCHEDULER.ENABLE('greet_job');
  DBMS_SCHEDULER.CREATE_JOB(job_name => '"Mixed Case"', job_type => 'PLSQL_BLOCK', job_action => 'BEGIN NULL; END;',
    start_date => TIMESTAMP '2090-01-01 00:00:00 +05:30', repeat_interval => 'FREQ=YEARLY', enabled => FALSE);
END;
/
SET SESSION AUTHORIZATION regress_bob;
BEGIN
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'bobs', job_type => 'PLSQL_BLOCK', job_action => 'BEGIN NULL; END;',
    start_date => TIMESTAMP '2090-01-01 00:00:00 +00:00', repeat_interval => 'FREQ=DAILY', enabled => TRUE);
  DBMS_SCHEDULER.RUN_JOB('bobs');
END;
/
}, connect_to_oraport => 1);
# many runs, and one that never ended
$node->safe_psql(
	'src', q{
INSERT INTO sys.scheduler_job_run_details (job_owner, job_name, job_id, status, log_date)
  SELECT 'regress_ann', 'GREET_JOB', 1, 's', '2026-01-01 00:00:00+00'::timestamptz + n * interval '1 day' FROM generate_series(1, 2500) n;
});
my $src = $node->safe_psql('src', $contents);
my $src_jobs = 'regress_ann.GREET_JOB true SCHEDULED, regress_ann.Mixed Case false DISABLED, regress_bob.BOBS true SCHEDULED';
is($node->safe_psql('src', $jobs), $src_jobs, 'jobs in the source');
is($node->safe_psql('src', $runs), '2501', 'runs in the source');

# all formats, by a superuser
foreach my $format ('plain', 'custom', 'tar', 'directory', 'inserts')
{
	my $file = "$dir/$format";
	my @opts = $format eq 'inserts' ? ('--inserts') : ('--format' => $format);
	push @opts, '--jobs' => 3 if $format eq 'directory';
	$node->command_ok([ 'pg_dump', @conn, '--no-sync', @opts, '--file' => $file, 'src' ], "$format: dump");
	new_database("dst_$format");
	if ($format eq 'plain' || $format eq 'inserts')
	{
		$node->command_ok([ 'psql', '-X', '-q', '-o', "$dir/out", '-v', 'ON_ERROR_STOP=1', @conn, '-d', "dst_$format", '-f', $file ],
			"$format: restore");
	}
	else
	{
		my @jobs = $format eq 'tar' ? () : ('--jobs' => 3);
		$node->command_ok([ 'pg_restore', @conn, '--exit-on-error', @jobs, '--dbname' => "dst_$format", $file ],
			"$format: restore");
	}
	is($node->safe_psql("dst_$format", $contents), $src, "$format: everything is the same");
}

# new numbers go on after the restored ones
$node->safe_psql(
	'dst_custom', q{
BEGIN
  DBMS_SCHEDULER.CREATE_JOB(job_name => 'later', job_type => 'PLSQL_BLOCK', job_action => 'BEGIN NULL; END;');
  DBMS_SCHEDULER.RUN_JOB('later');
  DBMS_SCHEDULER.DROP_JOB('later');
END;
/
}, connect_to_oraport => 1);
is( $node->safe_psql(
		'dst_custom',
		q{SELECT count(*), bool_and(log_id > 2501 AND job_id > 3) FROM sys.scheduler_job_run_details WHERE job_name = 'LATER'}),
	'1|t',
	'numbers go on after the highest ones');

# a run that had not ended can't be stopped after a restore
$node->safe_psql(
	'src', q{
INSERT INTO sys.scheduler_job_run_details (job_owner, job_name, job_id, status, worker_pid, worker_backend_start)
  SELECT 'regress_ann', 'GREET_JOB', 1, 'r', pid, backend_start FROM pg_stat_activity WHERE pid = pg_backend_pid();
UPDATE sys.scheduler_jobs SET state = 'RUNNING' WHERE job_name = 'GREET_JOB';
});
$node->command_ok([ 'pg_dump', @conn, '--no-sync', '--format' => 'custom', '--file' => "$dir/running", 'src' ], 'dump while a job runs');
new_database('dst_running');
$node->command_ok([ 'pg_restore', @conn, '--exit-on-error', '--dbname' => 'dst_running', "$dir/running" ], 'restore it');
is($node->safe_psql('dst_running', $jobs), $src_jobs, 'the job waits for its next run');
is( $node->safe_psql(
		'dst_running',
		q{SELECT status, error_message, worker_backend_start IS NULL FROM sys.scheduler_job_run_details ORDER BY log_id DESC LIMIT 1}),
	'f|job execution was interrupted (server or scheduler restart)|t',
	'the run is marked as interrupted');
$node->safe_psql(
	'src', q{
DELETE FROM sys.scheduler_job_run_details WHERE status = 'r';
UPDATE sys.scheduler_jobs SET state = 'SCHEDULED' WHERE job_name = 'GREET_JOB';
});

# parts of a dump
foreach my $case (
	[ 'schema', ['--schema-only'], $src_jobs, 0 ],
	[ 'data', ['--data-only'], '', 2501 ],
	[ 'nschema', [ '--schema' => 'public' ], '', 0 ],
	[ 'ntable', [ '--table' => 'nothing*' ], '', 0 ])
{
	my ($name, $opts, $want_jobs, $want_runs) = @$case;
	my ($code, $err) = run_it('pg_dump', @conn, '--no-sync', @$opts, '--file' => "$dir/$name", 'src');
	new_database("dst_$name");
	run_it('psql', '-X', '-q', '-o', "$dir/out", @conn, '-d', "dst_$name", '-f', "$dir/$name") if $code == 0;
	is($node->safe_psql("dst_$name", $jobs), $want_jobs, "@$opts: jobs");
	is($node->safe_psql("dst_$name", $runs), $want_runs, "@$opts: runs");
}

# restore again over what is there
my ($code, $err) = run_it('pg_restore', @conn, '--dbname' => 'dst_tar', "$dir/tar");
is($code, 1, 'restore over existing jobs fails');
like($err, qr/scheduler object "regress_ann"\."GREET_JOB" already exists/, 'the message names the job');
is($node->safe_psql('dst_tar', $contents), $src, 'nothing is changed or there twice');
$node->safe_psql('dst_tar', q{UPDATE sys.scheduler_jobs SET comments = 'changed'; DELETE FROM sys.scheduler_schedules});
foreach my $opts ([], ['--if-exists'])
{
	($code, $err) = run_it('pg_restore', @conn, '--clean', @$opts, '--dbname' => 'dst_tar', "$dir/tar");
	is("$code$err", '0', "restore with --clean @$opts");
	is($node->safe_psql('dst_tar', $contents), $src, 'the jobs are those of the dump again');
}

# The owner is not changed by --no-owner and --role, and a user can't get jobs
# of somebody else.
new_database('dst_no_owner');
$node->command_ok([ 'pg_restore', @conn, '--exit-on-error', '--no-owner', '--dbname' => 'dst_no_owner', "$dir/custom" ],
	'restore with --no-owner');
is($node->safe_psql('dst_no_owner', $jobs), $src_jobs, '--no-owner keeps the owners of jobs');

foreach my $case ([ 'dst_ann', [ '--username' => 'regress_ann' ] ], [ 'dst_role', [ '--role' => 'regress_ann' ] ])
{
	my ($db, $opts) = @$case;
	new_database($db, 'regress_ann');
	($code, $err) = run_it('pg_restore', @conn, @$opts, '--no-owner', '--dbname' => $db, "$dir/custom");
	is($code, 1, "@$opts: errors");
	like($err, qr/could not restore the job "regress_bob"\."BOBS" of DBMS_SCHEDULER\nDETAIL:  It belongs to another user/,
		"@$opts: the message names the job of another user");
	unlike($err, qr/could not restore the job "regress_ann"/, "@$opts: own jobs are restored");
	like($err, qr/could not restore the log of jobs of the user "regress_bob" of DBMS_SCHEDULER/, "@$opts: the same for the log");
	is( $node->safe_psql($db, $jobs),
		'regress_ann.GREET_JOB true SCHEDULED, regress_ann.Mixed Case false DISABLED',
		"@$opts: only own jobs");
	is($node->safe_psql($db, $runs), '2500', "@$opts: only own runs");
}

# In one transaction, an error stops everything, and the message says what to do
new_database('dst_single', 'regress_ann');
my @single = ('pg_restore', @conn, '--username' => 'regress_ann', '--no-owner', '--single-transaction', '--dbname' => 'dst_single');
($code, $err) = run_it(@single, "$dir/custom");
is($code, 1, '--single-transaction fails');
like($err, qr/user "regress_bob" of DBMS_SCHEDULER.*HINT:  Restore the dump as a superuser, or leave out this entry with --use-list/s, 'with a hint');
my ($list) = run_command([ 'pg_restore', '--list', "$dir/custom" ]);
$list =~ s/^.*regress_bob.*\n?//mg;
append_to_file("$dir/list", $list);
($code, $err) = run_it(@single, '--use-list' => "$dir/list", "$dir/custom");
is("$code$err", '0', 'without the entries of that user, it works');
is( $node->safe_psql('dst_single', $jobs),
	'regress_ann.GREET_JOB true SCHEDULED, regress_ann.Mixed Case false DISABLED',
	'the other jobs are there');

# a program of another user, and the functions called directly
my $call = q{SELECT sys._ora_scheduler_restore('job', 'regress_ann', 'X', '{"program_owner": "regress_bob", "program_name": "P",
  "schedule_owner": "regress_ann", "schedule_name": "S", "enabled": true, "auto_drop": true, "state": "SCHEDULED", "job_id": 9000000000000000000,
  "number_of_arguments": 0, "run_count": 0, "failure_count": 0}', NULL)};
my ($rc, $stdout, $stderr) = $node->psql('dst_ann', "SET SESSION AUTHORIZATION regress_ann; $call");
like($stderr, qr/It uses a program or schedule of the user "regress_bob"/, 'program of another user');
$call =~ s/regress_bob/regress_ann/;
(my $bad = $call) =~ s/"enabled"/"repeat_interval": "FREQ=NEVER", "enabled"/;
($rc, $stdout, $stderr) = $node->psql('dst_ann', "SET SESSION AUTHORIZATION regress_ann; $bad");
like($stderr, qr/ERROR: .*FREQ/, 'a calendar string that is not valid');
(my $incomplete = $call) =~ s/"program_name"/"no_name"/;
($rc, $stdout, $stderr) = $node->psql('dst_ann', "SET SESSION AUTHORIZATION regress_ann; $incomplete");
like($stderr, qr/violates check constraint "scheduler_jobs_style_check"/, 'a job without a program');
$node->safe_psql('dst_ann', "SET SESSION AUTHORIZATION regress_ann; $call");
is($node->safe_psql('dst_ann', q{SELECT job_id < 1000 FROM sys.scheduler_jobs WHERE job_name = 'X'}), 't',
	'a user cannot choose the number of a job');
($rc, $stdout, $stderr) = $node->psql('dst_plain',
	q{SET SESSION AUTHORIZATION regress_ann; SELECT sys._ora_scheduler_drop('job', 'regress_bob', 'BOBS')});
like($stderr, qr/could not drop the job "regress_bob"\."BOBS"/, 'a user cannot drop jobs of another one');

# the owner doesn't exist
$node->safe_psql('src', q{UPDATE sys.scheduler_jobs SET job_owner = 'regress_gone' WHERE job_owner = 'regress_bob'::regrole});
$node->command_ok([ 'pg_dump', @conn, '--no-sync', '--format' => 'custom', '--file' => "$dir/gone", 'src' ], 'dump before a user is dropped');
$node->safe_psql('src', q{UPDATE sys.scheduler_jobs SET job_owner = 'regress_bob' WHERE job_owner = 'regress_gone'::regrole});
$node->safe_psql('postgres', 'DROP ROLE regress_gone');
new_database('dst_gone');
($code, $err) = run_it('pg_restore', @conn, '--dbname' => 'dst_gone', "$dir/gone");
is($code, 1, 'restore without the owner of a job fails');
like($err, qr/could not restore the job "regress_gone"\."BOBS" of DBMS_SCHEDULER\nDETAIL:  The user "regress_gone" does not exist/,
	'the message names the job and its owner');
is( $node->safe_psql('dst_gone', $jobs),
	'regress_ann.GREET_JOB true SCHEDULED, regress_ann.Mixed Case false DISABLED',
	'the other jobs are there');

# a user who can't read the tables
$node->safe_psql('src', 'DROP PROCEDURE greet(varchar2)', connect_to_oraport => 1);
($code, $err) = run_it('pg_dump', @conn, '--no-sync', '--username' => 'regress_ann', '--file' => "$dir/ann", 'src');
is($code, 0, 'an ordinary user can still dump the database');
like($err, qr/warning: jobs, programs and schedules of DBMS_SCHEDULER, and the log of its runs, are not in this dump/,
	'with a warning that jobs are missing');
unlike($err, qr/bob/i, 'the warning has no details');
unlike(slurp_file("$dir/ann"), qr/scheduler/i, 'the dump has no jobs');
new_database('no_jobs', 'regress_ann');
($code, $err) = run_it('pg_dump', @conn, '--no-sync', '--username' => 'regress_ann', '--file' => "$dir/none", 'no_jobs');
is("$code$err", '0', 'no warning without jobs');

# all databases
$node->command_ok([ 'pg_dumpall', @conn, '--no-sync', '--file' => "$dir/all" ], 'pg_dumpall');
my $other = PostgreSQL::Test::Cluster->new('other');
$other->init;
$other->start;
run_it('psql', '-X', '-q', '-o', "$dir/out", '--host' => $other->host, '--port' => $other->oraport, '-d', 'postgres', '-f', "$dir/all");
is($other->safe_psql('src', $contents), $node->safe_psql('src', $contents), 'pg_dumpall has the jobs, too');
$other->stop;

# A user with jobs in other databases can't be dropped, but can be renamed.
($rc, $stdout, $stderr) = $node->psql('postgres', 'DROP USER regress_bob CASCADE', connect_to_oraport => 1);
like($stderr, qr/role "regress_bob" cannot be dropped because some objects depend on it\nDETAIL:.*1 object in database src/s,
	'DROP USER names other databases that have jobs');
$node->safe_psql('postgres', 'ALTER ROLE regress_bob RENAME TO regress_robert; CREATE ROLE regress_bob LOGIN');
like($node->safe_psql('src', $jobs), qr/regress_robert\.BOBS true/, 'jobs in other databases follow a user who is renamed');
$node->command_ok([ 'pg_dump', @conn, '--no-sync', '--format' => 'custom', '--file' => "$dir/renamed", 'src' ], 'dump after that');
new_database('dst_renamed');
$node->command_ok([ 'pg_restore', @conn, '--exit-on-error', '--dbname' => 'dst_renamed', "$dir/renamed" ], 'restore it');
is($node->safe_psql('dst_renamed', $jobs), $node->safe_psql('src', $jobs), 'the jobs have the new name of their owner');

# A copy of a database counts, too.
$node->safe_psql('postgres', 'CREATE ROLE regress_copied');
$node->safe_psql('dst_renamed', q{
BEGIN DBMS_SCHEDULER.CREATE_SCHEDULE('regress_copied.s', NULL, 'FREQ=YEARLY'); END;
/
}, connect_to_oraport => 1);
$node->safe_psql('postgres', 'CREATE DATABASE dst_copied TEMPLATE dst_renamed');
$node->safe_psql('dst_renamed', 'DROP OWNED BY regress_copied');
($rc, $stdout, $stderr) = $node->psql('dst_renamed', 'DROP ROLE regress_copied');
like($stderr, qr/1 object in database dst_copied/, 'the copy still has the schedule');
$node->safe_psql('postgres', 'DROP DATABASE dst_copied');
$node->safe_psql('postgres', 'DROP ROLE regress_copied');

# a backup of the files
$node->backup('files');
my $copy = PostgreSQL::Test::Cluster->new('copy');
$copy->init_from_backup($node, 'files');
$copy->start;
is($copy->safe_psql('src', $contents), $node->safe_psql('src', $contents), 'pg_basebackup has the jobs, too');
$copy->stop;

# An extension that was made in Oracle mode: '' is NULL there, and means all rows
my $share = "$dir/share";
mkdir $share;
mkdir "$share/extension";
append_to_file("$share/extension/regress_conf.control", "default_version = '1.0'\nrelocatable = true\n");
append_to_file(
	"$share/extension/regress_conf--1.0.sql",
	q{CREATE TABLE regress_conf_all (a int);
CREATE TABLE regress_conf_some (a int);
SELECT pg_catalog.pg_extension_config_dump('regress_conf_all', '');
SELECT pg_catalog.pg_extension_config_dump('regress_conf_some', 'WHERE a > 1');
});
my $sep = $windows_os ? ';' : ':';
$node->append_conf('postgresql.conf', "extension_control_path = '\$system$sep$share'");
$node->reload;
foreach my $oracle (1, 0)
{
	my $db = $oracle ? 'ext_oracle' : 'ext_pg';
	new_database($db);
	$node->safe_psql(
		$db,
		'CREATE EXTENSION regress_conf; INSERT INTO regress_conf_all VALUES (1), (2); INSERT INTO regress_conf_some VALUES (1), (2);',
		connect_to_oraport => $oracle);
	$node->command_ok([ 'pg_dump', @conn, '--no-sync', '--file' => "$dir/$db", $db ], "$db: dump");
	new_database("${db}_2");
	$node->command_ok([ 'psql', '-X', '-q', '-o', "$dir/out", '-v', 'ON_ERROR_STOP=1', @conn, '-d', "${db}_2", '-f', "$dir/$db" ], "$db: restore");
	is($node->safe_psql("${db}_2", 'SELECT (SELECT count(*) FROM regress_conf_all), (SELECT count(*) FROM regress_conf_some)'),
		'2|1', "$db: rows of the tables of an extension");
}

$node->stop;
done_testing();
