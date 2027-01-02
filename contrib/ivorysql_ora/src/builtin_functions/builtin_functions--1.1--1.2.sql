/*
 * Keep the old OIDs so that stored expressions retain their VARCHAR2 type.
 * Read the installed argument types to preserve VARCHAR2 length semantics.
 */
DO $upgrade$
DECLARE
    old_func record;
    signature text;
    new_acl pg_catalog.aclitem[];
    permission record;
    grantee_sql text;
BEGIN
    FOR old_func IN
        SELECT p.proowner,
               COALESCE(p.proacl, pg_catalog.acldefault('f', p.proowner)) AS acl,
               (SELECT pg_catalog.string_agg(pg_catalog.format('%I.%I', n.nspname, t.typname),
                                             ', ' ORDER BY a.ord)
                  FROM pg_catalog.unnest(p.proargtypes) WITH ORDINALITY AS a(typid, ord)
                  JOIN pg_catalog.pg_type t ON t.oid = a.typid
                  JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace) AS arguments
        FROM pg_catalog.pg_proc p
        JOIN pg_catalog.pg_depend d ON d.classid = 'pg_catalog.pg_proc'::pg_catalog.regclass
                                  AND d.objid = p.oid
                                  AND d.refclassid = 'pg_catalog.pg_extension'::pg_catalog.regclass
                                  AND d.deptype = 'e'
        JOIN pg_catalog.pg_extension e ON e.oid = d.refobjid
        WHERE e.extname = 'ivorysql_ora'
          AND p.pronamespace = 'sys'::pg_catalog.regnamespace
          AND p.proname = 'regexp_instr'
          AND p.prosrc = 'ora_regexp_instr'
    LOOP
        signature := pg_catalog.format('sys.regexp_instr(%s)', old_func.arguments);
        EXECUTE pg_catalog.format('ALTER FUNCTION %s RENAME TO _regexp_instr_varchar2', signature);
        EXECUTE pg_catalog.format($create$
            CREATE FUNCTION %s RETURNS sys.number
            AS 'MODULE_PATHNAME', 'ora_regexp_instr_number'
            LANGUAGE C PARALLEL SAFE STABLE
        $create$, signature);
        EXECUTE pg_catalog.format('ALTER FUNCTION %s OWNER TO %I', signature,
                                  pg_catalog.pg_get_userbyid(old_func.proowner));

        SELECT COALESCE(p.proacl, pg_catalog.acldefault('f', p.proowner))
        INTO STRICT new_acl
        FROM pg_catalog.pg_proc p WHERE p.oid = signature::pg_catalog.regprocedure;

        /* Carry over effective EXECUTE grants, including revocations of PUBLIC. */
        IF new_acl IS DISTINCT FROM old_func.acl THEN
            FOR permission IN SELECT DISTINCT grantee FROM pg_catalog.aclexplode(new_acl)
            LOOP
                grantee_sql := CASE WHEN permission.grantee = 0 THEN 'PUBLIC'
                    ELSE pg_catalog.quote_ident(pg_catalog.pg_get_userbyid(permission.grantee)) END;
                EXECUTE pg_catalog.format('REVOKE ALL ON FUNCTION %s FROM %s', signature, grantee_sql);
            END LOOP;
            FOR permission IN
                SELECT grantee, pg_catalog.bool_or(is_grantable) AS grantable
                FROM pg_catalog.aclexplode(old_func.acl)
                WHERE privilege_type = 'EXECUTE'
                GROUP BY grantee
            LOOP
                grantee_sql := CASE WHEN permission.grantee = 0 THEN 'PUBLIC'
                    ELSE pg_catalog.quote_ident(pg_catalog.pg_get_userbyid(permission.grantee)) END;
                EXECUTE pg_catalog.format('GRANT EXECUTE ON FUNCTION %s TO %s%s', signature,
                    grantee_sql, CASE WHEN permission.grantable THEN ' WITH GRANT OPTION' ELSE '' END);
            END LOOP;
        END IF;
    END LOOP;
END;
$upgrade$;

CREATE FUNCTION sys.regexp_instr(pg_catalog.text, pg_catalog.text)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_regexp_instr_number'
LANGUAGE C PARALLEL SAFE STABLE;

/* The same for the other functions, so that two literals don't call PostgreSQL's. */
CREATE FUNCTION sys.regexp_substr(pg_catalog.text, pg_catalog.text)
RETURNS sys.oravarcharchar
AS 'MODULE_PATHNAME', 'ora_regexp_substr'
LANGUAGE C PARALLEL SAFE IMMUTABLE;

CREATE FUNCTION sys.regexp_count(pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.int4
LANGUAGE SQL PARALLEL SAFE STABLE
RETURN sys.regexp_count($1::sys.oravarcharchar, $2::sys.oravarcharchar);

/*
 * SYS_CONTEXT: now in C, as policies call it for each row, and with an optional
 * length.  The types of the arguments depend on how the extension was created.
 */
DO $do$
DECLARE
	arg_a text;
	arg_b text;
	result_type text;
BEGIN
	/* Match the installed extension member, not a user-defined overload. */
	SELECT pg_catalog.format('sys.%I', a.typname),
		   pg_catalog.format('sys.%I', b.typname),
		   pg_catalog.format('%I.%I', n.nspname, r.typname)
	INTO STRICT arg_a, arg_b, result_type
	FROM pg_catalog.pg_proc p
	JOIN pg_catalog.pg_depend d ON d.classid = 'pg_catalog.pg_proc'::pg_catalog.regclass
		AND d.objid = p.oid AND d.deptype = 'e'
		AND d.refclassid = 'pg_catalog.pg_extension'::pg_catalog.regclass
	JOIN pg_catalog.pg_extension e ON e.oid = d.refobjid
	JOIN pg_catalog.pg_type a ON a.oid = p.proargtypes[0]
	JOIN pg_catalog.pg_type b ON b.oid = p.proargtypes[1]
	JOIN pg_catalog.pg_type r ON r.oid = p.prorettype
	JOIN pg_catalog.pg_namespace n ON n.oid = r.typnamespace
	WHERE e.extname = 'ivorysql_ora'
	  AND p.pronamespace = 'sys'::pg_catalog.regnamespace
	  AND p.proname = 'sys_context' AND p.pronargs = 2
	  AND a.typnamespace = p.pronamespace AND b.typnamespace = p.pronamespace
	  AND a.typname IN ('oravarcharbyte', 'oravarcharchar')
	  AND b.typname IN ('oravarcharbyte', 'oravarcharchar');

	EXECUTE pg_catalog.format($fn$
CREATE OR REPLACE FUNCTION sys.sys_context(a %1$s, b %2$s)
RETURNS %3$s
AS '$libdir/ivorysql_ora', 'ora_sys_context'
LANGUAGE C STABLE PARALLEL RESTRICTED
	$fn$, arg_a, arg_b, result_type);

	EXECUTE pg_catalog.format($fn$
CREATE FUNCTION sys.sys_context(a %1$s, b %2$s, length pg_catalog.float8)
RETURNS %3$s
AS '$libdir/ivorysql_ora', 'ora_sys_context'
LANGUAGE C STABLE PARALLEL RESTRICTED
	$fn$, arg_a, arg_b, result_type);
END
$do$ LANGUAGE plpgsql;

/*
 * RAISE_APPLICATION_ERROR: a procedure, because Oracle code calls it as a
 * statement.  keep_errors only matters for DBMS_UTILITY.FORMAT_ERROR_STACK and
 * FORMAT_ERROR_BACKTRACE.
 */
CREATE PROCEDURE sys.raise_application_error(
	error_number sys.number,
	message pg_catalog.text,
	keep_errors pg_catalog.bool DEFAULT false)
AS 'MODULE_PATHNAME', 'ora_raise_application_error'
LANGUAGE C SECURITY INVOKER;

/*
 * CONNECT BY queries often pass LEVEL, a NUMBER, to these functions, but
 * NUMBER does not cast to INTEGER implicitly.  As with SUBSTR, take BINARY_DOUBLE:
 * it is the preferred type of its category, so no call becomes ambiguous.
 */
CREATE FUNCTION sys.regexp_substr(pg_catalog.text, pg_catalog.text,
								  pg_catalog.float8, pg_catalog.float8)
RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN sys.regexp_substr($1, $2, pg_catalog.trunc($3)::pg_catalog.int4,
						 pg_catalog.trunc($4)::pg_catalog.int4)::pg_catalog.text;

CREATE FUNCTION sys.regexp_substr(pg_catalog.text, pg_catalog.text,
								  pg_catalog.float8, pg_catalog.float8, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN sys.regexp_substr($1, $2, pg_catalog.trunc($3)::pg_catalog.int4,
						 pg_catalog.trunc($4)::pg_catalog.int4, $5)::pg_catalog.text;

CREATE FUNCTION sys.regexp_substr(pg_catalog.text, pg_catalog.text,
								  pg_catalog.float8, pg_catalog.float8, pg_catalog.text,
								  pg_catalog.float8)
RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE PARALLEL SAFE
RETURN sys.regexp_substr($1, $2, pg_catalog.trunc($3)::pg_catalog.int4,
						 pg_catalog.trunc($4)::pg_catalog.int4, $5,
						 pg_catalog.trunc($6)::pg_catalog.int4)::pg_catalog.text;

/*
 * CHR and ASCII, where the number of a character is its bytes in the encoding
 * of the database.  The old ASCII of a string returns an integer, and only the
 * first byte.  It gets another name, as views can use it.
 */
CREATE FUNCTION sys.chr(pg_catalog.float8) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_chr'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.chr(pg_catalog.int4) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_chr_int4'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

ALTER FUNCTION sys.ascii(sys.oravarcharchar) RENAME TO _ascii_byte;

CREATE FUNCTION sys.ascii(pg_catalog.text) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_ascii_text'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * Mathematical functions of NUMBER.
 *
 * NUMBER casts implicitly to both numeric and double precision, and the latter
 * is the preferred type, so a call such as ROUND(n) used to be calculated in
 * floating point: digits were lost, and a half was rounded to even.  These
 * functions match a NUMBER exactly.  See OraSelectNumericCandidate() for calls
 * that mix it with other types.
 */
CREATE FUNCTION sys.abs(sys.number) RETURNS sys.number
AS 'numeric_abs' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.sign(sys.number) RETURNS sys.number
AS 'numeric_sign' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ceil(sys.number) RETURNS sys.number
AS 'numeric_ceil' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ceiling(sys.number) RETURNS sys.number
AS 'numeric_ceil' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.floor(sys.number) RETURNS sys.number
AS 'numeric_floor' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.round(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_round'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * ROUND(n, integer) returned numeric, whose trailing zeros are shown.  Keep
 * the old function for the views and indexes that use it.
 */
ALTER FUNCTION sys.round(sys.number, integer) RENAME TO _round_numeric;

CREATE FUNCTION sys.round(sys.number, integer) RETURNS sys.number
AS 'numeric_round' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.trunc(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_trunc'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.trunc(sys.number, integer) RETURNS sys.number
AS 'numeric_trunc' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.mod(sys.number, sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_mod'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.sqrt(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_sqrt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.exp(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_exp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ln(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_ln'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/* These forms are PostgreSQL's, but they take a NUMBER as well. */
CREATE FUNCTION sys.log(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_log'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.log10(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_log'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.pow(sys.number, sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_power'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.power(sys.number, sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_power'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * A literal such as 2.5 is a numeric.  These shadow the functions of the same
 * name that may calculate no more than 16 significant digits.
 */
CREATE FUNCTION sys.sqrt(pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_sqrt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.exp(pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_exp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ln(pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_ln'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * LOG(base, n) has no variant for double precision, so NUMBER arguments find
 * this one.  Another one for NUMBER would make LOG(2, 8) ambiguous for those
 * who have sys in the search_path in PostgreSQL mode.
 */
CREATE FUNCTION sys.log(pg_catalog.numeric, pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_log'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.log(pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_log'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.log10(pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_log'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.pow(pg_catalog.numeric, pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_power'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.power(pg_catalog.numeric, pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_power'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/* The trigonometric functions return a NUMBER of double precision. */
CREATE FUNCTION sys.sin(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_sin'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.cos(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_cos'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.tan(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_tan'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.asin(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_asin'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.acos(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_acos'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.atan(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_atan'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.atan2(sys.number, sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_atan2'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.sinh(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_sinh'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.cosh(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_cosh'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.tanh(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_tanh'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.width_bucket(sys.number, sys.number, sys.number, integer)
RETURNS integer
AS 'width_bucket_numeric' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

/* STABLE, as the format can depend on the locale */
CREATE FUNCTION sys.to_char(sys.number, pg_catalog.text) RETURNS pg_catalog.text
AS 'numeric_to_char' LANGUAGE internal STABLE STRICT PARALLEL SAFE;

/* Interpolate between numbers, and find the rows, without rounding. */
CREATE FUNCTION sys.number_percentile_cont(internal, sys.number)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_percentile_cont'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.percentile_cont(sys.number ORDER BY sys.number) (
  SFUNC = pg_catalog.ordered_set_transition,
  STYPE = internal,
  FINALFUNC = sys.number_percentile_cont,
  FINALFUNC_MODIFY = SHAREABLE,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_percentile_disc(internal, sys.number)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_percentile_disc'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.percentile_disc(sys.number ORDER BY sys.number) (
  SFUNC = pg_catalog.ordered_set_transition,
  STYPE = internal,
  FINALFUNC = sys.number_percentile_disc,
  FINALFUNC_MODIFY = SHAREABLE,
  PARALLEL = SAFE
);

/* Regression functions, which had only been there for double precision */
CREATE FUNCTION sys.number_regr_accum(internal, sys.number, sys.number)
RETURNS internal
AS 'MODULE_PATHNAME', 'ora_number_regr_accum'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_covar_pop(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_covar_pop'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.covar_pop(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_covar_pop,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_covar_samp(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_covar_samp'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.covar_samp(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_covar_samp,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_corr(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_corr'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.corr(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_corr,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_avgx(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_avgx'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_avgx(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_avgx,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_avgy(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_avgy'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_avgy(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_avgy,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_sxx(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_sxx'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_sxx(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_sxx,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_syy(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_syy'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_syy(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_syy,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_sxy(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_sxy'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_sxy(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_sxy,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_slope(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_slope'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_slope(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_slope,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_intercept(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_intercept'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_intercept(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_intercept,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_regr_r2(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_regr_r2'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.regr_r2(sys.number, sys.number) (
  SFUNC = sys.number_regr_accum,
  STYPE = internal,
  FINALFUNC = sys.number_regr_r2,
  PARALLEL = SAFE
);

/*
 * Division
 *
 * An integer is a NUMBER in Oracle, so 5/2 is 2.5.  These operators shadow the
 * ones in pg_catalog, as sys comes first in Oracle mode.  Stored expressions
 * keep the operator that they were created with.
 */
CREATE FUNCTION sys.number_div_int2_int2(pg_catalog.int2, pg_catalog.int2) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int2_int2_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int2_int2,
  LEFTARG = pg_catalog.int2,
  RIGHTARG = pg_catalog.int2
);

CREATE FUNCTION sys.number_div_int2_int4(pg_catalog.int2, pg_catalog.int4) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int2_int4_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int2_int4,
  LEFTARG = pg_catalog.int2,
  RIGHTARG = pg_catalog.int4
);

CREATE FUNCTION sys.number_div_int2_int8(pg_catalog.int2, pg_catalog.int8) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int2_int8_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int2_int8,
  LEFTARG = pg_catalog.int2,
  RIGHTARG = pg_catalog.int8
);

CREATE FUNCTION sys.number_div_int4_int2(pg_catalog.int4, pg_catalog.int2) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int4_int2_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int4_int2,
  LEFTARG = pg_catalog.int4,
  RIGHTARG = pg_catalog.int2
);

CREATE FUNCTION sys.number_div_int4_int4(pg_catalog.int4, pg_catalog.int4) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int4_int4_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int4_int4,
  LEFTARG = pg_catalog.int4,
  RIGHTARG = pg_catalog.int4
);

CREATE FUNCTION sys.number_div_int4_int8(pg_catalog.int4, pg_catalog.int8) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int4_int8_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int4_int8,
  LEFTARG = pg_catalog.int4,
  RIGHTARG = pg_catalog.int8
);

CREATE FUNCTION sys.number_div_int8_int2(pg_catalog.int8, pg_catalog.int2) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int8_int2_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int8_int2,
  LEFTARG = pg_catalog.int8,
  RIGHTARG = pg_catalog.int2
);

CREATE FUNCTION sys.number_div_int8_int4(pg_catalog.int8, pg_catalog.int4) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int8_int4_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int8_int4,
  LEFTARG = pg_catalog.int8,
  RIGHTARG = pg_catalog.int4
);

CREATE FUNCTION sys.number_div_int8_int8(pg_catalog.int8, pg_catalog.int8) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int8_int8_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_int8_int8,
  LEFTARG = pg_catalog.int8,
  RIGHTARG = pg_catalog.int8
);

/* numeric stops at about 16 significant digits, but a NUMBER has 39 or 40. */
CREATE FUNCTION sys.number_div_numeric(pg_catalog.numeric, pg_catalog.numeric)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys./ (
  PROCEDURE = sys.number_div_numeric,
  LEFTARG = pg_catalog.numeric,
  RIGHTARG = pg_catalog.numeric
);

CREATE OR REPLACE FUNCTION sys.number_div(sys.number, sys.number)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_div'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * Indexes that contain quotients of NUMBERs, or differences of DATEs, must
 * have the same digits.
 */
DO $reindex$
DECLARE
	index_name text;
BEGIN
	FOR index_name IN
		SELECT DISTINCT c.oid::pg_catalog.regclass::pg_catalog.text
		FROM pg_catalog.pg_class c
		JOIN pg_catalog.pg_depend d
			ON d.classid = 'pg_catalog.pg_class'::pg_catalog.regclass
			AND d.objid = c.oid
			AND d.refclassid = 'pg_catalog.pg_operator'::pg_catalog.regclass
			AND d.refobjid IN ('sys./(sys.number, sys.number)'::pg_catalog.regoperator,
							   'sys.-(sys.oradate, sys.oradate)'::pg_catalog.regoperator)
		WHERE c.relkind = 'i'
	LOOP
		EXECUTE 'REINDEX INDEX ' || index_name;
	END LOOP;
END
$reindex$ LANGUAGE plpgsql;

/*
 * AVG, VARIANCE and STDDEV return as many digits as the division, and no
 * trailing zeros.  VARIANCE and STDDEV of a single value are 0.
 */
CREATE OR REPLACE FUNCTION sys.number_avg(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_avg'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int8_avg(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int8_avg'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_avg(pg_catalog.int8[]) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_int_avg'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys.avg(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_avg_accum,
  STYPE = pg_catalog.int8[],
  FINALFUNC = sys.number_int_avg,
  COMBINEFUNC = pg_catalog.int4_avg_combine,
  INITCOND = '{0,0}',
  MSFUNC = pg_catalog.int2_avg_accum,
  MINVFUNC = pg_catalog.int2_avg_accum_inv,
  MSTYPE = pg_catalog.int8[],
  MFINALFUNC = sys.number_int_avg,
  MINITCOND = '{0,0}',
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.avg(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_avg_accum,
  STYPE = pg_catalog.int8[],
  FINALFUNC = sys.number_int_avg,
  COMBINEFUNC = pg_catalog.int4_avg_combine,
  INITCOND = '{0,0}',
  MSFUNC = pg_catalog.int4_avg_accum,
  MINVFUNC = pg_catalog.int4_avg_accum_inv,
  MSTYPE = pg_catalog.int8[],
  MFINALFUNC = sys.number_int_avg,
  MINITCOND = '{0,0}',
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.avg(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_avg_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int8_avg,
  COMBINEFUNC = pg_catalog.int8_avg_combine,
  SERIALFUNC = pg_catalog.int8_avg_serialize,
  DESERIALFUNC = pg_catalog.int8_avg_deserialize,
  MSFUNC = pg_catalog.int8_avg_accum,
  MINVFUNC = pg_catalog.int8_avg_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int8_avg,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.avg(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_avg_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_avg,
  COMBINEFUNC = pg_catalog.numeric_avg_combine,
  SERIALFUNC = pg_catalog.numeric_avg_serialize,
  DESERIALFUNC = pg_catalog.numeric_avg_deserialize,
  MSFUNC = pg_catalog.numeric_avg_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_avg,
  PARALLEL = SAFE
);

CREATE OR REPLACE FUNCTION sys.number_var_pop(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_var_pop'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_var_pop(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_poly_var_pop'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.var_pop(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_var_pop,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int2_accum,
  MINVFUNC = pg_catalog.int2_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_var_pop,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.var_pop(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_var_pop,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int4_accum,
  MINVFUNC = pg_catalog.int4_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_var_pop,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.var_pop(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_var_pop,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.int8_accum,
  MINVFUNC = pg_catalog.int8_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_var_pop,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.var_pop(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_var_pop,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.numeric_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_var_pop,
  PARALLEL = SAFE
);

CREATE OR REPLACE FUNCTION sys.number_var_samp(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_var_samp'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_var_samp(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_poly_var_samp'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.var_samp(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_var_samp,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int2_accum,
  MINVFUNC = pg_catalog.int2_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_var_samp,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.var_samp(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_var_samp,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int4_accum,
  MINVFUNC = pg_catalog.int4_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_var_samp,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.var_samp(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_var_samp,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.int8_accum,
  MINVFUNC = pg_catalog.int8_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_var_samp,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.var_samp(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_var_samp,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.numeric_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_var_samp,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_variance(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_variance'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_variance(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_poly_variance'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.variance(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_variance,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int2_accum,
  MINVFUNC = pg_catalog.int2_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_variance,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.variance(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_variance,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int4_accum,
  MINVFUNC = pg_catalog.int4_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_variance,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.variance(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_variance,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.int8_accum,
  MINVFUNC = pg_catalog.int8_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_variance,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.variance(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_variance,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.numeric_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_variance,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.variance(sys.number) (
  SFUNC = sys.number_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_variance,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = sys.number_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_variance,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.float8_variance(pg_catalog.float8[]) RETURNS pg_catalog.float8
AS 'MODULE_PATHNAME', 'ora_float8_variance'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys.variance(pg_catalog.float4) (
  SFUNC = pg_catalog.float4_accum,
  STYPE = pg_catalog.float8[],
  FINALFUNC = sys.float8_variance,
  COMBINEFUNC = pg_catalog.float8_combine,
  INITCOND = '{0,0,0}',
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.variance(pg_catalog.float8) (
  SFUNC = pg_catalog.float8_accum,
  STYPE = pg_catalog.float8[],
  FINALFUNC = sys.float8_variance,
  COMBINEFUNC = pg_catalog.float8_combine,
  INITCOND = '{0,0,0}',
  PARALLEL = SAFE
);

CREATE OR REPLACE FUNCTION sys.number_stddev_pop(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_stddev_pop'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_stddev_pop(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_poly_stddev_pop'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.stddev_pop(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_stddev_pop,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int2_accum,
  MINVFUNC = pg_catalog.int2_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_stddev_pop,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev_pop(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_stddev_pop,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int4_accum,
  MINVFUNC = pg_catalog.int4_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_stddev_pop,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev_pop(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev_pop,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.int8_accum,
  MINVFUNC = pg_catalog.int8_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev_pop,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev_pop(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev_pop,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.numeric_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev_pop,
  PARALLEL = SAFE
);

CREATE OR REPLACE FUNCTION sys.number_stddev_samp(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_stddev_samp'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_stddev_samp(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_poly_stddev_samp'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.stddev_samp(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_stddev_samp,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int2_accum,
  MINVFUNC = pg_catalog.int2_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_stddev_samp,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev_samp(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_stddev_samp,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int4_accum,
  MINVFUNC = pg_catalog.int4_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_stddev_samp,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev_samp(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev_samp,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.int8_accum,
  MINVFUNC = pg_catalog.int8_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev_samp,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev_samp(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev_samp,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.numeric_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev_samp,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.number_stddev(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_stddev'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.number_int_stddev(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_poly_stddev'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.stddev(pg_catalog.int2) (
  SFUNC = pg_catalog.int2_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_stddev,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int2_accum,
  MINVFUNC = pg_catalog.int2_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_stddev,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev(pg_catalog.int4) (
  SFUNC = pg_catalog.int4_accum,
  STYPE = internal,
  SSPACE = 48,
  FINALFUNC = sys.number_int_stddev,
  COMBINEFUNC = pg_catalog.numeric_poly_combine,
  SERIALFUNC = pg_catalog.numeric_poly_serialize,
  DESERIALFUNC = pg_catalog.numeric_poly_deserialize,
  MSFUNC = pg_catalog.int4_accum,
  MINVFUNC = pg_catalog.int4_accum_inv,
  MSTYPE = internal,
  MSSPACE = 48,
  MFINALFUNC = sys.number_int_stddev,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev(pg_catalog.int8) (
  SFUNC = pg_catalog.int8_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.int8_accum,
  MINVFUNC = pg_catalog.int8_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev(pg_catalog.numeric) (
  SFUNC = pg_catalog.numeric_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = pg_catalog.numeric_accum,
  MINVFUNC = pg_catalog.numeric_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.stddev(sys.number) (
  SFUNC = sys.number_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = sys.number_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.float8_stddev(pg_catalog.float8[]) RETURNS pg_catalog.float8
AS 'MODULE_PATHNAME', 'ora_float8_stddev'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys.stddev(pg_catalog.float4) (
  SFUNC = pg_catalog.float4_accum,
  STYPE = pg_catalog.float8[],
  FINALFUNC = sys.float8_stddev,
  COMBINEFUNC = pg_catalog.float8_combine,
  INITCOND = '{0,0,0}',
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.stddev(pg_catalog.float8) (
  SFUNC = pg_catalog.float8_accum,
  STYPE = pg_catalog.float8[],
  FINALFUNC = sys.float8_stddev,
  COMBINEFUNC = pg_catalog.float8_combine,
  INITCOND = '{0,0,0}',
  PARALLEL = SAFE
);

/*
 * An empty result of LTRIM, RTRIM, LPAD and RPAD is null.  The arguments of
 * these functions are of type text in most calls.
 */
CREATE FUNCTION sys.ltrim(pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ltrim1'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ltrim(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ltrim2'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.rtrim(pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'rtrim1'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.rtrim(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'rtrim2'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.lpad(pg_catalog.text, pg_catalog.int4) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_lpad'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.lpad(pg_catalog.text, pg_catalog.int4, pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_lpad'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.rpad(pg_catalog.text, pg_catalog.int4) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_rpad'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.rpad(pg_catalog.text, pg_catalog.int4, pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_rpad'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * LPAD, RPAD and INSTR ignore the fraction of a NUMBER, as the other functions
 * do.  The type VARCHAR2 of their arguments depends on NLS_LENGTH_SEMANTICS
 * when they were created.
 */
DO $number_args$
DECLARE
	func record;
BEGIN
	FOR func IN
		SELECT p.proname, pg_catalog.format_type(p.prorettype, NULL) AS result,
			   pg_catalog.pg_get_function_identity_arguments(p.oid) AS arguments
		FROM pg_catalog.pg_proc p
		JOIN pg_catalog.pg_depend d ON d.classid = 'pg_catalog.pg_proc'::pg_catalog.regclass
			AND d.objid = p.oid AND d.deptype = 'e'
			AND d.refclassid = 'pg_catalog.pg_extension'::pg_catalog.regclass
		JOIN pg_catalog.pg_extension e ON e.oid = d.refobjid
		WHERE e.extname = 'ivorysql_ora'
		  AND p.pronamespace = 'sys'::pg_catalog.regnamespace
		  AND (p.proname IN ('lpad', 'rpad') AND p.proargtypes[1] = 'sys.number'::pg_catalog.regtype
			   OR p.proname = 'instr' AND p.proargtypes[2] = 'sys.number'::pg_catalog.regtype)
	LOOP
		EXECUTE pg_catalog.format($create$
			CREATE OR REPLACE FUNCTION sys.%I(%s) RETURNS %s
			AS 'MODULE_PATHNAME', 'ora_%s_number'
			LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
		$create$, func.proname, func.arguments, func.result, func.proname);
	END LOOP;
END
$number_args$ LANGUAGE plpgsql;

/*
 * HEXTORAW returns RAW, so that its result is converted to a string as Oracle
 * does it.  Its own argument can only have hexadecimal digits.
 */
UPDATE pg_catalog.pg_proc SET prorettype = 'sys.raw'::pg_catalog.regtype
WHERE oid = 'sys.hextoraw(pg_catalog.text)'::pg_catalog.regprocedure;

CREATE OR REPLACE FUNCTION sys.hextoraw(pg_catalog.text)
RETURNS sys.raw
AS 'ora_hextoraw'
LANGUAGE internal
PARALLEL SAFE
STRICT
IMMUTABLE;

/*
 * MONTHS_BETWEEN and the window functions PERCENT_RANK and CUME_DIST return a
 * NUMBER.  What depends on the old MONTHS_BETWEEN, such as an index, keeps it
 * under another name.
 */
DO $months_between$
BEGIN
	DROP FUNCTION sys.months_between(sys.oradate, sys.oradate);
EXCEPTION WHEN dependent_objects_still_exist THEN
	ALTER FUNCTION sys.months_between(sys.oradate, sys.oradate) RENAME TO _ora_months_between_double;
END
$months_between$ LANGUAGE plpgsql;

/* New databases have it, too, so that a dump with such an index can be restored */
CREATE OR REPLACE FUNCTION sys._ora_months_between_double(sys.oradate, sys.oradate) RETURNS pg_catalog.float8
AS 'MODULE_PATHNAME', 'ora_months_between_double'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.months_between(sys.oradate, sys.oradate) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_months_between'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.percent_rank() RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_window_percent_rank'
LANGUAGE C WINDOW IMMUTABLE PARALLEL SAFE
SUPPORT pg_catalog.window_percent_rank_support;

CREATE FUNCTION sys.cume_dist() RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_window_cume_dist'
LANGUAGE C WINDOW IMMUTABLE PARALLEL SAFE
SUPPORT pg_catalog.window_cume_dist_support;

/* COLLECT makes a collection, usually as in CAST(COLLECT(x) AS type) */
CREATE AGGREGATE sys.collect(pg_catalog.anynonarray) (
  SFUNC = pg_catalog.array_agg_transfn,
  STYPE = pg_catalog.internal,
  FINALFUNC = pg_catalog.ora_collect_finalfn,
  FINALFUNC_EXTRA,
  COMBINEFUNC = pg_catalog.array_agg_combine,
  SERIALFUNC = pg_catalog.array_agg_serialize,
  DESERIALFUNC = pg_catalog.array_agg_deserialize,
  PARALLEL = SAFE
);

/* SET(collection) removes duplicates */
CREATE FUNCTION sys.set(pg_catalog.anyarray)
RETURNS pg_catalog.anyarray
AS 'ora_collection_set'
LANGUAGE internal
STRICT
PARALLEL SAFE
IMMUTABLE;

/*
 * TO_CHAR for numbers with a format.  This adds the formats that the function
 * in pg_catalog doesn't have, and puts the dollar sign in the right place.
 */
DROP FUNCTION sys.to_char(sys.number, pg_catalog.text);

CREATE FUNCTION sys.to_char(sys.number, pg_catalog.text)
RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_number_to_char'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

/*
 * In C, as its result depends on NLS_NUMERIC_CHARACTERS and the query of an SQL
 * function can't know whether it belongs to an index
 */
CREATE OR REPLACE FUNCTION sys.to_char(sys.number)
RETURNS sys.oravarcharchar
AS 'MODULE_PATHNAME','ora_number_to_char_default'
LANGUAGE C
STRICT
PARALLEL SAFE
IMMUTABLE;

CREATE FUNCTION sys.to_char(sys.number, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_number_to_char'
LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.to_char(pg_catalog.int2, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(pg_catalog.int2, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(pg_catalog.int4, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(pg_catalog.int4, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(pg_catalog.int8, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(pg_catalog.int8, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(pg_catalog.numeric, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(pg_catalog.numeric, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(pg_catalog.float4, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(pg_catalog.float4, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(pg_catalog.float8, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(pg_catalog.float8, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(sys.binary_float, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(sys.binary_float, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

CREATE FUNCTION sys.to_char(sys.binary_double, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2);

CREATE FUNCTION sys.to_char(sys.binary_double, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1::sys.number, $2, $3);

/* A string with a format is converted to a number first. */
CREATE FUNCTION sys.to_char(pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char(sys.to_number($1), $2);

CREATE FUNCTION sys.to_number(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_to_number'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/* ... DEFAULT x ON CONVERSION ERROR and VALIDATE_CONVERSION */
CREATE FUNCTION sys.ora_to_number_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_to_number_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_number_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_to_number_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_number_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_to_number_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_binary_float_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.binary_float
AS 'MODULE_PATHNAME', 'ora_to_binary_float_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_binary_float_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.binary_float
AS 'MODULE_PATHNAME', 'ora_to_binary_float_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_binary_float_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.binary_float
AS 'MODULE_PATHNAME', 'ora_to_binary_float_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_binary_double_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.binary_double
AS 'MODULE_PATHNAME', 'ora_to_binary_double_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_binary_double_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.binary_double
AS 'MODULE_PATHNAME', 'ora_to_binary_double_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_binary_double_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.binary_double
AS 'MODULE_PATHNAME', 'ora_to_binary_double_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_date_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.oradate
AS 'MODULE_PATHNAME', 'ora_to_date_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_date_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.oradate
AS 'MODULE_PATHNAME', 'ora_to_date_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_date_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.oradate
AS 'MODULE_PATHNAME', 'ora_to_date_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_timestamp_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.oratimestamp
AS 'MODULE_PATHNAME', 'ora_to_timestamp_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_timestamp_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.oratimestamp
AS 'MODULE_PATHNAME', 'ora_to_timestamp_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_timestamp_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.oratimestamp
AS 'MODULE_PATHNAME', 'ora_to_timestamp_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_timestamp_tz_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.oratimestamptz
AS 'MODULE_PATHNAME', 'ora_to_timestamp_tz_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_timestamp_tz_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.oratimestamptz
AS 'MODULE_PATHNAME', 'ora_to_timestamp_tz_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_timestamp_tz_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.oratimestamptz
AS 'MODULE_PATHNAME', 'ora_to_timestamp_tz_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_dsinterval_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.dsinterval
AS 'MODULE_PATHNAME', 'ora_to_dsinterval_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_dsinterval_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.dsinterval
AS 'MODULE_PATHNAME', 'ora_to_dsinterval_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_dsinterval_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.dsinterval
AS 'MODULE_PATHNAME', 'ora_to_dsinterval_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_yminterval_or_default(pg_catalog.text, pg_catalog.text)
RETURNS sys.yminterval
AS 'MODULE_PATHNAME', 'ora_to_yminterval_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_yminterval_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.yminterval
AS 'MODULE_PATHNAME', 'ora_to_yminterval_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_to_yminterval_or_default(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS sys.yminterval
AS 'MODULE_PATHNAME', 'ora_to_yminterval_or_default'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_validate_conversion(pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_validate_conversion'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_validate_conversion(pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_validate_conversion'
LANGUAGE C STABLE PARALLEL UNSAFE;

CREATE FUNCTION sys.ora_validate_conversion(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.text)
RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_validate_conversion'
LANGUAGE C STABLE PARALLEL UNSAFE;

/* MOD returns the first argument if the second one is 0. */
CREATE FUNCTION sys.mod(pg_catalog.int2, pg_catalog.int2) RETURNS pg_catalog.int2
AS 'MODULE_PATHNAME', 'ora_int2_mod'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.mod(pg_catalog.int4, pg_catalog.int4) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_int4_mod'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.mod(pg_catalog.int8, pg_catalog.int8) RETURNS pg_catalog.int8
AS 'MODULE_PATHNAME', 'ora_int8_mod'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.mod(pg_catalog.numeric, pg_catalog.numeric) RETURNS pg_catalog.numeric
AS 'MODULE_PATHNAME', 'ora_number_mod'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.remainder(sys.number, sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_number_remainder'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.remainder(sys.binary_double, sys.binary_double) RETURNS sys.binary_double
AS 'MODULE_PATHNAME', 'ora_double_remainder'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.bin_to_num(VARIADIC sys.number[]) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_bin_to_num'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/* hashes of the bytes that Oracle would store */
CREATE FUNCTION sys.standard_hash(pg_catalog.text, method pg_catalog.text DEFAULT 'SHA1')
RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_standard_hash_text'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.standard_hash(pg_catalog.bytea, method pg_catalog.text DEFAULT 'SHA1')
RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_standard_hash_text'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.standard_hash(sys.number, method pg_catalog.text DEFAULT 'SHA1')
RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_standard_hash_number'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.standard_hash(sys.oradate, method pg_catalog.text DEFAULT 'SHA1')
RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_standard_hash_date'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.standard_hash(sys.oratimestamp, method pg_catalog.text DEFAULT 'SHA1')
RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_standard_hash_date'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * DUMP shows the bytes that Oracle stores for a value.  The type is "any", whose
 * case changes here as that of every name in quotes.
 */
CREATE FUNCTION sys.dump(pg_catalog."ANY", format pg_catalog.int4 DEFAULT 10,
						 start_position pg_catalog.int4 DEFAULT 1,
						 length pg_catalog.int4 DEFAULT 0)
RETURNS sys.oravarcharchar
AS 'MODULE_PATHNAME', 'ora_dump'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

/* The values aren't those of Oracle. */
CREATE FUNCTION sys.ora_hash(pg_catalog."ANY", max_bucket sys.number DEFAULT 4294967295,
							 seed_value sys.number DEFAULT 0)
RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_hash'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

/* character functions */
CREATE FUNCTION sys.soundex(pg_catalog.text) RETURNS sys.oravarcharchar
AS 'MODULE_PATHNAME', 'ora_soundex'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.nlssort(pg_catalog.text) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_nlssort'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ora_nlssort_support(pg_catalog.internal) RETURNS pg_catalog.internal
AS 'MODULE_PATHNAME', 'ora_nlssort_support'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.nlssort(pg_catalog.text, pg_catalog.text) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_nlssort'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
SUPPORT sys.ora_nlssort_support;

/* What queries are sorted by with NLS_SORT, see ora_sort.c */
CREATE FUNCTION sys._ora_sort_key(pg_catalog.text, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_sort_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * Those for CHAR, where blanks at the end don't count.  The parser takes
 * _nlssort_char for NLSSORT, as functions of the same name for these types would
 * make NLSSORT(12) ambiguous.
 */
CREATE FUNCTION sys._nlssort_char(pg_catalog.bpchar) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_nlssort'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._nlssort_char(pg_catalog.bpchar, pg_catalog.text) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_nlssort'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
SUPPORT sys.ora_nlssort_support;

CREATE FUNCTION sys._ora_sort_key(pg_catalog.bpchar, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_sort_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_key(sys.oracharchar, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_sort_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_key(sys.oracharbyte, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_sort_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * What compares strings with NLS_COMP = LINGUISTIC, see ora_compare.c: keys
 * without a limit, and LIKE, INSTR and the like by the letters of a sort
 */
CREATE FUNCTION sys._ora_whole_key(pg_catalog.text, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_whole_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_whole_key(pg_catalog.bpchar, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_whole_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_whole_key(sys.oracharchar, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_whole_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_whole_key(sys.oracharbyte, sort pg_catalog.int4) RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_whole_key'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_compare_support(pg_catalog.internal) RETURNS pg_catalog.internal
AS 'MODULE_PATHNAME', 'ora_compare_support'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_same_string(pg_catalog.text, pg_catalog.text, sort pg_catalog.int4) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_same_string'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
SUPPORT sys._ora_compare_support;

CREATE FUNCTION sys._ora_like(pg_catalog.text, pg_catalog.text, sort pg_catalog.int4) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_linguistic_like'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE
SUPPORT sys._ora_compare_support;

CREATE FUNCTION sys._ora_instr(pg_catalog.text, pg_catalog.text, pg_catalog.int4, pg_catalog.int4, sort pg_catalog.int4, bytes pg_catalog.bool) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_linguistic_instr'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_instr(pg_catalog.text, pg_catalog.text, sys.number, sys.number, sort pg_catalog.int4, bytes pg_catalog.bool) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_linguistic_instr_number'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_replace(pg_catalog.text, pg_catalog.text, pg_catalog.text, sort pg_catalog.int4) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_linguistic_replace'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys._ora_trim(pg_catalog.text, pg_catalog.text, at_start pg_catalog.bool, at_end pg_catalog.bool, sort pg_catalog.int4) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_linguistic_trim'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_translate(pg_catalog.text, pg_catalog.text, pg_catalog.text, sort pg_catalog.int4) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_linguistic_translate'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

/*
 * Compare strings by these keys, for queries that can't have the key as another
 * column.  The collation of the strings says which sort that is; each of these
 * collations is only a name for it, with its number.
 */
DO $do$
BEGIN
  FOR i IN 0 .. 56 LOOP
    FOR variant IN 0 .. 2 LOOP
      CONTINUE WHEN i = 0 AND variant = 0;
      EXECUTE pg_catalog.format('CREATE COLLATION sys._ora_sort_%s (provider = builtin, locale = ''C'')', i + variant * 4096);
    END LOOP;
  END LOOP;
  -- the multilingual ones
  FOR i IN 100 .. 136 LOOP
    CONTINUE WHEN i BETWEEN 106 AND 109 OR i BETWEEN 116 AND 119 OR i BETWEEN 127 AND 129;
    FOR variant IN 0 .. 11 LOOP
      EXIT WHEN (i < 110 OR i BETWEEN 120 AND 126) AND variant > 2;
      EXECUTE pg_catalog.format('CREATE COLLATION sys._ora_sort_%s (provider = builtin, locale = ''C'')', i + variant * 4096);
    END LOOP;
  END LOOP;
END;
$do$ LANGUAGE plpgsql;

CREATE FUNCTION sys._ora_sort_sortsupport(pg_catalog.internal) RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_sort_sortsupport'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_char_sortsupport(pg_catalog.internal) RETURNS pg_catalog.void
AS 'MODULE_PATHNAME', 'ora_sort_char_sortsupport'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_lt(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_lt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_le(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_le'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_eq(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_eq'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_ge(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_ge'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_gt(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_gt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_cmp(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_cmp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys.|<| (
  LEFTARG = pg_catalog.text, RIGHTARG = pg_catalog.text, FUNCTION = sys._ora_sort_lt,
  COMMUTATOR = OPERATOR(sys.|>|), NEGATOR = OPERATOR(sys.|>=|),
  RESTRICT = pg_catalog.scalarltsel, JOIN = pg_catalog.scalarltjoinsel);

CREATE OPERATOR sys.|<=| (
  LEFTARG = pg_catalog.text, RIGHTARG = pg_catalog.text, FUNCTION = sys._ora_sort_le,
  COMMUTATOR = OPERATOR(sys.|>=|), NEGATOR = OPERATOR(sys.|>|),
  RESTRICT = pg_catalog.scalarlesel, JOIN = pg_catalog.scalarlejoinsel);

CREATE OPERATOR sys.|=| (
  LEFTARG = pg_catalog.text, RIGHTARG = pg_catalog.text, FUNCTION = sys._ora_sort_eq,
  COMMUTATOR = OPERATOR(sys.|=|),
  RESTRICT = pg_catalog.eqsel, JOIN = pg_catalog.eqjoinsel, HASHES, MERGES);

CREATE OPERATOR sys.|>=| (
  LEFTARG = pg_catalog.text, RIGHTARG = pg_catalog.text, FUNCTION = sys._ora_sort_ge,
  COMMUTATOR = OPERATOR(sys.|<=|), NEGATOR = OPERATOR(sys.|<|),
  RESTRICT = pg_catalog.scalargesel, JOIN = pg_catalog.scalargejoinsel);

CREATE OPERATOR sys.|>| (
  LEFTARG = pg_catalog.text, RIGHTARG = pg_catalog.text, FUNCTION = sys._ora_sort_gt,
  COMMUTATOR = OPERATOR(sys.|<|), NEGATOR = OPERATOR(sys.|<=|),
  RESTRICT = pg_catalog.scalargtsel, JOIN = pg_catalog.scalargtjoinsel);

CREATE OPERATOR CLASS sys._ora_sort_text_ops FOR TYPE pg_catalog.text USING btree AS
  OPERATOR 1 sys.|<|, OPERATOR 2 sys.|<=|, OPERATOR 3 sys.|=|, OPERATOR 4 sys.|>=|, OPERATOR 5 sys.|>|,
  FUNCTION 1 sys._ora_sort_cmp(pg_catalog.text, pg_catalog.text),
  FUNCTION 2 (pg_catalog.text, pg_catalog.text) sys._ora_sort_sortsupport(pg_catalog.internal);

CREATE FUNCTION sys._ora_sort_lt(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_lt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_le(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_le'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_eq(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_eq'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_ge(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_ge'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_gt(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_gt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_cmp(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_cmp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys.|<| (
  LEFTARG = pg_catalog.bpchar, RIGHTARG = pg_catalog.bpchar, FUNCTION = sys._ora_sort_lt,
  COMMUTATOR = OPERATOR(sys.|>|), NEGATOR = OPERATOR(sys.|>=|),
  RESTRICT = pg_catalog.scalarltsel, JOIN = pg_catalog.scalarltjoinsel);

CREATE OPERATOR sys.|<=| (
  LEFTARG = pg_catalog.bpchar, RIGHTARG = pg_catalog.bpchar, FUNCTION = sys._ora_sort_le,
  COMMUTATOR = OPERATOR(sys.|>=|), NEGATOR = OPERATOR(sys.|>|),
  RESTRICT = pg_catalog.scalarlesel, JOIN = pg_catalog.scalarlejoinsel);

CREATE OPERATOR sys.|=| (
  LEFTARG = pg_catalog.bpchar, RIGHTARG = pg_catalog.bpchar, FUNCTION = sys._ora_sort_eq,
  COMMUTATOR = OPERATOR(sys.|=|),
  RESTRICT = pg_catalog.eqsel, JOIN = pg_catalog.eqjoinsel, HASHES, MERGES);

CREATE OPERATOR sys.|>=| (
  LEFTARG = pg_catalog.bpchar, RIGHTARG = pg_catalog.bpchar, FUNCTION = sys._ora_sort_ge,
  COMMUTATOR = OPERATOR(sys.|<=|), NEGATOR = OPERATOR(sys.|<|),
  RESTRICT = pg_catalog.scalargesel, JOIN = pg_catalog.scalargejoinsel);

CREATE OPERATOR sys.|>| (
  LEFTARG = pg_catalog.bpchar, RIGHTARG = pg_catalog.bpchar, FUNCTION = sys._ora_sort_gt,
  COMMUTATOR = OPERATOR(sys.|<|), NEGATOR = OPERATOR(sys.|<=|),
  RESTRICT = pg_catalog.scalargtsel, JOIN = pg_catalog.scalargtjoinsel);

CREATE OPERATOR CLASS sys._ora_sort_bpchar_ops FOR TYPE pg_catalog.bpchar USING btree AS
  OPERATOR 1 sys.|<|, OPERATOR 2 sys.|<=|, OPERATOR 3 sys.|=|, OPERATOR 4 sys.|>=|, OPERATOR 5 sys.|>|,
  FUNCTION 1 sys._ora_sort_cmp(pg_catalog.bpchar, pg_catalog.bpchar),
  FUNCTION 2 (pg_catalog.bpchar, pg_catalog.bpchar) sys._ora_sort_char_sortsupport(pg_catalog.internal);

CREATE FUNCTION sys._ora_sort_lt(sys.oracharchar, sys.oracharchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_lt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_le(sys.oracharchar, sys.oracharchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_le'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_eq(sys.oracharchar, sys.oracharchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_eq'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_ge(sys.oracharchar, sys.oracharchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_ge'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_gt(sys.oracharchar, sys.oracharchar) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_gt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_cmp(sys.oracharchar, sys.oracharchar) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_cmp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys.|<| (
  LEFTARG = sys.oracharchar, RIGHTARG = sys.oracharchar, FUNCTION = sys._ora_sort_lt,
  COMMUTATOR = OPERATOR(sys.|>|), NEGATOR = OPERATOR(sys.|>=|),
  RESTRICT = pg_catalog.scalarltsel, JOIN = pg_catalog.scalarltjoinsel);

CREATE OPERATOR sys.|<=| (
  LEFTARG = sys.oracharchar, RIGHTARG = sys.oracharchar, FUNCTION = sys._ora_sort_le,
  COMMUTATOR = OPERATOR(sys.|>=|), NEGATOR = OPERATOR(sys.|>|),
  RESTRICT = pg_catalog.scalarlesel, JOIN = pg_catalog.scalarlejoinsel);

CREATE OPERATOR sys.|=| (
  LEFTARG = sys.oracharchar, RIGHTARG = sys.oracharchar, FUNCTION = sys._ora_sort_eq,
  COMMUTATOR = OPERATOR(sys.|=|),
  RESTRICT = pg_catalog.eqsel, JOIN = pg_catalog.eqjoinsel, HASHES, MERGES);

CREATE OPERATOR sys.|>=| (
  LEFTARG = sys.oracharchar, RIGHTARG = sys.oracharchar, FUNCTION = sys._ora_sort_ge,
  COMMUTATOR = OPERATOR(sys.|<=|), NEGATOR = OPERATOR(sys.|<|),
  RESTRICT = pg_catalog.scalargesel, JOIN = pg_catalog.scalargejoinsel);

CREATE OPERATOR sys.|>| (
  LEFTARG = sys.oracharchar, RIGHTARG = sys.oracharchar, FUNCTION = sys._ora_sort_gt,
  COMMUTATOR = OPERATOR(sys.|<|), NEGATOR = OPERATOR(sys.|<=|),
  RESTRICT = pg_catalog.scalargtsel, JOIN = pg_catalog.scalargtjoinsel);

CREATE OPERATOR CLASS sys._ora_sort_oracharchar_ops FOR TYPE sys.oracharchar USING btree AS
  OPERATOR 1 sys.|<|, OPERATOR 2 sys.|<=|, OPERATOR 3 sys.|=|, OPERATOR 4 sys.|>=|, OPERATOR 5 sys.|>|,
  FUNCTION 1 sys._ora_sort_cmp(sys.oracharchar, sys.oracharchar),
  FUNCTION 2 (sys.oracharchar, sys.oracharchar) sys._ora_sort_char_sortsupport(pg_catalog.internal);

CREATE FUNCTION sys._ora_sort_lt(sys.oracharbyte, sys.oracharbyte) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_lt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_le(sys.oracharbyte, sys.oracharbyte) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_le'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_eq(sys.oracharbyte, sys.oracharbyte) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_eq'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_ge(sys.oracharbyte, sys.oracharbyte) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_ge'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_gt(sys.oracharbyte, sys.oracharbyte) RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_sort_gt'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_cmp(sys.oracharbyte, sys.oracharbyte) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_cmp'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR sys.|<| (
  LEFTARG = sys.oracharbyte, RIGHTARG = sys.oracharbyte, FUNCTION = sys._ora_sort_lt,
  COMMUTATOR = OPERATOR(sys.|>|), NEGATOR = OPERATOR(sys.|>=|),
  RESTRICT = pg_catalog.scalarltsel, JOIN = pg_catalog.scalarltjoinsel);

CREATE OPERATOR sys.|<=| (
  LEFTARG = sys.oracharbyte, RIGHTARG = sys.oracharbyte, FUNCTION = sys._ora_sort_le,
  COMMUTATOR = OPERATOR(sys.|>=|), NEGATOR = OPERATOR(sys.|>|),
  RESTRICT = pg_catalog.scalarlesel, JOIN = pg_catalog.scalarlejoinsel);

CREATE OPERATOR sys.|=| (
  LEFTARG = sys.oracharbyte, RIGHTARG = sys.oracharbyte, FUNCTION = sys._ora_sort_eq,
  COMMUTATOR = OPERATOR(sys.|=|),
  RESTRICT = pg_catalog.eqsel, JOIN = pg_catalog.eqjoinsel, HASHES, MERGES);

CREATE OPERATOR sys.|>=| (
  LEFTARG = sys.oracharbyte, RIGHTARG = sys.oracharbyte, FUNCTION = sys._ora_sort_ge,
  COMMUTATOR = OPERATOR(sys.|<=|), NEGATOR = OPERATOR(sys.|<|),
  RESTRICT = pg_catalog.scalargesel, JOIN = pg_catalog.scalargejoinsel);

CREATE OPERATOR sys.|>| (
  LEFTARG = sys.oracharbyte, RIGHTARG = sys.oracharbyte, FUNCTION = sys._ora_sort_gt,
  COMMUTATOR = OPERATOR(sys.|<|), NEGATOR = OPERATOR(sys.|<=|),
  RESTRICT = pg_catalog.scalargtsel, JOIN = pg_catalog.scalargtjoinsel);

CREATE OPERATOR CLASS sys._ora_sort_oracharbyte_ops FOR TYPE sys.oracharbyte USING btree AS
  OPERATOR 1 sys.|<|, OPERATOR 2 sys.|<=|, OPERATOR 3 sys.|=|, OPERATOR 4 sys.|>=|, OPERATOR 5 sys.|>|,
  FUNCTION 1 sys._ora_sort_cmp(sys.oracharbyte, sys.oracharbyte),
  FUNCTION 2 (sys.oracharbyte, sys.oracharbyte) sys._ora_sort_char_sortsupport(pg_catalog.internal);

/* To find equal strings with them, and for MIN, MAX, GREATEST and LEAST */
CREATE FUNCTION sys._ora_sort_hash(pg_catalog.text) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_hash'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_hash(pg_catalog.text, pg_catalog.int8) RETURNS pg_catalog.int8
AS 'MODULE_PATHNAME', 'ora_sort_hash_extended'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR CLASS sys._ora_sort_text_hash_ops FOR TYPE pg_catalog.text USING hash AS
  OPERATOR 1 sys.|=|,
  FUNCTION 1 sys._ora_sort_hash(pg_catalog.text),
  FUNCTION 2 sys._ora_sort_hash(pg_catalog.text, pg_catalog.int8);

CREATE FUNCTION sys._ora_sort_smaller(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_sort_smaller'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_min(pg_catalog.text) (
  SFUNC = sys._ora_sort_smaller, STYPE = pg_catalog.text, COMBINEFUNC = sys._ora_sort_smaller, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_larger(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_sort_larger'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_max(pg_catalog.text) (
  SFUNC = sys._ora_sort_larger, STYPE = pg_catalog.text, COMBINEFUNC = sys._ora_sort_larger, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_hash(pg_catalog.bpchar) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_hash'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_hash(pg_catalog.bpchar, pg_catalog.int8) RETURNS pg_catalog.int8
AS 'MODULE_PATHNAME', 'ora_sort_hash_extended'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR CLASS sys._ora_sort_bpchar_hash_ops FOR TYPE pg_catalog.bpchar USING hash AS
  OPERATOR 1 sys.|=|,
  FUNCTION 1 sys._ora_sort_hash(pg_catalog.bpchar),
  FUNCTION 2 sys._ora_sort_hash(pg_catalog.bpchar, pg_catalog.int8);

CREATE FUNCTION sys._ora_sort_smaller(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bpchar
AS 'MODULE_PATHNAME', 'ora_sort_smaller'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_min(pg_catalog.bpchar) (
  SFUNC = sys._ora_sort_smaller, STYPE = pg_catalog.bpchar, COMBINEFUNC = sys._ora_sort_smaller, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_larger(pg_catalog.bpchar, pg_catalog.bpchar) RETURNS pg_catalog.bpchar
AS 'MODULE_PATHNAME', 'ora_sort_larger'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_max(pg_catalog.bpchar) (
  SFUNC = sys._ora_sort_larger, STYPE = pg_catalog.bpchar, COMBINEFUNC = sys._ora_sort_larger, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_hash(sys.oracharchar) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_hash'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_hash(sys.oracharchar, pg_catalog.int8) RETURNS pg_catalog.int8
AS 'MODULE_PATHNAME', 'ora_sort_hash_extended'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR CLASS sys._ora_sort_oracharchar_hash_ops FOR TYPE sys.oracharchar USING hash AS
  OPERATOR 1 sys.|=|,
  FUNCTION 1 sys._ora_sort_hash(sys.oracharchar),
  FUNCTION 2 sys._ora_sort_hash(sys.oracharchar, pg_catalog.int8);

CREATE FUNCTION sys._ora_sort_smaller(sys.oracharchar, sys.oracharchar) RETURNS sys.oracharchar
AS 'MODULE_PATHNAME', 'ora_sort_smaller'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_min(sys.oracharchar) (
  SFUNC = sys._ora_sort_smaller, STYPE = sys.oracharchar, COMBINEFUNC = sys._ora_sort_smaller, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_larger(sys.oracharchar, sys.oracharchar) RETURNS sys.oracharchar
AS 'MODULE_PATHNAME', 'ora_sort_larger'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_max(sys.oracharchar) (
  SFUNC = sys._ora_sort_larger, STYPE = sys.oracharchar, COMBINEFUNC = sys._ora_sort_larger, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_hash(sys.oracharbyte) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_sort_hash'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys._ora_sort_hash(sys.oracharbyte, pg_catalog.int8) RETURNS pg_catalog.int8
AS 'MODULE_PATHNAME', 'ora_sort_hash_extended'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OPERATOR CLASS sys._ora_sort_oracharbyte_hash_ops FOR TYPE sys.oracharbyte USING hash AS
  OPERATOR 1 sys.|=|,
  FUNCTION 1 sys._ora_sort_hash(sys.oracharbyte),
  FUNCTION 2 sys._ora_sort_hash(sys.oracharbyte, pg_catalog.int8);

CREATE FUNCTION sys._ora_sort_smaller(sys.oracharbyte, sys.oracharbyte) RETURNS sys.oracharbyte
AS 'MODULE_PATHNAME', 'ora_sort_smaller'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_min(sys.oracharbyte) (
  SFUNC = sys._ora_sort_smaller, STYPE = sys.oracharbyte, COMBINEFUNC = sys._ora_sort_smaller, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_sort_larger(sys.oracharbyte, sys.oracharbyte) RETURNS sys.oracharbyte
AS 'MODULE_PATHNAME', 'ora_sort_larger'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE AGGREGATE sys._ora_max(sys.oracharbyte) (
  SFUNC = sys._ora_sort_larger, STYPE = sys.oracharbyte, COMBINEFUNC = sys._ora_sort_larger, PARALLEL = SAFE);

CREATE FUNCTION sys._ora_greatest(strings pg_catalog.text[], largest pg_catalog.bool,
  skip_nulls pg_catalog.bool, is_char pg_catalog.bool) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_sort_greatest'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.ora_check_nls_case(pg_catalog.text, nlsparam pg_catalog.text)
RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_check_nls_case'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.nls_upper(pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.upper($1);

CREATE FUNCTION sys.nls_upper(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.upper(sys.ora_check_nls_case($1, $2));

CREATE FUNCTION sys.nls_lower(pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.lower($1);

CREATE FUNCTION sys.nls_lower(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.lower(sys.ora_check_nls_case($1, $2));

CREATE FUNCTION sys.nls_initcap(pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.initcap($1);

CREATE FUNCTION sys.nls_initcap(pg_catalog.text, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN pg_catalog.initcap(sys.ora_check_nls_case($1, $2));

CREATE FUNCTION sys.length2(pg_catalog.text) RETURNS pg_catalog.int4
AS 'MODULE_PATHNAME', 'ora_length2'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.length4(pg_catalog.text) RETURNS pg_catalog.int4
AS 'textlen' LANGUAGE internal IMMUTABLE STRICT PARALLEL SAFE;

/* The national character set is the one of the database. */
CREATE FUNCTION sys.nchr(pg_catalog.float8) RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_nchr'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.to_nchar(pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN $1;

CREATE FUNCTION sys.to_nchar(sys.number) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1);

CREATE FUNCTION sys.to_nchar(sys.number, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1, $2);

CREATE FUNCTION sys.to_nchar(sys.oradate) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1);

CREATE FUNCTION sys.to_nchar(sys.oradate, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1, $2);

CREATE FUNCTION sys.to_nchar(sys.oratimestamp) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1);

CREATE FUNCTION sys.to_nchar(sys.oratimestamp, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1, $2);

CREATE FUNCTION sys.to_nchar(sys.oratimestamptz) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1);

CREATE FUNCTION sys.to_nchar(sys.oratimestamptz, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1, $2);

CREATE FUNCTION sys.to_nchar(sys.oratimestampltz) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1);

CREATE FUNCTION sys.to_nchar(sys.oratimestampltz, pg_catalog.text) RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.to_char($1, $2);

CREATE FUNCTION sys.to_nclob(pg_catalog.text) RETURNS sys.nclob
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN $1::sys.nclob;

/* pg_catalog.sys_guid() of uuid-ossp returns bytea */
CREATE FUNCTION sys.sys_guid() RETURNS sys.raw
AS 'MODULE_PATHNAME', 'ora_sys_guid_raw'
LANGUAGE C VOLATILE PARALLEL SAFE;

/* The national character set is the one of the database. */

/*
 * LISTAGG.  The grammar always gives the delimiter.  For ON OVERFLOW TRUNCATE,
 * it calls listagg_truncate, also with the indicator and whether to add the
 * count.
 */
CREATE FUNCTION sys.listagg_transfn(internal, pg_catalog.text, pg_catalog.text)
RETURNS internal
AS 'MODULE_PATHNAME', 'ora_listagg_transfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.listagg_transfn(internal, pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.bool)
RETURNS internal
AS 'MODULE_PATHNAME', 'ora_listagg_transfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.listagg_finalfn(internal)
RETURNS pg_catalog.text
AS 'MODULE_PATHNAME', 'ora_listagg_finalfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.listagg(pg_catalog.text, pg_catalog.text) (
  SFUNC = sys.listagg_transfn,
  STYPE = internal,
  FINALFUNC = sys.listagg_finalfn,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.listagg_truncate(pg_catalog.text, pg_catalog.text, pg_catalog.text, pg_catalog.bool) (
  SFUNC = sys.listagg_transfn,
  STYPE = internal,
  FINALFUNC = sys.listagg_finalfn,
  PARALLEL = SAFE
);

/* BIT_AND_AGG, BIT_OR_AGG and BIT_XOR_AGG */
CREATE FUNCTION sys.bit_and_transfn(internal, sys.number) RETURNS internal
AS 'MODULE_PATHNAME', 'ora_bit_and_transfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.bit_or_transfn(internal, sys.number) RETURNS internal
AS 'MODULE_PATHNAME', 'ora_bit_or_transfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.bit_xor_transfn(internal, sys.number) RETURNS internal
AS 'MODULE_PATHNAME', 'ora_bit_xor_transfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.bit_finalfn(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_bit_finalfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.bit_and_agg(sys.number) (
  SFUNC = sys.bit_and_transfn,
  STYPE = internal,
  FINALFUNC = sys.bit_finalfn,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.bit_or_agg(sys.number) (
  SFUNC = sys.bit_or_transfn,
  STYPE = internal,
  FINALFUNC = sys.bit_finalfn,
  PARALLEL = SAFE
);

CREATE AGGREGATE sys.bit_xor_agg(sys.number) (
  SFUNC = sys.bit_xor_transfn,
  STYPE = internal,
  FINALFUNC = sys.bit_finalfn,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.approx_count_transfn(internal, pg_catalog.anyelement) RETURNS internal
AS 'MODULE_PATHNAME', 'ora_approx_count_transfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.approx_count_finalfn(internal) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_approx_count_finalfn'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.approx_count_distinct(pg_catalog.anyelement) (
  SFUNC = sys.approx_count_transfn,
  STYPE = internal,
  SSPACE = 4200,
  FINALFUNC = sys.approx_count_finalfn,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.ratio_to_report(sys.number) RETURNS sys.number
AS 'MODULE_PATHNAME', 'ora_ratio_to_report_number'
LANGUAGE C WINDOW IMMUTABLE PARALLEL SAFE;

CREATE FUNCTION sys.ratio_to_report(pg_catalog.float8) RETURNS pg_catalog.float8
AS 'MODULE_PATHNAME', 'ora_ratio_to_report_float8'
LANGUAGE C WINDOW IMMUTABLE PARALLEL SAFE;

/* NTH_VALUE(...) FROM LAST */
CREATE FUNCTION sys.nth_value_from_last(anyelement, pg_catalog.int4) RETURNS anyelement
AS 'MODULE_PATHNAME', 'ora_nth_value_from_last'
LANGUAGE C WINDOW IMMUTABLE PARALLEL SAFE;

/* MEDIAN and PERCENTILE_CONT of dates, timestamps and intervals */
CREATE FUNCTION sys.datetime_percentile_cont(internal, sys.number)
RETURNS sys.oradate
AS 'MODULE_PATHNAME', 'ora_datetime_percentile_cont'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.percentile_cont(sys.number ORDER BY sys.oradate) (
  SFUNC = pg_catalog.ordered_set_transition,
  STYPE = internal,
  FINALFUNC = sys.datetime_percentile_cont,
  FINALFUNC_MODIFY = SHAREABLE,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.timestamp_percentile_cont(internal, sys.number)
RETURNS sys.oratimestamp
AS 'MODULE_PATHNAME', 'ora_datetime_percentile_cont'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.percentile_cont(sys.number ORDER BY sys.oratimestamp) (
  SFUNC = pg_catalog.ordered_set_transition,
  STYPE = internal,
  FINALFUNC = sys.timestamp_percentile_cont,
  FINALFUNC_MODIFY = SHAREABLE,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.timestamptz_percentile_cont(internal, sys.number)
RETURNS sys.oratimestamptz
AS 'MODULE_PATHNAME', 'ora_datetime_percentile_cont'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.percentile_cont(sys.number ORDER BY sys.oratimestamptz) (
  SFUNC = pg_catalog.ordered_set_transition,
  STYPE = internal,
  FINALFUNC = sys.timestamptz_percentile_cont,
  FINALFUNC_MODIFY = SHAREABLE,
  PARALLEL = SAFE
);

CREATE FUNCTION sys.timestampltz_percentile_cont(internal, sys.number)
RETURNS sys.oratimestampltz
AS 'MODULE_PATHNAME', 'ora_datetime_percentile_cont'
LANGUAGE C IMMUTABLE PARALLEL SAFE;

CREATE AGGREGATE sys.percentile_cont(sys.number ORDER BY sys.oratimestampltz) (
  SFUNC = pg_catalog.ordered_set_transition,
  STYPE = internal,
  FINALFUNC = sys.timestampltz_percentile_cont,
  FINALFUNC_MODIFY = SHAREABLE,
  PARALLEL = SAFE
);

/* RANGE BETWEEN n PRECEDING ..., where n is a number of days or an interval */
CREATE FUNCTION sys.in_range(sys.oradate, sys.oradate, sys.number, pg_catalog.bool, pg_catalog.bool)
RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_in_range_date_number'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.in_range(sys.oradate, sys.oradate, sys.dsinterval, pg_catalog.bool, pg_catalog.bool)
RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_in_range_datetime_interval'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.in_range(sys.oradate, sys.oradate, sys.yminterval, pg_catalog.bool, pg_catalog.bool)
RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_in_range_datetime_interval'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.in_range(sys.oratimestamp, sys.oratimestamp, sys.dsinterval, pg_catalog.bool, pg_catalog.bool)
RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_in_range_datetime_interval'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.in_range(sys.oratimestamp, sys.oratimestamp, sys.yminterval, pg_catalog.bool, pg_catalog.bool)
RETURNS pg_catalog.bool
AS 'MODULE_PATHNAME', 'ora_in_range_datetime_interval'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

ALTER OPERATOR FAMILY sys.oradatetime_ops USING btree ADD
  FUNCTION 3 (sys.oradate, sys.number)
    sys.in_range(sys.oradate, sys.oradate, sys.number, pg_catalog.bool, pg_catalog.bool),
  FUNCTION 3 (sys.oradate, sys.dsinterval)
    sys.in_range(sys.oradate, sys.oradate, sys.dsinterval, pg_catalog.bool, pg_catalog.bool),
  FUNCTION 3 (sys.oradate, sys.yminterval)
    sys.in_range(sys.oradate, sys.oradate, sys.yminterval, pg_catalog.bool, pg_catalog.bool),
  FUNCTION 3 (sys.oratimestamp, sys.dsinterval)
    sys.in_range(sys.oratimestamp, sys.oratimestamp, sys.dsinterval, pg_catalog.bool, pg_catalog.bool),
  FUNCTION 3 (sys.oratimestamp, sys.yminterval)
    sys.in_range(sys.oratimestamp, sys.oratimestamp, sys.yminterval, pg_catalog.bool, pg_catalog.bool);

/* pg_catalog.text means PostgreSQL's form of the number now, 0.5 rather than .5 */
CREATE OR REPLACE FUNCTION sys.substr(pg_catalog.float8, pg_catalog.float8, pg_catalog.float8)
RETURNS pg_catalog.text
LANGUAGE SQL STABLE STRICT PARALLEL SAFE
RETURN sys.substr(sys.to_char($1)::pg_catalog.text, $2, $3);

CREATE OR REPLACE FUNCTION sys.substr(pg_catalog.numeric, pg_catalog.float8, pg_catalog.float8)
RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN sys.substr(sys.to_char($1)::pg_catalog.text, $2, $3);

CREATE OR REPLACE FUNCTION sys.substr(sys.number, pg_catalog.float8, pg_catalog.float8)
RETURNS pg_catalog.text
LANGUAGE SQL IMMUTABLE STRICT PARALLEL SAFE
RETURN sys.substr(sys.to_char($1)::pg_catalog.text, $2, $3);

/*
 * These aggregates were not marked as safe for parallel plans, which kept the
 * whole query from using one, and had no functions to combine partial results.
 */
CREATE OR REPLACE AGGREGATE sys.max(sys.oracharchar) (
  SFUNC = sys.oracharchar_larger,
  STYPE = sys.oracharchar,
  COMBINEFUNC = sys.oracharchar_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oracharchar) (
  SFUNC = sys.oracharchar_smaller,
  STYPE = sys.oracharchar,
  COMBINEFUNC = sys.oracharchar_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oracharbyte) (
  SFUNC = sys.oracharbyte_larger,
  STYPE = sys.oracharbyte,
  COMBINEFUNC = sys.oracharbyte_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oracharbyte) (
  SFUNC = sys.oracharbyte_smaller,
  STYPE = sys.oracharbyte,
  COMBINEFUNC = sys.oracharbyte_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oravarcharchar) (
  SFUNC = sys.oravarchar_larger,
  STYPE = sys.oravarcharchar,
  COMBINEFUNC = sys.oravarchar_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oravarcharchar) (
  SFUNC = sys.oravarchar_smaller,
  STYPE = sys.oravarcharchar,
  COMBINEFUNC = sys.oravarchar_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oravarcharbyte) (
  SFUNC = sys.oravarchar_larger,
  STYPE = sys.oravarcharbyte,
  COMBINEFUNC = sys.oravarchar_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oravarcharbyte) (
  SFUNC = sys.oravarchar_smaller,
  STYPE = sys.oravarcharbyte,
  COMBINEFUNC = sys.oravarchar_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oradate) (
  SFUNC = sys.oradate_larger,
  STYPE = sys.oradate,
  COMBINEFUNC = sys.oradate_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oradate) (
  SFUNC = sys.oradate_smaller,
  STYPE = sys.oradate,
  COMBINEFUNC = sys.oradate_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oratimestamp) (
  SFUNC = sys.oratimestamp_larger,
  STYPE = sys.oratimestamp,
  COMBINEFUNC = sys.oratimestamp_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oratimestamp) (
  SFUNC = sys.oratimestamp_smaller,
  STYPE = sys.oratimestamp,
  COMBINEFUNC = sys.oratimestamp_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oratimestamptz) (
  SFUNC = sys.oratimestamptz_larger,
  STYPE = sys.oratimestamptz,
  COMBINEFUNC = sys.oratimestamptz_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oratimestamptz) (
  SFUNC = sys.oratimestamptz_smaller,
  STYPE = sys.oratimestamptz,
  COMBINEFUNC = sys.oratimestamptz_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.oratimestampltz) (
  SFUNC = sys.oratimestampltz_larger,
  STYPE = sys.oratimestampltz,
  COMBINEFUNC = sys.oratimestampltz_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.oratimestampltz) (
  SFUNC = sys.oratimestampltz_smaller,
  STYPE = sys.oratimestampltz,
  COMBINEFUNC = sys.oratimestampltz_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.yminterval) (
  SFUNC = sys.yminterval_larger,
  STYPE = sys.yminterval,
  COMBINEFUNC = sys.yminterval_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.yminterval) (
  SFUNC = sys.yminterval_smaller,
  STYPE = sys.yminterval,
  COMBINEFUNC = sys.yminterval_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.dsinterval) (
  SFUNC = sys.dsinterval_larger,
  STYPE = sys.dsinterval,
  COMBINEFUNC = sys.dsinterval_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.dsinterval) (
  SFUNC = sys.dsinterval_smaller,
  STYPE = sys.dsinterval,
  COMBINEFUNC = sys.dsinterval_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.number) (
  SFUNC = sys.number_larger,
  STYPE = sys.number,
  COMBINEFUNC = sys.number_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.number) (
  SFUNC = sys.number_smaller,
  STYPE = sys.number,
  COMBINEFUNC = sys.number_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.max(sys.binary_float) (
  SFUNC = sys.binary_float_larger,
  STYPE = sys.binary_float,
  COMBINEFUNC = sys.binary_float_larger,
  SORTOP = OPERATOR(sys.>),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.min(sys.binary_float) (
  SFUNC = sys.binary_float_smaller,
  STYPE = sys.binary_float,
  COMBINEFUNC = sys.binary_float_smaller,
  SORTOP = OPERATOR(sys.<),
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.avg(sys.number) (
  SFUNC = sys.number_avg_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_avg,
  COMBINEFUNC = pg_catalog.numeric_avg_combine,
  SERIALFUNC = pg_catalog.numeric_avg_serialize,
  DESERIALFUNC = pg_catalog.numeric_avg_deserialize,
  MSFUNC = sys.number_avg_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_avg,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.sum(sys.number) (
  SFUNC = sys.number_avg_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_sum,
  COMBINEFUNC = pg_catalog.numeric_avg_combine,
  SERIALFUNC = pg_catalog.numeric_avg_serialize,
  DESERIALFUNC = pg_catalog.numeric_avg_deserialize,
  MSFUNC = sys.number_avg_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_sum,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.var_pop(sys.number) (
  SFUNC = sys.number_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_var_pop,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = sys.number_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_var_pop,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.var_samp(sys.number) (
  SFUNC = sys.number_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_var_samp,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = sys.number_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_var_samp,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.stddev_pop(sys.number) (
  SFUNC = sys.number_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev_pop,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = sys.number_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev_pop,
  PARALLEL = SAFE
);

CREATE OR REPLACE AGGREGATE sys.stddev_samp(sys.number) (
  SFUNC = sys.number_accum,
  STYPE = internal,
  SSPACE = 128,
  FINALFUNC = sys.number_stddev_samp,
  COMBINEFUNC = pg_catalog.numeric_combine,
  SERIALFUNC = pg_catalog.numeric_serialize,
  DESERIALFUNC = pg_catalog.numeric_deserialize,
  MSFUNC = sys.number_accum,
  MINVFUNC = sys.number_accum_inv,
  MSTYPE = internal,
  MSSPACE = 128,
  MFINALFUNC = sys.number_stddev_samp,
  PARALLEL = SAFE
);

/* SQLERRM(number), which only PL/iSQL has */
CREATE FUNCTION sys.ora_sqlerrm(sys.number)
RETURNS text
AS 'MODULE_PATHNAME','ora_sqlerrm'
LANGUAGE C
STRICT
PARALLEL SAFE
IMMUTABLE;

CREATE FUNCTION sys.rowidtochar(rowid sys.rowid) RETURNS sys.oravarcharchar
LANGUAGE SQL
PARALLEL SAFE
STRICT
IMMUTABLE
RETURN CAST($1 AS sys.oravarcharchar);

CREATE FUNCTION sys.rowidtonchar(rowid sys.rowid) RETURNS sys.oravarcharchar
LANGUAGE SQL
PARALLEL SAFE
STRICT
IMMUTABLE
RETURN CAST($1 AS sys.oravarcharchar);

CREATE FUNCTION sys.chartorowid(string sys.oravarcharchar) RETURNS sys.rowid
LANGUAGE SQL
PARALLEL SAFE
STRICT
IMMUTABLE
RETURN CAST($1 AS sys.rowid);

/*
 * ROWID is converted to VARCHAR2 implicitly.  There is more than one function
 * LENGTH that accepts it then.
 */
CREATE FUNCTION sys.length(sys.rowid) RETURNS pg_catalog.int4
LANGUAGE SQL
PARALLEL SAFE
STRICT
IMMUTABLE
RETURN pg_catalog.length($1::pg_catalog.text);

CREATE FUNCTION sys.lengthb(sys.rowid) RETURNS pg_catalog.int4
LANGUAGE SQL
PARALLEL SAFE
STRICT
IMMUTABLE
RETURN pg_catalog.octet_length($1::pg_catalog.text);

/* TO_LOB, which converts a LONG or LONG RAW */
CREATE FUNCTION sys.to_lob(sys.long) RETURNS sys.clob
AS 'SELECT $1::pg_catalog.text::sys.clob'
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION sys.to_lob(sys.long_raw) RETURNS sys.blob
AS 'SELECT $1::pg_catalog.bytea::sys.blob'
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE;
