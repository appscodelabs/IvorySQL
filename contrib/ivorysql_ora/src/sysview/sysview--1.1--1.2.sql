/*
 * DBA_SYNONYMS, ALL_SYNONYMS and USER_SYNONYMS.  As in the other views, OWNER
 * is the role that owns the object; it is PUBLIC for a public synonym.
 */
DO $$
DECLARE
	varchar2_type text;
BEGIN
	/* Use the same VARCHAR2 byte or character semantics as existing views. */
	SELECT pg_catalog.format('%I.%I', n.nspname, t.typname) INTO STRICT varchar2_type
	FROM pg_catalog.pg_attribute a
	JOIN pg_catalog.pg_type t ON t.oid = a.atttypid
	JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace
	WHERE a.attrelid = 'sys.user_source'::pg_catalog.regclass
	  AND a.attname = 'name';

	EXECUTE pg_catalog.format($view$
CREATE VIEW sys.dba_synonyms AS
	SELECT
		CASE
			WHEN s.synnamespace = 0
				THEN 'PUBLIC'::%1$s(128)
			ELSE sys.ora_case_trans(pg_catalog.pg_get_userbyid(s.synowner)::%1$s)::%1$s(128)
		END AS owner,
		sys.ora_case_trans(s.synname::%1$s)::%1$s(128) AS synonym_name,
		sys.ora_case_trans(s.synobjschema::%1$s)::%1$s(128) AS table_owner,
		sys.ora_case_trans(s.synobjname::%1$s)::%1$s(128) AS table_name,
		NULL::%1$s(128) AS db_link,
		0::sys.number AS origin_con_id
	FROM
		pg_catalog.pg_synonym AS s
	$view$, varchar2_type);

	/* Synonyms that the user can use, whatever the rights on the target. */
	EXECUTE pg_catalog.format($view$
CREATE VIEW sys.all_synonyms AS
	SELECT
		CASE
			WHEN s.synnamespace = 0
				THEN 'PUBLIC'::%1$s(128)
			ELSE sys.ora_case_trans(pg_catalog.pg_get_userbyid(s.synowner)::%1$s)::%1$s(128)
		END AS owner,
		sys.ora_case_trans(s.synname::%1$s)::%1$s(128) AS synonym_name,
		sys.ora_case_trans(s.synobjschema::%1$s)::%1$s(128) AS table_owner,
		sys.ora_case_trans(s.synobjname::%1$s)::%1$s(128) AS table_name,
		NULL::%1$s(128) AS db_link,
		0::sys.number AS origin_con_id
	FROM
		pg_catalog.pg_synonym AS s
	WHERE
		s.synnamespace = 0
		OR pg_catalog.pg_get_userbyid(s.synowner) = current_user
		OR pg_catalog.has_schema_privilege(current_user, s.synnamespace, 'USAGE')
	$view$, varchar2_type);

	EXECUTE pg_catalog.format($view$
CREATE VIEW sys.user_synonyms AS
	SELECT
		sys.ora_case_trans(s.synname::%1$s)::%1$s(128) AS synonym_name,
		sys.ora_case_trans(s.synobjschema::%1$s)::%1$s(128) AS table_owner,
		sys.ora_case_trans(s.synobjname::%1$s)::%1$s(128) AS table_name,
		NULL::%1$s(128) AS db_link,
		0::sys.number AS origin_con_id
	FROM
		pg_catalog.pg_synonym AS s
	WHERE
		s.synnamespace <> 0
		AND pg_catalog.pg_get_userbyid(s.synowner) = current_user
	$view$, varchar2_type);
END
$$ LANGUAGE plpgsql;

GRANT SELECT ON sys.dba_synonyms TO PUBLIC;
GRANT SELECT ON sys.all_synonyms TO PUBLIC;
GRANT SELECT ON sys.user_synonyms TO PUBLIC;
