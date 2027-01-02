/*-------------------------------------------------------------------------
 *
 * pl_handler.c		- Handler for the PL/iSQL
 *			  procedural language
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/pl/plisql/src/pl_handler.c
 *
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/namespace.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/ora_trigger.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "plisql.h"
#include "pl_subproc_function.h"
#include "pl_package.h"
#include "pl_autonomous.h"
#include "storage/proc.h"
#include "tcop/pquery.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/ora_compatible.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/varlena.h"
#include "commands/packagecmds.h"
#include "parser/parse_param.h"
#include "utils/datum.h"
#include "oracle_parser/ora_with_function.h"
#include "executor/executor.h"
#include "nodes/params.h"
#include "parser/parse_type.h"
#include "utils/typcache.h"


static bool plisql_extra_checks_check_hook(char **newvalue, void **extra, GucSource source);
static void plisql_extra_warnings_assign_hook(const char *newvalue, void *extra);
static void plisql_extra_errors_assign_hook(const char *newvalue, void *extra);

PG_MODULE_MAGIC_EXT(
					.name = "plisql",
					.version = PG_VERSION
);

/* Custom GUC variable */
static const struct config_enum_entry variable_conflict_options[] = {
	{"error", PLISQL_RESOLVE_ERROR, false},
	{"use_variable", PLISQL_RESOLVE_VARIABLE, false},
	{"use_column", PLISQL_RESOLVE_COLUMN, false},
	{NULL, 0, false}
};

int			plisql_variable_conflict = PLISQL_RESOLVE_COLUMN;

bool		plisql_print_strict_params = false;

bool		plisql_check_asserts = true;

static char *plisql_extra_warnings_string = NULL;
static char *plisql_extra_errors_string = NULL;
int			plisql_extra_warnings;
int			plisql_extra_errors;

/* Hook for plugins */
PLiSQL_plugin **plisql_plugin_ptr = NULL;

/* Active WITH-clause entries during WITH function execution (enables recursive calls) */
List *plisql_active_with_func_entries = NIL;


static bool
plisql_extra_checks_check_hook(char **newvalue, void **extra, GucSource source)
{
	char	   *rawstring;
	List	   *elemlist;
	ListCell   *l;
	int			extrachecks = 0;
	int		   *myextra;

	if (pg_strcasecmp(*newvalue, "all") == 0)
		extrachecks = PLISQL_XCHECK_ALL;
	else if (pg_strcasecmp(*newvalue, "none") == 0)
		extrachecks = PLISQL_XCHECK_NONE;
	else
	{
		/* Need a modifiable copy of string */
		rawstring = pstrdup(*newvalue);

		/* Parse string into list of identifiers */
		if (!SplitIdentifierString(rawstring, ',', &elemlist))
		{
			/* syntax error in list */
			GUC_check_errdetail("List syntax is invalid.");
			pfree(rawstring);
			list_free(elemlist);
			return false;
		}

		foreach(l, elemlist)
		{
			char	   *tok = (char *) lfirst(l);

			if (pg_strcasecmp(tok, "shadowed_variables") == 0)
				extrachecks |= PLISQL_XCHECK_SHADOWVAR;
			else if (pg_strcasecmp(tok, "too_many_rows") == 0)
				extrachecks |= PLISQL_XCHECK_TOOMANYROWS;
			else if (pg_strcasecmp(tok, "strict_multi_assignment") == 0)
				extrachecks |= PLISQL_XCHECK_STRICTMULTIASSIGNMENT;
			else if (pg_strcasecmp(tok, "all") == 0 || pg_strcasecmp(tok, "none") == 0)
			{
				GUC_check_errdetail("Key word \"%s\" cannot be combined with other key words.", tok);
				pfree(rawstring);
				list_free(elemlist);
				return false;
			}
			else
			{
				GUC_check_errdetail("Unrecognized key word: \"%s\".", tok);
				pfree(rawstring);
				list_free(elemlist);
				return false;
			}
		}

		pfree(rawstring);
		list_free(elemlist);
	}

	myextra = (int *) guc_malloc(LOG, sizeof(int));
	if (!myextra)
		return false;
	*myextra = extrachecks;
	*extra = myextra;

	return true;
}

static void
plisql_extra_warnings_assign_hook(const char *newvalue, void *extra)
{
	plisql_extra_warnings = *((int *) extra);
}

static void
plisql_extra_errors_assign_hook(const char *newvalue, void *extra)
{
	plisql_extra_errors = *((int *) extra);
}


/**
 * Initialize the PL/iSQL shared library at load time.
 *
 * Registers module GUC variables (including hooks for extra checks), reserves
 * the PL/iSQL GUC prefix, initializes module state and hash tables, registers
 * transaction and subtransaction callbacks, registers internal functions,
 * establishes the plugin rendezvous point, and initializes autonomous-transaction
 * support.
 *
 * DO NOT make this function static or rename it; PostgreSQL calls it at library
 * load time.
 */
void
_PG_init(void)
{
	/* Be sure we do initialization only once (should be redundant now) */
	static bool inited = false;

	if (inited)
		return;

	pg_bindtextdomain(TEXTDOMAIN);

	DefineCustomEnumVariable("plisql.variable_conflict",
							 gettext_noop("Sets handling of conflicts between PL/iSQL variable names and table column names."),
							 NULL,
							 &plisql_variable_conflict,
							 PLISQL_RESOLVE_COLUMN,
							 variable_conflict_options,
							 PGC_SUSET, 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("plisql.print_strict_params",
							 gettext_noop("Print information about parameters in the DETAIL part of the error messages generated on INTO ... STRICT failures."),
							 NULL,
							 &plisql_print_strict_params,
							 false,
							 PGC_USERSET, 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("plisql.check_asserts",
							 gettext_noop("Perform checks given in ASSERT statements."),
							 NULL,
							 &plisql_check_asserts,
							 true,
							 PGC_USERSET, 0,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("plisql.statement_rollback",
							 gettext_noop("Errors with a handler undo only the statement that failed, and not the block."),
							 gettext_noop("This also allows COMMIT and ROLLBACK in blocks with exception handlers."),
							 &plisql_statement_rollback,
							 true,
							 PGC_SUSET, 0,
							 NULL, NULL, NULL);

	DefineCustomStringVariable("plisql.extra_warnings",
							   gettext_noop("List of programming constructs that should produce a warning."),
							   NULL,
							   &plisql_extra_warnings_string,
							   "none",
							   PGC_USERSET, GUC_LIST_INPUT,
							   plisql_extra_checks_check_hook,
							   plisql_extra_warnings_assign_hook,
							   NULL);

	DefineCustomStringVariable("plisql.extra_errors",
							   gettext_noop("List of programming constructs that should produce an error."),
							   NULL,
							   &plisql_extra_errors_string,
							   "none",
							   PGC_USERSET, GUC_LIST_INPUT,
							   plisql_extra_checks_check_hook,
							   plisql_extra_errors_assign_hook,
							   NULL);

	MarkGUCPrefixReserved("plisql");

	plisql_HashTableInit();
	RegisterXactCallback(plisql_xact_cb, NULL);
	RegisterSubXactCallback(plisql_subxact_cb, NULL);
	SPI_renew_subxacts = &plisql_renew_subxacts;

	plisql_register_internal_func();

	/* Set up a rendezvous point with optional instrumentation plugin */
	plisql_plugin_ptr = (PLiSQL_plugin * *) find_rendezvous_variable("PLiSQL_plugin");

	inited = true;
}

/*
 * Cleanup: deregister internal routines.
 */
void _PG_fini(void);

void
_PG_fini(void)
{
	plisql_unregister_internal_func();
}

/* -----------------------------------------------------------------------
 * WITH clause inline function support (Phase 3: execution-time)
 *
 * buildWithFuncContainer and plisql_get_with_func live here (inside
 * plisql.so) so they can call plisql_compile_inline() without creating a
 * dependency from the main postgres binary on plisql internals.
 * ----------------------------------------------------------------------- */

/*
 * buildParamListForFunc — build a ParamListInfo for plisql_compile_inline.
 *
 * Supplies parameter names and types to the PL/iSQL compiler so that each
 * IN/INOUT parameter becomes a named variable accessible in the function body.
 */
static ParamListInfo
buildParamListForFunc(List *args)
{
	int			nparams = list_length(args);
	int			i;
	ListCell   *lc;
	ParamListInfo paramLI;

	if (nparams == 0)
		return NULL;

	paramLI = makeParamList(nparams);
	paramLI->paramnames = (char **) palloc0(nparams * sizeof(char *));

	i = 0;
	foreach(lc, args)
	{
		FunctionParameter *fp = (FunctionParameter *) lfirst(lc);
		Oid			ptype;
		int32		ptypmod;

		/*
		 * Resolve both the type OID and the typmod so that declarations like
		 * VARCHAR2(10) or NUMBER(5,2) are preserved on the parameter; using
		 * typenameTypeId() alone would drop the user-supplied modifier and
		 * leave ptypmod at its initial -1 ("no typmod") sentinel.
		 */
		typenameTypeIdAndMod(NULL, fp->argType, &ptype, &ptypmod);

		paramLI->paramnames[i]       = fp->name;
		paramLI->params[i].value     = (Datum) 0;
		paramLI->params[i].isnull    = true;
		paramLI->params[i].pflags    = 0;
		paramLI->params[i].ptype     = ptype;
		paramLI->params[i].ptypmod   = ptypmod;
		paramLI->params[i].pmode     = (char) fp->mode;
		i++;
	}

	return paramLI;
}

/*
 * buildWithFuncEntries — build a WithFuncEntry list from withFuncDefs.
 *
 * Creates the same descriptor structs that transformWithFuncDefs() builds at
 * parse time, but at execution time from the already-serialised InlineFunctionDef
 * list.  Stored in WithFuncContainer.func_entries so that
 * plisql_active_with_func_entries can be set while each WITH function executes,
 * allowing recursive and mutually-recursive calls (T10).
 */
static List *
buildWithFuncEntries(List *withFuncDefs)
{
	List	   *result = NIL;
	int			funcindex = 0;
	ListCell   *lc;

	foreach(lc, withFuncDefs)
	{
		InlineFunctionDef *ifd = (InlineFunctionDef *) lfirst(lc);
		WithFuncEntry *entry;
		List	   *argtypes = NIL;
		List	   *analyzeddefaults = NIL;
		ListCell   *alc;

		foreach(alc, ifd->args)
		{
			FunctionParameter *fp = (FunctionParameter *) lfirst(alc);

			if (fp->mode == FUNC_PARAM_OUT)
				continue;

			argtypes = lappend_oid(argtypes,
								   typenameTypeId(NULL, fp->argType));

			/*
			 * Default expressions are analyzed only at parse time
			 * (transformWithFuncDefs) where a real ParseState exists.  Here
			 * we have none, so record a NULL placeholder positionally aligned
			 * with argtypes.  withFuncLookupHook indexes analyzeddefaults by
			 * parameter position when nargs < nentryargs; without this the
			 * field would be uninitialized and list_nth() would read garbage.
			 */
			analyzeddefaults = lappend(analyzeddefaults, NULL);
		}

		entry = palloc(sizeof(WithFuncEntry));
		entry->funcname  = pstrdup(ifd->funcname);
		entry->argtypes  = argtypes;
		entry->rettype   = (ifd->rettype != NULL)
						   ? typenameTypeId(NULL, ifd->rettype)
						   : InvalidOid;
		entry->is_proc   = ifd->is_proc;
		entry->funcindex = funcindex++;
		entry->def       = ifd;
		entry->ndefaults = 0;
		entry->analyzeddefaults = analyzeddefaults;

		result = lappend(result, entry);
	}

	return result;
}

/*
 * fixupCompiledReturnType — patch fn_rettype after plisql_compile_inline.
 *
 * plisql_compile_inline always sets fn_rettype = VOIDOID.  We fix that up
 * so plisql_exec_function returns the correct type.
 */
static void
fixupCompiledReturnType(PLiSQL_function *func, Oid rettype, bool is_proc)
{
	int16	typlen;
	bool	typbyval;

	if (is_proc || rettype == InvalidOid)
	{
		func->fn_rettype    = VOIDOID;
		func->fn_retbyval   = true;
		func->fn_rettyplen  = sizeof(int32);
		func->fn_retistuple = false;
		func->fn_retisdomain = false;
		func->fn_prokind    = PROKIND_PROCEDURE;
		return;
	}

	func->fn_rettype    = rettype;
	func->fn_prokind    = PROKIND_FUNCTION;
	func->fn_retset     = false;

	get_typlenbyval(rettype, &typlen, &typbyval);
	func->fn_rettyplen  = typlen;
	func->fn_retbyval   = typbyval;
	func->fn_retistuple = (typlen == -2 || type_is_rowtype(rettype));
	func->fn_retisdomain = (get_typtype(rettype) == TYPTYPE_DOMAIN);
}

/* Error context callback for WITH FUNCTION compilation errors */
typedef struct
{
	const char *funcname;
	bool		is_proc;
} WithFuncCompileErrCtx;

static void
with_func_compile_error_callback(void *arg)
{
	WithFuncCompileErrCtx *ctx = (WithFuncCompileErrCtx *) arg;

	errcontext("while compiling WITH %s \"%s\"",
			   ctx->is_proc ? "PROCEDURE" : "FUNCTION",
			   ctx->funcname);
}

/*
 * buildWithFuncContainer — compile all WITH-clause functions and return a
 * container stored in EState.es_with_func_container.
 *
 * Called lazily on the first invocation of any WITH-clause function within
 * a query execution.  Subsequent calls within the same query reuse the
 * cached container.
 */
WithFuncContainer *
buildWithFuncContainer(EState *estate)
{
	PlannedStmt    *pstmt = estate->es_plannedstmt;
	MemoryContext   oldcxt;
	MemoryContext   mcxt;
	WithFuncContainer *container;
	int				nfuncs;
	int				i;
	ListCell	   *lc;

	if (pstmt->withFuncDefs == NIL)
		elog(ERROR, "statement has no functions in its WITH clause");

	nfuncs = list_length(pstmt->withFuncDefs);

	mcxt = AllocSetContextCreate(estate->es_query_cxt,
								 "WITH function container",
								 ALLOCSET_DEFAULT_SIZES);
	oldcxt = MemoryContextSwitchTo(mcxt);

	container = palloc0(sizeof(WithFuncContainer));
	container->nfuncs = nfuncs;
	container->funcs  = palloc0(nfuncs * sizeof(PLiSQL_subproc_function *));
	container->mcxt   = mcxt;
	container->func_entries = buildWithFuncEntries(pstmt->withFuncDefs);

	i = 0;
	foreach(lc, pstmt->withFuncDefs)
	{
		InlineFunctionDef		*ifd = (InlineFunctionDef *) lfirst(lc);
		ParamListInfo			 paramLI;
		PLiSQL_function			*compiled;
		PLiSQL_subproc_function *subprocfunc;
		Oid						 rettype;
		ErrorContextCallback	 errcallback;
		WithFuncCompileErrCtx	 errctx;
		OraParamScope			*save_oraparam_scope = CurrentOraParamScope;

		/*
		 * Set up error context so compilation errors name the function.
		 *
		 * Note: this push/pop pattern matches PG's plisql_compile in
		 * pl_comp.c (lines 345-1239) which similarly does NOT wrap in
		 * PG_TRY/PG_FINALLY.  If any of the calls below throws, the pop is
		 * skipped and error_context_stack carries a dangling pointer until
		 * postgres.c:4626 resets it at top-level command abort.  An earlier
		 * attempt to wrap in PG_TRY/PG_FINALLY caused a segfault in T11
		 * (interaction with PL/iSQL's internal EXCEPTION handler), so we
		 * follow PG's established convention here.
		 */
		errctx.funcname = ifd->funcname;
		errctx.is_proc  = ifd->is_proc;
		errcallback.callback = with_func_compile_error_callback;
		errcallback.arg		 = &errctx;
		errcallback.previous = error_context_stack;
		error_context_stack  = &errcallback;

		paramLI  = buildParamListForFunc(ifd->args);
		rettype = (ifd->rettype != NULL)
				  ? typenameTypeId(NULL, ifd->rettype)
				  : InvalidOid;
		/* the bind variables of the statement are not visible in there */
		CurrentOraParamScope = NULL;
		compiled = plisql_compile_inline(ifd->src, paramLI, false,
										 rettype, ifd->is_proc);
		CurrentOraParamScope = save_oraparam_scope;
		fixupCompiledReturnType(compiled, rettype, ifd->is_proc);

		/*
		 * Tag the compiled function so plisql_parser_setup knows this body
		 * is a WITH-clause inline subprogram and may see WITH-clause names.
		 * Without this tag, lexical scope leaks into catalog functions
		 * called from within a WITH-clause execution frame.
		 */
		compiled->is_with_clause_func = true;

		error_context_stack = errcallback.previous;

		subprocfunc = palloc0(sizeof(PLiSQL_subproc_function));
		subprocfunc->fno       = i;
		subprocfunc->func_name = pstrdup(ifd->funcname);
		subprocfunc->is_proc   = ifd->is_proc;
		subprocfunc->object_method_kind = OBJECT_METHOD_NONE;
		subprocfunc->function  = compiled;
		subprocfunc->src       = pstrdup(ifd->src);

		container->funcs[i] = subprocfunc;
		i++;
	}

	MemoryContextSwitchTo(oldcxt);

	return container;
}

/*
 * plisql_get_with_func — look up the compiled PLiSQL_function for a WITH-
 * clause function call.
 *
 * Called from plisql_call_handler() when function_from == FUNC_FROM_WITH_CLAUSE.
 * Builds the WithFuncContainer lazily on first call within a query.
 */
PLiSQL_function *
plisql_get_with_func(FunctionCallInfo fcinfo)
{
	EState			  *estate;
	WithFuncContainer *container;
	int				   fno;

	estate = (EState *) fcinfo->flinfo->fn_extra;
	if (estate == NULL)
		elog(ERROR, "WITH clause function has no executor state");

	fno = (int) fcinfo->flinfo->fn_oid;

	if (estate->es_with_func_container == NULL)
		estate->es_with_func_container = buildWithFuncContainer(estate);

	container = (WithFuncContainer *) estate->es_with_func_container;

	if (fno < 0 || fno >= container->nfuncs)
		elog(ERROR, "invalid WITH function index %d", fno);

	return container->funcs[fno]->function;
}

/*
 * The last call of a DETERMINISTIC function at one place of an SQL statement.
 *
 * Like Oracle, we don't call the function again if the arguments are the same.
 * Unlike a value computed by the planner, this is forgotten when the statement
 * ends: the function can read tables.
 */
typedef struct DeterministicCall
{
	FmgrInfo   *flinfo;			/* hash key */
	MemoryContextCallback callback;
	Node	   *fn_expr;		/* to be sure that it is the same call */
	MemoryContext context;		/* for args and result */
	bool		context_used;
	bool		valid;
	/* what data did it see? */
	LocalTransactionId lxid;
	TransactionId xmax;
	uint32		xcnt;
	CommandId	curcid;
	int			nargs;
	struct
	{
		int16		typlen;
		bool		typbyval;
		NullableDatum value;
	}			args[FLEXIBLE_ARRAY_MEMBER];
	/* the result is the last element */
} DeterministicCall;

static HTAB *deterministic_calls = NULL;

/* The one that was used last, to save the lookup */
static DeterministicCall *last_deterministic_call = NULL;

typedef struct DeterministicEntry
{
	FmgrInfo   *flinfo;
	DeterministicCall *call;
} DeterministicEntry;

static void
forget_deterministic_call(void *arg)
{
	if (last_deterministic_call == arg)
		last_deterministic_call = NULL;
	(void) hash_search(deterministic_calls, &((DeterministicCall *) arg)->flinfo,
					   HASH_REMOVE, NULL);
}

/*
 * Find what we know of former calls, or return NULL if that can't be used for
 * this call.
 */
static DeterministicCall *
get_deterministic_call(FunctionCallInfo fcinfo, PLiSQL_function *func)
{
	FmgrInfo   *flinfo = fcinfo->flinfo;
	int			nargs = fcinfo->nargs;
	DeterministicEntry *entry;
	DeterministicCall *call;
	bool		found;

	/*
	 * The node tells that this belongs to a statement, and not to a cache that
	 * lives as long as the session.
	 */
	if (!func->fn_deterministic || !plisql_called_by_sql() ||
		func->fn_retset || func->out_param_varno >= 0 ||
		flinfo->fn_expr == NULL || !IsA(flinfo->fn_expr, FuncExpr))
		return NULL;

	if (last_deterministic_call != NULL &&
		last_deterministic_call->flinfo == flinfo &&
		last_deterministic_call->fn_expr == flinfo->fn_expr)
		return last_deterministic_call;

	if (deterministic_calls == NULL)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(FmgrInfo *);
		ctl.entrysize = sizeof(DeterministicEntry);
		deterministic_calls = hash_create("DETERMINISTIC calls", 32, &ctl,
										  HASH_ELEM | HASH_BLOBS);
	}

	entry = (DeterministicEntry *) hash_search(deterministic_calls, &flinfo,
											   HASH_FIND, NULL);
	if (entry != NULL)
	{
		if (entry->call->fn_expr != flinfo->fn_expr)
			return NULL;
		last_deterministic_call = entry->call;
		return entry->call;
	}

	call = (DeterministicCall *)
		MemoryContextAllocZero(flinfo->fn_mcxt,
							   offsetof(DeterministicCall, args) +
							   (nargs + 1) * sizeof(call->args[0]));
	call->flinfo = flinfo;
	call->fn_expr = flinfo->fn_expr;
	call->nargs = nargs;
	for (int i = 0; i < nargs; i++)
		get_typlenbyval(get_fn_expr_argtype(flinfo, i),
						&call->args[i].typlen, &call->args[i].typbyval);
	get_typlenbyval(get_fn_expr_rettype(flinfo),
					&call->args[nargs].typlen, &call->args[nargs].typbyval);
	call->context = AllocSetContextCreate(flinfo->fn_mcxt, "DETERMINISTIC call",
										  ALLOCSET_SMALL_SIZES);

	entry = (DeterministicEntry *) hash_search(deterministic_calls, &flinfo,
											   HASH_ENTER, &found);
	entry->call = call;
	call->callback.func = forget_deterministic_call;
	call->callback.arg = call;
	MemoryContextRegisterResetCallback(flinfo->fn_mcxt, &call->callback);
	last_deterministic_call = call;

	return call;
}

/* Does the call have the same arguments as the last one? */
static bool
is_same_deterministic_call(FunctionCallInfo fcinfo, DeterministicCall *call)
{
	Snapshot	snapshot = GetActiveSnapshot();

	if (!call->valid || call->nargs != fcinfo->nargs ||
		call->lxid != MyProc->vxid.lxid ||
		call->xmax != snapshot->xmax || call->xcnt != snapshot->xcnt ||
		call->curcid != snapshot->curcid)
		return false;

	for (int i = 0; i < call->nargs; i++)
	{
		NullableDatum *last = &call->args[i].value;

		if (last->isnull != fcinfo->args[i].isnull)
			return false;
		if (!last->isnull &&
			!datumIsEqual(last->value, fcinfo->args[i].value,
						  call->args[i].typbyval, call->args[i].typlen))
			return false;
	}

	return true;
}

/* Keep a value, or return false if it is too large, or can change */
static bool
keep_deterministic_value(DeterministicCall *call, int i, NullableDatum value)
{
	int16		typlen = call->args[i].typlen;
	bool		typbyval = call->args[i].typbyval;

	if (!value.isnull && !typbyval)
	{
		if (typlen == -1 &&
			VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(value.value)))
			return false;
		if (datumGetSize(value.value, typbyval, typlen) > BLCKSZ)
			return false;
		call->context_used = true;
		value.value = datumCopy(value.value, typbyval, typlen);
	}
	call->args[i].value = value;
	return true;
}

static void
keep_deterministic_call(FunctionCallInfo fcinfo, DeterministicCall *call,
						Datum result)
{
	MemoryContext oldcontext;
	NullableDatum value = {.value = result, .isnull = fcinfo->isnull};
	Snapshot	snapshot = GetActiveSnapshot();

	call->valid = false;
	if (call->nargs != fcinfo->nargs)
		return;

	if (call->context_used)
		MemoryContextReset(call->context);
	call->context_used = false;
	oldcontext = MemoryContextSwitchTo(call->context);
	call->lxid = MyProc->vxid.lxid;
	call->xmax = snapshot->xmax;
	call->xcnt = snapshot->xcnt;
	call->curcid = snapshot->curcid;
	call->valid = keep_deterministic_value(call, call->nargs, value);
	for (int i = 0; i < call->nargs && call->valid; i++)
		call->valid = keep_deterministic_value(call, i, fcinfo->args[i]);
	MemoryContextSwitchTo(oldcontext);
}

/* Get a copy of the result of the last call, in the current memory context */
static Datum
get_deterministic_result(FunctionCallInfo fcinfo, const DeterministicCall *call)
{
	const NullableDatum *result = &call->args[call->nargs].value;

	fcinfo->isnull = result->isnull;
	if (result->isnull)
		return (Datum) 0;
	return datumCopy(result->value, call->args[call->nargs].typbyval,
					 call->args[call->nargs].typlen);
}

/* ----------
 * plisql_call_handler
 *
 * The PostgreSQL function manager and trigger manager
 * call this function for execution of PL/iSQL procedures.
 * ----------
 */
PG_FUNCTION_INFO_V1(plisql_call_handler);

Datum
plisql_call_handler(PG_FUNCTION_ARGS)
{
	bool		nonatomic;
	PLiSQL_function *func;
	PLiSQL_execstate *save_cur_estate;
	ResourceOwner procedure_resowner;
	volatile Datum retval = (Datum) 0;
	int			rc;

	char		function_from = plisql_function_from(fcinfo);
	bool		enter_package;
	OraParamScope *save_oraparam_scope = CurrentOraParamScope;
	volatile List *save_with_func_entries = NIL;
	volatile EState *save_with_func_estate = NULL;
	int			save_nestlevel = -1;
	Oid			fn_schema;
	RoutineSchemaFrame schemaframe;
	PLiSQL_package_frame package_frame;
	PLiSQL_routine_state save_routine_state = plisql_routine_state;
	volatile bool failed = true;
	MemoryContext callercontext = CurrentMemoryContext;
	DeterministicCall *deterministic_call = NULL;

	/* Most often, a call that can be saved is at the same place as the last */
	if (last_deterministic_call != NULL &&
		last_deterministic_call->flinfo == fcinfo->flinfo &&
		last_deterministic_call->fn_expr == fcinfo->flinfo->fn_expr &&
		plisql_called_by_sql() && ActiveSnapshotSet() &&
		is_same_deterministic_call(fcinfo, last_deterministic_call))
		return get_deterministic_result(fcinfo, last_deterministic_call);

	/* The body of an Oracle-style trigger is compiled and run in its own way */
	if (CALLED_AS_TRIGGER(fcinfo) || CALLED_AS_EVENT_TRIGGER(fcinfo))
		save_nestlevel = BeginTriggerBody(fcinfo->flinfo->fn_oid);

	nonatomic = plisql_is_nonatomic_call(fcinfo);

	/*
	 * The caller can be in PostgreSQL mode.  A procedure that can end the
	 * transaction can't be called there.
	 */
	if (compatible_db != ORA_PARSER && save_nestlevel < 0 && !nonatomic)
		save_nestlevel = enter_oracle_mode();

	/*
	 * Connect to SPI manager
	 */
	SPI_connect_ext(SPI_OPT_ORA_NAMES | (nonatomic ? SPI_OPT_NONATOMIC : 0));

	/* Find or compile the function */
	if (function_from == FUNC_FROM_SUBPROCFUNC)
		func = plisql_get_subproc_func(fcinfo, false);
	else if (function_from == FUNC_FROM_PACKAGE)
	{
		func = plisql_get_package_func(fcinfo, false);
	}
	else if (function_from == FUNC_FROM_WITH_CLAUSE)
	{
		func = plisql_get_with_func(fcinfo);

		/*
		 * Make WITH-clause entries and the owning EState visible during this
		 * function's execution so that recursive and mutually-recursive calls
		 * can be resolved.  We save/restore to handle nested WITH-clause
		 * calls correctly.
		 */
		{
			EState		   *wf_estate = (EState *) fcinfo->flinfo->fn_extra;
			WithFuncContainer *wc =
				(WithFuncContainer *) wf_estate->es_with_func_container;

			save_with_func_entries = plisql_active_with_func_entries;
			plisql_active_with_func_entries = wc->func_entries;

			save_with_func_estate = plisql_active_with_func_estate;
			plisql_active_with_func_estate = wf_estate;
		}
	}
	else if (CALLED_AS_TRIGGER(fcinfo) &&
			 (func = plisql_active_compound_trigger(fcinfo->flinfo->fn_oid)) != NULL)
	{
		/* Stay with the function whose variables the other sections set */
	}
	else
		func = plisql_compile(fcinfo, false);

	/*
	 * Is this a subprogram of a package that is called by something else than
	 * another one?  The query of a package's cursor calls it directly, but runs
	 * whenever rows are fetched, and anybody can do that.
	 */
	enter_package = function_from == FUNC_FROM_PACKAGE ||
		(function_from == FUNC_FROM_SUBPROCFUNC &&
		 plisql_is_package_body((PLiSQL_function *)
								((FuncExpr *) fcinfo->flinfo->fn_expr)->parent_func));
	if (enter_package && function_from == FUNC_FROM_SUBPROCFUNC)
		((PLiSQL_function *)
		 ((FuncExpr *) fcinfo->flinfo->fn_expr)->parent_func)->use_count++;

	/*
	 * Where are names looked up?  A nested subprogram goes on with the path
	 * of the routine around it, unlike a subprogram of a package.
	 */
	fn_schema = enter_package ? InvalidOid : func->fn_schema;

	if (plisql_routine_state.estate != NULL)
		plisql_check_package_versions(plisql_routine_state.estate->func, func);

	/* Record the active function for this SPI level. */
	SPI_remember_func(func);

	/* Must save and restore prior value of cur_estate */
	save_cur_estate = func->cur_estate;

	/* Mark the function as busy, so it can't be deleted from under us */
	func->use_count++;

	/*
	 * If we'll need a procedure-lifespan resowner to execute any CALL or DO
	 * statements, create it now.  Since this resowner is not tied to any
	 * parent, failing to free it would result in process-lifespan leaks.
	 * Therefore, be very wary of adding any code between here and the PG_TRY
	 * block.
	 */
	procedure_resowner =
		(nonatomic && func->requires_procedure_resowner) ?
		ResourceOwnerCreate(NULL, "PL/iSQL procedure resources") : NULL;

	if (OidIsValid(fn_schema))
		EnterRoutineSchema(&schemaframe, fn_schema);
	memset(&package_frame, 0, sizeof(package_frame));
	if (save_routine_state.estate == NULL)
		plisql_sql_rowcount = -1;
	deterministic_call = get_deterministic_call(fcinfo, func);

	PG_TRY();
	{
		/*
		 * The bind variables of an anonymous block can be used in its nested
		 * subprograms, but in no other routine.
		 */
		if (enter_package || function_from != FUNC_FROM_SUBPROCFUNC)
			CurrentOraParamScope = NULL;

		/* A subprogram of a package has the rights and names of the package. */
		if (enter_package)
			plisql_enter_package(&package_frame, func->item->pkey);

		/*
		 * Determine if called as function or trigger and call appropriate
		 * subhandler
		 */
		if (deterministic_call != NULL &&
			is_same_deterministic_call(fcinfo, deterministic_call))
		{
			MemoryContext oldcontext = MemoryContextSwitchTo(callercontext);

			retval = get_deterministic_result(fcinfo, deterministic_call);
			MemoryContextSwitchTo(oldcontext);
			deterministic_call = NULL;
		}
		else if (func->fn_is_autonomous)
			retval = plisql_exec_autonomous(func, fcinfo, NULL, NULL,
											callercontext);
		else if (CALLED_AS_TRIGGER(fcinfo))
			retval = PointerGetDatum(plisql_exec_trigger(func,
														 (TriggerData *) fcinfo->context));
		else if (CALLED_AS_EVENT_TRIGGER(fcinfo))
		{
			plisql_exec_event_trigger(func,
									  (EventTriggerData *) fcinfo->context);
			/* there's no return value in this case */
		}
		else
			retval = plisql_exec_function(func, fcinfo,
										  NULL, NULL,
										  procedure_resowner,
										  !nonatomic);
		if (deterministic_call != NULL)
			keep_deterministic_call(fcinfo, deterministic_call, retval);
		failed = false;
	}
	PG_FINALLY();
	{
		plisql_leave_package(&package_frame);
		if (OidIsValid(fn_schema))
			LeaveRoutineSchema(&schemaframe);

		CurrentOraParamScope = save_oraparam_scope;
		plisql_leave_routine(&save_routine_state, failed);
		ora_lob_buffer = NULL;

		/* Restore WITH-clause globals saved before WITH function execution */
		if (function_from == FUNC_FROM_WITH_CLAUSE)
		{
			plisql_active_with_func_entries = (List *) save_with_func_entries;
			plisql_active_with_func_estate  = (EState *) save_with_func_estate;
		}

		/* Decrement use-count, restore cur_estate */
		func->use_count--;
		func->cur_estate = save_cur_estate;

		if (enter_package)
			release_package_func_usecount(fcinfo);

		/* Be sure to release the procedure resowner if any */
		if (procedure_resowner)
		{
			ReleaseAllPlanCacheRefsInOwner(procedure_resowner);
			ResourceOwnerDelete(procedure_resowner);
		}
	}
	PG_END_TRY();

	/* Was this the last use of something that was replaced meanwhile? */
	if (func->use_count == 0 &&
		(func->item != NULL ? !func->item->intable : func->fn_hashkey == NULL))
		plisql_close_unused_package_cursors();

	/*
	 * Disconnect from SPI manager
	 */
	if ((rc = SPI_finish()) != SPI_OK_FINISH)
		elog(ERROR, "SPI_finish failed: %s", SPI_result_code_string(rc));

	/* The expression goes on, and needs one even if this was a new transaction */
	if (nonatomic && fcinfo->context == NULL)
		EnsurePortalSnapshotExists();

	/* If an error occurs, (sub)transaction abort undoes this instead. */
	if (save_nestlevel > 0)
		AtEOXact_GUC(true, save_nestlevel);

	return retval;
}

/* ----------
 * plisql_inline_handler
 *
 * Called by PostgreSQL to execute an anonymous code block
 * ----------
 */

/*
 * A client can pass a reference to a LOB of a table as a parameter of a block.
 * In the block this is a CLOB or BLOB, as if a query had selected it.
 */
static ParamListInfo
take_lob_references(ParamListInfo params)
{
	ParamListInfo result = NULL;

	for (int i = 0; i < params->numParams; i++)
	{
		ParamExternData *param = &params->params[i];
		PLiSQL_lobs *lobs;

		if (param->ptype != ORA_LOB_REFOID)
			continue;
		if (param->isnull)
			ereport(ERROR,
					(errcode(ERRCODE_INDETERMINATE_DATATYPE),
					 errmsg("the type of parameter %d is not known", i + 1),
					 errdetail("The reference to the LOB is null."),
					 errhint("Use the type CLOB or BLOB for the parameter.")));
		if (result == NULL)
		{
			Size		size = offsetof(ParamListInfoData, params) +
				params->numParams * sizeof(ParamExternData);

			result = palloc(size);
			memcpy(result, params, size);
			result->outctext = CurrentMemoryContext;
			result->paramlobs = palloc0_array(void *, params->numParams);
		}
		lobs = palloc0(offsetof(PLiSQL_lobs, refs) + sizeof(PLiSQL_lob_ref));
		lobs->nrefs = 1;
		param = &result->params[i];
		param->value =
			PointerGetDatum(OraLobFromClient(&lobs->refs[0].lob,
											 (const OraLobRef *) DatumGetPointer(param->value),
											 &param->ptype));
		result->paramlobs[i] = lobs;
	}
	return result ? result : params;
}

PG_FUNCTION_INFO_V1(plisql_inline_handler);

Datum
plisql_inline_handler(PG_FUNCTION_ARGS)
{
	LOCAL_FCINFO(fake_fcinfo, FUNC_MAX_ARGS);
	InlineCodeBlock *codeblock = castNode(InlineCodeBlock, DatumGetPointer(PG_GETARG_DATUM(0)));
	PLiSQL_function *func;
	FmgrInfo	flinfo;
	EState	   *simple_eval_estate;
	ResourceOwner simple_eval_resowner;
	Datum		retval;
	int			rc;
	OraParamScope scope;
	MemoryContext oldcontext = CurrentMemoryContext;
	PLiSQL_routine_state save_routine_state = plisql_routine_state;

	/* fake_fcinfo has room for FUNC_MAX_ARGS arguments only */
	if (codeblock->params != NULL && codeblock->params->numParams > FUNC_MAX_ARGS)
		ereport(ERROR,
				(errcode(ERRCODE_TOO_MANY_ARGUMENTS),
				 errmsg("cannot pass more than %d arguments to an anonymous block",
						FUNC_MAX_ARGS)));

	/*
	 * Connect to SPI manager
	 */
	SPI_connect_ext(SPI_OPT_ORA_NAMES | (codeblock->atomic ? 0 : SPI_OPT_NONATOMIC));

	if (codeblock->toplevel && codeblock->params != NULL)
		codeblock->params = take_lob_references(codeblock->params);

	/*
	 * The names of the bind variables are needed until the end, since most
	 * expressions are only parsed when they are evaluated.  ExecuteDoStmt()
	 * restores the previous scope.
	 */
	if (codeblock->params != NULL)
	{
		EnterOraParamScope(&scope, CurrentMemoryContext);
		scope.bind_by_name = (codeblock->params->paramnames != NULL);
	}

	/* Compile the anonymous code block */
	func = plisql_compile_inline(codeblock->source_text, codeblock->params, codeblock->do_from_call,
								VOIDOID, false);

	/* Record the active function for this SPI level. */
	SPI_remember_func(func);

	/* check variables */
	if (codeblock->params != NULL && SPI_get_connected() == 0)
	{
		PG_TRY();
		{
			check_variables_does_match(codeblock->params->numParams);
		}

		PG_CATCH();
		{
			plisql_subxact_cb(SUBXACT_EVENT_ABORT_SUB,
							  GetCurrentSubTransactionId(),
							  0, NULL);

			plisql_free_function_memory(func, 0, 0);

			/* throw out the error */
			PG_RE_THROW();
		}

		PG_END_TRY();
	}

	/* Mark the function as busy, just pro forma */
	func->use_count++;

	/*
	 * Set up a fake fcinfo with just enough info to satisfy
	 * plisql_exec_function().  In particular note that this sets things up
	 * with no arguments passed.
	 */
	if (codeblock->params)
		MemSet(fake_fcinfo, 0, SizeForFunctionCallInfo(codeblock->params->numParams));
	else
		MemSet(fake_fcinfo, 0, SizeForFunctionCallInfo(0));

	MemSet(&flinfo, 0, sizeof(flinfo));
	fake_fcinfo->flinfo = &flinfo;
	fake_fcinfo->context = (Node *) codeblock;
	flinfo.fn_oid = InvalidOid;
	flinfo.fn_mcxt = CurrentMemoryContext;

	/*
	 * Create a private EState and resowner for simple-expression execution.
	 * Notice that these are NOT tied to transaction-level resources; they
	 * must survive any COMMIT/ROLLBACK the DO block executes, since we will
	 * unconditionally try to clean them up below.  (Hence, be wary of adding
	 * anything that could fail between here and the PG_TRY block.)  See the
	 * comments for shared_simple_eval_estate.
	 *
	 * Because this resowner isn't tied to the calling transaction, we can
	 * also use it as the "procedure" resowner for any CALL statements.  That
	 * helps reduce the opportunities for failure here.
	 */
	simple_eval_estate = CreateExecutorState();
	simple_eval_resowner =
		ResourceOwnerCreate(NULL, "PL/iSQL DO block simple expressions");

	if (codeblock->params)
	{
		int			i;

		fake_fcinfo->nargs = codeblock->params->numParams;
		for (i = 0; i < codeblock->params->numParams; ++i)
		{
			fake_fcinfo->args[i].value = codeblock->params->params[i].value;
			fake_fcinfo->args[i].isnull = codeblock->params->params[i].isnull;
		}
	}

	if (save_routine_state.estate == NULL)
		plisql_sql_rowcount = -1;

	/* And run the function */
	plisql_running_blocks++;
	PG_TRY();
	{
		plisql_block_params = codeblock->params;
		if (func->fn_is_autonomous)
			retval = plisql_exec_autonomous(func, fake_fcinfo,
											simple_eval_estate,
											simple_eval_resowner,
											oldcontext);
		else
			retval = plisql_exec_function(func, fake_fcinfo,
										  simple_eval_estate,
										  simple_eval_resowner,
										  simple_eval_resowner, /* see above */
										  codeblock->atomic);
		plisql_leave_routine(&save_routine_state, false);
		plisql_blocks_run++;
		plisql_running_blocks--;
	}
	PG_CATCH();
	{
		plisql_running_blocks--;
		plisql_leave_routine(&save_routine_state, true);
		/*
		 * We need to clean up what would otherwise be long-lived resources
		 * accumulated by the failed DO block, principally cached plans for
		 * statements (which can be flushed by plisql_free_function_memory),
		 * execution trees for simple expressions, which are in the private
		 * EState, and cached-plan refcounts held by the private resowner.
		 *
		 * Before releasing the private EState, we must clean up any
		 * simple_econtext_stack entries pointing into it, which we can do by
		 * invoking the subxact callback.  (It will be called again later if
		 * some outer control level does a subtransaction abort, but no harm
		 * is done.)  We cheat a bit knowing that plisql_subxact_cb does not
		 * pay attention to its parentSubid argument.  That doesn't find those
		 * of an outer subtransaction, which are there if the block has set a
		 * savepoint.
		 */
		plisql_subxact_cb(SUBXACT_EVENT_ABORT_SUB,
						  GetCurrentSubTransactionId(),
						  0, NULL);
		plisql_drop_private_econtexts(simple_eval_estate);

		/* Clean up the private EState and resowner */
		FreeExecutorState(simple_eval_estate);
		ReleaseAllPlanCacheRefsInOwner(simple_eval_resowner);
		ResourceOwnerDelete(simple_eval_resowner);

		/* Function should now have no remaining use-counts ... */
		func->use_count--;
		Assert(func->use_count == 0);

		/* ... so we can free subsidiary storage */
		plisql_free_function_memory(func, 0, 0);

		/* For CALL statements, the client expects only the primary message */
		if (codeblock->do_from_call && oldcontext != ErrorContext)
		{
			ErrorData  *edata;

			MemoryContextSwitchTo(oldcontext);
			edata = CopyErrorData();
			FlushErrorState();
			if (edata->message)
			{
				edata->detail = NULL;
				edata->detail_log = NULL;
				edata->hint = NULL;
				edata->context = NULL;
				edata->backtrace = NULL;
				edata->internalquery = NULL;
				edata->cursorpos = 0;
				edata->internalpos = 0;
			}
			ThrowErrorData(edata);
		}

		/* And propagate the error */
		PG_RE_THROW();
	}
	PG_END_TRY();

	if (codeblock->params != NULL && codeblock->params->haveout)
	{
		int			i;
		int16		typLen;
		bool		typByVal;
		MemoryContext old;

		/*
		 * use datumCopy to pass variables, first switch to the caller's
		 * context if it gave one, else to the saved memory context
		 */
		old = MemoryContextSwitchTo(codeblock->params->outctext ?
									codeblock->params->outctext :
									Ora_spi_saved_memorycontext());
		for (i = 0; i < fake_fcinfo->nargs; ++i)
		{
			if (!fake_fcinfo->args[i].isnull)
			{
				get_typlenbyval(codeblock->params->params[i].ptype, &typLen, &typByVal);

				/*
				 * use datumCopy because fake_fcinfo memory will be freed by
				 * FreeExecutorState
				 */
				codeblock->params->params[i].value = datumCopy(fake_fcinfo->args[i].value, typByVal, typLen);
				codeblock->params->params[i].isnull = fake_fcinfo->args[i].isnull;
			}
			else
			{
				codeblock->params->params[i].value = (Datum) 0;
				codeblock->params->params[i].isnull = fake_fcinfo->args[i].isnull;
			}
		}
		codeblock->params->outassigned = true;

		/* switch to old memory context */
		MemoryContextSwitchTo(old);
	}

	/* Clean up the private EState and resowner */
	FreeExecutorState(simple_eval_estate);
	ReleaseAllPlanCacheRefsInOwner(simple_eval_resowner);
	ResourceOwnerDelete(simple_eval_resowner);

	/* Function should now have no remaining use-counts ... */
	func->use_count--;
	Assert(func->use_count == 0);

	/* ... so we can free subsidiary storage */
	plisql_free_function_memory(func, 0, 0);
	plisql_close_unused_package_cursors();

	/*
	 * Disconnect from SPI manager
	 */
	if ((rc = SPI_finish()) != SPI_OK_FINISH)
		elog(ERROR, "SPI_finish failed: %s", SPI_result_code_string(rc));

	return retval;
}

/* a function for plisql_test_compile() */
typedef struct plisql_test_function
{
	Oid			funcoid;
	bool		is_dml_trigger;
	bool		is_event_trigger;
} plisql_test_function;

/*
 * Test-compile a function
 */
static void
plisql_test_compile(void *arg)
{
	plisql_test_function *test = (plisql_test_function *) arg;
	LOCAL_FCINFO(fake_fcinfo, 0);
	FmgrInfo	flinfo;
	int			rc;
	int			save_nestlevel = -1;
	TriggerData trigdata;
	EventTriggerData etrigdata;

	/*
	 * Connect to SPI manager (is this needed for compilation?)
	 */
	if ((rc = SPI_connect_ext(SPI_OPT_ORA_NAMES)) != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed: %s", SPI_result_code_string(rc));

	/*
	 * Set up a fake fcinfo with just enough info to satisfy
	 * plisql_compile().
	 */
	MemSet(fake_fcinfo, 0, SizeForFunctionCallInfo(0));
	MemSet(&flinfo, 0, sizeof(flinfo));
	fake_fcinfo->flinfo = &flinfo;
	flinfo.fn_oid = test->funcoid;
	flinfo.fn_mcxt = CurrentMemoryContext;
	if (test->is_dml_trigger)
	{
		MemSet(&trigdata, 0, sizeof(trigdata));
		trigdata.type = T_TriggerData;
		fake_fcinfo->context = (Node *) &trigdata;
		save_nestlevel = BeginTriggerBody(test->funcoid);
	}
	else if (test->is_event_trigger)
	{
		MemSet(&etrigdata, 0, sizeof(etrigdata));
		etrigdata.type = T_EventTriggerData;
		fake_fcinfo->context = (Node *) &etrigdata;
		save_nestlevel = BeginTriggerBody(test->funcoid);
	}

	/* Calls can use what is compiled here, and they are in Oracle mode. */
	if (save_nestlevel < 0)
		save_nestlevel = enter_oracle_mode();

	PG_TRY();
	{
		/* Test-compile the function */
		plisql_compile(fake_fcinfo, true);
	}
	PG_CATCH();
	{
		/*
		 * Disconnect from SPI manager
		 */
		if ((rc = SPI_finish()) != SPI_OK_FINISH)
			elog(ERROR, "SPI_finish failed: %s", SPI_result_code_string(rc));

		PG_RE_THROW();
	}
	PG_END_TRY();

	/*
	 * Disconnect from SPI manager
	 */
	if ((rc = SPI_finish()) != SPI_OK_FINISH)
		elog(ERROR, "SPI_finish failed: %s", SPI_result_code_string(rc));

	if (save_nestlevel > 0)
		AtEOXact_GUC(true, save_nestlevel);
}

/* ----------
 * plisql_validator
 *
 * This function attempts to validate a PL/iSQL function at
 * CREATE FUNCTION time.
 * ----------
 */
PG_FUNCTION_INFO_V1(plisql_validator);

Datum
plisql_validator(PG_FUNCTION_ARGS)
{
	Oid			funcoid = PG_GETARG_OID(0);
	HeapTuple	tuple;
	Form_pg_proc proc;
	char		functyptype;
	int			numargs;
	Oid		   *argtypes;
	char	  **argnames;
	char	   *argmodes;
	char	  **argtypenames;
	bool		is_dml_trigger = false;
	bool		is_event_trigger = false;
	plisql_test_function test;
	int			i;

	if (!CheckFunctionValidatorAccess(fcinfo->flinfo->fn_oid, funcoid))
		PG_RETURN_VOID();

	/* Get the new function's pg_proc entry */
	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcoid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for function %u", funcoid);
	proc = (Form_pg_proc) GETSTRUCT(tuple);

	functyptype = get_typtype(proc->prorettype);

	/* Disallow pseudotype result */
	/* except for TRIGGER, EVTTRIGGER, RECORD, VOID, or polymorphic */
	if (functyptype == TYPTYPE_PSEUDO)
	{
		if (proc->prorettype == TRIGGEROID)
			is_dml_trigger = true;
		else if (proc->prorettype == EVENT_TRIGGEROID)
			is_event_trigger = true;
		else if (proc->prorettype != RECORDOID &&
				 proc->prorettype != VOIDOID &&
				 !IsPolymorphicType(proc->prorettype) &&
				 !plisql_proc_returns_pkg_collection(tuple))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("PL/iSQL functions cannot return type %s",
							format_type_be(proc->prorettype))));
	}

	/* Disallow pseudotypes in arguments (either IN or OUT) */
	/* except for RECORD, polymorphic, and package collection types */
	numargs = get_func_arg_info(tuple,
								&argtypes, &argnames, &argmodes);
	get_func_typename_info(tuple, &argtypenames, NULL);
	for (i = 0; i < numargs; i++)
	{
		if (get_typtype(argtypes[i]) == TYPTYPE_PSEUDO)
		{
			if (argtypes[i] != RECORDOID &&
				!IsPolymorphicType(argtypes[i]) &&
				!plisql_is_pkg_collection_type(argtypes[i],
											   argtypenames ? argtypenames[i] : NULL))
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("PL/iSQL functions cannot accept type %s",
								format_type_be(argtypes[i]))));
		}
	}

	test.funcoid = funcoid;
	test.is_dml_trigger = is_dml_trigger;
	test.is_event_trigger = is_event_trigger;

	/*
	 * Postpone body checks if !check_function_bodies, but record what the
	 * function depends on, as far as possible.  The function that belongs to
	 * a trigger with an inline body is never dumped, so it doesn't matter.
	 */
	if (check_function_bodies)
	{
		PG_TRY();
		{
			plisql_test_compile(&test);
		}
		PG_FINALLY();
		{
			ReleaseSysCache(tuple);
		}
		PG_END_TRY();
	}
	else
	{
		Oid			namespaceId = proc->pronamespace;
		bool		is_inline = !heap_attisnull(tuple, Anum_pg_proc_probin, NULL);

		ReleaseSysCache(tuple);
		if (!is_inline &&
			!plisql_try_compile(plisql_test_compile, &test, namespaceId))
			(void) plisql_try_compile(plisql_record_signature_dependencies,
									  &funcoid, namespaceId);
	}

	PG_RETURN_VOID();
}
