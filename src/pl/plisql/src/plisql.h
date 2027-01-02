/*-------------------------------------------------------------------------
 *
 * plisql.h		- Definitions for the PL/iSQL
 *			  procedural language
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/pl/plisql/src/plisql.h
 *
 * add the file for requirement "SQL PARSER"
 *
 *-------------------------------------------------------------------------
 */

#ifndef PLISQL_H
#define PLISQL_H

#include "access/xact.h"
#include "commands/event_trigger.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "nodes/parsenodes.h"
#include "utils/expandedrecord.h"
#include "parser/parse_ora_condcomp.h"
#include "utils/ora_lob.h"
#include "utils/packagecache.h"
#include "utils/typcache.h"

#include "pl_collection.h"

/**********************************************************************
 * Definitions
 **********************************************************************/

/* define our text domain for translations */
#undef TEXTDOMAIN
#define TEXTDOMAIN PG_TEXTDOMAIN("plisql")

#undef _
#define _(x) dgettext(TEXTDOMAIN, x)

/*
 * Compiler's namespace item types
 */
typedef enum PLiSQL_nsitem_type
{
	PLISQL_NSTYPE_LABEL,		/* block label */
	PLISQL_NSTYPE_VAR,			/* scalar variable */
	PLISQL_NSTYPE_REC,			/* composite variable */
	PLISQL_NSTYPE_ROWTYPE,		/* TYPE ... IS RECORD declaration */
	PLISQL_NSTYPE_TBLTYPE,		/* TYPE ... IS TABLE OF / VARRAY declaration */
	PLISQL_NSTYPE_CURTYPE,		/* TYPE ... IS REF CURSOR declaration */
	PLISQL_NSTYPE_SUBTYPE,		/* SUBTYPE ... IS declaration */
	PLISQL_NSTYPE_SUBPROC_FUNC, /* subproc function */
	PLISQL_NSTYPE_SUBPROC_PROC	/* subproc proc */
}			PLiSQL_nsitem_type;

/*
 * A PLISQL_NSTYPE_LABEL stack entry must be one of these types
 */
typedef enum PLiSQL_label_type
{
	PLISQL_LABEL_BLOCK,			/* DECLARE/BEGIN block */
	PLISQL_LABEL_LOOP,			/* looping construct */
	PLISQL_LABEL_OTHER			/* anything else */
}			PLiSQL_label_type;

/*
 * Datum array node types
 */
typedef enum PLiSQL_datum_type
{
	PLISQL_DTYPE_VAR,
	PLISQL_DTYPE_ROW,
	PLISQL_DTYPE_REC,
	PLISQL_DTYPE_RECFIELD,
	PLISQL_DTYPE_PROMISE,
	PLISQL_DTYPE_PACKAGE_DATUM,
	PLISQL_DTYPE_EXCEPTION,
}			PLiSQL_datum_type;

/*
 * DTYPE_PROMISE datums have these possible ways of computing the promise
 */
typedef enum PLiSQL_promise_type
{
	PLISQL_PROMISE_NONE = 0,	/* not a promise, or promise satisfied */
	PLISQL_PROMISE_TG_NAME,
	PLISQL_PROMISE_TG_WHEN,
	PLISQL_PROMISE_TG_LEVEL,
	PLISQL_PROMISE_TG_OP,
	PLISQL_PROMISE_TG_RELID,
	PLISQL_PROMISE_TG_TABLE_NAME,
	PLISQL_PROMISE_TG_TABLE_SCHEMA,
	PLISQL_PROMISE_TG_NARGS,
	PLISQL_PROMISE_TG_ARGV,
	PLISQL_PROMISE_TG_EVENT,
	PLISQL_PROMISE_TG_TAG,
	/* the following exist only in Oracle-style triggers */
	PLISQL_PROMISE_INSERTING,
	PLISQL_PROMISE_UPDATING,
	PLISQL_PROMISE_DELETING,
	PLISQL_PROMISE_UPDATED_COLUMNS
}			PLiSQL_promise_type;

/*
 * Tells whether a record is a row of an Oracle-style trigger, whose columns
 * cannot always be changed
 */
typedef enum PLiSQL_trigrec_type
{
	PLISQL_TRIGREC_NONE = 0,	/* any other record */
	PLISQL_TRIGREC_NEW,
	PLISQL_TRIGREC_NEW_READONLY,	/* the event or timing forbids changes */
	PLISQL_TRIGREC_OLD
}			PLiSQL_trigrec_type;

/*
 * Variants distinguished in PLiSQL_type structs
 */
typedef enum PLiSQL_type_type
{
	PLISQL_TTYPE_SCALAR,		/* scalar types and domains */
	PLISQL_TTYPE_REC,			/* composite types, including RECORD */
	PLISQL_TTYPE_PSEUDO			/* pseudotypes */
}			PLiSQL_type_type;

/*
 * Execution tree node types
 */
typedef enum PLiSQL_stmt_type
{
	PLISQL_STMT_BLOCK,
	PLISQL_STMT_ASSIGN,
	PLISQL_STMT_IF,
	PLISQL_STMT_CASE,
	PLISQL_STMT_LOOP,
	PLISQL_STMT_WHILE,
	PLISQL_STMT_FORI,
	PLISQL_STMT_FORS,
	PLISQL_STMT_FORC,
	PLISQL_STMT_FOREACH_A,
	PLISQL_STMT_EXIT,
	PLISQL_STMT_RETURN,
	PLISQL_STMT_RETURN_NEXT,
	PLISQL_STMT_RETURN_QUERY,
	PLISQL_STMT_RAISE,
	PLISQL_STMT_ASSERT,
	PLISQL_STMT_EXECSQL,
	PLISQL_STMT_DYNEXECUTE,
	PLISQL_STMT_DYNFORS,
	PLISQL_STMT_GETDIAG,
	PLISQL_STMT_OPEN,
	PLISQL_STMT_FETCH,
	PLISQL_STMT_CLOSE,
	PLISQL_STMT_PERFORM,
	PLISQL_STMT_CALL,
	PLISQL_STMT_COMMIT,
	PLISQL_STMT_ROLLBACK,
	PLISQL_STMT_SAVEPOINT,
	PLISQL_STMT_ROLLBACK_TO,
	PLISQL_STMT_LABEL,
	PLISQL_STMT_GOTO,
	PLISQL_STMT_COLL_ASSIGN,
	PLISQL_STMT_COLL_METHOD,
	PLISQL_STMT_COLL_COPY,
	PLISQL_STMT_ELEMENT_TARGET,
	PLISQL_STMT_FORALL,
	PLISQL_STMT_PIPE_ROW
}			PLiSQL_stmt_type;

/*
 * Execution node return codes
 */
enum
{
	PLISQL_RC_OK, PLISQL_RC_EXIT, PLISQL_RC_RETURN, PLISQL_RC_CONTINUE,
	PLISQL_RC_GOTO,
	PLISQL_RC_BULK_ERROR		/* FORALL ... SAVE EXCEPTIONS had errors, or
								 * PIPE ROW needs no more rows; see
								 * PLiSQL_execstate.bulk_error */
};

/*
 * GET DIAGNOSTICS information items
 */
typedef enum PLiSQL_getdiag_kind
{
	PLISQL_GETDIAG_ROW_COUNT,
	PLISQL_GETDIAG_ROUTINE_OID,
	PLISQL_GETDIAG_CONTEXT,
	PLISQL_GETDIAG_ERROR_CONTEXT,
	PLISQL_GETDIAG_ERROR_DETAIL,
	PLISQL_GETDIAG_ERROR_HINT,
	PLISQL_GETDIAG_RETURNED_SQLSTATE,
	PLISQL_GETDIAG_COLUMN_NAME,
	PLISQL_GETDIAG_CONSTRAINT_NAME,
	PLISQL_GETDIAG_DATATYPE_NAME,
	PLISQL_GETDIAG_MESSAGE_TEXT,
	PLISQL_GETDIAG_TABLE_NAME,
	PLISQL_GETDIAG_SCHEMA_NAME
}			PLiSQL_getdiag_kind;

/*
 * RAISE statement options
 */
typedef enum PLiSQL_raise_option_type
{
	PLISQL_RAISEOPTION_ERRCODE,
	PLISQL_RAISEOPTION_MESSAGE,
	PLISQL_RAISEOPTION_DETAIL,
	PLISQL_RAISEOPTION_HINT,
	PLISQL_RAISEOPTION_COLUMN,
	PLISQL_RAISEOPTION_CONSTRAINT,
	PLISQL_RAISEOPTION_DATATYPE,
	PLISQL_RAISEOPTION_TABLE,
	PLISQL_RAISEOPTION_SCHEMA
}			PLiSQL_raise_option_type;

/*
 * Behavioral modes for plpgsql variable resolution
 */
typedef enum PLiSQL_resolve_option
{
	PLISQL_RESOLVE_ERROR,		/* throw error if ambiguous */
	PLISQL_RESOLVE_VARIABLE,	/* prefer plpgsql var to table column */
	PLISQL_RESOLVE_COLUMN		/* prefer table column to plpgsql var, as
								 * Oracle does; the default */
}			PLiSQL_resolve_option;

/*
 * Does an error that is handled undo only the statement that failed?  This is
 * what a routine itself says; the default is the setting of the session.
 */
typedef enum PLiSQL_statement_rollback
{
	PLISQL_STATEMENT_ROLLBACK_DEFAULT,
	PLISQL_STATEMENT_ROLLBACK_ON,
	PLISQL_STATEMENT_ROLLBACK_OFF,
}			PLiSQL_statement_rollback;

typedef enum PLiSQL_rwopt
{
	PLISQL_RWOPT_UNKNOWN = 0,	/* applicability not determined yet */
	PLISQL_RWOPT_NOPE,			/* cannot do any optimization */
	PLISQL_RWOPT_TRANSFER,		/* transfer the old value into expr state */
	PLISQL_RWOPT_INPLACE,		/* pass value as R/W to top-level function */
}			PLiSQL_rwopt;

/**********************************************************************
 * Node and structure definitions
 **********************************************************************/

/* forward reference; full definition follows further down this file */
struct PLiSQL_tbl_type;

/*
 * Postgres data type
 */
typedef struct PLiSQL_type
{
	char	   *typname;		/* (simple) name of the type */
	Oid			typoid;			/* OID of the data type */
	PLiSQL_type_type ttype;		/* PLISQL_TTYPE_ code */
	int16		typlen;			/* stuff copied from its pg_type entry */
	bool		typbyval;
	char		typtype;
	Oid			collation;		/* from pg_type, but can be overridden */
	bool		typisarray;		/* is "true" array, or domain over one */
	int32		atttypmod;		/* typmod (taken from someplace else) */
	bool		notnull;		/* the type is built by variable%type, isnull
								 * or notnull of the variable */
	TypeName   *pctrowtypname;	/* type name only for the types that use %TYPE
								 * or %ROWTYPE */
	/* Remaining fields are used only for named composite types (not RECORD) */
	TypeName   *origtypname;	/* type name as written by user */
	TypeCacheEntry *tcache;		/* typcache entry for composite type */
	uint64		tupdesc_id;		/* last-seen tupdesc identifier */

	/*
	 * Set only when this type was resolved from a "TYPE ... IS TABLE OF /
	 * VARRAY" declaration (PLISQL_NSTYPE_TBLTYPE); NULL for every other
	 * type, including a plain array type declared directly (e.g. "int[]").
	 * Lets later compile-time hooks (dot-method resolution, coll(i)
	 * indexing, the type-name constructor) recognize a genuine declared
	 * collection and recover its kind/bound/element type.
	 */
	struct PLiSQL_tbl_type *tbltype;

	/*
	 * For a type declared with "TYPE ... IS REF CURSOR RETURN rowtype", what
	 * the rows of the query must look like; otherwise NULL.
	 */
	struct PLiSQL_type *cursor_rowtype;

	/*
	 * The "TYPE ... IS RECORD" declaration that this type was resolved from,
	 * which has the default values and the constraints of the fields; NULL for
	 * every other type, including cursor%ROWTYPE.
	 */
	struct PLiSQL_row *rectype;

	/* The remaining fields are for subtypes, see pl_subtype.c */
	bool		is_subtype;		/* from a SUBTYPE declaration? */
	char	   *unsized_name;	/* how the type was written, if a length or
								 * precision can be added to it; else NULL */
	bool		has_range;		/* RANGE range_low .. range_high? */
	int32		range_low;
	int32		range_high;
}			PLiSQL_type;

/* What is a value assigned to?  This is for error messages. */
typedef enum PLiSQL_target_kind
{
	PLISQL_TARGET_VARIABLE,
	PLISQL_TARGET_FIELD,
	PLISQL_TARGET_ELEMENT,
	PLISQL_TARGET_SUBSCRIPT,	/* the name is that of the variable */
	PLISQL_TARGET_RESULT
} PLiSQL_target_kind;

/*
 * SQL Query to plan and execute
 */
typedef struct PLiSQL_expr
{
	char	   *query;			/* query string, verbatim from function body */
	RawParseMode parseMode;		/* raw_parser() mode to use */
	struct PLiSQL_function *func;	/* function containing this expr */
	struct PLiSQL_nsitem *ns;	/* namespace chain visible to this expr */

	/*
	 * These fields are used to help optimize assignments to expanded-datum
	 * variables.  If this expression is the source of an assignment to a
	 * simple variable, target_param holds that variable's dno (else it's -1),
	 * and target_is_local indicates whether the target is declared inside the
	 * closest exception block containing the assignment
	 */
	int			target_param;	/* dno of assign target, or -1 if none */
	bool		target_is_local;	/* is it within nearest exception block? */

	/*
	 * Is this the query of a cursor or loop, whose columns are NUMBERs?  See
	 * parse_ora_columns.c.  This is decided when the routine is compiled, since
	 * the records get their types then.
	 */
	bool		defines_number_columns;

	/*
	 * The collection types of what the result columns are assigned to, with
	 * NULL for anything else, or NIL if there is no collection among them
	 */
	List	   *target_tbltypes;

	/*
	 * Fields above are set during plpgsql parsing.  Remaining fields are left
	 * as zeroes/NULLs until we first parse/plan the query.
	 */
	SPIPlanPtr	plan;			/* plan, or NULL if not made yet */
	Bitmapset  *paramnos;		/* all dnos referenced by this query */
	Bitmapset  *collparamnos;	/* those with PLISQL_PARAM_COLLECTION_VALUE */
	int			coll_param_base;	/* see PLISQL_PARAM_COLLECTION_VALUE */
	List	   *element_targets;	/* PLiSQL_element_targets in the query */
	int			subscript_level;	/* > 0 while the parser is in a subscript */

	/* only valid during the first analysis of the query, see pl_colltype.c */
	List	   *constructors;
	MemoryContext constructor_cxt;

	/* fields for "simple expression" fast-path execution: */
	Expr	   *expr_simple_expr;	/* NULL means not a simple expr */
	Oid			expr_simple_type;	/* result type Oid, if simple */
	int32		expr_simple_typmod; /* result typmod, if simple */
	bool		expr_simple_mutable;	/* true if simple expr is mutable */

	/*
	 * expr_rwopt tracks whether we have determined that assignment to a
	 * read/write expanded object (stored in the target_param datum) can be
	 * optimized by passing it to the expr as a read/write expanded-object
	 * pointer.  If so, expr_rw_param identifies the specific Param that
	 * should emit a read/write pointer; any others will emit read-only
	 * pointers.
	 */
	PLiSQL_rwopt expr_rwopt;	/* can we apply R/W optimization? */
	Param	   *expr_rw_param;	/* read/write Param within expr, if any */

	/*
	 * If the expression was ever determined to be simple, we remember its
	 * CachedPlanSource and CachedPlan here.  If expr_simple_plan_lxid matches
	 * current LXID, then we hold a refcount on expr_simple_plan in the
	 * current transaction.  Otherwise we need to get one before re-using it.
	 */
	CachedPlanSource *expr_simple_plansource;	/* extracted from "plan" */
	CachedPlan *expr_simple_plan;	/* extracted from "plan" */
	LocalTransactionId expr_simple_plan_lxid;

	/*
	 * if expr is simple AND prepared in current transaction,
	 * expr_simple_state and expr_simple_in_use are valid. Test validity by
	 * seeing if expr_simple_lxid matches current LXID.  (If not,
	 * expr_simple_state probably points at garbage!)
	 */
	ExprState  *expr_simple_state;	/* eval tree for expr_simple_expr */
	bool		expr_simple_in_use; /* true if eval tree is active */
	LocalTransactionId expr_simple_lxid;

	/*
	 * The privileges on functions are checked when expr_simple_state is made,
	 * so another user can't use it, unless there is nothing to check.
	 */
	bool		expr_simple_has_func;	/* does it call functions? */
	Oid			expr_simple_userid; /* user who made expr_simple_state */
}			PLiSQL_expr;

/*
 * Generic datum array item
 *
 * PLiSQL_datum is the common supertype for PLiSQL_var, PLiSQL_row,
 * PLiSQL_rec, and PLiSQL_recfield.
 */
typedef struct PLiSQL_datum
{
	PLiSQL_datum_type dtype;
	int			dno;
	Oid			pkgoid;			/* package whose state this is part of, or
								 * InvalidOid (also for the parameters and
								 * variables of the routines of a package) */
}			PLiSQL_datum;

/*
 * Scalar or composite variable
 *
 * The variants PLiSQL_var, PLiSQL_row, and PLiSQL_rec share these
 * fields.
 */
typedef struct PLiSQL_variable
{
	PLiSQL_datum_type dtype;
	int			dno;
	Oid			pkgoid;
	char	   *refname;
	int			lineno;
	bool		isconst;
	bool		notnull;
	PLiSQL_expr *default_val;
	bool		no_init;		/* stands for a field of a record type or a cursor
								 * parameter: not set to null or its default
								 * value when its block starts */
}			PLiSQL_variable;

typedef enum PLiSQL_cursor_attribute_kind
{
	PLISQL_CURSOR_ATTRIBUTE_NONE,
	PLISQL_CURSOR_ISOPEN,
	PLISQL_CURSOR_FOUND,
	PLISQL_CURSOR_NOTFOUND,
	PLISQL_CURSOR_ROWCOUNT,
	PLISQL_CURSOR_BULK_ROWCOUNT,
	PLISQL_CURSOR_BULK_EXCEPTIONS,
	/* not of a cursor, but computed in the same way */
	PLISQL_SQLCODE,
	PLISQL_SQLERRM
} PLiSQL_cursor_attribute_kind;

/*
 * The LOBs of tables that a value has, see pl_lob.c.  "field" is the position
 * of the field of a record, not counting dropped ones, or 0 for the value
 * itself.  PLISQL_LOB_ANY_FIELD means that we know of a LOB, but not where.
 */
#define PLISQL_LOB_ANY_FIELD	(-1)

typedef struct PLiSQL_lob_ref
{
	int			field;
	OraLobVar	lob;
} PLiSQL_lob_ref;

typedef struct PLiSQL_lobs
{
	int			nrefs;
	PLiSQL_lob_ref refs[FLEXIBLE_ARRAY_MEMBER];
} PLiSQL_lobs;

/*
 * Scalar variable
 *
 * DTYPE_VAR and DTYPE_PROMISE datums both use this struct type.
 * A PROMISE datum works exactly like a VAR datum for most purposes,
 * but if it is read without having previously been assigned to, then
 * a special "promised" value is computed and assigned to the datum
 * before the read is performed.  This technique avoids the overhead of
 * computing the variable's value in cases where we expect that many
 * functions will never read it.
 */
typedef struct PLiSQL_var
{
	PLiSQL_datum_type dtype;
	int			dno;
	Oid			pkgoid;
	char	   *refname;
	int			lineno;
	bool		isconst;
	bool		notnull;
	PLiSQL_expr *default_val;
	bool		no_init;
	/* end of PLiSQL_variable fields */

	PLiSQL_type *datatype;
	bool		is_cursor;		/* is that refcursor?  For when "datatype" can
								 * be free already */

	/*
	 * Variables declared as CURSOR FOR <query> are mostly like ordinary
	 * scalar variables of type refcursor, but they have these additional
	 * properties:
	 */
	PLiSQL_expr *cursor_explicit_expr;
	int			cursor_explicit_argrow;
	int			cursor_options;
	struct PLiSQL_cursor_rowdesc *cursor_rowdesc;	/* if %ROWTYPE is used */

	char		info;			/* record the argument mode which may be IN,
								 * OUT or IN OUT. If variable is built in
								 * plisql block locally, it is empty */

	/* Fields below here can change at runtime */

	Datum		value;
	bool		isnull;
	bool		freeval;
	PLiSQL_lobs *lobs;			/* if it is a CLOB or BLOB of a table */
	OraLobBuffer *lob_buffer;	/* if DBMS_LOB can change value in place */

	/*
	 * Collection variables (datatype->tbltype != NULL) keep their
	 * authoritative value HERE, not in "value".
	 *
	 *		isnull == true
	 *			=>	collection == NULL, value == 0
	 *		collection != NULL
	 *			=>	it is authoritative, and value is its flat cache
	 *		collection == NULL && !isnull
	 *			=>	value is a plain elem[] that has not been imported yet
	 *
	 * The third state should now be unreachable: assignment and argument
	 * binding both install a collection, and every other arrival path --
	 * INTO, FOR-loop and FOREACH stores, cursor fetches, subprogram
	 * global-variable propagation -- routes through one of them.  It is
	 * still described here because it is what a newly added arrival path
	 * would produce, and exec_eval_datum() asserts against it rather than
	 * importing on demand: such a path would have bypassed the declaration
	 * metadata that says what kind of collection this is.
	 *
	 * What must never happen is a STALE collection, and that holds by
	 * construction: assign_simple_var() -- the single mechanism for
	 * assignment to a simple variable -- drops an attached collection, so
	 * any assignment that bypasses the collection path also destroys the
	 * representation it bypassed.  The one place that tears variable
	 * storage down without going through it, plisql_package_reset_context(),
	 * calls plisql_var_collection_clear() for the same reason.
	 *
	 * "value" holds the densified, SQL-visible elem[] form of the same
	 * collection: a CACHE, never an independent value.  It is borrowed from
	 * the collection object (see plisql_collection_flatten_sql(), which
	 * allocates in the object's own context), so freeval is false for it and
	 * it lives exactly as long as the collection does.
	 *
	 * collection_flat_valid says whether "value" still reflects
	 * "collection".  Anything that mutates the collection in place must
	 * clear it; anything that hands "value" to a consumer must refresh it
	 * first.  Only ONE of the two is authoritative -- do not let them drift
	 * into two independent values.
	 *
	 * WHY A CACHE AND NOT A REPLACEMENT.  var->value is read by an open set
	 * of generic consumers that all expect the DECLARED elem[] type:
	 * exec_eval_datum() alone feeds cursors, RAISE, dynamic SQL and CALL,
	 * and OUT parameters are copied back by packing var->value into a tuple.
	 * Storing an expanded collection in "value" hands those consumers an
	 * expanded datum whose declared type is an array, which array code casts
	 * on declared type alone; when it does not trip ea_magic it silently
	 * reads the internal flat form as an array header.  Keeping "value"
	 * permanently valid as elem[] is what lets those paths stay untouched.
	 *
	 * OWNERSHIP.  The object is created under plisql_datum_context(), that
	 * is the main context of the routine that declares the variable, or the
	 * package context when pkgoid is valid, and is owned by this
	 * PLiSQL_var.  PLiSQL_var is shallow-copied with memcpy for each
	 * execution (copy_plisql_datums), so the copy must NOT inherit the
	 * pointer: two structs pointing at one object would have the first
	 * assignment free what the other still holds.  Local collection
	 * variables therefore start each execution with no representation and
	 * build one on first assignment.  Variables of a package or an enclosing
	 * routine are shared by reference rather than copied, so their objects
	 * stay owned by the context of the package or of that routine.
	 */
	PLiSQL_expanded_collection *collection;
	bool		collection_flat_valid;

	/*
	 * The promise field records which "promised" value to assign if the
	 * promise must be honored.  If it's a normal variable, or the promise has
	 * been fulfilled, this is PLISQL_PROMISE_NONE.
	 */
	PLiSQL_promise_type promise;

	/* 内部只读变量按源游标编号读取当前属性值。 */
	PLiSQL_cursor_attribute_kind cursor_attribute;
	int			cursor_attr_dno;	/* -1 for the implicit cursor, SQL */
}			PLiSQL_var;

/*
 * Row variable - this represents one or more variables that are listed in an
 * INTO clause, FOR-loop targetlist, cursor argument list, etc.  We also use
 * a row to represent a function's OUT parameters when there's more than one.
 *
 * Note that there's no way to name the row as such from PL/pgSQL code,
 * so many functions don't need to support these.
 *
 * That also means that there's no real name for the row variable, so we
 * conventionally set refname to "(unnamed row)".  We could leave it NULL,
 * but it's too convenient to be able to assume that refname is valid in
 * all variants of PLiSQL_variable.
 *
 * isconst, notnull, and default_val are unsupported (and hence
 * always zero/null) for a row.  The member variables of a row should have
 * been checked to be writable at compile time, so isconst is correctly set
 * to false.  notnull and default_val aren't applicable.
 */
typedef struct PLiSQL_row
{
	PLiSQL_datum_type dtype;
	int			dno;
	Oid			pkgoid;
	char	   *refname;
	int			lineno;
	bool		isconst;
	bool		notnull;
	PLiSQL_expr *default_val;
	bool		no_init;
	/* end of PLiSQL_variable fields */

	/*
	 * rowtupdesc is only set up if we might need to convert the row into a
	 * composite datum, which currently only happens for OUT parameters.
	 * Otherwise it is NULL.
	 */
	TupleDesc	rowtupdesc;

	int			nfields;
	char	  **fieldnames;
	int		   *varnos;

	/* set if the row receives the OUT arguments of a call */
	bool		is_call_args;

	/*
	 * Default values of the fields of a "TYPE ... IS RECORD" declaration, or
	 * of the parameters of a cursor: an array with NULL for those that have
	 * none, or NULL.  They are not in the variables that varnos points to,
	 * because those get initialized along with the block.
	 */
	PLiSQL_expr **defaults;

	/* These are only for declarations of types. */
	PLiSQL_type **fieldtypes;
	bool		has_defaults;	/* any defaults, also of nested records? */
	bool		constrained;	/* any constraints of fields or elements? */
	bool		first_is_done;	/* assignments skip the first variable */
}			PLiSQL_row;

/*
 * PLiSQL_tbl_kind is defined in pl_collection.h, which this file includes:
 * the collection runtime needs it and must not depend on the compiler's own
 * structures, so it lives on the runtime-facing side of that boundary.
 */

/*
 * Collection type declaration: "TYPE t IS TABLE OF elem" or
 * "TYPE t IS VARRAY(n) OF elem", declared in a DECLARE section or a
 * package spec/body.
 *
 * Phase 1 represents the collection as an ordinary PostgreSQL array type
 * (elem[]).  A variable of the type is therefore just an array-typed
 * scalar, so declaration, parameter passing, %TYPE, RETURN and
 * package-qualified / cross-package resolution all work through the
 * existing machinery with no executor changes.  Oracle surface syntax
 * (coll(i), constructors, collection methods) and associative arrays
 * ("INDEX BY") are later phases.
 *
 * Like a "TYPE ... IS RECORD" declaration, this is recorded as a datum so
 * the namespace can point at it, but it is not a variable: the embedded
 * PLiSQL_row (which must stay first) is left empty and tagged
 * PLISQL_DTYPE_ROW so the runtime datum walkers that special-case
 * PLISQL_DTYPE_ROW treat it as an inert, read-only row.  The real
 * discriminator is the namespace item type PLISQL_NSTYPE_TBLTYPE, which
 * lookup code checks before ever casting to this struct.
 */
typedef struct PLiSQL_tbl_type
{
	PLiSQL_row	row;			/* must be first; dtype == PLISQL_DTYPE_ROW */

	char		tbl_kind;		/* a PLiSQL_tbl_kind value */
	int32		varray_limit;	/* declared max size for VARRAY, else -1 */
	Oid			elemtypoid;		/* element type OID */
	int32		elemtypmod;		/* element typmod */
	Oid			elemcollation;	/* element collation, if any */
	Oid			arraytypoid;	/* resolved elem[] type OID */
	int32		arraytypmod;	/* typmod carried by the array type */
	Oid			keytypoid;		/* subscript type of an associative array */
	int32		keytypmod;
	Oid			schematypoid;	/* type made by CREATE TYPE, else InvalidOid */
	PLiSQL_type *elemtype;		/* element type as declared, with its
								 * constraints and default values.  For a
								 * collection type declared in PL/iSQL, its
								 * typoid is not elemtypoid, see
								 * pl_collection.h. */
	PLiSQL_type *keytype;		/* the same for the subscripts */

	/* This is made when it is first needed. */
	PLiSQL_coll_meta *meta;
}			PLiSQL_tbl_type;

/*
 * Subtype declaration: "SUBTYPE t IS type"
 */
typedef struct PLiSQL_subtype
{
	PLiSQL_row	row;			/* must be first; dtype == PLISQL_DTYPE_ROW */

	PLiSQL_type *type;
}			PLiSQL_subtype;

/*
 * Cursor type declaration: "TYPE t IS REF CURSOR [RETURN rowtype]"
 *
 * A variable of the type is a variable of type refcursor.  Like a collection
 * type, the declaration is an empty row, only there for the namespace.
 */
typedef struct PLiSQL_cursor_type
{
	PLiSQL_row	row;			/* must be first; dtype == PLISQL_DTYPE_ROW */

	PLiSQL_type *rowtype;		/* NULL if there is no RETURN */
}			PLiSQL_cursor_type;

/*
 * The row type of an explicit cursor, see pl_cursor_rowtype.c
 */
typedef struct PLiSQL_cursor_rowdesc
{
	PLiSQL_var *cursor;
	int32		typmod;			/* the type is RECORD with this typmod */
	struct CachedPlanSource *plansource;	/* the analyzed query */
	bool		changed;		/* no longer valid? */
}			PLiSQL_cursor_rowdesc;

/*
 * Record variable (any composite type, including RECORD)
 */
typedef struct PLiSQL_rec
{
	PLiSQL_datum_type dtype;
	int			dno;
	Oid			pkgoid;
	char	   *refname;
	int			lineno;
	bool		isconst;
	bool		notnull;
	PLiSQL_expr *default_val;
	bool		no_init;
	/* end of PLiSQL_variable fields */

	/*
	 * Note: for non-RECORD cases, we may from time to time re-look-up the
	 * composite type, using datatype->origtypname.  That can result in
	 * changing rectypeid.
	 */

	PLiSQL_type *datatype;		/* can be NULL, if rectypeid is RECORDOID */
	Oid			rectypeid;		/* declared type of variable */
	/* RECFIELDs for this record are chained together for easy access */
	int			firstfield;		/* dno of first RECFIELD, or -1 if none */

	char		info;			/* record the argument mode which may be IN,
								 * OUT or IN OUT. If variable is built in
								 * plisql block locally, it is empty */

	/* Fields below here can change at runtime */

	PLiSQL_trigrec_type trigrec;	/* is this a row of a trigger? */

	/* We always store record variables as "expanded" records */
	ExpandedRecordHeader *erh;

	List	   *field_colls;	/* of PLiSQL_field_coll; see there */
	PLiSQL_lobs *lobs;			/* fields with a CLOB or BLOB of a table;
								 * allocated with erh */
}			PLiSQL_rec;

/*
 * The expanded form of a collection in a field of a record variable, or the
 * open record (see pl_open_record.c) if it is a record.  It is kept, as making
 * it for each access to an element would be expensive.  It is valid if version
 * is the er_version of the record.  After a change of it the field is pending
 * in the record, which gets the value when it is needed.
 */
typedef struct PLiSQL_field_coll
{
	int			fieldno;		/* datum number of the RECFIELD */
	int			fnumber;		/* number of the field, once it is changed */
	uint64		version;
	Oid			typoid;			/* what meta is for */
	PLiSQL_coll_meta meta;
	PLiSQL_expanded_collection *coll;	/* NULL if it is a NULL value */
	PLiSQL_open_record *open;
}			PLiSQL_field_coll;

/*
 * Field in record
 */
typedef struct PLiSQL_recfield
{
	PLiSQL_datum_type dtype;
	int			dno;
	/* end of PLiSQL_datum fields */

	Oid			pkgoid;

	char	   *fieldname;		/* name of field */
	int			recparentno;	/* dno of parent record */
	int			nextfield;		/* dno of next child, or -1 if none */
	uint64		rectupledescid; /* record's tupledesc ID as of last lookup */
	ExpandedRecordFieldInfo finfo;	/* field's attnum and type info */
	/* if rectupledescid == INVALID_TUPLEDESC_IDENTIFIER, finfo isn't valid */
}			PLiSQL_recfield;

/*
 * A path to an element of a collection, or to a field of a record at any
 * depth: "coll(i)", "rec.coll(i)(j).field".  It starts at a collection variable
 * or at a field of a record variable.
 */
typedef struct PLiSQL_path_step
{
	char	   *fieldname;		/* NULL if it is a subscript */
	PLiSQL_expr *subscript;
	PLiSQL_type *type;			/* declared type of what it leads to */
}			PLiSQL_path_step;

typedef struct PLiSQL_path
{
	char	   *refname;		/* as it is written, for messages */
	int			varno;
	PLiSQL_type *basetype;		/* declared type of varno */
	int			nsteps;			/* can be 0 */
	PLiSQL_path_step *steps;
	PLiSQL_type *type;			/* declared type of the whole path */
}			PLiSQL_path;

/*
 * A path that a statement assigns to other than by ":=", such as in "INTO
 * coll(i)" or as an OUT argument.  The statement uses a hidden variable, whose
 * value is then assigned to the path.  The subscripts are evaluated once,
 * before the statement.
 */
typedef struct PLiSQL_element_target
{
	PLiSQL_path *path;
	int			varno;			/* the hidden variable */
	int			location;		/* of the path in the query, or -1 */
	bool		copyin;			/* also an input, so it must have a value */
	bool		is_input;		/* only an input, so this is not needed */
}			PLiSQL_element_target;

/*
 * Item in the compilers namespace tree
 */
typedef struct PLiSQL_nsitem
{
	PLiSQL_nsitem_type itemtype;

	/*
	 * For labels, itemno is a value of enum PLiSQL_label_type. For other
	 * itemtypes, itemno is the associated PLiSQL_datum's dno.
	 */
	int			itemno;
	struct PLiSQL_nsitem *prev;
	List	   *subprocfunc;
	char		name[FLEXIBLE_ARRAY_MEMBER];	/* nul-terminated string */
}			PLiSQL_nsitem;

/*
 * Generic execution node
 */
typedef struct PLiSQL_stmt
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;

	/*
	 * Unique statement ID in this function (starting at 1; 0 is invalid/not
	 * set).  This can be used by a profiler as the index for an array of
	 * per-statement metrics.
	 */
	unsigned int stmtid;
}			PLiSQL_stmt;

/*
 * One EXCEPTION condition name
 */
typedef struct PLiSQL_condition
{
	int			sqlerrstate;	/* SQLSTATE code, or PLISQL_OTHERS */
	int			errnum;			/* Oracle error number, or 0 */
	uint64		exception_id;	/* user-defined exception that must match too,
								 * or 0 */
	char	   *condname;		/* condition name (for debugging) */
	struct PLiSQL_condition *next;
}			PLiSQL_condition;

/* This value mustn't match any possible output of MAKE_SQLSTATE() */
#define PLISQL_OTHERS (-1)

/*
 * EXCEPTION block
 */
typedef struct PLiSQL_exception_block
{
	int			sqlstate_varno;
	int			sqlerrm_varno;
	int			sqlcode_varno;
	List	   *exc_list;		/* List of WHEN clauses */
	bool		ends_rows;		/* Or is it the block around the body of a
								 * pipelined function, which just ends with
								 * NO_DATA_FOUND if a query calls it?  Nothing
								 * else is set then. */
}			PLiSQL_exception_block;

/*
 * One EXCEPTION ... WHEN clause
 */
typedef struct PLiSQL_exception
{
	int			lineno;
	PLiSQL_condition *conditions;
	List	   *action;			/* List of statements */
}			PLiSQL_exception;

/*
 * Block of statements
 */
typedef struct PLiSQL_stmt_block
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	List	   *body;			/* List of statements */
	int			n_initvars;		/* Length of initvarnos[] */
	int		   *initvarnos;		/* dnos of variables declared in this block */
	PLiSQL_exception_block *exceptions;
}			PLiSQL_stmt_block;

/*
 * Assign statement
 */
typedef struct PLiSQL_stmt_assign
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	int			varno;
	PLiSQL_expr *expr;
}			PLiSQL_stmt_assign;

/*
 * Indexed assignment to a collection variable: "coll(i) := value".
 *
 * This is its own statement rather than an ordinary assignment because the
 * ordinary form evaluates a whole new elem[] and stores it, which for a
 * collection means rebuilding and re-importing the entire array for every
 * element written -- quadratic over a fill loop, and it cannot preserve
 * holes either.  Here the subscript and the value are two ordinary scalar
 * expressions and the write goes straight to plisql_collection_set().
 *
 * The target can be any path to an element of a collection or to a field of an
 * element.  A field of a record variable only needs this if it is in a nested
 * record of a type declared in PL/iSQL; otherwise that takes the general
 * assignment path.
 */
typedef struct PLiSQL_stmt_coll_assign
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_path *path;
	PLiSQL_expr *val;			/* value to store */
}			PLiSQL_stmt_coll_assign;

/*
 * A collection mutation method used as a statement: EXTEND, TRIM, DELETE().
 *
 * These call the runtime directly, for the same reason indexed assignment
 * does.  They used to compile to "coll := pg_catalog.plisql_coll_*_internal
 * (coll, n)", which handed the collection out as a Param, mutated a copy,
 * densified the result back to elem[] and re-imported it -- O(n) per call,
 * and holes could not survive the densification.  Nothing about the
 * operations needed that; it was the only way to reach the runtime before
 * there was a statement to do it from.
 */
typedef enum PLiSQL_coll_method
{
	PLISQL_COLL_METHOD_EXTEND,
	PLISQL_COLL_METHOD_TRIM,
	PLISQL_COLL_METHOD_DELETE_ALL,
	PLISQL_COLL_METHOD_DELETE_AT,
	PLISQL_COLL_METHOD_DELETE_RANGE
}			PLiSQL_coll_method;

typedef struct PLiSQL_stmt_coll_method
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_path *path;			/* the collection */
	PLiSQL_coll_method method;
	PLiSQL_expr *arg;			/* EXTEND/TRIM count or DELETE subscript;
								 * NULL when omitted */
	PLiSQL_expr *arg2;			/* EXTEND's element to copy or DELETE's upper
								 * subscript; NULL when omitted */
}			PLiSQL_stmt_coll_method;

/*
 * A statement that assigns to elements of collections, see
 * PLiSQL_element_target.  A CALL has its own list of them.
 */
typedef struct PLiSQL_stmt_element_target
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	List	   *targets;
	List	   *body;			/* the one statement */
}			PLiSQL_stmt_element_target;

/*
 * Whole-variable collection assignment, "target := source".
 *
 * This is boundary 1 of pl_collection.h: a plisql-to-plisql transfer, which
 * MUST preserve holes.  Compiled as an ordinary assignment it does not --
 * the source is evaluated as a SQL value, which densifies it, and the
 * subscripts after a hole come back renumbered.  That was invisible while
 * nothing could create a hole; DELETE(i) makes it reachable.
 *
 * Only variable-to-variable assignment is this statement.  A constructor,
 * a function result or any other expression really is a SQL value, and
 * densifying it at that boundary is the documented behavior.
 */
typedef struct PLiSQL_stmt_coll_copy
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	int			varno;			/* target collection variable */
	int			srcvarno;		/* source collection variable */
}			PLiSQL_stmt_coll_copy;

/*
 * PERFORM statement
 */
typedef struct PLiSQL_stmt_perform
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *expr;
}			PLiSQL_stmt_perform;

/*
 * CALL statement
 */
typedef struct PLiSQL_stmt_call
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *expr;
	bool		is_call;
	PLiSQL_variable *target;
	bool		has_element_targets;	/* any OUT argument in the
										 * element_targets of expr? */
	bool		writes_lob;		/* a procedure of DBMS_LOB that changes its
								 * first argument */
}			PLiSQL_stmt_call;

/*
 * COMMIT statement
 */
typedef struct PLiSQL_stmt_commit
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	bool		chain;
}			PLiSQL_stmt_commit;

/*
 * ROLLBACK statement
 */
typedef struct PLiSQL_stmt_rollback
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	bool		chain;
}			PLiSQL_stmt_rollback;

/*
 * SAVEPOINT and ROLLBACK TO SAVEPOINT statements
 */
typedef struct PLiSQL_stmt_savepoint
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *name;
}			PLiSQL_stmt_savepoint;

/*
 * A statement with a label.  This is not used for blocks and loops, which have
 * their own, unless they have more than one.
 */
typedef struct PLiSQL_stmt_label
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	List	   *body;			/* the one statement, or NIL if it is NULL */
}			PLiSQL_stmt_label;

/*
 * GOTO statement
 */
typedef struct PLiSQL_stmt_goto
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	int			location;
	PLiSQL_stmt *target;		/* an element of a list of statements that this
								 * one is in, see pl_goto.c */
}			PLiSQL_stmt_goto;

/*
 * GET DIAGNOSTICS item
 */
typedef struct PLiSQL_diag_item
{
	PLiSQL_getdiag_kind kind;	/* id for diagnostic value desired */
	int			target;			/* where to assign it */
}			PLiSQL_diag_item;

/*
 * GET DIAGNOSTICS statement
 */
typedef struct PLiSQL_stmt_getdiag
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	bool		is_stacked;		/* STACKED or CURRENT diagnostics area? */
	List	   *diag_items;		/* List of PLiSQL_diag_item */
}			PLiSQL_stmt_getdiag;

/*
 * IF statement
 */
typedef struct PLiSQL_stmt_if
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *cond;			/* boolean expression for THEN */
	List	   *then_body;		/* List of statements */
	List	   *elsif_list;		/* List of PLiSQL_if_elsif structs */
	List	   *else_body;		/* List of statements */
}			PLiSQL_stmt_if;

/*
 * one ELSIF arm of IF statement
 */
typedef struct PLiSQL_if_elsif
{
	int			lineno;
	PLiSQL_expr *cond;			/* boolean expression for this case */
	List	   *stmts;			/* List of statements */
}			PLiSQL_if_elsif;

/*
 * CASE statement
 */
typedef struct PLiSQL_stmt_case
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *t_expr;		/* test expression, or NULL if none */
	int			t_varno;		/* var to store test expression value into */
	List	   *case_when_list; /* List of PLiSQL_case_when structs */
	bool		have_else;		/* flag needed because list could be empty */
	List	   *else_stmts;		/* List of statements */
}			PLiSQL_stmt_case;

/*
 * one arm of CASE statement
 */
typedef struct PLiSQL_case_when
{
	int			lineno;
	PLiSQL_expr *expr;			/* boolean expression for this case */
	List	   *stmts;			/* List of statements */
}			PLiSQL_case_when;

/*
 * Unconditional LOOP statement
 */
typedef struct PLiSQL_stmt_loop
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	List	   *body;			/* List of statements */
}			PLiSQL_stmt_loop;

/*
 * WHILE cond LOOP statement
 */
typedef struct PLiSQL_stmt_while
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	PLiSQL_expr *cond;
	List	   *body;			/* List of statements */
}			PLiSQL_stmt_while;

/*
 * FOR statement with integer loopvar
 */
typedef struct PLiSQL_stmt_fori
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	PLiSQL_var *var;
	PLiSQL_expr *lower;
	PLiSQL_expr *upper;
	PLiSQL_expr *step;			/* NULL means default (ie, BY 1) */
	int			reverse;
	List	   *body;			/* List of statements */
}			PLiSQL_stmt_fori;

/*
 * PLiSQL_stmt_forq represents a FOR statement running over a SQL query.
 * It is the common supertype of PLiSQL_stmt_fors, PLiSQL_stmt_forc
 * and PLiSQL_stmt_dynfors.
 */
typedef struct PLiSQL_stmt_forq
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	PLiSQL_variable *var;		/* Loop variable (record or row) */
	List	   *body;			/* List of statements */
}			PLiSQL_stmt_forq;

/*
 * FOR statement running over SELECT
 */
typedef struct PLiSQL_stmt_fors
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	PLiSQL_variable *var;		/* Loop variable (record or row) */
	List	   *body;			/* List of statements */
	/* end of fields that must match PLiSQL_stmt_forq */
	PLiSQL_expr *query;
}			PLiSQL_stmt_fors;

/*
 * FOR statement running over cursor
 */
typedef struct PLiSQL_stmt_forc
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	PLiSQL_variable *var;		/* Loop variable (record or row) */
	List	   *body;			/* List of statements */
	/* end of fields that must match PLiSQL_stmt_forq */
	int			curvar;
	PLiSQL_expr *argquery;		/* cursor arguments if any */
	List	   *argdefaults;	/* numbers of the arguments to take the default
								 * values for */
}			PLiSQL_stmt_forc;

/*
 * FOR statement running over EXECUTE
 */
typedef struct PLiSQL_stmt_dynfors
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	PLiSQL_variable *var;		/* Loop variable (record or row) */
	List	   *body;			/* List of statements */
	/* end of fields that must match PLiSQL_stmt_forq */
	PLiSQL_expr *query;
	List	   *params;			/* USING expressions */
}			PLiSQL_stmt_dynfors;

/*
 * FOREACH item in array loop
 */
typedef struct PLiSQL_stmt_foreach_a
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	char	   *label;
	int			varno;			/* loop target variable */
	int			slice;			/* slice dimension, or 0 */
	PLiSQL_expr *expr;			/* array expression */
	List	   *body;			/* List of statements */
}			PLiSQL_stmt_foreach_a;

/*
 * OPEN a curvar
 */
typedef struct PLiSQL_stmt_open
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	int			curvar;
	int			cursor_options;
	PLiSQL_expr *argquery;
	List	   *argdefaults;	/* as in PLiSQL_stmt_forc */
	PLiSQL_expr *query;
	PLiSQL_expr *dynquery;
	List	   *params;			/* USING expressions */
}			PLiSQL_stmt_open;

/*
 * FETCH or MOVE statement
 */
typedef struct PLiSQL_stmt_fetch
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_variable *target;	/* target (record or row) */
	int			curvar;			/* cursor variable to fetch from */
	FetchDirection direction;	/* fetch direction */
	long		how_many;		/* count, if constant (expr is NULL) */
	PLiSQL_expr *expr;			/* count, if expression */
	bool		is_move;		/* is this a fetch or move? */
	bool		returns_multiple_rows;	/* can return more than one row? */
	List	   *bulk_targets;	/* dnos of BULK COLLECT INTO collections; then
								 * "expr" is the LIMIT, if any */
}			PLiSQL_stmt_fetch;

/*
 * FORALL statement
 *
 * The index takes the values lower .. upper, or those of the subscripts or
 * elements of a collection.
 */
typedef enum PLiSQL_forall_kind
{
	PLISQL_FORALL_RANGE,		/* lower .. upper */
	PLISQL_FORALL_INDICES,		/* INDICES OF coll [BETWEEN lower AND upper] */
	PLISQL_FORALL_VALUES		/* VALUES OF coll */
}			PLiSQL_forall_kind;

typedef struct PLiSQL_stmt_forall
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_var *var;			/* the index */
	PLiSQL_forall_kind kind;
	PLiSQL_expr *lower;
	PLiSQL_expr *upper;
	PLiSQL_path *coll;			/* the INDICES OF or VALUES OF collection */
	bool		save_exceptions;
	List	   *body;			/* the one DML statement */
}			PLiSQL_stmt_forall;

/*
 * CLOSE curvar
 */
typedef struct PLiSQL_stmt_close
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	int			curvar;
}			PLiSQL_stmt_close;

/*
 * EXIT or CONTINUE statement
 */
typedef struct PLiSQL_stmt_exit
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	bool		is_exit;		/* Is this an exit or a continue? */
	char	   *label;			/* NULL if it's an unlabeled EXIT/CONTINUE */
	PLiSQL_expr *cond;
}			PLiSQL_stmt_exit;

/*
 * RETURN statement
 */
typedef struct PLiSQL_stmt_return
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *expr;
	int			retvarno;
}			PLiSQL_stmt_return;

/*
 * RETURN NEXT statement
 */
typedef struct PLiSQL_stmt_return_next
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *expr;
	int			retvarno;
}			PLiSQL_stmt_return_next;

/*
 * PIPE ROW statement
 */
typedef struct PLiSQL_stmt_pipe_row
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *expr;
}			PLiSQL_stmt_pipe_row;

/*
 * RETURN QUERY statement
 */
typedef struct PLiSQL_stmt_return_query
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *query;			/* if static query */
	PLiSQL_expr *dynquery;		/* if dynamic query (RETURN QUERY EXECUTE) */
	List	   *params;			/* USING arguments for dynamic query */
}			PLiSQL_stmt_return_query;

/*
 * RAISE statement
 */
typedef struct PLiSQL_stmt_raise
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	int			elog_level;
	char	   *condname;		/* condition name, SQLSTATE, or NULL */
	char	   *message;		/* old-style message format literal, or NULL */
	List	   *params;			/* list of expressions for old-style message */
	List	   *options;		/* list of PLiSQL_raise_option */
	struct PLiSQL_exception_var *exception_var; /* user-defined exception, or
												 * NULL */
}			PLiSQL_stmt_raise;

/*
 * RAISE statement option
 */
typedef struct PLiSQL_raise_option
{
	PLiSQL_raise_option_type opt_type;
	PLiSQL_expr *expr;
}			PLiSQL_raise_option;

/*
 * ASSERT statement
 */
typedef struct PLiSQL_stmt_assert
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *cond;
	PLiSQL_expr *message;
}			PLiSQL_stmt_assert;

/*
 * Generic SQL statement to execute
 */
typedef struct PLiSQL_stmt_execsql
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *sqlstmt;
	bool		mod_stmt;		/* is the stmt INSERT/UPDATE/DELETE/MERGE? */
	bool		mod_stmt_set;	/* is mod_stmt valid yet? */
	bool		into;			/* INTO supplied? */
	bool		strict;			/* INTO STRICT flag */
	PLiSQL_variable *target;	/* INTO target (record or row) */
	bool		target_resolved;	/* use target itself, not the datum that
									 * has its number? */
	List	   *bulk_targets;	/* dnos of BULK COLLECT INTO collections;
								 * "into" is not set then */
}			PLiSQL_stmt_execsql;

/*
 * Dynamic SQL string to execute
 */
typedef struct PLiSQL_stmt_dynexecute
{
	PLiSQL_stmt_type cmd_type;
	int			lineno;
	unsigned int stmtid;
	PLiSQL_expr *query;			/* string expression */
	bool		into;			/* INTO supplied? */
	bool		strict;			/* INTO STRICT flag */
	bool		returning;		/* INTO is that of a RETURNING clause */
	PLiSQL_variable *target;	/* INTO target (record or row) */
	List	   *bulk_targets;	/* dnos of BULK COLLECT INTO collections;
								 * "into" is not set then */
	List	   *params;			/* USING expressions */
	List	   *parammodes;		/* PROARGMODE_* of each USING expression
								 * (EXECUTE IMMEDIATE only) */
	bool		haveout;		/* "out" or "in out" mode */
	PLiSQL_row *out;			/* OUT and IN OUT targets, in USING order */
}			PLiSQL_stmt_dynexecute;

/*
 * Hash lookup key for functions
 */
typedef struct PLiSQL_func_hashkey
{
	Oid			funcOid;

	bool		isTrigger;		/* true if called as a DML trigger */
	bool		isEventTrigger; /* true if called as an event trigger */

	/* be careful that pad bytes in this struct may get zeroed! */

	/*
	 * For a trigger function, the OID of the trigger is part of the hash key
	 * --- we want to compile the trigger function separately for each trigger
	 * it uses with, in case the rowtype or transition table names are
	 * different.  Zero if not called as a DML trigger.
	 */
	Oid			trigOid;

	/*
	 * We must include the input collation as part of the hash key too,
	 * because we have to generate different plans (with different Param
	 * collations) for different collation settings.
	 */
	Oid			inputCollation;

	/*
	 * A routine that has no schema of its own to look up names in uses that of
	 * the routine that calls it, if this has one.  It must not get there what
	 * was compiled when it was called with some other search path: the names
	 * of types could stand for those of a user with fewer rights.
	 */
	Oid			callerSchema;

	/*
	 * We include actual argument types in the hash key to support polymorphic
	 * PLiSQL functions.  Be careful that extra positions are zeroed!
	 */
	Oid			argtypes[FUNC_MAX_ARGS];
}			PLiSQL_func_hashkey;

/*
 * Trigger type
 */
typedef enum PLiSQL_trigtype
{
	PLISQL_DML_TRIGGER,
	PLISQL_EVENT_TRIGGER,
	PLISQL_NOT_TRIGGER
}			PLiSQL_trigtype;

/*
 * What the body of an Oracle-style trigger can refer to
 */
typedef struct PLiSQL_trigrefs
{
	char	   *newname;		/* name of the NEW row, without the colon */
	char	   *oldname;		/* name of the OLD row, without the colon */
	Oid			relid;			/* table of the trigger */
	int16		tgtype;			/* pg_trigger.tgtype; but while a section of a
								 * compound trigger is compiled, the type of a
								 * simple trigger like that */
	int16		sections;		/* compound trigger: TRIGGER_TYPE bits of its
								 * sections, or 0 */
	int16		cur_section;	/* the one that is compiled now, or 0 */
}			PLiSQL_trigrefs;

/* Number of different sections that a compound trigger can have */
#define NUM_TRIGGER_SECTIONS	5

/*
 * Complete compiled function
 */
typedef struct PLiSQL_function
{
	char	   *fn_signature;
	Oid			fn_oid;
	TransactionId fn_xmin;
	ItemPointerData fn_tid;
	bool		uses_synonym;	/* did we follow a synonym to compile it? */
	uint64		synonym_change_count;	/* GetSynonymChangeCount() then */
	Oid			fn_user;		/* user it was compiled for, if that matters */
	PLiSQL_trigtype fn_is_trigger;
	Oid			fn_input_collation;
	PLiSQL_func_hashkey *fn_hashkey;	/* back-link to hashtable key */
	MemoryContext fn_cxt;

	/*
	 * The schema where names are looked up, or InvalidOid if the routine uses
	 * the path of its caller.  For the subprograms of a package, see the
	 * package itself.
	 */
	Oid			fn_schema;
	Oid			fn_caller_schema;	/* see PLiSQL_func_hashkey */

	Oid			fn_rettype;
	PLiSQL_type *ret_datatype;	/* set if the result has constraints */
	struct PLiSQL_tbl_type *ret_tbltype;	/* if it's a collection type */
	int			fn_rettyplen;
	bool		fn_retbyval;
	bool		fn_retistuple;
	bool		fn_retisdomain;
	bool		fn_retset;

	/*
	 * A pipelined function returns a set of the elements of its declared
	 * result type.  fn_rettype etc. are about these rows.
	 */
	bool		fn_pipelined;
	struct PLiSQL_tbl_type *fn_rowcoll; /* the declared result type */

	bool		fn_readonly;
	char		fn_prokind;
	ObjectTypeMethodKind object_method_kind;

	int			fn_nargs;
	int			fn_argvarnos[FUNC_MAX_ARGS];
	int			out_param_varno;
	int			found_varno;
	int			new_varno;
	int			old_varno;

	bool		fn_inline_trigger;	/* body of an Oracle-style trigger? */
	PLiSQL_trigrefs *trigrefs;	/* set for that, and subprograms in it */

	PLiSQL_resolve_option resolve_option;
	PLiSQL_statement_rollback statement_rollback;

	bool		print_strict_params;

	/* extra checks */
	int			extra_warnings;
	int			extra_errors;

	/* the datums representing the function's local variables */
	int			ndatums;
	PLiSQL_datum **datums;
	Size		copiable_size;	/* space for locally instantiated datums */

	/*
	 * A subprogram's array starts with outer_ndatums datums that belong to
	 * the scopes around it.  "outer" is the routine that declares it, or NULL
	 * if that is a package.
	 */
	int			outer_ndatums;
	struct PLiSQL_function *outer;
	bool		has_subprograms;	/* does it declare any itself? */

	int			nsubprocfuncs;
	struct PLiSQL_subproc_function **subprocfuncs;

	PackageCacheItem *item;		/* if this function comes from a package */
	List	   *funclist;		/* functions list which references to package */
	List	   *pkgcachelist;	/* references to package'cache list */

	/* see plisql_check_package_versions() */
	uint64		compile_id;		/* a number that isn't used again */
	uint64		package_replacements;	/* how many were replaced when it was
										 * known to refer to current versions */
	uint64		checked_callee; /* compile_id of a routine it can call */
	uint64		checked_replacements;	/* and when that was found */
	List	   *cursor_rowdescs;	/* all PLiSQL_cursor_rowdescs made for it */
	uint64		cursor_rowdescs_checked;	/* when they were last valid */
	char	   *namelabel;		/* for label */

	/* function body parsetree */
	PLiSQL_stmt_block *action;

	/*
	 * In a compound trigger, the body of that block are the sections.  These
	 * are the same ones, with that for TRIGGER_TYPE_BEFORE_STATEMENT first and
	 * so on.
	 */
	PLiSQL_stmt_block *sections[NUM_TRIGGER_SECTIONS];

	/* data derived while parsing body */
	unsigned int nstatements;	/* counter for assigning stmtids */
	List	   *element_targets;	/* those of the statement being parsed */
	bool		requires_procedure_resowner;	/* contains CALL or DO? */
	bool		has_exception_block;	/* contains BEGIN...EXCEPTION? */
	bool		fn_is_autonomous;	/* PRAGMA AUTONOMOUS_TRANSACTION? */
	bool		fn_has_config;	/* does it have SET clauses? */
	bool		fn_has_declarations;	/* are its own declarations complete? */
	bool		fn_deterministic;	/* DETERMINISTIC, also known as IMMUTABLE? */
	PLiSQL_var *bulk_rowcount;	/* SQL%BULK_ROWCOUNT, or NULL if not used */
	PLiSQL_var *bulk_exceptions;	/* SQL%BULK_EXCEPTIONS, or NULL */
	PLiSQL_var *sqlcode;		/* SQLCODE outside of handlers, or NULL */
	PLiSQL_var *sqlerrm;		/* the same for SQLERRM */

	/* these fields change when the function is used */
	struct PLiSQL_execstate *cur_estate;
	unsigned long use_count;
	int			fn_ret_vardno;	/* the variable dno for the function return
								 * value */
	bool		fn_no_return;	/* when the function return type is not
								 * VOIDOID, if the body has not a RETURN
								 * statment, the CREATE FUNCTION can be
								 * executed successfully, but when the
								 * function is called, an error will be
								 * reported */
	bool		do_from_call;
	char	  **paramnames;		/* saved do + using parameter'name */
	bool		is_with_clause_func;	/* true: body is a WITH
										 * FUNCTION/PROCEDURE inline
										 * subprogram */
}			PLiSQL_function;

typedef struct plisql_hashent
{
	PLiSQL_func_hashkey key;
	PLiSQL_function *function;
}			plisql_HashEnt;

/*
 * Runtime execution data
 */
typedef struct PLiSQL_execstate
{
	PLiSQL_function *func;		/* function being executed */

	/*
	 * True if nothing is executed, and only func and the datums are valid.
	 * Then the parser hooks must not look at the values of variables.
	 */
	bool		compile_only;

	/* Has it begun in Oracle mode?  Only DO can run a block in the other one. */
	bool		oracle_mode;

	/*
	 * If func is nested in another routine: the activation of that routine
	 * whose variables func sees.  With recursion this need not be the latest
	 * one.
	 */
	struct PLiSQL_execstate *outer_estate;

	TriggerData *trigdata;		/* if regular trigger, data about firing */
	EventTriggerData *evtrigdata;	/* if event trigger, data about firing */

	Datum		retval;
	bool		retisnull;
	Oid			rettype;		/* type of current retval */
	bool		retpkgvar;		/* ret comes from a package'var */
	PLiSQL_lobs *ret_lobs;		/* LOBs of tables in ret */
	struct PLiSQL_execstate *caller;	/* other routine that is running */
	FunctionCallInfo fcinfo;	/* of this call, NULL for triggers */
	int			chain_level;	/* nesting level where SQL called this routine,
								 * or the PL/iSQL routines that called it */
	Expr	   *running_expr;	/* simple expression that is being evaluated */
	int			eval_guc_level; /* nesting level of settings in that */
	LocalTransactionId eval_lxid;	/* transaction of eval_econtext */
	LocalTransactionId start_lxid;	/* transaction that it was called in */
	struct PLiSQL_kept_evaluation *kept_evaluations;	/* in which a function
														 * has ended the transaction */
	struct PLiSQL_loop_rows *loop_rows; /* rows that loops have fetched, for
										 * the innermost one first */
	bool		statement_rollback; /* does an error that is handled undo
									 * only the statement? */
	OraLobRollback lob_rollback;	/* variables may have LOBs with writes
									 * that were rolled back */
	PLiSQL_lobs *written_lob;	/* this is a procedure of DBMS_LOB that
								 * writes to the LOB of a table */
	PLiSQL_var *lob_argument;	/* ... and the LOB that it changes */
	ParamListInfo lob_params;	/* of the dynamic statement that is running,
								 * for the LOBs of tables that they have */
	ParamListInfo block_params; /* the same if this is the block */
	uint64		element_lobs_read;	/* counters when the evaluation of an */
	uint64		routine_lobs_returned;	/* expression began */
	uint64		table_lobs_returned;
	bool		lob_in_place;	/* it has changed the caller's variable */
	bool		called_by_sql;	/* and not by an expression of PL/iSQL */
	bool		called_by_query;	/* the same, known from the beginning, and
									 * also set if the client calls it */

	Oid			fn_rettype;		/* info about declared function rettype */
	bool		retistuple;
	bool		retisset;

	bool		readonly_func;
	bool		atomic;

	PLiSQL_stmt *goto_target;	/* the target of the current GOTO */
	char	   *exitlabel;		/* the "target" label of the current EXIT or
								 * CONTINUE stmt, if any */
	ErrorData  *cur_error;		/* current exception handler's error */
	struct PLiSQL_former_error *cur_former; /* the errors below that one in
										 * the error stack */
	bool		cur_from_handler;	/* has it left a handler of this routine? */

	Tuplestorestate *tuple_store;	/* SRFs accumulate results here */
	TupleDesc	tuple_store_desc;	/* descriptor for tuples in tuple_store */
	MemoryContext tuple_store_cxt;
	ResourceOwner tuple_store_owner;
	ReturnSetInfo *rsi;

	int			found_varno;

	/*
	 * The datums representing the function's local variables.  Some of these
	 * are local storage in this execstate, but some just point to the shared
	 * copy belonging to the PLiSQL_function, depending on whether or not we
	 * need any per-execution state for the datum's dtype.  Variables of a
	 * package point to the storage of the package, and variables of an
	 * enclosing routine to that of outer_estate.
	 */
	int			ndatums;
	PLiSQL_datum **datums;
	/* context containing variable values (same as func's SPI_proc context) */
	MemoryContext datum_context;

	/*
	 * paramLI is what we use to pass local variable values to the executor.
	 * It does not have a ParamExternData array; we just dynamically
	 * instantiate parameter data as needed.  By convention, PARAM_EXTERN
	 * Params have paramid equal to the dno of the referenced local variable.
	 */
	ParamListInfo paramLI;

	/* EState and resowner to use for "simple" expression evaluation */
	EState	   *simple_eval_estate;
	ResourceOwner simple_eval_resowner;

	/* if running nonatomic procedure or DO block, resowner to use for CALL */
	ResourceOwner procedure_resowner;

	/* lookup table to use for executing type casts */
	HTAB	   *cast_hash;

	/* memory context for statement-lifespan temporary values */
	MemoryContext stmt_mcontext;	/* current stmt context, or NULL if none */
	MemoryContext stmt_mcontext_parent; /* parent of current context */

	/* temporary state for results from evaluation of query or expr */
	SPITupleTable *eval_tuptable;
	uint64		eval_processed;

	bool		no_row_for_target;	/* did an INTO get no row? */

	/* what RETURNING BULK COLLECT adds to while a FORALL is running */
	struct PLiSQL_bulk *forall_bulk;

	/*
	 * Error of a FORALL ... SAVE EXCEPTIONS, which is on its way to a handler
	 * as PLISQL_RC_BULK_ERROR.  In a pipelined function it can also be
	 * NO_DATA_NEEDED, which is no error if there is no handler for it.
	 */
	ErrorData  *bulk_error;

	/* rows returned by PIPE ROW, and are these all that the caller needs? */
	int64		rows_piped;
	bool		rows_done;

	/* the same rows if the caller wants a collection and not a set */
	ArrayBuildState *piped_elements;

	ExprContext *eval_econtext; /* for executing simple expressions */

	/* names of the savepoints that were set, see pl_savepoint.c */
	List	   *savepoint_names;

	/* status information for error context reporting */
	PLiSQL_stmt *err_stmt;		/* current stmt */
	PLiSQL_variable *err_var;	/* current variable, if in a DECLARE section */
	const char *err_text;		/* additional state info */
	bool		in_cast;		/* converting a value to another type? */

	void	   *plugin_info;	/* reserved for use by optional plugin */
}			PLiSQL_execstate;

/*
 * A PLiSQL_plugin structure represents an instrumentation plugin.
 * To instrument PL/pgSQL, a plugin library must access the rendezvous
 * variable "PLiSQL_plugin" and set it to point to a PLiSQL_plugin struct.
 * Typically the struct could just be static data in the plugin library.
 * We expect that a plugin would do this at library load time (_PG_init()).
 * Be careful to set the rendezvous variable back to NULL if it is unloaded (_PG_fini()).
 *
 * This structure is basically a collection of function pointers --- at
 * various interesting points in pl_exec.c, we call these functions
 * (if the pointers are non-NULL) to give the plugin a chance to watch
 * what we are doing.
 *
 * func_setup is called when we start a function, before we've initialized
 * the local variables defined by the function.
 *
 * func_beg is called when we start a function, after we've initialized
 * the local variables.
 *
 * func_end is called at the end of a function.
 *
 * stmt_beg and stmt_end are called before and after (respectively) each
 * statement.
 *
 * Also, immediately before any call to func_setup, PL/pgSQL fills in the
 * remaining fields with pointers to some of its own functions, allowing the
 * plugin to invoke those functions conveniently.  The exposed functions are:
 *		plisql_exec_error_callback
 *		exec_assign_expr
 *		exec_assign_value
 *		exec_eval_datum
 *		exec_cast_value
 * (plisql_exec_error_callback is not actually meant to be called by the
 * plugin, but rather to allow it to identify PL/iSQL error context stack
 * frames.  The others are useful for debugger-like plugins to examine and
 * set variables.)
 */
typedef struct PLiSQL_plugin
{
	/* Function pointers set up by the plugin */
	void		(*func_setup) (PLiSQL_execstate * estate, PLiSQL_function * func);
	void		(*func_beg) (PLiSQL_execstate * estate, PLiSQL_function * func);
	void		(*func_end) (PLiSQL_execstate * estate, PLiSQL_function * func);
	void		(*stmt_beg) (PLiSQL_execstate * estate, PLiSQL_stmt * stmt);
	void		(*stmt_end) (PLiSQL_execstate * estate, PLiSQL_stmt * stmt);

	/* Function pointers set by PL/pgSQL itself */
	void		(*error_callback) (void *arg);
	void		(*assign_expr) (PLiSQL_execstate * estate, PLiSQL_datum * target,
								PLiSQL_expr * expr);
	void		(*assign_value) (PLiSQL_execstate * estate, PLiSQL_datum * target,
								 Datum value, bool isNull, Oid valtype, int32 valtypmod);
	void		(*eval_datum) (PLiSQL_execstate * estate, PLiSQL_datum * datum, Oid *typeId,
							   int32 *typetypmod, Datum *value, bool *isnull);
	Datum		(*cast_value) (PLiSQL_execstate * estate, Datum value, bool *isnull,
							   Oid valtype, int32 valtypmod, Oid reqtype,
							   int32 reqtypmod);
}			PLiSQL_plugin;

/*
 * Struct types used during parsing
 */

typedef struct PLword
{
	char	   *ident;			/* palloc'd converted identifier */
	bool		quoted;			/* Was it double-quoted? */
} PLword;

typedef struct PLcword
{
	List	   *idents;			/* composite identifiers (list of String) */
} PLcword;

typedef struct PLwdatum
{
	PLiSQL_datum *datum;		/* referenced variable */
	char	   *ident;			/* valid if simple name */
	bool		quoted;
	List	   *idents;			/* valid if composite name */
	int			nname_used;		/* to find datum, we match n names */
	char	   *subfield;		/* a third name that isn't part of datum */
} PLwdatum;

union YYSTYPE;
#define YYLTYPE int
#ifndef YY_TYPEDEF_YY_SCANNER_T
#define YY_TYPEDEF_YY_SCANNER_T
typedef void *yyscan_t;
#endif
typedef struct compile_error_callback_arg
{
	const char *proc_source;
	yyscan_t	yyscanner;
}			compile_error_callback_arg;

/**********************************************************************
 * Global variable declarations
 **********************************************************************/

typedef enum
{
	IDENTIFIER_LOOKUP_NORMAL,	/* normal processing of var names */
	IDENTIFIER_LOOKUP_DECLARE,	/* In DECLARE --- don't look up names */
	IDENTIFIER_LOOKUP_EXPR		/* In SQL expression --- special case */
} IdentifierLookup;

extern IdentifierLookup plisql_IdentifierLookup;

extern int	plisql_variable_conflict;

extern bool plisql_print_strict_params;

extern bool plisql_check_asserts;


/* extra compile-time and run-time checks */
#define PLISQL_XCHECK_NONE 0
#define PLISQL_XCHECK_SHADOWVAR (1 << 1)
#define PLISQL_XCHECK_TOOMANYROWS (1 << 2)
#define PLISQL_XCHECK_STRICTMULTIASSIGNMENT (1 << 3)
#define PLISQL_XCHECK_ALL ((int)~0)

extern int	plisql_extra_warnings;
extern int	plisql_extra_errors;

extern bool plisql_check_syntax;
extern bool plisql_DumpExecTree;

extern int	plisql_nDatums;
extern PLiSQL_datum * *plisql_Datums;

extern int	datums_last;

extern int	datums_alloc;

extern char *plisql_error_funcname;

extern PLiSQL_function * plisql_curr_compile;
extern MemoryContext plisql_compile_tmp_cxt;

extern PLiSQL_plugin * *plisql_plugin_ptr;

extern bool check_referenced_objects;
extern List
		   *plisql_referenced_objects;	/* the elements in list are
										 * ObjectAddress */
extern void plisql_record_referenced_objects(Oid classId, Oid objectId);
extern void plisql_record_signature_dependencies(void *arg);

/* Active WITH-clause function entries during WITH function execution (T10 recursive calls) */
extern List *plisql_active_with_func_entries;

/**********************************************************************
 * Function declarations
 **********************************************************************/

/*
 * Functions in pl_comp.c
 */
extern Oid	plisql_get_routine_schema(HeapTuple procTup);
extern bool plisql_schema_applies(Oid namespaceId);
extern PGDLLEXPORT PLiSQL_function * plisql_compile(FunctionCallInfo fcinfo,
													bool forValidator);

extern PLiSQL_function * plisql_compile_inline(char *proc_source, ParamListInfo inparams, bool fromcall,
											   Oid initial_rettype, bool initial_is_proc);
extern PGDLLEXPORT void plisql_parser_setup(struct ParseState *pstate,
											PLiSQL_expr * expr);
extern bool plisql_parse_word(char *paramname, char *word1, const char *yytxt,
							  bool lookup, PLwdatum *wdatum, PLword *word);
extern bool plisql_parse_dblword(char *paramname, char *word1, char *word2,
								 PLwdatum *wdatum, PLcword *cword);
extern bool plisql_parse_tripword(char *paramname, char *word1, char *word2,
								  char *word3, PLwdatum *wdatum,
								  PLcword *cword);
/*
 * Which semantic representation a Param for a plisql datum should carry.
 *
 * A collection variable has two representations, and which one a reference
 * gets depends on the CONTEXT of the reference, not on the variable.  That is
 * why this is a parameter of Param construction rather than a property read
 * out of plisql_exec_get_datum_type_info(), whose unconditional declared type
 * stays correct for ordinary datum metadata.
 *
 *	PLISQL_PARAM_SQL_VALUE
 *		Param type is the declared type -- for a collection, its elem[] --
 *		and a collection variable gets an explicit flatten conversion.  This
 *		is what ordinary SQL expressions, SQL function arguments, operators
 *		and column assignments receive.
 *
 *	PLISQL_PARAM_COLLECTION_VALUE
 *		Param type is the internal collection type, dispatched straight to
 *		the collection runtime.  No array operator or array coercion may be
 *		applied to it -- see "THE IN-MEMORY COLLECTION IS NOT AN ARRAY TYPE"
 *		in pl_collection.h for what happens if one is.
 *
 *		A query can refer to a variable in both ways, and a ParamListInfo has
 *		one value for each paramid.  So the paramid here is not the dno plus
 *		one but that plus coll_param_base, the number of datums that the
 *		function had when the query was parsed.
 *
 * This enum governs expression references.  The paths that do not go through
 * Param construction at all -- package variables, RETURN into a SQL-visible
 * result, OUT-parameter copy-back -- reach the collection through
 * PLiSQL_var.collection and its accessors instead; see the contract on that
 * field for which representation each of them sees.
 */
typedef enum PLiSQL_param_context
{
	PLISQL_PARAM_SQL_VALUE,
	PLISQL_PARAM_COLLECTION_VALUE
}			PLiSQL_param_context;

extern Node *make_datum_param(PLiSQL_expr * expr, int dno, int location,
							  PLiSQL_param_context context);
extern PLiSQL_var *plisql_datum_collection(PLiSQL_datum * datum);
extern PLiSQL_type *plisql_field_type(PLiSQL_type * type, const char *fieldname);
extern PLiSQL_type *plisql_element_type(PLiSQL_tbl_type * tbltype);
extern PLiSQL_type *plisql_datum_type(PLiSQL_datum * datum, PLiSQL_datum * *datums);
extern int	plisql_lookup_path_base(PLiSQL_nsitem * ns, PLiSQL_datum * *datums,
									List *names, int *dno);
extern Node *plisql_make_collection_expr(Node *array,
										 const PLiSQL_tbl_type * tbltype);
extern Node *plisql_element_target_param(ParseState *pstate, int location);
extern Node *plisql_pre_funccall(ParseState *pstate, FuncCall *fn);
extern Node *plisql_pre_indirection(ParseState *pstate, A_Indirection *ind,
									int *nresolved);
extern Node *plisql_transform_column_path(ParseState *pstate, ColumnRef *cref);
extern bool plisql_is_collection_method(const char *name);

/*
 * Functions in pl_collection.c bridging the compiler to the collection
 * runtime (pl_collection.h / pl_collection_runtime.c)
 */
extern void plisql_coll_meta_from_tbltype(const PLiSQL_tbl_type *tbltype,
										  PLiSQL_coll_meta *meta);
extern Datum plisql_coll_expand_datum(Datum value, bool isnull,
									  const PLiSQL_tbl_type *tbltype,
									  MemoryContext mc, bool *resnull);

/*
 * Release a variable's collection representation (pl_exec.c).  Exported for
 * the one place outside pl_exec.c that tears down variable storage by hand
 * rather than through assign_simple_var(): plisql_package_reset_context().
 * Leaves var->value alone -- the caller must overwrite it or have already
 * handed the storage away.
 */
extern void plisql_var_collection_clear(PLiSQL_var *var);
extern PLiSQL_type * plisql_parse_wordtype(char *ident);
extern PLiSQL_type * plisql_parse_cwordtype(List *idents);
extern PLiSQL_type * plisql_parse_wordrowtype(char *ident);
extern PLiSQL_type * plisql_parse_cwordrowtype(List *idents);
extern Oid	plisql_current_package(void);
extern PGDLLEXPORT PLiSQL_type * plisql_build_datatype(Oid typeOid, int32 typmod,
													   Oid collation,
													   TypeName *origtypname);
extern PLiSQL_var *plisql_build_bulk_attribute(PLiSQL_cursor_attribute_kind kind);
extern PLiSQL_var *plisql_build_error_function(PLiSQL_cursor_attribute_kind kind);
extern PLiSQL_type * plisql_build_tbl_datatype(PLiSQL_tbl_type * tbltype);
extern PLiSQL_tbl_type * plisql_schema_collection_type(Oid typeoid);
extern Oid	plisql_make_pipelined(PLiSQL_function * function,
								  PLiSQL_tbl_type * tbltype);
extern PLiSQL_type * plisql_build_cursor_datatype(PLiSQL_cursor_type * curtype);

/*
 * Functions in pl_subtype.c
 */
extern PLiSQL_type * plisql_copy_type(const PLiSQL_type * type);
extern PLiSQL_type * plisql_build_record_datatype(PLiSQL_row * rectype);
extern PLiSQL_type * plisql_parameter_type(PLiSQL_type * type);
extern PLiSQL_type * plisql_predefined_subtype(const char *name);
extern bool plisql_type_has_constraints(const PLiSQL_type * type);
extern bool plisql_type_has_defaults(const PLiSQL_type * type);
extern void plisql_check_type_constraints(const PLiSQL_type * type,
										  Datum value, bool isnull,
										  PLiSQL_target_kind kind,
										  const char *name);
extern void plisql_check_record_fields(const PLiSQL_row * rectype,
									   const Datum *values, const bool *nulls);

/*
 * Functions in pl_colltype.c
 */
extern bool plisql_same_collection_type(const PLiSQL_tbl_type * a,
										const PLiSQL_tbl_type * b);
extern void plisql_check_collection_type(const PLiSQL_tbl_type * source,
										 const PLiSQL_tbl_type * target);
extern void plisql_set_collection_target(PLiSQL_expr * expr,
										 PLiSQL_datum * target,
										 PLiSQL_datum * *datums);
extern void plisql_note_collection_constructor(ParseState *pstate,
											   const PLiSQL_tbl_type * tbltype);
extern void plisql_note_collection_element(ParseState *pstate,
										   const PLiSQL_tbl_type * tbltype,
										   int location);
extern PLiSQL_type *plisql_record_field_type(PLiSQL_rec * rec, const char *fieldname);
extern PLiSQL_type *plisql_value_type(ParseState *pstate, Node *node);
extern bool plisql_is_nested_table(ParseState *pstate, Node *node);
extern void plisql_check_collection_types(PLiSQL_execstate * estate,
										  PLiSQL_expr * expr, SPIPlanPtr plan);

/*
 * Functions in pl_cursor_rowtype.c
 */
extern PLiSQL_type * plisql_cursor_rowtype(PLiSQL_var * cursor);
extern PLiSQL_type * plisql_compile_cursor_rowtype(PLiSQL_var * cursor);
extern void plisql_save_cursor_rowdescs(PLiSQL_function * func);
extern void plisql_free_cursor_rowdescs(PLiSQL_function * func);
extern bool plisql_cursor_rowdescs_current(PLiSQL_function * func);

/*
 * Functions in pl_condcomp.c
 */
extern yyscan_t plisql_conditional_compile(const char *source, yyscan_t scanner,
										   const char *name, const char *type,
										   Oid schema, Oid specoid);
extern void plisql_reference_condition_packages(PLiSQL_function * func);
extern void plisql_check_cursor_rowdesc(PLiSQL_var * cursor, TupleDesc tupdesc);
extern bool plisql_is_pkg_collection_type(Oid typeoid, const char *typname);
extern bool plisql_proc_returns_pkg_collection(HeapTuple procTup);
extern PLiSQL_type * plisql_build_datatype_arrayof(PLiSQL_type * dtype);
extern PLiSQL_variable * plisql_build_variable(const char *refname, int lineno,
											   PLiSQL_type * dtype,
											   bool add2namespace);
extern PLiSQL_rec * plisql_build_record(const char *refname, int lineno,
										PLiSQL_type * dtype, Oid rectypeid,
										bool add2namespace);
extern PLiSQL_recfield * plisql_build_recfield(PLiSQL_rec * rec,
											   const char *fldname);
extern PGDLLEXPORT int plisql_recognize_err_condition(const char *condname,
													  bool allow_sqlstate);
extern PLiSQL_condition * plisql_parse_err_condition(char *condname);
extern void plisql_adddatum(PLiSQL_datum * newdatum);
extern int	plisql_add_initdatums(int **varnos);
extern void plisql_HashTableInit(void);

extern void plisql_resolve_polymorphic_argtypes(int numargs, Oid *argtypes,
												char *argmodes, Node *call_expr,
												bool forValidator,
												const char *proname);
extern void add_parameter_name(PLiSQL_nsitem_type itemtype, int itemno,
							   const char *name);
extern PLiSQL_row * build_row_from_vars(PLiSQL_variable * *vars, int numvars);
extern void add_dummy_return(PLiSQL_function * function);
extern void plisql_start_datums(void);
extern void plisql_compile_error_callback(void *arg);
extern void plisql_finish_datums(PLiSQL_function * function);

extern void plisql_compile_inline_internal(char *proc_source);
extern void dynamic_build_func_vars(PLiSQL_function * *function);

extern void delete_function(PLiSQL_function * func);

extern void plisql_free_function(Oid funcOid);

/*
 * Functions in pl_inline_trigger.c
 */
extern void plisql_begin_trigger_section(PLiSQL_function *function, int section,
										 int location, yyscan_t yyscanner);
extern void plisql_end_trigger_section(PLiSQL_function *function,
									   PLiSQL_stmt_block *block, int section,
									   int location, yyscan_t yyscanner);
extern void plisql_check_trigger_sections(PLiSQL_function *function);
extern PLiSQL_stmt_block *plisql_get_trigger_section(PLiSQL_function *function,
													 TriggerEvent event);
extern void plisql_build_inline_trigger_vars(PLiSQL_function *function,
											 TriggerData *trigdata,
											 char *newname, char *oldname);
extern const char *plisql_trigger_record_name(PLiSQL_function *function,
											  const char *bindname);
extern const char *plisql_check_trigger_bind(PLiSQL_function *function,
											 const char *bindname,
											 const char *colname,
											 int location,
											 yyscan_t yyscanner);
extern char *plisql_trigger_bindname_hook(ParseState *pstate,
										  const char *bindname);
extern Node *plisql_trigger_funccall_hook(ParseState *pstate, FuncCall *fn);
extern bool plisql_trigger_rec_is_readonly(PLiSQL_rec *rec);
extern int	plisql_trigger_rec_errmsg(PLiSQL_rec *rec);
extern bool plisql_is_trigger_predicate(PLiSQL_datum *datum);
extern Datum plisql_trigger_updated_columns(TriggerData *trigdata);

/*
 * Functions in pl_savepoint.c
 */
typedef struct PLiSQL_subxact PLiSQL_subxact;

extern bool plisql_statement_rollback;
extern const SPIRenewSubXacts plisql_renew_subxacts;

extern PLiSQL_statement_rollback plisql_statement_rollback_of_config(HeapTuple procTup);
extern bool plisql_rolls_back_statements(PLiSQL_function * func);
extern void plisql_suspend_subxacts(void);
extern void plisql_keep_statement(PLiSQL_execstate * estate);
extern void plisql_remember_cursor(Portal portal);
extern void plisql_keep_cursor(Datum value);
extern PLiSQL_subxact *plisql_begin_block(PLiSQL_execstate * estate);
extern PLiSQL_subxact *plisql_begin_dynamic(PLiSQL_execstate * estate);
extern void plisql_abort_block(PLiSQL_execstate * estate,
							   PLiSQL_subxact * block);
extern void plisql_release_block(PLiSQL_execstate * estate,
								 PLiSQL_subxact * block);
extern void plisql_release_savepoints(PLiSQL_execstate * estate);
extern bool plisql_savepoints_left;
extern void plisql_adopt_savepoints(PLiSQL_execstate * estate);
extern SubTransactionId plisql_subxact_of_caller(void);
extern void plisql_abort_savepoints(PLiSQL_execstate * caller, int chain_level);
extern bool plisql_has_savepoints(PLiSQL_execstate * estate);
extern void plisql_end_savepoints(PLiSQL_execstate * estate);
extern PLiSQL_execstate *plisql_direct_caller(PLiSQL_execstate * estate);
extern bool plisql_called_by_client(PLiSQL_execstate * estate);
extern bool plisql_is_nonatomic_call(FunctionCallInfo fcinfo);
extern void plisql_forget_subxacts(void);
extern int	plisql_exec_savepoint(PLiSQL_execstate * estate,
								  PLiSQL_stmt_savepoint * stmt);
extern int	plisql_exec_rollback_to(PLiSQL_execstate * estate,
									PLiSQL_stmt_savepoint * stmt);

/*
 * Functions in pl_goto.c
 */
extern void plisql_resolve_gotos(PLiSQL_stmt_block * block, yyscan_t yyscanner);

/*
 * Functions in pl_exec.c
 */
/*
 * What runs: the innermost routine, and the call that is about to happen.  The
 * handlers restore it when the routine has ended, also with an error.
 */
typedef struct PLiSQL_routine_state
{
	PLiSQL_execstate *estate;
	int			chain_level;	/* of the estate, for after an error */
	struct LobCall *call;
	bool		sql_running;	/* is an error now the one of a statement? */
	int64		forall_rows;	/* rows of the iterations before that */
	bool		in_query;		/* does another kind of SQL run, like FETCH? */
	bool		autonomous_call;	/* estate is NULL for an autonomous
									 * transaction, but PL/iSQL calls it */
	int			loop_level;		/* number of cursor loops, here and in callers */
	ErrorData  *error;			/* for SQLCODE: the error being handled, here or
								 * in a caller */
} PLiSQL_routine_state;

extern PLiSQL_routine_state plisql_routine_state;

/* Does an SQL statement call the routine that starts now, and not PL/iSQL? */
static inline bool
plisql_called_by_sql(void)
{
	return plisql_routine_state.estate == NULL ||
		plisql_routine_state.sql_running || plisql_routine_state.in_query;
}

extern void plisql_leave_routine(const PLiSQL_routine_state *caller, bool failed);

/*
 * For SQL%ROWCOUNT: the rows that the last SQL statement has processed, in this
 * or in another routine; -1 if there was none since the outermost one started
 */
extern int64 plisql_sql_rowcount;

/* Anonymous blocks that have ended in this session */
extern uint64 plisql_blocks_run;

/*
 * Functions in pl_lob.c
 */
extern PGDLLIMPORT ParamListInfo plisql_block_params;
extern const PLiSQL_lobs *plisql_unknown_lobs(void);
extern PLiSQL_lobs *plisql_copy_lobs(MemoryContext cxt, const PLiSQL_lobs *lobs);
extern bool plisql_can_have_lob(Oid typid);
extern int	plisql_field_position(TupleDesc tupdesc, int attnum);
extern PLiSQL_lobs *plisql_lobs_of_field(const PLiSQL_lobs *lobs, int field, Oid typid);
extern PLiSQL_lobs *plisql_lobs_for_type(MemoryContext cxt, Oid typid,
										 TupleDesc tupdesc, const PLiSQL_lobs *lobs);
extern PLiSQL_lobs *plisql_replace_lobs_of_field(MemoryContext cxt, const PLiSQL_lobs *lobs,
												 int field, const PLiSQL_lobs *new);
extern PLiSQL_lobs **plisql_take_lob_columns(SPITupleTable *tuptab);
extern PLiSQL_lobs **plisql_unknown_lob_columns(SPITupleTable *tuptab, List *targetlist);

extern Datum plisql_exec_function(PLiSQL_function * func,
								  FunctionCallInfo fcinfo,
								  EState *simple_eval_estate,
								  ResourceOwner simple_eval_resowner,
								  ResourceOwner procedure_resowner,
								  bool atomic);
extern PLiSQL_function *plisql_active_compound_trigger(Oid funcoid);
extern HeapTuple plisql_exec_trigger(PLiSQL_function * func,
									 TriggerData *trigdata);
extern void plisql_exec_event_trigger(PLiSQL_function * func,
									  EventTriggerData *trigdata);
extern void plisql_create_econtext(PLiSQL_execstate * estate);
extern void plisql_create_econtext_in(PLiSQL_execstate * estate,
									  SubTransactionId subid);
extern void plisql_destroy_econtext(PLiSQL_execstate * estate);
extern void plisql_drop_econtexts(PLiSQL_execstate * estate);
extern void plisql_drop_private_econtexts(EState *simple_eval_estate);
extern void plisql_xact_cb(XactEvent event, void *arg);
extern void plisql_subxact_cb(SubXactEvent event, SubTransactionId mySubid,
							  SubTransactionId parentSubid, void *arg);
extern PGDLLEXPORT Oid plisql_exec_get_datum_type(PLiSQL_execstate * estate,
												  PLiSQL_datum * datum);
extern void plisql_exec_get_datum_type_info(PLiSQL_execstate * estate,
											PLiSQL_datum * datum, Oid *typeId,
											int32 *typMod, Oid *collation);


/*
 * Functions for namespace handling in pl_funcs.c
 */
extern void plisql_ns_init(void);
extern void plisql_set_ns(PLiSQL_nsitem * cur);
extern void plisql_ns_push(const char *label, PLiSQL_label_type label_type);
extern void plisql_ns_pop(void);
extern PLiSQL_nsitem * plisql_ns_top(void);
extern void plisql_ns_additem(PLiSQL_nsitem_type itemtype, int itemno,
							  const char *name);
extern PGDLLEXPORT PLiSQL_nsitem *
plisql_ns_lookup(PLiSQL_nsitem * ns_cur, bool localmode, const char *name1,
				 const char *name2, const char *name3, int *names_used);
extern PLiSQL_nsitem * plisql_ns_lookup_label(PLiSQL_nsitem * ns_cur,
											  const char *name);
extern PLiSQL_nsitem * plisql_ns_find_nearest_loop(PLiSQL_nsitem * ns_cur);

/*
 * Other functions in pl_funcs.c
 */
extern PGDLLEXPORT const char *plisql_stmt_typename(PLiSQL_stmt * stmt);
extern const char *plisql_getdiag_kindname(PLiSQL_getdiag_kind kind);
extern void plisql_free_function_memory(PLiSQL_function * func, int start_datum,
										int start_inlinefunc);
extern void plisql_mark_local_assignment_targets(PLiSQL_function * func);
extern void plisql_dumptree(PLiSQL_function * func, int start_datum,
							int start_subprocfunc);

/*
 * Scanner functions in pl_scanner.c
 */

extern int	plisql_yylex(union YYSTYPE *yylvalp, YYLTYPE *yyllocp,
						 yyscan_t yyscanner);
extern int	plisql_token_length(yyscan_t yyscanner);
extern void plisql_push_back_token(int token, union YYSTYPE *yylvalp,
								   YYLTYPE *yyllocp, yyscan_t yyscanner);
extern bool plisql_token_is_unreserved_keyword(int token);
extern PLiSQL_cursor_attribute_kind plisql_scan_cursor_attribute(yyscan_t yyscanner,
																 int *endlocation);
extern void plisql_append_source_text(StringInfo buf, int startlocation,
									  int endlocation, yyscan_t yyscanner);
extern int	plisql_peek(yyscan_t yyscanner);
extern char *plisql_strip_returning_into(const char *str);
extern bool plisql_peek_is_word(const char *word, yyscan_t yyscanner);
extern bool plisql_peek_is_query(yyscan_t yyscanner);
extern void plisql_peek2(int *tok1_p, int *tok2_p, int *tok1_loc, int *tok2_loc,
						 yyscan_t yyscanner);
extern int	plisql_scanner_errposition(int location, yyscan_t yyscanner);
pg_noreturn extern void
			plisql_yyerror(YYLTYPE *yyllocp, PLiSQL_stmt_block * *plisql_parse_result_p,
						   yyscan_t yyscanner, const char *message);
extern int	plisql_location_to_lineno(int location, yyscan_t yyscanner);
extern int	plisql_latest_lineno(yyscan_t yyscanner);
extern yyscan_t plisql_scanner_init(const char *str);
extern yyscan_t plisql_scanner_init_processed(const char *str,
											  const char *source,
											  const OraCondShift *shifts,
											  int nshifts);
extern void plisql_scanner_finish(yyscan_t yyscanner);
extern void *plisql_get_yylex_global_proper(void);
extern void plisql_recover_yylex_global_proper(void *yylex_data);

/*
 * Externs in gram.y
 */
extern int	plisql_yyparse(PLiSQL_stmt_block * *plisql_parse_result_p,
						   yyscan_t yyscanner);

/*
 * Externs in pl_exec.c for exception context access (used by DBMS_UTILITY)
 */
extern PGDLLEXPORT char *plisql_get_current_exception_context(void);
extern PGDLLEXPORT bool plisql_get_current_exception(int level, const char **text,
													 const char **backtrace,
													 bool *with_handler);
extern PGDLLEXPORT bool plisql_is_called_by(const char *schema, const char *name);
extern PGDLLEXPORT char *plisql_get_call_stack(void);

#endif							/* PLISQL_H */
