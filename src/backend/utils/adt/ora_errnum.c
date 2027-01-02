/*-------------------------------------------------------------------------
 *
 * ora_errnum.c
 *	  Messages of Oracle's errors
 *
 * Portions Copyright (c) 2026-2027, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/backend/utils/adt/ora_errnum.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_class.h"
#include "miscadmin.h"
#include "nodes/primnodes.h"
#include "parser/scansup.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/ora_compatible.h"
#include "utils/ora_errnum.h"
#include "utils/rls.h"

/*
 * Set while RAISE_APPLICATION_ERROR raises an error that is to be added to the
 * ones before it, instead of replacing them.
 */
bool		ora_keep_former_errors = false;

/* Without the names of objects, which SQLERRM(number) leaves out, too */
static const struct
{
	int			errnum;
	const char *message;
}			error_messages[] =
{
	{1, "unique constraint (.) violated"},
	{54, "resource busy and acquire with NOWAIT specified or timeout expired"},
	{60, "deadlock detected while waiting for resource"},
	{904, "invalid identifier"},
	{942, "table or view does not exist"},
	{955, "name is already used by an existing object"},
	{1001, "invalid cursor"},
	{1002, "fetch out of sequence"},
	{1012, "not logged on"},
	{1013, "user requested cancel of current operation"},
	{1017, "invalid username/password; logon denied"},
	{1031, "insufficient privileges"},
	{1086, "savepoint never established in this session or is invalid"},
	{1400, "cannot insert NULL"},
	{1403, "no data found"},
	{1410, "invalid ROWID"},
	{1422, "exact fetch returns more than requested number of rows"},
	{1427, "single-row subquery returns more than one row"},
	{1438, "value larger than specified precision allowed for this column"},
	{1476, "divisor is equal to zero"},
	{1722, "invalid number"},
	{2290, "check constraint (.) violated"},
	{2291, "integrity constraint (.) violated - parent key not found"},
	{2292, "integrity constraint (.) violated - child record found"},
	{4068, "existing state of packages has been discarded"},
	{4091, "table is mutating, trigger/function may not see it"},
	{6500, "PL/SQL: storage error"},
	{6501, "PL/SQL: program error"},
	{6502, "PL/SQL: numeric or value error"},
	{6504, "PL/SQL: Return types of Result Set variables or query do not match"},
	{6510, "PL/SQL: unhandled user-defined exception"},
	{6511, "PL/SQL: cursor already open"},
	{6519, "active autonomous transaction detected and rolled back"},
	{6530, "Reference to uninitialized composite"},
	{6531, "Reference to uninitialized collection"},
	{6532, "Subscript outside of limit"},
	{6533, "Subscript beyond count"},
	{6548, "no more rows needed"},
	{6592, "CASE not found while executing CASE statement"},
	{8177, "can't serialize access for this transaction"},
	{12899, "value too large for column"},
	{21560, "argument  is null, invalid, or out of range"},
	{22925, "operation would exceed maximum size allowed for a LOB"},
	{24381, "error(s) in array DML"},
};

/*
 * The message for an Oracle error number, given without its sign, or NULL if we
 * don't know it.
 */
const char *
ora_errnum_message(int errnum)
{
	for (int i = 0; i < lengthof(error_messages); i++)
	{
		if (error_messages[i].errnum == errnum)
			return error_messages[i].message;
	}

	return NULL;
}

/* A name as the data dictionary of Oracle has it */
static const char *
dictionary_name(const char *name)
{
	if (name != NULL && enable_case_switch &&
		identifier_case_switch == INTERCHANGE)
		return identifier_case_transform(name, strlen(name));
	return name ? name : "";
}

/*
 * errmsg() for a table that doesn't exist.  Like recent versions of Oracle, tell
 * the name.  The schema is only there if the statement has it.
 */
int
errmsg_undefined_relation(const char *schema, const char *name)
{
	if (compatible_db == ORA_PARSER)
	{
		if (schema)
			return errmsg("ORA-00942: table or view \"%s\".\"%s\" does not exist",
						  dictionary_name(schema), dictionary_name(name));
		return errmsg("ORA-00942: table or view \"%s\" does not exist",
					  dictionary_name(name));
	}
	if (schema)
		return errmsg("relation \"%s.%s\" does not exist", schema, name);
	return errmsg("relation \"%s\" does not exist", name);
}

/* The same for other kinds of relations.  pg_message is that of PostgreSQL. */
int
errmsg_undefined_object(char relkind, const char *schema, const char *name,
						const char *pg_message)
{
	switch (compatible_db == ORA_PARSER ? relkind : 0)
	{
		case RELKIND_RELATION:
		case RELKIND_VIEW:
			return errmsg_undefined_relation(schema, name);
		case RELKIND_SEQUENCE:
			return errmsg("ORA-02289: sequence \"%s\" does not exist",
						  dictionary_name(name));
		case RELKIND_INDEX:
			return errmsg("ORA-01418: specified index \"%s\" does not exist",
						  dictionary_name(name));
		case RELKIND_MATVIEW:
			return errmsg("ORA-12003: materialized view \"%s\" does not exist",
						  dictionary_name(name));
		default:
			return errmsg(pg_message, name);
	}
}

/*
 * Errors that name a column
 *
 * If a value doesn't fit into the column that INSERT, UPDATE or MERGE puts it
 * in, Oracle raises other errors than for a variable, and names the column.  But
 * the cast that finds this out doesn't know what it is for.  So the parser leaves
 * the column in the implicit cast, which is at the top of the expression.  "source"
 * is the expression without it, if the caller knows that.
 */
void
ora_set_target_column(Node *expr, Node *source, Oid relid, AttrNumber attnum)
{
	while (expr != source && IsA(expr, RelabelType))
		expr = (Node *) ((RelabelType *) expr)->arg;
	if (expr != source && IsA(expr, FuncExpr) &&
		((FuncExpr *) expr)->funcformat == COERCE_IMPLICIT_CAST)
	{
		((FuncExpr *) expr)->targetrelid = relid;
		((FuncExpr *) expr)->targetattnum = attnum;
	}
}

/* The same for the table of a view, when the rewriter replaces the view */
void
ora_move_target_column(Node *expr, Oid relid, AttrNumber attnum)
{
	while (expr != NULL && IsA(expr, RelabelType))
		expr = (Node *) ((RelabelType *) expr)->arg;
	if (expr != NULL && IsA(expr, FuncExpr) &&
		OidIsValid(((FuncExpr *) expr)->targetrelid))
	{
		((FuncExpr *) expr)->targetrelid = relid;
		((FuncExpr *) expr)->targetattnum = attnum;
	}
}

bool
ora_has_target_column(FunctionCallInfo fcinfo)
{
	Node	   *expr = fcinfo->flinfo ? fcinfo->flinfo->fn_expr : NULL;

	return expr != NULL && IsA(expr, FuncExpr) &&
		OidIsValid(((FuncExpr *) expr)->targetrelid);
}

static const char *
target_column_name(FunctionCallInfo fcinfo)
{
	FuncExpr   *expr = (FuncExpr *) fcinfo->flinfo->fn_expr;
	Oid			relid = expr->targetrelid;

	return psprintf("\"%s\".\"%s\".\"%s\"",
					dictionary_name(get_namespace_name_or_temp(get_rel_namespace(relid))),
					dictionary_name(get_rel_name(relid)),
					dictionary_name(get_attname(relid, expr->targetattnum, true)));
}

/*
 * May the message tell something about the value?  It isn't always the user's own:
 * it can come from a default, a generated column or a rule.  As for constraints,
 * that depends on the right to read the column.
 */
static bool
target_value_is_visible(FunctionCallInfo fcinfo)
{
	FuncExpr   *expr = (FuncExpr *) fcinfo->flinfo->fn_expr;
	Oid			relid = expr->targetrelid;

	return check_enable_rls(relid, InvalidOid, true) != RLS_ENABLED &&
		(pg_class_aclcheck(relid, GetUserId(), ACL_SELECT) == ACLCHECK_OK ||
		 pg_attribute_aclcheck(relid, expr->targetattnum, GetUserId(),
							   ACL_SELECT) == ACLCHECK_OK);
}

/*
 * Raise Oracle's error for a value that is too long, if it is for a column.
 * Otherwise the caller does that.  The numbers are those of bytes or characters,
 * like the length of the column.
 */
void
ora_check_column_length(FunctionCallInfo fcinfo, int actual, int maximum)
{
	if (!ora_has_target_column(fcinfo))
		return;
	ereport(ERROR,
			(errcode(ERRCODE_STRING_DATA_RIGHT_TRUNCATION),
			 target_value_is_visible(fcinfo) ?
			 errmsg("ORA-12899: value too large for column %s (actual: %d, maximum: %d)",
					target_column_name(fcinfo), actual, maximum) :
			 errmsg("ORA-12899: value too large for column %s (maximum: %d)",
					target_column_name(fcinfo), maximum)));
}

/* The same for a NUMBER with too many digits before the decimal point */
void
ora_column_precision_error(FunctionCallInfo fcinfo, const char *value,
						   int precision, int scale)
{
	ereport(ERROR,
			(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
			 target_value_is_visible(fcinfo) ?
			 errmsg("ORA-01438: value %s greater than specified precision (%d, %d) for column %s",
					value, precision, scale, target_column_name(fcinfo)) :
			 errmsg("ORA-01438: value greater than specified precision (%d, %d) for column %s",
					precision, scale, target_column_name(fcinfo))));
}
