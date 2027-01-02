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

CREATE FUNCTION sys._ora_scheduler_restore_log(runs pg_catalog.jsonb)
RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_dbms_scheduler_restore_log'
LANGUAGE C VOLATILE STRICT;
