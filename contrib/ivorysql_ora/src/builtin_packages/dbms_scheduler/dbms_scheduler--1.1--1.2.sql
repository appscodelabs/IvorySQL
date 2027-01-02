/*
 * The tables have the owners by number and not by name: so jobs, programs and
 * schedules stay with their user when that is renamed, and a new user with an
 * old name doesn't get them.
 */
DROP VIEW sys.dba_scheduler_programs;
DROP VIEW sys.user_scheduler_programs;
DROP VIEW sys.dba_scheduler_program_args;
DROP VIEW sys.user_scheduler_program_args;
DROP VIEW sys.dba_scheduler_schedules;
DROP VIEW sys.user_scheduler_schedules;
DROP VIEW sys.dba_scheduler_jobs;
DROP VIEW sys.user_scheduler_jobs;
DROP VIEW sys.dba_scheduler_job_args;
DROP VIEW sys.user_scheduler_job_args;
DROP VIEW sys.dba_scheduler_job_run_details;
DROP VIEW sys.user_scheduler_job_run_details;

ALTER TABLE sys.scheduler_program_args DROP CONSTRAINT scheduler_program_args_fk;
ALTER TABLE sys.scheduler_job_args DROP CONSTRAINT scheduler_job_args_fk;

/* of users that were dropped */
DELETE FROM sys.scheduler_programs WHERE program_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles);
DELETE FROM sys.scheduler_program_args WHERE program_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles);
DELETE FROM sys.scheduler_schedules WHERE schedule_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles);
DELETE FROM sys.scheduler_jobs WHERE job_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles)
	OR program_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles)
	OR schedule_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles);
DELETE FROM sys.scheduler_job_args WHERE job_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles);
DELETE FROM sys.scheduler_job_run_details WHERE job_owner NOT IN (SELECT rolname FROM pg_catalog.pg_roles);

ALTER TABLE sys.scheduler_programs
	ALTER COLUMN program_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(program_owner::pg_catalog.text));
ALTER TABLE sys.scheduler_program_args
	ALTER COLUMN program_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(program_owner::pg_catalog.text));
ALTER TABLE sys.scheduler_schedules
	ALTER COLUMN schedule_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(schedule_owner::pg_catalog.text));
ALTER TABLE sys.scheduler_jobs
	ALTER COLUMN job_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(job_owner::pg_catalog.text)),
	ALTER COLUMN program_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(program_owner::pg_catalog.text)),
	ALTER COLUMN schedule_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(schedule_owner::pg_catalog.text));
ALTER TABLE sys.scheduler_job_args
	ALTER COLUMN job_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(job_owner::pg_catalog.text));
ALTER TABLE sys.scheduler_job_run_details
	ALTER COLUMN job_owner TYPE pg_catalog.regrole USING pg_catalog.to_regrole(pg_catalog.quote_ident(job_owner::pg_catalog.text));

ALTER TABLE sys.scheduler_program_args ADD CONSTRAINT scheduler_program_args_fk
	FOREIGN KEY (program_owner, program_name)
	REFERENCES sys.scheduler_programs (program_owner, program_name) ON DELETE CASCADE;
ALTER TABLE sys.scheduler_job_args ADD CONSTRAINT scheduler_job_args_fk
	FOREIGN KEY (job_owner, job_name)
	REFERENCES sys.scheduler_jobs (job_owner, job_name) ON DELETE CASCADE;

CREATE VIEW sys.dba_scheduler_programs AS
	SELECT pg_catalog.pg_get_userbyid(program_owner) AS owner, program_name, program_type,
		   program_action, number_of_arguments, enabled, comments
	FROM sys.scheduler_programs;

CREATE VIEW sys.user_scheduler_programs AS
	SELECT program_name, program_type, program_action,
		   number_of_arguments, enabled, comments
	FROM sys.scheduler_programs
	WHERE program_owner = (SELECT r.oid FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

CREATE VIEW sys.dba_scheduler_program_args AS
	SELECT pg_catalog.pg_get_userbyid(program_owner) AS owner, program_name, argument_name,
		   argument_position, argument_type, default_value, out_argument
	FROM sys.scheduler_program_args;

CREATE VIEW sys.user_scheduler_program_args AS
	SELECT program_name, argument_name, argument_position, argument_type,
		   default_value, out_argument
	FROM sys.scheduler_program_args
	WHERE program_owner = (SELECT r.oid FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

CREATE VIEW sys.dba_scheduler_schedules AS
	SELECT pg_catalog.pg_get_userbyid(schedule_owner) AS owner, schedule_name, start_date,
		   repeat_interval, end_date, comments
	FROM sys.scheduler_schedules;

CREATE VIEW sys.user_scheduler_schedules AS
	SELECT schedule_name, start_date, repeat_interval, end_date, comments
	FROM sys.scheduler_schedules
	WHERE schedule_owner = (SELECT r.oid FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

CREATE VIEW sys.dba_scheduler_jobs AS
	SELECT pg_catalog.pg_get_userbyid(job_owner) AS owner, job_name, job_id, pg_catalog.pg_get_userbyid(program_owner) AS program_owner, program_name,
		   job_type, job_action, number_of_arguments,
		   pg_catalog.pg_get_userbyid(schedule_owner) AS schedule_owner, schedule_name, start_date, repeat_interval,
		   end_date, next_run_date, job_class, auto_drop, enabled, state,
		   run_count, failure_count, last_start_date,
		   (last_end_date - last_start_date) AS last_run_duration, comments
	FROM sys.scheduler_jobs;

CREATE VIEW sys.user_scheduler_jobs AS
	SELECT job_name, job_id, pg_catalog.pg_get_userbyid(program_owner) AS program_owner, program_name,
		   job_type, job_action, number_of_arguments,
		   pg_catalog.pg_get_userbyid(schedule_owner) AS schedule_owner, schedule_name, start_date, repeat_interval,
		   end_date, next_run_date, job_class, auto_drop, enabled, state,
		   run_count, failure_count, last_start_date,
		   (last_end_date - last_start_date) AS last_run_duration, comments
	FROM sys.scheduler_jobs
	WHERE job_owner = (SELECT r.oid FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

CREATE VIEW sys.dba_scheduler_job_args AS
	SELECT pg_catalog.pg_get_userbyid(job_owner) AS owner, job_name, argument_position, argument_value AS value
	FROM sys.scheduler_job_args;

CREATE VIEW sys.user_scheduler_job_args AS
	SELECT job_name, argument_position, argument_value AS value
	FROM sys.scheduler_job_args
	WHERE job_owner = (SELECT r.oid FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

/* worker_pid is exposed under Oracle's column name for the same thing. */
CREATE VIEW sys.dba_scheduler_job_run_details AS
	SELECT log_id, log_date, pg_catalog.pg_get_userbyid(job_owner) AS owner, job_name, job_id, status,
		   error_no, error_message, req_start_date, actual_start_date,
		   worker_pid AS slave_pid, run_duration
	FROM sys.scheduler_job_run_details;

CREATE VIEW sys.user_scheduler_job_run_details AS
	SELECT log_id, log_date, job_name, job_id, status,
		   error_no, error_message, req_start_date, actual_start_date,
		   worker_pid AS slave_pid, run_duration
	FROM sys.scheduler_job_run_details
	WHERE job_owner = (SELECT r.oid FROM pg_catalog.pg_roles r WHERE r.rolname = current_user);

GRANT SELECT ON sys.user_scheduler_programs TO PUBLIC;
GRANT SELECT ON sys.user_scheduler_program_args TO PUBLIC;
GRANT SELECT ON sys.user_scheduler_schedules TO PUBLIC;
GRANT SELECT ON sys.user_scheduler_jobs TO PUBLIC;
GRANT SELECT ON sys.user_scheduler_job_args TO PUBLIC;
GRANT SELECT ON sys.user_scheduler_job_run_details TO PUBLIC;

/*
 * For dumps: pg_dump writes calls of these functions for the jobs, programs and
 * schedules of DBMS_SCHEDULER, and for the log of the runs.  They check the
 * rights of the caller, like the procedures of the package.
 */
CREATE FUNCTION sys._ora_scheduler_restore(kind pg_catalog.text, owner pg_catalog.text,
	name pg_catalog.text, definition pg_catalog.jsonb, arguments pg_catalog.jsonb)
RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_dbms_scheduler_restore'
LANGUAGE C VOLATILE;

CREATE FUNCTION sys._ora_scheduler_drop(kind pg_catalog.text, owner pg_catalog.text, name pg_catalog.text)
RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_dbms_scheduler_drop'
LANGUAGE C VOLATILE;

CREATE FUNCTION sys._ora_scheduler_restore_log(owner pg_catalog.text, runs pg_catalog.jsonb)
RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_dbms_scheduler_restore_log'
LANGUAGE C VOLATILE STRICT;

/* For DROP USER ... CASCADE and DROP OWNED */
CREATE FUNCTION sys._ora_scheduler_drop_owned(owner pg_catalog.oid)
RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_dbms_scheduler_drop_owned'
LANGUAGE C VOLATILE STRICT;
