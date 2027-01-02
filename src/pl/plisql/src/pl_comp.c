/*-------------------------------------------------------------------------
 *
 * pl_comp.c		- Compiler part of the PL/iSQL
 *			  procedural language
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/pl/plisql/src/pl_comp.c
 *
 * add the file for requirement "SQL PARSER"
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <ctype.h>

#include "access/htup_details.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_synonym.h"
#include "catalog/pg_type.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "parser/parse_param.h"
#include "parser/parse_coerce.h"
#include "parser/parse_type.h"
#include "plisql.h"
#include "pl_subproc_function.h"
#include "pl_package.h"
#include "pl_exception_type.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/ora_compatible.h"
#include "utils/ora_rowid.h"
#include "utils/memutils.h"
#include "utils/regproc.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "commands/ora_trigger.h"
#include "commands/proclang.h"
#include "commands/view.h"
#include "catalog/pg_package.h"
#include "access/table.h"
#include "catalog/indexing.h"
#include "access/skey.h"
#include "catalog/pg_depend.h"
#include "access/genam.h"


/* ----------
 * Our own local and global variables
 * ----------
 */

int	datums_alloc; 
int	plisql_nDatums;
PLiSQL_datum **plisql_Datums;
int			datums_last;

char	   *plisql_error_funcname;
bool		plisql_DumpExecTree = false;
bool		plisql_check_syntax = false;

PLiSQL_function *plisql_curr_compile;

/* A context appropriate for short-term allocs during compilation */
MemoryContext plisql_compile_tmp_cxt;

/* ----------
 * Hash table for compiled functions
 * ----------
 */
static HTAB *plisql_HashTable = NULL;

#define FUNCS_PER_USER		128 /* initial table size */

/* ----------
 * Lookup table for EXCEPTION condition names
 * ----------
 */
typedef struct
{
	const char *label;
	int	sqlerrstate;
} ExceptionLabelMap;

static const ExceptionLabelMap exception_label_map[] = {
#include "plerrcodes.h"			/* pgrminclude ignore */
	{NULL, 0}
};

bool		check_referenced_objects = false;
List	   *plisql_referenced_objects = NIL;	/* the elements of list are
												 * ObjectAddress */


/* ----------
 * static prototypes
 * ----------
 */
static void check_call_types(FunctionCallInfo fcinfo, Form_pg_proc procStruct,
							 HeapTuple procTup, PLiSQL_function *function);
static PLiSQL_function *do_compile(FunctionCallInfo fcinfo,
					HeapTuple procTup,
					PLiSQL_function *function,
					PLiSQL_func_hashkey *hashkey,
					bool forValidator);
static Node *plisql_pre_column_ref(ParseState *pstate, ColumnRef *cref);
static Node *plisql_post_column_ref(ParseState *pstate, ColumnRef *cref, Node *var);
static Node *plisql_param_ref(ParseState *pstate, ParamRef *pref);
static Node *resolve_column_ref(ParseState *pstate, PLiSQL_expr *expr,
					ColumnRef *cref, bool error_if_no_field);
static PLiSQL_type *build_datatype(HeapTuple typeTup, int32 typmod,
					Oid collation, TypeName *origtypname);
static void compute_function_hashkey(FunctionCallInfo fcinfo,
					 Form_pg_proc procStruct,
					 PLiSQL_func_hashkey *hashkey,
					 bool forValidator,
					 HeapTuple procTup); 
static PLiSQL_function *plisql_HashTableLookup(PLiSQL_func_hashkey *func_key);
static void plisql_HashTableInsert(PLiSQL_function *function,
					PLiSQL_func_hashkey *func_key);
static void plisql_HashTableDelete(PLiSQL_function *function);
static void plisql_add_type_referenced_objects(TypeName *typeName);
static void plisql_add_signature_referenced_objects(HeapTuple procTup);
void		delete_function(PLiSQL_function * func);

/*
 * Get the schema where the names in a function are looked up first, or
 * InvalidOid if the search path of the caller is to be used.
 *
 * In Oracle, names in a routine with definer's rights refer to objects of the
 * owner of the routine.  prosecdef tells these routines: in Oracle mode it is
 * the default for PL/iSQL, and only AUTHID CURRENT_USER turns it off.
 *
 * If the function has a SET clause for search_path, then that is what the
 * user wants.  The routines that come with the system can be there to work on
 * objects of their caller, and sys is always in the path anyway.
 */
Oid
plisql_get_routine_schema(HeapTuple procTup)
{
	Form_pg_proc procStruct = (Form_pg_proc) GETSTRUCT(procTup);
	Datum		proconfig;
	bool		isnull;

	if (!procStruct->prosecdef ||
		!plisql_schema_applies(procStruct->pronamespace))
		return InvalidOid;

	proconfig = SysCacheGetAttr(PROCOID, procTup, Anum_pg_proc_proconfig,
								&isnull);
	if (!isnull)
	{
		List	   *names;
		List	   *values;

		TransformGUCArray(DatumGetArrayTypeP(proconfig), &names, &values);
		foreach_ptr(char, name, names)
		{
			if (pg_strcasecmp(name, "search_path") == 0)
				return InvalidOid;
		}
	}

	return procStruct->pronamespace;
}

/*
 * Tell whether the routines in a schema look up names there first.
 */
bool
plisql_schema_applies(Oid namespaceId)
{
	return !IsCatalogNamespace(namespaceId) &&
		namespaceId != PG_SYS_NAMESPACE;
}

/*
 * Get the name that messages show for a function.  Whether it includes the
 * schema depends on search_path, as the user sees it, and not on the schema
 * that the running routine looks up names in.
 */
static char *
format_routine_signature(Oid funcOid)
{
	RoutineSchemaFrame schemaframe;
	char	   *volatile result = NULL;

	EnterRoutineSchema(&schemaframe, InvalidOid);
	PG_TRY();
	{
		result = format_procedure(funcOid);
	}
	PG_FINALLY();
	{
		LeaveRoutineSchema(&schemaframe);
	}
	PG_END_TRY();

	return result;
}

/* ----------
 * plisql_compile		Build an execution tree for a PL/iSQL function.
 *
 * If forValidator is true, we're just compiling for validation purpose,
 * and so some checks are skipped.
 *
 * Note: it's important for this to fall through quickly if the function
 * has already been compiled.
 * ----------
 */
PLiSQL_function *
plisql_compile(FunctionCallInfo fcinfo, bool forValidator)
{
	Oid		funcOid = fcinfo->flinfo->fn_oid;
	HeapTuple	procTup;
	Form_pg_proc procStruct;
	PLiSQL_function *function;
	PLiSQL_func_hashkey hashkey;
	bool		function_valid = false;
	bool		hashkey_valid = false;
	Oid			rettypeoid = InvalidOid;

	/*
	 * Lookup the pg_proc tuple by Oid; we need it in any case
	 */
	procTup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcOid));
	if (!HeapTupleIsValid(procTup))
		elog(ERROR, "cache lookup failed for function %u", funcOid);
	procStruct = (Form_pg_proc) GETSTRUCT(procTup);

	rettypeoid = get_func_real_rettype(procTup);

	/*
	 * See if there's already a cache entry for the current FmgrInfo. If not,
	 * try to find one in the hash table.
	 */
	function = (PLiSQL_function *) fcinfo->flinfo->fn_extra;
	if (function && !OidIsValid(function->fn_schema) &&
		function->fn_caller_schema != GetRoutineSchema())
		function = NULL;

recheck:
	if (!function)
	{
		/* Compute hashkey using function signature and actual arg types */
		compute_function_hashkey(fcinfo, procStruct, &hashkey, forValidator, procTup);
		hashkey_valid = true;

		/* And do the lookup */
		function = plisql_HashTableLookup(&hashkey);
	}

	if (function)
	{
		/* We have a compiled function, but is it still valid? */
		if (function->fn_xmin == HeapTupleHeaderGetRawXmin(procTup->t_data) &&
			ItemPointerEquals(&function->fn_tid, &procTup->t_self) &&
			(!OidIsValid(rettypeoid) || rettypeoid == function->fn_rettype) &&
			(!function->uses_synonym ||
			 function->synonym_change_count == GetSynonymChangeCount()) &&
			(!OidIsValid(function->fn_user) ||
			 function->fn_user == GetUserId()) &&
			plisql_cursor_rowdescs_current(function))
			function_valid = true;
		else
		{
			/*
			 * Nope, so remove it from hashtable and try to drop associated
			 * storage (if not done already).
			 */
			delete_function(function);

			/*
			 * If the function isn't in active use then we can overwrite the
			 * func struct with new data, allowing any other existing fn_extra
			 * pointers to make use of the new definition on their next use.
			 * If it is in use then just leave it alone and make a new one.
			 * (The active invocations will run to completion using the
			 * previous definition, and then the cache entry will just be
			 * leaked; doesn't seem worth adding code to clean it up, given
			 * what a corner case this is.)
			 *
			 * If we found the function struct via fn_extra then it's possible
			 * a replacement has already been made, so go back and recheck the
			 * hashtable.
			 */
			if (function->use_count != 0)
			{
				function = NULL;
				if (!hashkey_valid)
					goto recheck;
			}
		}
	}

	/*
	 * If the function wasn't found or was out-of-date, we have to compile it
	 */
	if (!function_valid)
	{
		uint64		synonym_use_count = GetSynonymUseCount();
		uint64		synonym_change_count = GetSynonymChangeCount();
		uint64		package_owner_checks = GetPackageOwnerChecks();
		Oid			fn_schema = plisql_get_routine_schema(procTup);
		RoutineSchemaFrame schemaframe;
		OraParamScope *save_oraparam_scope = CurrentOraParamScope;

		if (OidIsValid(fn_schema))
			EnterRoutineSchema(&schemaframe, fn_schema);

		PG_TRY();
		{
			/* The bind variables of a caller have nothing to do with this. */
			CurrentOraParamScope = NULL;

			if (!forValidator &&
				procStruct->prostatus == PROSTATUS_INVALID)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("%s %s is in an invalid state",
								(procStruct->prokind == PROKIND_FUNCTION) ? "function" : "procedure",
								NameStr(procStruct->proname))));

			/*
			 * Calculate hashkey if we didn't already; we'll need it to store the
			 * compiled function.
			 */
			if (!hashkey_valid)
				compute_function_hashkey(fcinfo, procStruct, &hashkey,
										 forValidator, procTup);

			/*
			 * Do the hard part.
			 */
			for (int i = 1;; i++)
			{
				PLiSQL_package_uses uses;

				plisql_push_package_uses(&uses, NULL);
				PG_TRY(uses);
				{
					function = do_compile(fcinfo, procTup, function,
										  &hashkey, forValidator);
				}
				PG_FINALLY(uses);
				{
					plisql_pop_package_uses(&uses);
				}
				PG_END_TRY(uses);

				/* If a package was replaced meanwhile, compile it again. */
				if (plisql_finish_package_uses(&uses, function) ||
					i == PLISQL_MAX_COMPILE_ATTEMPTS)
					break;
				delete_function(function);
			}
			function->fn_schema = fn_schema;
			function->fn_caller_schema = hashkey.callerSchema;

			/* Compile it again if a synonym changes, in case it matters */
			function->uses_synonym =
				(GetSynonymUseCount() != synonym_use_count);
			function->synonym_change_count = synonym_change_count;

			/* and for another user, if a name means something else to him */
			function->fn_user =
				(GetPackageOwnerChecks() != package_owner_checks) ?
				GetUserId() : InvalidOid;
		}

		PG_CATCH();
		{
			CurrentOraParamScope = save_oraparam_scope;
			if (OidIsValid(fn_schema))
				LeaveRoutineSchema(&schemaframe);
			ReleaseSysCache(procTup);
			PG_RE_THROW();
		}

		PG_END_TRY();

		CurrentOraParamScope = save_oraparam_scope;
		if (OidIsValid(fn_schema))
			LeaveRoutineSchema(&schemaframe);
	}

	if (!forValidator)
		check_call_types(fcinfo, procStruct, procTup, function);

	ReleaseSysCache(procTup);

	/*
	 * Save pointer in FmgrInfo to avoid search on subsequent calls
	 */
	fcinfo->flinfo->fn_extra = function;

	/*
	 * Finally return the compiled function
	 */
	return function;
}


/*
 * The result and the parameters can have other types than when the function was
 * created, because of %TYPE.  A stored expression, such as that of an index or
 * a default value, can have been made for the old types.
 */
static void
check_call_types(FunctionCallInfo fcinfo, Form_pg_proc procStruct,
				 HeapTuple procTup, PLiSQL_function *function)
{
	Node	   *call = fcinfo->flinfo->fn_expr;

	if (call == NULL || CALLED_AS_TRIGGER(fcinfo) ||
		CALLED_AS_EVENT_TRIGGER(fcinfo))
		return;

	if (OidIsValid(function->fn_rettype) &&
		function->fn_rettype != procStruct->prorettype)
	{
		Oid			expected = InvalidOid;
		Oid			rettype = function->fn_rettype;
		char	   *rettypename = NULL;

		if (IsA(call, FuncExpr))
		{
			expected = ((FuncExpr *) call)->funcresulttype;

			/* Outside FROM, it is the collection and not the type of the rows */
			if (function->fn_pipelined && !((FuncExpr *) call)->funcretset)
				rettype = OidIsValid(function->fn_rowcoll->schematypoid) ?
					function->fn_rowcoll->schematypoid :
					function->fn_rowcoll->arraytypoid;
		}
		else if (IsA(call, OpExpr))
			expected = ((OpExpr *) call)->opresulttype;
		if (OidIsValid(expected) && expected != rettype)
			get_func_typename_info(procTup, NULL, &rettypename);
		if (rettypename != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("result type of function \"%s\" has changed",
							NameStr(procStruct->proname)),
					 errhint("Create the view or other object that calls the function again.")));
	}

	if (function->fn_hashkey == NULL)
		return;
	for (int i = 0; i < procStruct->pronargs; i++)
	{
		Oid			argtype = function->fn_hashkey->argtypes[i];
		Oid			given;

		if (argtype == procStruct->proargtypes.values[i] ||
			IsPolymorphicType(procStruct->proargtypes.values[i]))
			continue;
		given = get_fn_expr_argtype(fcinfo->flinfo, i);
		if (OidIsValid(given) && !IsBinaryCoercible(given, argtype))
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("type of parameter %d of function \"%s\" has changed",
							i + 1, NameStr(procStruct->proname)),
					 errhint("Create the view or other object that calls the function again.")));
	}
}

/*
 * This is the slow part of plisql_compile().
 *
 * The passed-in "function" pointer is either NULL or an already-allocated
 * function struct to overwrite.
 *
 * While compiling a function, the CurrentMemoryContext is the
 * per-function memory context of the function we are compiling. That
 * means a palloc() will allocate storage with the same lifetime as
 * the function itself.
 *
 * Because palloc()'d storage will not be immediately freed, temporary
 * allocations should either be performed in a short-lived memory
 * context or explicitly pfree'd. Since not all backend functions are
 * careful about pfree'ing their allocations, it is also wise to
 * switch into a short-term context before calling into the
 * backend. An appropriate context for performing short-term
 * allocations is the plisql_compile_tmp_cxt.
 *
 * NB: this code is not re-entrant.  We assume that nothing we do here could
 * result in the invocation of another plisql function.
 */
static PLiSQL_function *
do_compile(FunctionCallInfo fcinfo,
		   HeapTuple procTup,
		   PLiSQL_function * function,
		   PLiSQL_func_hashkey * hashkey,
		   bool forValidator)
{
	Form_pg_proc procStruct = (Form_pg_proc) GETSTRUCT(procTup);
	bool		is_dml_trigger = CALLED_AS_TRIGGER(fcinfo);
	bool		is_event_trigger = CALLED_AS_EVENT_TRIGGER(fcinfo);
	char	   *newname;
	char	   *oldname;
	yyscan_t	scanner;
	Datum		prosrcdatum;
	char	   *proc_source;
	char	   *proc_signature;
	HeapTuple	typeTup;
	Form_pg_type typeStruct;
	PLiSQL_variable *var;
	PLiSQL_rec *rec;
	int			i;
	compile_error_callback_arg cbarg;
	ErrorContextCallback plerrcontext;
	int			parse_rc;
	Oid			rettypeid;
	int			numargs;
	const char *unit_name;
	int			num_in_args = 0;
	int			num_out_args = 0;
	Oid		   *argtypes;
	char	  **argnames;
	char	   *argmodes;
	int		   *in_arg_varnos = NULL;
	PLiSQL_variable **out_arg_variables;
	MemoryContext func_cxt;

	bool		is_plisql_function = false;
	int		   *all_arg_varnos = NULL;

	char	  **argtypenames = NULL;
	char	   *rettypename = NULL;
	PLiSQL_type *rettype = NULL;
	int32		rowtypmod;

	/*
	 * Setup the scanner input and error info.
	 */
	prosrcdatum = SysCacheGetAttrNotNull(PROCOID, procTup, Anum_pg_proc_prosrc);
	proc_source = TextDatumGetCString(prosrcdatum);
	/* The body of an Oracle-style trigger can be a single CALL */
	if (pg_strncasecmp(proc_source, "call", 4) == 0 &&
		IsTriggerBodyFunction(procTup))
		proc_source = psprintf("%s%s%s", INLINE_TRIGGER_CALL_PREFIX,
							   proc_source, INLINE_TRIGGER_CALL_SUFFIX);
	scanner = plisql_scanner_init(proc_source);

	plisql_error_funcname = pstrdup(NameStr(procStruct->proname));

	/*
	 * Setup error traceback support for ereport()
	 */
	cbarg.proc_source = forValidator ? proc_source : NULL;
	cbarg.yyscanner = scanner;
	plerrcontext.callback = plisql_compile_error_callback;
	plerrcontext.arg = &cbarg;
	plerrcontext.previous = error_context_stack;
	error_context_stack = &plerrcontext;

	/* The name of a trigger isn't that of its function */
	unit_name = NameStr(procStruct->proname);
	if (is_dml_trigger && fcinfo->context != NULL &&
		((TriggerData *) fcinfo->context)->tg_trigger != NULL)
		unit_name = ((TriggerData *) fcinfo->context)->tg_trigger->tgname;
	scanner = plisql_conditional_compile(proc_source, scanner, unit_name,
										 is_dml_trigger || is_event_trigger ? "TRIGGER" :
										 procStruct->prokind == PROKIND_PROCEDURE ?
										 "PROCEDURE" : "FUNCTION",
										 procStruct->pronamespace, InvalidOid);
	cbarg.yyscanner = scanner;

	/*
	 * Do extra syntax checks when validating the function definition. We skip
	 * this when actually compiling functions for execution, due to performance
	 * reasons.
	 */
	plisql_check_syntax = forValidator;

	/*
	 * Create the new function struct, if not done already.  The function
	 * structs are never thrown away, so keep them in TopMemoryContext.
	 */
	if (function == NULL)
	{
		function = (PLiSQL_function *)
			MemoryContextAllocZero(TopMemoryContext, sizeof(PLiSQL_function));
	}
	else
	{
		/* re-using a previously existing struct, so clear it out */
		memset(function, 0, sizeof(PLiSQL_function));
	}
	function->object_method_kind = OBJECT_METHOD_NONE;
	plisql_curr_compile = function;

    /* format_procedure leaks memory, so run it in temp context */
	proc_signature = format_routine_signature(fcinfo->flinfo->fn_oid);

	/*
	 * All the permanent output of compilation (e.g. parse tree) is kept in a
	 * per-function memory context, so it can be reclaimed easily.
	 */
	func_cxt = AllocSetContextCreate(TopMemoryContext,
						 "PL/iSQL function",
						 ALLOCSET_DEFAULT_SIZES);
	plisql_compile_tmp_cxt = MemoryContextSwitchTo(func_cxt);

	function->fn_signature = pstrdup(proc_signature);
	MemoryContextSetIdentifier(func_cxt, function->fn_signature);
	function->fn_oid = fcinfo->flinfo->fn_oid;
	function->fn_xmin = HeapTupleHeaderGetRawXmin(procTup->t_data);
	function->fn_tid = procTup->t_self;
	function->fn_input_collation = fcinfo->fncollation;
	function->fn_cxt = func_cxt;
	function->out_param_varno = -1; /* set up for no OUT param */
	function->resolve_option = plisql_variable_conflict;
	function->statement_rollback = plisql_statement_rollback_of_config(procTup);
	function->fn_has_config = !heap_attisnull(procTup, Anum_pg_proc_proconfig, NULL);
	function->print_strict_params = plisql_print_strict_params;
	/* only promote extra warnings and errors at CREATE FUNCTION time */
	function->extra_warnings = forValidator ? plisql_extra_warnings : 0;
	function->extra_errors = forValidator ? plisql_extra_errors : 0;
	function->paramnames = NULL;

	if (is_dml_trigger)
		function->fn_is_trigger = PLISQL_DML_TRIGGER;
	else if (is_event_trigger)
		function->fn_is_trigger = PLISQL_EVENT_TRIGGER;
	else
		function->fn_is_trigger = PLISQL_NOT_TRIGGER;

	function->fn_prokind = procStruct->prokind;

	function->nstatements = 0;
	function->requires_procedure_resowner = false;
	function->has_exception_block = false;

	function->fn_ret_vardno = -1;
	function->fn_no_return = false;

	if (function->fn_prokind == PROKIND_FUNCTION &&
		LANG_PLISQL_OID == procStruct->prolang)
		is_plisql_function = true;

	function->namelabel = pstrdup(NameStr(procStruct->proname));
	plisql_reference_condition_packages(function);

	check_referenced_objects = true;
	plisql_referenced_objects = NIL;

	/*
	 * Initialize the compiler, particularly the namespace stack.  The
	 * outermost namespace contains function parameters and other special
	 * variables (such as FOUND), and is named after the function itself.
	 */
	plisql_ns_init();
	plisql_ns_push(NameStr(procStruct->proname), PLISQL_LABEL_BLOCK);
	plisql_DumpExecTree = false;
	plisql_start_datums();
	cur_compile_func_level = 0;
	plisql_start_subproc_func();
	plisql_compile_packageitem = NULL;
	plisql_saved_compile[cur_compile_func_level] = function;
	Assert(plisql_curr_global_proper_level == 0);
	plisql_IdentifierLookup = IDENTIFIER_LOOKUP_DECLARE;

	switch (function->fn_is_trigger)
	{
		case PLISQL_NOT_TRIGGER:

			/*
			 * Fetch info about the procedure's parameters. Allocations aren't
			 * needed permanently, so make them in tmp cxt.
			 *
			 * We also need to resolve any polymorphic input or output
			 * argument types.  In validation mode we won't be able to, so we
			 * arbitrarily assume we are dealing with integers.
			 */
			MemoryContextSwitchTo(plisql_compile_tmp_cxt);

			numargs = get_func_arg_info(procTup,
							&argtypes, &argnames, &argmodes);

			get_func_typename_info(procTup,
							&argtypenames, &rettypename);

			plisql_resolve_polymorphic_argtypes(numargs, argtypes, argmodes,
								 fcinfo->flinfo->fn_expr,
								 forValidator,
								 plisql_error_funcname);

			in_arg_varnos = palloc_array(int, numargs);
			if (is_plisql_function)
				out_arg_variables = (PLiSQL_variable * *) palloc((numargs + 1) * sizeof(PLiSQL_variable *));
			else
				out_arg_variables = palloc_array(PLiSQL_variable *, numargs);

			all_arg_varnos = palloc_array(int, numargs);

			MemoryContextSwitchTo(func_cxt);

			/*
			 * Create the variables for the procedure's parameters.
			 */
			for (i = 0; i < numargs; i++)
			{
				char		buf[32];
				Oid		argtypeid = argtypes[i];
				char		argmode = argmodes ? argmodes[i] : PROARGMODE_IN;
				PLiSQL_type *argdtype;
				PLiSQL_variable *argvariable;
				PLiSQL_nsitem_type argitemtype;

				/* Create $n name for variable */
				snprintf(buf, sizeof(buf), "$%d", i + 1);

				/* Create datatype info */
				/* consider the argument type that comes from a package */
				if (argtypenames != NULL && strcmp(argtypenames[i], "") != 0)
				{
					TypeName   *tname;

					tname = (TypeName *) stringToNode(argtypenames[i]);

					if (tname->pct_type || tname->row_type)
						argdtype = plisql_parse_package_type(tname,
															 tname->row_type ?
															 parse_by_var_rowtype :
															 parse_by_var_type,
															 false);
					else
						argdtype = plisql_parse_package_type(tname, parse_by_pkg_type, false);
					if (argdtype == NULL)
					{
						/*
						 * Check if parameter type refers to %TYPE or %ROWTYPE
						 */
						Type		typtup;

						typtup = LookupOraTypeName(NULL, tname, NULL, true);
						if (typtup == NULL)
							ereport(ERROR,
									(errcode(ERRCODE_UNDEFINED_OBJECT),
									 errmsg("type \"%s\" does not exist",
											TypeNameToString(tname)),
									 routine_type_hint(tname),
									 parser_errposition(NULL, tname->location)));

						argtypeid = typeTypeId(typtup);
						argdtype = plisql_build_datatype(argtypeid,
														 -1,
														 function->fn_input_collation,
														 NULL);
						ReleaseSysCache(typtup);
					}
					pfree(tname);
				}
				else
				{
					argdtype = plisql_build_datatype(argtypeid,
													 -1,
													 function->fn_input_collation,
													 NULL);
				}


				argdtype = plisql_parameter_type(argdtype);

				/* Disallow pseudotype argument */
				/* note we already replaced polymorphic types */
				/* build_variable can do this, but with wrong message */
				if (argdtype->ttype == PLISQL_TTYPE_PSEUDO)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("PL/iSQL functions cannot accept type %s",
									format_type_be(argtypeid))));

				/*
				 * Build variable and add to datum list.  If there's a name
				 * for the argument, use that as refname, else use $n name.
				 */
				argvariable = plisql_build_variable((argnames &&
									 argnames[i][0] != '\0') ?
									 argnames[i] : buf,
									 0, argdtype, false);

				if (argvariable->dtype == PLISQL_DTYPE_VAR)
				{
					argitemtype = PLISQL_NSTYPE_VAR;

					/*
					 * remember the variable mode for IN, OUT and IN OUT,
					 * variable of IN mode is not allowned to have value.
					 */
					if (argmode == PROARGMODE_IN ||
						argmode == PROARGMODE_OUT ||
						argmode == PROARGMODE_INOUT)
						((PLiSQL_var *) argvariable)->info = argmode;
					else
						((PLiSQL_var *) argvariable)->info = PROARGMODE_IN;
				}
				else
				{
					Assert(argvariable->dtype == PLISQL_DTYPE_REC);
					argitemtype = PLISQL_NSTYPE_REC;

					/*
					 * remember the variable mode for IN, OUT and IN OUT,
					 * variable of IN mode is not allowned to have value.
					 */
					if (argmode == PROARGMODE_IN ||
						argmode == PROARGMODE_OUT ||
						argmode == PROARGMODE_INOUT)
						((PLiSQL_rec *) argvariable)->info = argmode;
					else
						((PLiSQL_rec *) argvariable)->info = PROARGMODE_IN;
				}

				/* Remember arguments in appropriate arrays */
				if (argmode == PROARGMODE_IN ||
					argmode == PROARGMODE_INOUT ||
					argmode == PROARGMODE_VARIADIC)
					in_arg_varnos[num_in_args++] = argvariable->dno;
				if (argmode == PROARGMODE_OUT ||
					argmode == PROARGMODE_INOUT ||
					argmode == PROARGMODE_TABLE)
					out_arg_variables[num_out_args++] = argvariable;

				all_arg_varnos[i] = argvariable->dno;

				/* Add to namespace under the $n name */
				add_parameter_name(argitemtype, argvariable->dno, buf);

				/* If there's a name for the argument, make an alias */
				if (argnames && argnames[i][0] != '\0')
					add_parameter_name(argitemtype, argvariable->dno,
									   argnames[i]);
			}

			if (rettypename != NULL)
			{
				TypeName   *tname;

				tname = (TypeName *) stringToNode(rettypename);
				if (tname->pct_type || tname->row_type)
					rettype = plisql_parse_package_type(tname,
														tname->row_type ?
														parse_by_var_rowtype :
														parse_by_var_type,
														false);
				else
					rettype = plisql_parse_package_type(tname, parse_by_pkg_type, false);

				if (rettype == NULL)
				{
					/*
					 * Check if return type refers to %TYPE or %ROWTYPE
					 */
					Type		typtup;

					typtup = LookupOraTypeName(NULL, tname, NULL, true);
					if (typtup == NULL)
						ereport(ERROR,
								(errcode(ERRCODE_UNDEFINED_OBJECT),
								 errmsg("type \"%s\" does not exist",
										TypeNameToString(tname)),
								 routine_type_hint(tname),
								 parser_errposition(NULL, tname->location)));

					rettypeid = typeTypeId(typtup);
					rettype = plisql_build_datatype(rettypeid,
													-1,
													function->fn_input_collation,
													NULL);
					ReleaseSysCache(typtup);
				}
				else
				{
					rettypeid = rettype->typoid;
				}

				pfree(tname);
			}
			else
				rettypeid = procStruct->prorettype;

			/* A pipelined function returns rows instead */
			if (OidIsValid(get_func_pipelined_rowtype(procTup, &rowtypmod)))
				rettypeid = plisql_make_pipelined(function,
												  rettype != NULL ?
												  rettype->tbltype :
												  plisql_schema_collection_type(rettypeid));

			/* Build a '_retval_' variable for the function return value */
			if (num_out_args > 0 && is_plisql_function)
			{
				if (procStruct->prorettype != VOIDOID)
				{
					char		buf[32];
					Oid			argtypeid = rettypeid;
					PLiSQL_type *argdtype;
					PLiSQL_variable *argvariable;
					PLiSQL_nsitem_type argitemtype;

					if (IsPolymorphicType(argtypeid))
					{
						if (forValidator)
						{
							if (argtypeid == ANYARRAYOID)
								argtypeid = INT4ARRAYOID;
							else if (argtypeid == ANYRANGEOID)
								argtypeid = INT4RANGEOID;
							else
								argtypeid = INT4OID;
						}
						else
						{
							argtypeid = get_fn_expr_rettype(fcinfo->flinfo);

							if (!OidIsValid(argtypeid))
							{
								ereport(ERROR,
										(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
										 errmsg("could not know the actual return type "
												"for polymorphic function \"%s\"",
												plisql_error_funcname)));
							}
						}
					}

					snprintf(buf, sizeof(buf), "$%d", i + 1);

					if (rettype != NULL &&
						(rettype->tbltype != NULL || rettype->rectype != NULL ||
						 plisql_type_has_constraints(rettype)))
						argdtype = plisql_parameter_type(rettype);
					else
						argdtype = plisql_build_datatype(argtypeid, -1,
														 function->fn_input_collation,
														 NULL);

					argvariable = plisql_build_variable("_RETVAL_",
														0, argdtype, false);

					function->fn_ret_vardno = argvariable->dno;

					if (argvariable->dtype == PLISQL_DTYPE_VAR)
						argitemtype = PLISQL_NSTYPE_VAR;
					else
						argitemtype = PLISQL_NSTYPE_REC;

					/*
					 * the variable for function return value follows all
					 * function OUT args
					 */
					out_arg_variables[num_out_args] = argvariable;
					num_out_args++;

					add_parameter_name(argitemtype, argvariable->dno, buf);
					add_parameter_name(argitemtype, argvariable->dno, "_RETVAL_");
				}
			}

			/*
			 * If there's at least one OUT parameter in a procedure, build a
			 * row that holds all of them.  If there's at least one OUT
			 * parameter in a function, and the return type is VOID, also
			 * build a row that holds all of them.
			 *
			 * If the function return type is not VOID, build a row that
			 * combines all OUT parameters and return value.
			 *
			 * Procedures and functions return a row even for one OUT
			 * parameter.
			 */
			if (num_out_args > 0)
			{
				PLiSQL_row *row = build_row_from_vars(out_arg_variables, num_out_args);

				plisql_adddatum((PLiSQL_datum *) row);
				function->out_param_varno = row->dno;
			}

			/*
			 * Check for a polymorphic returntype. If found, use the actual
			 * returntype type from the caller's FuncExpr node, if we have
			 * one.  (In validation mode we arbitrarily assume we are dealing
			 * with integers.)
			 *
			 * Note: errcode is FEATURE_NOT_SUPPORTED as it would always work; 
			 * if it doesn't we're in some context that fails to make
			 * the info available.
			 */

			/* If a function has out arguments, change its return type to RECORDOID */
			if (num_out_args > 0 &&
				rettypeid != RECORDOID &&
				is_plisql_function)
			{
				rettypeid = RECORDOID;
			}

			if (IsPolymorphicType(rettypeid))
			{
				if (forValidator)
				{
					if (rettypeid == ANYARRAYOID ||
						rettypeid == ANYCOMPATIBLEARRAYOID)
						rettypeid = INT4ARRAYOID;
					else if (rettypeid == ANYRANGEOID ||
							 rettypeid == ANYCOMPATIBLERANGEOID)
						rettypeid = INT4RANGEOID;
					else if (rettypeid == ANYMULTIRANGEOID ||
							 rettypeid == ANYCOMPATIBLEMULTIRANGEOID)
						rettypeid = INT4MULTIRANGEOID;
					else		/* ANYELEMENT or ANYNONARRAY or ANYCOMPATIBLE */
						rettypeid = INT4OID;
				}
				else
				{
					rettypeid = get_fn_expr_rettype(fcinfo->flinfo);
					if (!OidIsValid(rettypeid))
						ereport(ERROR,
								(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
								 errmsg("could not determine actual return type "
										"for polymorphic function \"%s\"",
										plisql_error_funcname)));
				}
			}

			/*
			 * Normal function has a defined returntype
			 */
			function->fn_rettype = rettypeid;
			if (rettype != NULL && num_out_args == 0 &&
				plisql_type_has_constraints(rettype))
				function->ret_datatype = rettype;
			if (num_out_args == 0)
				function->ret_tbltype = rettype != NULL ? rettype->tbltype :
					plisql_schema_collection_type(rettypeid);
			function->fn_retset = procStruct->proretset;

			/*
			 * Lookup the function's return type
			 */
			typeTup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(rettypeid));
			if (!HeapTupleIsValid(typeTup))
				elog(ERROR, "cache lookup failed for type %u", rettypeid);
			typeStruct = (Form_pg_type) GETSTRUCT(typeTup);

			/* Disallow pseudotype result, except VOID or RECORD */
			/* note we already replaced polymorphic types */
			if (typeStruct->typtype == TYPTYPE_PSEUDO)
			{
				if (rettypeid == VOIDOID ||
					rettypeid == RECORDOID ||
					(rettype != NULL && rettype->tbltype != NULL))
					 /* okay */ ;
				else if (rettypeid == TRIGGEROID || rettypeid == EVENT_TRIGGEROID)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("trigger functions can only be called as triggers")));
				else
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("PL/iSQL functions cannot return type %s",
									format_type_be(rettypeid))));
			}

			function->fn_retistuple = type_is_rowtype(rettypeid);
			function->fn_retisdomain = (typeStruct->typtype == TYPTYPE_DOMAIN);
			function->fn_retbyval = typeStruct->typbyval;
			function->fn_rettyplen = typeStruct->typlen;

			/*
			 * install $0 reference, but only for polymorphic return types,
			 * and not when the return is specified through an output
			 * parameter.
			 */
			if (IsPolymorphicType(procStruct->prorettype) &&
				num_out_args == 0)
			{
				(void) plisql_build_variable("$0", 0,
								  build_datatype(typeTup,
								 -1,
								 function->fn_input_collation,
								 NULL),
								  true);
			}

			ReleaseSysCache(typeTup);
			break;

		case PLISQL_DML_TRIGGER:
			/* Trigger procedure's return type is unknown yet */
			function->fn_rettype = InvalidOid;
			function->fn_retbyval = false;
			function->fn_retistuple = true;
			function->fn_retisdomain = false;
			function->fn_retset = false;

			/* shouldn't be any declared arguments */
			if (procStruct->pronargs != 0)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						 errmsg("trigger functions cannot have declared arguments"),
						 errhint("The arguments of the trigger can be accessed through TG_NARGS and TG_ARGV instead.")));

			/* The body of an Oracle-style trigger has other variables. */
			if (GetInlineTriggerRowNames(procTup, &newname, &oldname))
			{
				plisql_build_inline_trigger_vars(function,
												 (TriggerData *) fcinfo->context,
												 newname, oldname);
				break;
			}

			/* Add the record for referencing NEW ROW */
			rec = plisql_build_record("new", 0, NULL, RECORDOID, true);
			function->new_varno = rec->dno;

			/* Add the record for referencing OLD ROW */
			rec = plisql_build_record("old", 0, NULL, RECORDOID, true);
			function->old_varno = rec->dno;

			/* Add the variable tg_name */
			var = plisql_build_variable("tg_name", 0,
							 plisql_build_datatype(NAMEOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_NAME;

			/* Add the variable tg_when */
			var = plisql_build_variable("tg_when", 0,
							 plisql_build_datatype(TEXTOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_WHEN;

			/* Add the variable tg_level */
			var = plisql_build_variable("tg_level", 0,
							 plisql_build_datatype(TEXTOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_LEVEL;

			/* Add the variable tg_op */
			var = plisql_build_variable("tg_op", 0,
							 plisql_build_datatype(TEXTOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_OP;

			/* Add the variable tg_relid */
			var = plisql_build_variable("tg_relid", 0,
							 plisql_build_datatype(OIDOID,
							-1,
							InvalidOid,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_RELID;

			/* Add the variable tg_relname */
			var = plisql_build_variable("tg_relname", 0,
							 plisql_build_datatype(NAMEOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_TABLE_NAME;

			/* tg_table_name is now preferred to be tg_relname */
			var = plisql_build_variable("tg_table_name", 0,
							 plisql_build_datatype(NAMEOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_TABLE_NAME;

			/* add the variable tg_table_schema */
			var = plisql_build_variable("tg_table_schema", 0,
							 plisql_build_datatype(NAMEOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_TABLE_SCHEMA;

			/* Add the variable tg_nargs */
			var = plisql_build_variable("tg_nargs", 0,
							 plisql_build_datatype(INT4OID,
							-1,
							InvalidOid,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_NARGS;

			/* Add the variable tg_argv */
			var = plisql_build_variable("tg_argv", 0,
							 plisql_build_datatype(TEXTARRAYOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_ARGV;

			break;

		case PLISQL_EVENT_TRIGGER:
			function->fn_rettype = VOIDOID;
			function->fn_retbyval = false;
			function->fn_retistuple = true;
			function->fn_retisdomain = false;
			function->fn_retset = false;

			/* shouldn't be any declared arguments */
			if (procStruct->pronargs != 0)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
						 errmsg("event trigger functions cannot have declared arguments")));

			/* A trigger ON SCHEMA or ON DATABASE calls functions instead */
			if (IsTriggerBodyFunction(procTup))
			{
				function->fn_inline_trigger = true;
				break;
			}

			/* Add the variable tg_event */
			var = plisql_build_variable("tg_event", 0,
							 plisql_build_datatype(TEXTOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_EVENT;

			/* Add the variable tg_tag */
			var = plisql_build_variable("tg_tag", 0,
							 plisql_build_datatype(TEXTOID,
							-1,
							function->fn_input_collation,
							NULL),
							 true);
			Assert(var->dtype == PLISQL_DTYPE_VAR);
			var->dtype = PLISQL_DTYPE_PROMISE;
			((PLiSQL_var *) var)->promise = PLISQL_PROMISE_TG_TAG;

			break;

		default:
			elog(ERROR, "unrecognized function typecode: %d",
				 (int) function->fn_is_trigger);
			break;
	}

	/* Remember if function is STABLE/IMMUTABLE */
	function->fn_readonly = (procStruct->provolatile != PROVOLATILE_VOLATILE);
	function->fn_deterministic = (procStruct->provolatile == PROVOLATILE_IMMUTABLE);

	/*
	 * Create the magic FOUND variable.
	 */
	var = plisql_build_variable("found", 0,
					 plisql_build_datatype(BOOLOID,
					-1,
					InvalidOid,
					NULL),
					 true);
	function->found_varno = var->dno;

	PG_TRY();
	{
		/*
		 * Now parse the function's text
		 */
		parse_rc = plisql_yyparse(&function->action, scanner);
		if (parse_rc != 0)
			elog(ERROR, "plisql parser returned %d", parse_rc);
	}
	PG_CATCH();
	{
		list_free(plisql_referenced_objects);
		PG_RE_THROW();
	}
	PG_END_TRY();

	if (num_out_args > 0 &&
		is_plisql_function &&
		procStruct->prorettype != VOIDOID &&
		((PLiSQL_stmt *) llast(function->action->body))->cmd_type != PLISQL_STMT_RETURN)
	{
		function->fn_no_return = true;
	}

	/*
	 * If it has OUT parameters or returns VOID or returns a set, we allow
	 * control to fall off the end without an explicit RETURN statement. The
	 * easiest way to implement this is to add a RETURN statement to the end
	 * of the statement list during parsing.
	 */
	if (num_out_args > 0 || function->fn_rettype == VOIDOID ||
		function->fn_retset)
		add_dummy_return(function);
	else if (function->fn_prokind == PROKIND_FUNCTION &&
			 function->fn_is_trigger == PLISQL_NOT_TRIGGER)
		add_no_data_block(function);

	/*
	 * Complete the function's info
	 */
	function->fn_nargs = procStruct->pronargs;

	if (is_plisql_function)
	{
		for (i = 0; i < function->fn_nargs; i++)
			function->fn_argvarnos[i] = all_arg_varnos[i];
	}
	else
	{
		for (i = 0; i < function->fn_nargs; i++)
			function->fn_argvarnos[i] = in_arg_varnos[i];
	}

	plisql_finish_datums(function);
	if (function->has_exception_block)
		plisql_mark_local_assignment_targets(function);
	plisql_finish_subproc_func(function);

	plisql_check_subproc_define(function, scanner);

	/*
	 * run after plisql_check_subproc_define for nice error message
	 */
	plisql_scanner_finish(scanner);
	pfree(proc_source);

	/* Debug dump for completed functions */
	if (plisql_DumpExecTree)
		plisql_dumptree(function, 0, 0);

	if (check_referenced_objects)
	{
		/*
		 * We have built a global list plisql_referenced_objects to store the
		 * objects referenced by %TYPE and %ROWTYPE in the function body.  Add
		 * those of the argument and result types.
		 */
		plisql_add_signature_referenced_objects(procTup);
		plisql_record_referenced_objects(ProcedureRelationId, function->fn_oid);
	}

	plisql_save_cursor_rowdescs(function);

	/*
	 * add it to the hash table
	 */
	plisql_HashTableInsert(function, hashkey);

	/*
	 * Pop the error context stack
	 */
	error_context_stack = plerrcontext.previous;
	plisql_error_funcname = NULL;

	plisql_check_syntax = false;

	check_referenced_objects = false;
	list_free(plisql_referenced_objects);

	MemoryContextSwitchTo(plisql_compile_tmp_cxt);
	plisql_compile_tmp_cxt = NULL;
	return function;
}

/* ----------
 * plisql_compile_inline	Make an execution tree for an anonymous code block.
 *
 * Note: this is generally parallel to do_compile(); is it worth trying to
 * merge the two?
 *
 * Note: we assume the block will be thrown away so there is no need to build
 * persistent data structures.
 * ----------
 */
static PLiSQL_function *
do_compile_inline(char *proc_source, ParamListInfo inparams, bool fromcall,
				  Oid initial_rettype, bool initial_is_proc)
{
	yyscan_t	scanner;
	struct compile_error_callback_arg cbarg;
	char	   *func_name = "inline_code_block";
	PLiSQL_function *function;
	ErrorContextCallback plerrcontext;
	PLiSQL_variable *var;
	int			parse_rc;
	MemoryContext func_cxt;

	/*
	 * Setup the scanner input and error info.
	 */
	scanner = plisql_scanner_init(proc_source);

	plisql_error_funcname = func_name;

	/*
	 * Setup error traceback support for ereport()
	 */
	cbarg.proc_source = proc_source;
	cbarg.yyscanner = scanner;
	plerrcontext.callback = plisql_compile_error_callback;
	plerrcontext.arg = &cbarg;
	plerrcontext.previous = error_context_stack;
	error_context_stack = &plerrcontext;

	scanner = plisql_conditional_compile(proc_source, scanner, NULL,
										 "ANONYMOUS BLOCK", InvalidOid,
										 InvalidOid);
	cbarg.yyscanner = scanner;

	/* Do extra syntax checking if check_function_bodies is on */
	plisql_check_syntax = check_function_bodies;

	/* Function struct does not live past current statement */
	function = palloc0_object(PLiSQL_function);
	function->object_method_kind = OBJECT_METHOD_NONE;

	plisql_curr_compile = function;

	/*
	 * All the rest of the compile-time storage (e.g. parse tree) is kept in
	 * its own memory context, so it can be reclaimed easily.
	 */
	func_cxt = AllocSetContextCreate(CurrentMemoryContext,
						 "PL/iSQL inline code context",
						 ALLOCSET_DEFAULT_SIZES);
	plisql_compile_tmp_cxt = MemoryContextSwitchTo(func_cxt);

	function->fn_signature = pstrdup(func_name);
	function->fn_is_trigger = PLISQL_NOT_TRIGGER;
	function->fn_input_collation = InvalidOid;
	function->fn_cxt = func_cxt;
	function->out_param_varno = -1; /* set up for no OUT param */
	function->resolve_option = plisql_variable_conflict;
	function->print_strict_params = plisql_print_strict_params;

	/*
	 * don't do extra validation for inline code 
	 * as we don't want to add spam at runtime.
	 */
	function->extra_warnings = 0;
	function->extra_errors = 0;

	function->nstatements = 0;
	function->requires_procedure_resowner = false;
	function->has_exception_block = false;
	function->fn_ret_vardno = -1;
	function->fn_no_return = false;

	function->namelabel = NULL;
	function->do_from_call = fromcall;

	check_referenced_objects = false;
	plisql_referenced_objects = NIL;

	plisql_ns_init();
	plisql_ns_push(func_name, PLISQL_LABEL_BLOCK);
	plisql_DumpExecTree = false;
	plisql_start_datums();
	cur_compile_func_level = 0;
	plisql_start_subproc_func();
	plisql_compile_packageitem = NULL;
	Assert(plisql_curr_global_proper_level == 0);
	plisql_saved_compile[cur_compile_func_level] = function;

	/* Set return type; WITH-clause functions supply the real type up front */
	if (initial_is_proc || initial_rettype == InvalidOid ||
		initial_rettype == VOIDOID)
	{
		function->fn_rettype = VOIDOID;
		function->fn_retset = false;
		function->fn_retistuple = false;
		function->fn_retisdomain = false;
		function->fn_prokind = initial_is_proc ? PROKIND_PROCEDURE : PROKIND_FUNCTION;
		/* a bit of hardwired knowledge about type VOID here */
		function->fn_retbyval = true;
		function->fn_rettyplen = sizeof(int32);
	}
	else
	{
		int16	typlen;
		bool	typbyval;

		function->fn_rettype = initial_rettype;
		function->fn_retset = false;
		function->fn_prokind = PROKIND_FUNCTION;
		get_typlenbyval(initial_rettype, &typlen, &typbyval);
		function->fn_rettyplen = typlen;
		function->fn_retbyval = typbyval;
		function->fn_retistuple = (typlen == -2 || type_is_rowtype(initial_rettype));
		function->fn_retisdomain = (get_typtype(initial_rettype) == TYPTYPE_DOMAIN);
	}

	/*
	 * Remember if function is STABLE/IMMUTABLE.  XXX would it be better to
	 * set this true inside a read-only transaction?  Not clear.
	 */
	function->fn_readonly = false;

	/*
	 * Create variables for the procedure's parameters.
	 */
	function->fn_nargs = 0;
	if (inparams)
	{
		int			i;

		function->fn_nargs = inparams->numParams;
		function->paramnames = inparams->paramnames;

		for (i = 0; i < inparams->numParams; i++)
		{
			PLiSQL_type *argdtype;
			PLiSQL_variable *argvariable;
			ParamExternData *param = &(inparams->params[i]);
			char		buf[32];
			Oid			argtypeid = param->ptype;
			int			argitemtype;

			/* Create $n name for variables */
			if (inparams->paramnames != NULL &&
				inparams->paramnames[i] != NULL)
				snprintf(buf, sizeof(buf), "%s", inparams->paramnames[i]);
			else
				snprintf(buf, sizeof(buf), "$%d", i + 1);

			/* Create datatype info */
			argdtype = plisql_build_datatype(argtypeid,
								param->ptypmod,
								function->fn_input_collation,
								NULL);

			/* Disallow pseudotype argument */
			if (argdtype->ttype != PLISQL_TTYPE_SCALAR &&
				argdtype->ttype != PLISQL_TTYPE_REC)
			{
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("PLI/SQL functions cannot accept type %s",
								format_type_be(argtypeid))));
			}

			/* Build variable and insert into datum list */
			argvariable = plisql_build_variable(buf, 0, argdtype, false);

			if (argvariable->dtype == PLISQL_DTYPE_VAR)
			{
				argitemtype = PLISQL_NSTYPE_VAR;
				((PLiSQL_var *) argvariable)->info = param->pmode;
			}
			else
			{
				Assert(argvariable->dtype == PLISQL_DTYPE_REC);
				argitemtype = PLISQL_NSTYPE_REC;
				((PLiSQL_rec *) argvariable)->info = param->pmode;
			}

			/* Add the $n name into namespace */
			add_parameter_name(argitemtype, argvariable->dno, buf);
			function->fn_argvarnos[i] = argvariable->dno;
		}

		if (inparams->numParams > 0 &&
			initial_rettype == VOIDOID && !initial_is_proc)
			function->fn_prokind = PROKIND_ANONYMOUS_BLOCK;
	}

	/*
	 * Create the magic FOUND variable.
	 */
	var = plisql_build_variable("found", 0,
					 plisql_build_datatype(BOOLOID,
					-1,
					InvalidOid,
					NULL),
					 true);
	function->found_varno = var->dno;

	/*
	 * Now parse the function's text
	 */
	parse_rc = plisql_yyparse(&function->action, scanner);
	if (parse_rc != 0)
		elog(ERROR, "plisql parser returned %d", parse_rc);

	/*
	 * If it returns VOID (always true except in WITH), we allow control to
	 * fall off the end without an explicit RETURN statement.
	 */
	if (function->fn_rettype == VOIDOID)
		add_dummy_return(function);
	else
		add_no_data_block(function);

	/*
	 * Complete the function's info
	 */
	plisql_finish_datums(function);

	plisql_finish_subproc_func(function);

	plisql_check_subproc_define(function, scanner);
	if (function->has_exception_block)
		plisql_mark_local_assignment_targets(function);

	/* Debug dump for completed functions */
	if (plisql_DumpExecTree)
		plisql_dumptree(function, 0, 0);

	/*
	 * run after plisql_check_subproc_define for nice error message
	 */
	plisql_scanner_finish(scanner);

	/*
	 * Pop the error context stack
	 */
	error_context_stack = plerrcontext.previous;
	plisql_error_funcname = NULL;

	plisql_check_syntax = false;

	check_referenced_objects = false;
	plisql_referenced_objects = NIL;

	MemoryContextSwitchTo(plisql_compile_tmp_cxt);
	plisql_compile_tmp_cxt = NULL;
	return function;
}

/*
 * plisql_compile_inline
 *
 * If a package that the code refers to is replaced meanwhile, compile it again.
 */
PLiSQL_function *
plisql_compile_inline(char *proc_source, ParamListInfo inparams, bool fromcall,
					  Oid initial_rettype, bool initial_is_proc)
{
	for (int i = 1;; i++)
	{
		PLiSQL_function *function;
		PLiSQL_package_uses uses;

		plisql_push_package_uses(&uses, NULL);
		PG_TRY();
		{
			function = do_compile_inline(proc_source, inparams, fromcall,
										 initial_rettype, initial_is_proc);
		}
		PG_FINALLY();
		{
			plisql_pop_package_uses(&uses);
		}
		PG_END_TRY();

		if (plisql_finish_package_uses(&uses, function) ||
			i == PLISQL_MAX_COMPILE_ATTEMPTS)
			return function;
		plisql_free_function_memory(function, 0, 0);
	}
}


/*
 * error context callback to let us supply a call-stack traceback.
 * If we are validating or executing an anonymous code block, the function
 * source text is passed as an argument.
 */
void
plisql_compile_error_callback(void *arg)
{
	struct compile_error_callback_arg *cbarg = (struct compile_error_callback_arg *) arg;
	yyscan_t	yyscanner = cbarg->yyscanner;

	if (cbarg->proc_source)
	{
		/*
		 * Try to convert syntax error position to reference text of original
		 * CREATE FUNCTION or DO command.
		 */
		if (function_parse_error_transpose(cbarg->proc_source))
			return;

		/*
		 * Done if a syntax error position was reported; otherwise we have to
		 * fall back to a "near line N" report.
		 */
	}

	if (plisql_error_funcname)
		errcontext("compilation of PL/iSQL function \"%s\" near line %d",
				   plisql_error_funcname, plisql_latest_lineno(yyscanner));
}


/*
 * Add a name for a function parameter to the function's namespace
 */
void
add_parameter_name(PLiSQL_nsitem_type itemtype, int itemno, const char *name)
{
	/*
	 * Before adding the name, check for duplicates.  We need this even though
	 * functioncmds.c has a similar check, because that code explicitly
	 * doesn't complain about conflicting IN and OUT parameter names.  In
	 * plisql, such names are in the same namespace, so there is no way to
	 * disambiguate.
	 */
	if (plisql_ns_lookup(plisql_ns_top(), true,
						 name, NULL, NULL,
						 NULL) != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
				 errmsg("parameter name \"%s\" used more than once",
						name)));

	/* OK, add the name */
	plisql_ns_additem(itemtype, itemno, name);
}

/*
 * Put the body of a function into a block that ends it if a query calls it and it
 * doesn't handle NO_DATA_FOUND.
 *
 * In Oracle, this exception isn't an error for a query.  It is also how a
 * pipelined function tells that there are no more rows, so such a function ends
 * with the rows that it has returned so far.  The result of any other function is
 * NULL.
 */
void
add_no_data_block(PLiSQL_function * function)
{
	PLiSQL_stmt_block *new;

	new = palloc0_object(PLiSQL_stmt_block);
	new->cmd_type = PLISQL_STMT_BLOCK;
	new->stmtid = ++function->nstatements;
	new->body = list_make1(function->action);
	new->exceptions = palloc0_object(PLiSQL_exception_block);
	new->exceptions->ends_function = true;

	function->action = new;
}

/*
 * Add a dummy RETURN statement to the given function's body
 */
void
add_dummy_return(PLiSQL_function * function)
{
	if (function->fn_pipelined)
		add_no_data_block(function);

	/*
	 * If the outer block has an EXCEPTION clause, we need to make a new outer
	 * block, since the added RETURN shouldn't act like it is inside the
	 * EXCEPTION clause.  Likewise, if it has a label, wrap it in a new outer
	 * block so that EXIT doesn't skip the RETURN.
	 */
	if (function->action->exceptions != NULL ||
		function->action->label != NULL)
	{
		PLiSQL_stmt_block *new;

		new = palloc0_object(PLiSQL_stmt_block);
		new->cmd_type = PLISQL_STMT_BLOCK;
		new->stmtid = ++function->nstatements;
		new->body = list_make1(function->action);

		function->action = new;
	}
	if (function->action->body == NIL ||
		function->fn_ret_vardno != -1 ||
		(function->fn_ret_vardno == -1 &&
		 ((PLiSQL_stmt *) llast(function->action->body))->cmd_type != PLISQL_STMT_RETURN))
	{
		PLiSQL_stmt_return *new;

		new = palloc0_object(PLiSQL_stmt_return);
		new->cmd_type = PLISQL_STMT_RETURN;
		new->stmtid = ++function->nstatements;
		new->expr = NULL;
		new->retvarno = function->out_param_varno;

		function->action->body = lappend(function->action->body, new);
	}
}


/*
 * plisql_parser_setup		set up parser hooks for dynamic parameters
 *
 * Note: this routine, and the hook functions it prepares for, are logically
 * part of plisql parsing.  But they actually run during function execution,
 * when we are ready to evaluate a SQL query or expression that has not
 * previously been parsed and planned.
 */
void
plisql_parser_setup(struct ParseState *pstate, PLiSQL_expr * expr)
{
	pstate->p_pre_columnref_hook = plisql_pre_column_ref;
	pstate->p_post_columnref_hook = plisql_post_column_ref;
	pstate->p_paramref_hook = plisql_param_ref;
	pstate->p_subprocfunc_hook = plisql_subprocfunc_ref;
	/* no need to use p_coerce_param_hook */
	pstate->p_ref_hook_state = expr;
	expr->subscript_level = 0;	/* there can have been an error */

	if (expr->func->trigrefs != NULL)
	{
		pstate->p_bindname_hook = plisql_trigger_bindname_hook;
	}
	pstate->p_pre_funccall_hook = plisql_pre_funccall;
	pstate->p_pre_indirection_hook = plisql_pre_indirection;
	pstate->p_nested_table_hook = plisql_is_nested_table;
	pstate->p_plisql_expr = (expr->parseMode != RAW_PARSE_DEFAULT);

	if (expr != NULL && expr->func != NULL && expr->func->cur_estate != NULL)
		expr->coll_param_base = expr->func->cur_estate->ndatums;

	/*
	 * If we are currently executing a WITH-clause function, expose the WITH
	 * function entries on this ParseState so that parse_func.c can resolve
	 * recursive calls (and calls to sibling WITH functions) even though the
	 * hook slot is occupied by plisql_subprocfunc_ref.
	 *
	 * Gate this on the *currently-being-compiled* function actually being a
	 * WITH-clause inline subprogram.  Without this gate, lexical scope leaks:
	 * a regular catalog PL/iSQL function called from inside a WITH-clause
	 * frame would see the WITH-clause names because the globals are still
	 * set across the nested call.  WITH names must remain local to the SQL
	 * statement that defines them and to the inline subprograms themselves.
	 */
	if (plisql_active_with_func_entries != NIL &&
		expr != NULL && expr->func != NULL &&
		expr->func->is_with_clause_func)
		pstate->p_with_func_list = plisql_active_with_func_entries;
}

/*
 * Is there a table column of this name that an unqualified reference can mean?
 *
 * This looks for what colNameToVar() finds, except for system columns.
 */
static bool
column_is_visible(ParseState *pstate, const char *name)
{
	for (; pstate != NULL; pstate = pstate->parentParseState)
	{
		foreach_ptr(ParseNamespaceItem, nsitem, pstate->p_namespace)
		{
			if (!nsitem->p_cols_visible ||
				(nsitem->p_lateral_only && !pstate->p_lateral_active))
				continue;
			foreach_node(String, colname, nsitem->p_names->colnames)
			{
				if (strcmp(strVal(colname), name) == 0)
					return true;
			}
		}
	}
	return false;
}

/*
 * plisql_pre_column_ref		parser callback before parsing a ColumnRef
 */
static Node *
plisql_pre_column_ref(ParseState *pstate, ColumnRef *cref)
{
	PLiSQL_expr *expr = (PLiSQL_expr *) pstate->p_ref_hook_state;

	if (expr->func->resolve_option == PLISQL_RESOLVE_VARIABLE)
	{
		Node	   *result = resolve_column_ref(pstate, expr, cref, false);

		return result != NULL ? result :
			plisql_transform_column_path(pstate, cref);
	}

	/*
	 * The value of a collection element is computed outside of SQL in Oracle,
	 * so a column cannot be meant in its subscript.  In FORALL, taking a
	 * column for the index would change the wrong rows.
	 */
	if (expr->func->resolve_option == PLISQL_RESOLVE_COLUMN &&
		expr->subscript_level > 0)
	{
		Node	   *result = resolve_column_ref(pstate, expr, cref, false);

		if (result != NULL)
			return result;
	}

	/*
	 * Even when resolve_option is not PLISQL_RESOLVE_VARIABLE, we need to
	 * check if the identifier is ROWNUM or ROWID and exists as a PL/iSQL
	 * variable. This is necessary because the SQL parser would otherwise
	 * convert these to pseudocolumn references before the post-columnref
	 * hook has a chance to resolve them as variables.
	 *
	 * This matches Oracle behavior where ROWNUM/ROWID can be used as
	 * variable names in PL/SQL.
	 */
	if (compatible_db == ORA_PARSER && list_length(cref->fields) == 1)
	{
		Node	   *field1 = (Node *) linitial(cref->fields);
		const char *name1 = strVal(field1);

		if (pg_strcasecmp(name1, "rownum") == 0 ||
			pg_strcasecmp(name1, "rowid") == 0)
		{
			Node	   *result;

			result = resolve_column_ref(pstate, expr, cref, false);
			if (result != NULL)
				return result;
		}

		/*
		 * A column is preferred to a variable, but the core parser also finds
		 * things that Oracle doesn't have: a table name can stand for the
		 * whole row, and there are more system columns.  Those must not hide
		 * a variable.
		 */
		if (expr->func->resolve_option == PLISQL_RESOLVE_COLUMN &&
			!column_is_visible(pstate, name1))
			return resolve_column_ref(pstate, expr, cref, false);
	}

	return NULL;
}

/*
 * plisql_post_column_ref		parser callback after parsing a ColumnRef
 */
static Node *
plisql_post_column_ref(ParseState *pstate, ColumnRef *cref, Node *var)
{
	PLiSQL_expr *expr = (PLiSQL_expr *) pstate->p_ref_hook_state;
	Node	   *myvar;

	if (expr->func->resolve_option == PLISQL_RESOLVE_VARIABLE)
		return NULL;			/* we already found there's no match */

	if (expr->func->resolve_option == PLISQL_RESOLVE_COLUMN && var != NULL)
		return NULL;			/* there's a table column, prefer that */

	/*
	 * If we find a record/row variable but can't match a field name, throw
	 * error if there was no core resolution for the ColumnRef either.  In
	 * that situation, the reference is inevitably going to fail, and
	 * complaining about the record/row variable is likely to be more on-point
	 * than the core parser's error message.  (It's too bad we don't have
	 * access to transformColumnRef's internal crerr state here, as in case of
	 * a conflict with a table name this could still be less than the most
	 * helpful error message possible.)
	 */
	myvar = resolve_column_ref(pstate, expr, cref, (var == NULL));
	if (myvar == NULL && var == NULL)
		myvar = plisql_transform_column_path(pstate, cref);

	if (myvar != NULL && var != NULL)
	{
		/*
		 * A synonym for a package must not get in the way of a column.
		 */
		if (IsA(myvar, Param))
		{
			PLiSQL_datum *datum = expr->func->cur_estate->datums[((Param *) myvar)->paramid - 1];

			if (datum->dtype == PLISQL_DTYPE_PACKAGE_DATUM &&
				((PLiSQL_pkg_datum *) datum)->via_synonym)
				return NULL;
		}

		/*
		 * We could leave it to the core parser to throw this error, but we
		 * can add a more useful detail message than the core could.
		 */
		ereport(ERROR,
				(errcode(ERRCODE_AMBIGUOUS_COLUMN),
				 errmsg("column reference \"%s\" is ambiguous",
						NameListToString(cref->fields)),
				 errdetail("It could refer to either a PL/iSQL variable or a table column."),
				 parser_errposition(pstate, cref->location)));
	}

	return myvar;
}

/*
 * plisql_param_ref		parser callback for ParamRefs ($n symbols)
 */
static Node *
plisql_param_ref(ParseState *pstate, ParamRef *pref)
{
	PLiSQL_expr *expr = (PLiSQL_expr *) pstate->p_ref_hook_state;
	char		pname[32];
	PLiSQL_nsitem *nse;

	if (nodeTag(pref) == T_OraParamRef)
	{
		OraParamRef *oraref = (OraParamRef *) pref;

		if (expr->func->paramnames != NULL)
		{
			int			i;

			for (i = 0; i < expr->func->fn_nargs; i++)
				if (expr->func->paramnames[i] != NULL &&
					strcmp(expr->func->paramnames[i], oraref->name) == 0)
					return make_datum_param(expr, expr->func->fn_argvarnos[i], oraref->location,
										PLISQL_PARAM_SQL_VALUE);
		}
	}

	snprintf(pname, sizeof(pname), "$%d", pref->number);

	nse = plisql_ns_lookup(expr->ns, false,
						   pname, NULL, NULL,
						   NULL);

	if (nse == NULL)
		return NULL;			/* name not known to plisql */

	return make_datum_param(expr, nse->itemno, pref->location,
										PLISQL_PARAM_SQL_VALUE);
}

/*
 * plisql_datum_collection
 *		The collection variable that a datum is or, for a reference to a
 *		variable of another package, stands for; NULL for any other datum
 */
PLiSQL_var *
plisql_datum_collection(PLiSQL_datum * datum)
{
	PLiSQL_var *var;

	if (datum->dtype == PLISQL_DTYPE_PACKAGE_DATUM)
		datum = ((PLiSQL_pkg_datum *) datum)->pkgvar;
	if (datum->dtype != PLISQL_DTYPE_VAR)
		return NULL;

	var = (PLiSQL_var *) datum;
	return (var->datatype != NULL && var->datatype->tbltype != NULL) ? var : NULL;
}

bool
plisql_is_collection_method(const char *name)
{
	static const char *const methods[] = {
		"count", "delete", "exists", "extend", "first", "last", "limit",
		"next", "prior", "trim"
	};

	for (int i = 0; i < lengthof(methods); i++)
	{
		if (pg_strcasecmp(name, methods[i]) == 0)
			return true;
	}
	return false;
}

/*
 * resolve_column_ref		attempt to resolve a ColumnRef as a plisql var
 *
 * Returns the translated node structure, or NULL if name not found
 *
 * error_if_no_field tells whether to throw error or quietly return NULL if
 * we are able to match a record/row name but don't find a field name match.
 */
static Node *
resolve_column_ref(ParseState *pstate, PLiSQL_expr * expr,
				   ColumnRef *cref, bool error_if_no_field)
{
	PLiSQL_execstate *estate;
	PLiSQL_nsitem *nse;
	const char *name1;
	const char *name2 = NULL;
	const char *name3 = NULL;
	const char *colname = NULL;
	int			nnames;
	int			nnames_scalar = 0;
	int			nnames_wholerow = 0;
	int			nnames_field = 0;
	Node	   *result;

	result = plisql_element_target_param(pstate, cref->location);
	if (result != NULL)
		return result;

	/*
	 * We use the function's current estate to resolve parameter data types.
	 * This is really pretty bogus because there is no provision for updating
	 * plans when those types change ...
	 */
	estate = expr->func->cur_estate;
	pstate->do_from_call = expr->func->do_from_call;

	/*----------
	 * The allowed syntaxes are:
	 *
	 * A		Scalar variable reference, or whole-row record reference.
	 * A.B		Qualified scalar or whole-row reference, or field reference.
	 * A.B.C	Qualified record field reference.
	 * A.*		Whole-row record reference.
	 * A.B.*	Qualified whole-row record reference.
	 *----------
	 */
	switch (list_length(cref->fields))
	{
		case 1:
			{
				Node	   *field1 = (Node *) linitial(cref->fields);

				name1 = strVal(field1);
				nnames_scalar = 1;
				nnames_wholerow = 1;
				break;
			}
		case 2:
			{
				Node	   *field1 = (Node *) linitial(cref->fields);
				Node	   *field2 = (Node *) lsecond(cref->fields);

				name1 = strVal(field1);

				/* Whole-row reference? */
				if (IsA(field2, A_Star))
				{
					/* Set name2 to prevent matches to scalar variables */
					name2 = "*";
					nnames_wholerow = 1;
					break;
				}

				name2 = strVal(field2);
				colname = name2;
				nnames_scalar = 2;
				nnames_wholerow = 2;
				nnames_field = 1;
				break;
			}
		case 3:
			{
				Node	   *field1 = (Node *) linitial(cref->fields);
				Node	   *field2 = (Node *) lsecond(cref->fields);
				Node	   *field3 = (Node *) lthird(cref->fields);

				name1 = strVal(field1);
				name2 = strVal(field2);

				/* Whole-row reference? */
				if (IsA(field3, A_Star))
				{
					/* Set name3 to prevent matches to scalar variables */
					name3 = "*";
					nnames_wholerow = 2;
					break;
				}

				name3 = strVal(field3);
				colname = name3;
				nnames_field = 2;
				break;
			}
		default:
			/* too many names, ignore */
			return NULL;
	}

	nse = plisql_ns_lookup(expr->ns, false,
					name1, name2, name3,
					&nnames);
	/* maybe a package var */
	if (nse == NULL)
	{
		char	   *refname;

		refname = NameListToString(cref->fields);

		nse = plisql_ns_lookup(expr->ns, false,
							   refname, NULL, NULL,
							   &nnames);
		pfree(refname);
		if (nse != NULL)
		{
			Assert(nse->itemtype == PLISQL_NSTYPE_VAR);
			return make_datum_param(expr, nse->itemno, cref->location,
										PLISQL_PARAM_SQL_VALUE);
		}
	}

	if (nse == NULL)
		return NULL;			/* name not known to plisql */

	switch (nse->itemtype)
	{
		case PLISQL_NSTYPE_VAR:
			if (nnames == nnames_scalar)
				return make_datum_param(expr, nse->itemno, cref->location,
										PLISQL_PARAM_SQL_VALUE);
			break;
		case PLISQL_NSTYPE_REC:
			if (nnames == nnames_wholerow)
				return make_datum_param(expr, nse->itemno, cref->location,
										PLISQL_PARAM_SQL_VALUE);
			if (nnames == nnames_field)
			{
				/*
				 * colname could be a field in this record.  The list of
				 * fields that this function knows is in its own datums, the
				 * record in the estate may be that of an enclosing scope.
				 */
				PLiSQL_rec *rec = (PLiSQL_rec *) expr->func->datums[nse->itemno];
				int			i;

				/* search for a datum referencing this field */
				i = rec->firstfield;
				while (i >= 0)
				{
					PLiSQL_recfield *fld = (PLiSQL_recfield *) estate->datums[i];

					Assert(fld->dtype == PLISQL_DTYPE_RECFIELD &&
						   fld->recparentno == nse->itemno);
					if (strcmp(fld->fieldname, colname) == 0)
					{
						return make_datum_param(expr, i, cref->location,
										PLISQL_PARAM_SQL_VALUE);
					}
					i = fld->nextfield;
				}

				/*
				 * Ideally we'd never get here, because a RECFIELD datum
				 * should have been built at parse time for every qualified
				 * reference to a field of this record that appears in the
				 * source text.  However, plpgsql_yylex will not build such a
				 * datum unless the field name lexes as token type IDENT.
				 * Hence, if the would-be field name is a PL/pgSQL reserved
				 * word, we lose.  Assume that that's what happened and tell
				 * the user to quote it, unless the caller prefers we just
				 * return NULL.
				 */
				if (error_if_no_field)
					ereport(ERROR,
							(errcode(ERRCODE_SYNTAX_ERROR),
							 errmsg("field name \"%s\" is a reserved key word",
									colname),
                             errhint("Use double quotes to quote it."),
							 parser_errposition(pstate, cref->location)));
			}
			break;
		case PLISQL_NSTYPE_SUBPROC_FUNC:
		case PLISQL_NSTYPE_SUBPROC_PROC:
		case PLISQL_NSTYPE_ROWTYPE:
		case PLISQL_NSTYPE_TBLTYPE:
		case PLISQL_NSTYPE_CURTYPE:
		case PLISQL_NSTYPE_SUBTYPE:
			break;
		default:
			elog(ERROR, "unrecognized plisql itemtype: %d", nse->itemtype);
	}

	/* Name format doesn't match the plisql variable type */
	return NULL;
}

/*
 * Helper for columnref parsing: build a Param referencing a plisql datum,
 * and make sure that datum is listed in the expression's paramnos.
 *
 * context selects which semantic representation the Param carries; see
 * PLiSQL_param_context in plisql.h.  It is an explicit argument rather than
 * something derived here because the choice belongs to the REFERENCE, not to
 * the variable: the same collection variable is an elem[] in an ordinary SQL
 * expression and an internal collection in a collection-aware one.
 *
 * Not static: also used by pl_subproc_function.c to build the collection
 * argument when redirecting Oracle collection-method call syntax
 * (coll(i), coll.EXISTS(i), etc.) to a real backing function.
 */
Node *
make_datum_param(PLiSQL_expr * expr, int dno, int location,
				 PLiSQL_param_context context)
{
	PLiSQL_execstate *estate;
	PLiSQL_datum *datum;
	Param	   *param;
	MemoryContext oldcontext;

	/* see comment in resolve_column_ref */
	estate = expr->func->cur_estate;
	Assert(dno >= 0 && dno < estate->ndatums);
	datum = estate->datums[dno];

	/*
	 * Bitmapset must be allocated in function's permanent memory context
	 */
	oldcontext = MemoryContextSwitchTo(expr->func->fn_cxt);
	expr->paramnos = bms_add_member(expr->paramnos, dno);
	if (context == PLISQL_PARAM_COLLECTION_VALUE)
		expr->collparamnos = bms_add_member(expr->collparamnos, dno);
	MemoryContextSwitchTo(oldcontext);

	param = makeNode(Param);
	param->paramkind = PARAM_EXTERN;
	param->paramid = dno + 1;
	plisql_exec_get_datum_type_info(estate,
					 datum,
					 &param->paramtype,
					 &param->paramtypmod,
					 &param->paramcollid);
	param->location = location;

	/*
	 * A collection-context reference carries the INTERNAL collection type,
	 * not the declared elem[].  That is the type-safety boundary: array
	 * operators and array coercion cannot name this type, so they can never
	 * reach the expanded object (see pl_collection.h).  The value itself is
	 * produced by plisql_param_eval_collection().  The caller has made sure
	 * that this is a collection variable or a field that is a collection.
	 */
	if (context == PLISQL_PARAM_COLLECTION_VALUE)
	{
		Assert(expr->coll_param_base == estate->ndatums);

		param->paramid += expr->coll_param_base;
		param->paramtype = PLISQL_COLLECTIONOID;
		param->paramtypmod = -1;
		param->paramcollid = InvalidOid;
	}
	else
	{
		/*
		 * The type-safety boundary, asserted rather than assumed: an
		 * ordinary SQL reference must never carry the internal collection
		 * type, because that is the type array code cannot safely receive
		 * (see pl_collection.h).  A collection variable referenced here
		 * keeps its declared elem[].
		 */
		Assert(param->paramtype != PLISQL_COLLECTIONOID);
	}

	return (Node *) param;
}


/* ----------
 * plisql_parse_word		The scanner calls this to postparse
 *				any single word that is not a reserved keyword.
 *
 * word1 is the downcased/dequoted identifier; it must be palloc'd in the
 * function's long-term memory context.
 *
 * yytxt is the original token text; we need this to check for quoting,
 * so that later checks for unreserved keywords work properly.
 *
 * We attempt to recognize the token as a variable only if lookup is true
 * and the plisql_IdentifierLookup context permits it.
 *
 * If recognized as a variable, fill in *wdatum and return true;
 * if not recognized, fill in *word and return false.
 * (Note: those two pointers actually point to members of the same union,
 * but for notational reasons we pass them separately.)
 * ----------
 */
bool
plisql_parse_word(char *paramname, char *word1, const char *yytxt, bool lookup,
				  PLwdatum *wdatum, PLword *word)
{
	PLiSQL_nsitem *ns;

	/* only a name that is a variable sets it */
	memset(wdatum, 0, sizeof(*wdatum));

	/*
	 * We should not lookup variables in DECLARE sections.  In SQL
	 * expressions, there's no need to do so either --- lookup will happen
	 * when the expression is compiled.
	 */
	if (lookup && plisql_IdentifierLookup == IDENTIFIER_LOOKUP_NORMAL)
	{
		/*
		 * Do a lookup in the current namespace stack
		 */
		ns = plisql_ns_lookup(plisql_ns_top(), false,
							  paramname, NULL, NULL,
							  NULL);

		if (ns != NULL)
		{
			switch (ns->itemtype)
			{
				case PLISQL_NSTYPE_VAR:
				case PLISQL_NSTYPE_REC:
					wdatum->datum = plisql_Datums[ns->itemno];
					wdatum->ident = word1;
					wdatum->quoted = (yytxt[0] == '"');
					wdatum->nname_used = 1;
					wdatum->idents = NIL;
					return true;

				case PLISQL_NSTYPE_SUBPROC_FUNC:
				case PLISQL_NSTYPE_SUBPROC_PROC:
				case PLISQL_NSTYPE_ROWTYPE:
				case PLISQL_NSTYPE_TBLTYPE:
				case PLISQL_NSTYPE_CURTYPE:
				case PLISQL_NSTYPE_SUBTYPE:
					break;

				default:
					/* plisql_ns_lookup should never return anything else */
					elog(ERROR, "unrecognized plisql itemtype: %d",
						 ns->itemtype);
			}
		}
		else if (!is_compile_standard_package())
		{
			/*
			 * Handle variables coming from standard.xxx; this might be a UDT
			 * constructor function like udt_type(xx), so parse the package
			 * entry.
			 */
			PkgEntry   *entry;
			size_t		len = 8 + strlen(word1) + 2;
			char	   *refname = (char *) palloc0(len);
			List	   *idents = list_make2(makeString("standard"),
											makeString(word1));

			snprintf(refname, len, "standard.%s", word1);

			entry = plisql_parse_package_entry(refname, -1, idents, true, true);
			pfree(refname);
			if (entry != NULL)
			{
				switch (entry->type)
				{
					case PKG_VAR:
						wdatum->datum = (PLiSQL_datum *) entry->value;
						wdatum->ident = word1;
						wdatum->quoted = false;
						wdatum->idents = NIL;
						wdatum->nname_used = 1;
						/* add namespace */
						if (plisql_ns_lookup(plisql_ns_top(), true,
											 word1, NULL, NULL,
											 NULL) == NULL)
							add_parameter_name(PLISQL_NSTYPE_VAR, wdatum->datum->dno, word1);
						return true;
						break;
					case PKG_TYPE:
						break;
					default:
						break;
				}
				pfree(entry);
			}
		}
	}

	/*
	 * there, make sure the local namespace has not found or we lookup
	 * standard'package first than local, which will result mistake. for
	 * example: exit when not found which then found, we mustn't use
	 * standard'found
	 */
	if (lookup &&
		plisql_IdentifierLookup != IDENTIFIER_LOOKUP_DECLARE &&
		!is_compile_standard_package() &&
		plisql_ns_lookup(plisql_ns_top(), false,
					   word1, NULL, NULL,
					   NULL) == NULL)
	{
		PkgEntry   *entry;
		size_t		len = 8 + strlen(word1) + 2;
		char	   *refname = (char *) palloc0(len);
		List	   *idents = list_make2(makeString("standard"),
										makeString(word1));

		snprintf(refname, len, "standard.%s", word1);

		entry = plisql_parse_package_entry(refname, -1, idents, true, true);
		pfree(refname);
		if (entry != NULL)
		{
			switch (entry->type)
			{
				case PKG_VAR:
					wdatum->datum = (PLiSQL_datum *) entry->value;
					wdatum->ident = word1;
					wdatum->quoted = false;
					wdatum->idents = NIL;
					wdatum->nname_used = 1;
					/* add namespace */
					if (plisql_ns_lookup(plisql_ns_top(), true,
										 word1, NULL, NULL,
										 NULL) == NULL)
						add_parameter_name(PLISQL_NSTYPE_VAR,
										   wdatum->datum->dno,
										   word1);
					return true;
					break;
				case PKG_TYPE:
					break;
				default:
					break;
			}
			pfree(entry);
		}
	}

	/*
	 * Nothing found - up to now it's a word without any special meaning for us.
	 */
	word->ident = word1;
	word->quoted = (yytxt[0] == '"');
	return false;
}


/* ----------
 * plisql_parse_dblword		Same lookup for two words
 *					separated by a dot.
 * ----------
 */
bool
plisql_parse_dblword(char *paramname, char *word1, char *word2,
					 PLwdatum *wdatum, PLcword *cword)
{
	PLiSQL_nsitem *ns;
	List	   *idents;
	int			nnames;

	memset(wdatum, 0, sizeof(*wdatum));
	idents = list_make2(makeString(word1),
						makeString(word2));

	/*
	 * We should do nothing in DECLARE sections.  In SQL expressions, we
	 * really only need to make sure that RECFIELD datums are created when
	 * needed.  In all the cases handled by this function, returning a T_DATUM
	 * with a two-word idents string is the right thing.
	 */
	if (plisql_IdentifierLookup != IDENTIFIER_LOOKUP_DECLARE)
	{
		/*
		 * Do a lookup in the current namespace stack
		 */
		ns = plisql_ns_lookup(plisql_ns_top(), false,
							  paramname, word2, NULL,
							  &nnames);
		if (ns != NULL)
		{
			switch (ns->itemtype)
			{
				case PLISQL_NSTYPE_VAR:
					/* Block-qualified reference to scalar variable. */
					wdatum->datum = plisql_Datums[ns->itemno];
					wdatum->ident = NULL;
					wdatum->quoted = false; /* not used */
					wdatum->idents = idents;
					wdatum->nname_used = nnames;
					return true;

				case PLISQL_NSTYPE_REC:
					if (nnames == 1)
					{
						/*
						 * First word is a record name, so second word could
						 * be a field in this record.  We build a RECFIELD
						 * datum whether it is or not --- any error will be
						 * detected later.
						 */
						PLiSQL_rec *rec;
						PLiSQL_recfield *new;

						rec = (PLiSQL_rec *) (plisql_Datums[ns->itemno]);
						new = plisql_build_recfield(rec, word2);

						wdatum->datum = (PLiSQL_datum *) new;
					}
					else
					{
						/* Block-qualified reference to record variable. */
						wdatum->datum = plisql_Datums[ns->itemno];
					}
					wdatum->ident = NULL;
					wdatum->quoted = false; /* not used */
					wdatum->idents = idents;
					wdatum->nname_used = nnames;
					return true;

				case PLISQL_NSTYPE_ROWTYPE:
					/* a type declaration is not a datum; emit T_CWORD */
					break;

				default:
					break;
			}
		}
		else
		{
			/*
			 * Handle variables coming from a package; this might be a UDT
			 * constructor function like udt_type(xx), so parse the package
			 * entry.
			 */
			PkgEntry   *entry;
			size_t		len = strlen(word1) + strlen(word2) + 2;
			char	   *refname = (char *) palloc0(len);

			snprintf(refname, len, "%s.%s", word1, word2);

			entry = plisql_parse_package_entry(refname, -1, idents, true, false);
			pfree(refname);
			if (entry != NULL)
			{
				switch (entry->type)
				{
					case PKG_VAR:
						wdatum->datum = (PLiSQL_datum *) entry->value;
						wdatum->ident = NULL;
						wdatum->quoted = false;
						wdatum->idents = idents;
						wdatum->nname_used = 2;
						return true;
						break;
					case PKG_TYPE:
						break;
					default:
						break;
				}
				pfree(entry);
			}
		}
	}

	/* Nothing found */
	cword->idents = idents;
	return false;
}


/* ----------
 * plisql_parse_tripword		Same lookup for three words
 *					separated by dots.
 * ----------
 */
bool
plisql_parse_tripword(char *paramname, char *word1, char *word2, char *word3,
					  PLwdatum *wdatum, PLcword *cword)
{
	PLiSQL_nsitem *ns;
	List	   *idents;
	int	nnames;

	memset(wdatum, 0, sizeof(*wdatum));
	/*
	 * We should do nothing in DECLARE sections.  In SQL expressions, we need
	 * to make sure that RECFIELD datums are created when needed, and we need
	 * to be careful about how many names are reported as belonging to the
	 * T_DATUM: the third word could be a sub-field reference, which we don't
	 * care about here.
	 */
	if (plisql_IdentifierLookup != IDENTIFIER_LOOKUP_DECLARE)
	{
		/*
		 * Do a lookup in the current namespace stack.  
		 * Must find a record reference, else ignore.
		 */
		ns = plisql_ns_lookup(plisql_ns_top(), false,
					   paramname, word2, word3,
					   &nnames);
		if (ns != NULL)
		{
			switch (ns->itemtype)
			{
				case PLISQL_NSTYPE_REC:
					{
						PLiSQL_rec *rec;
						PLiSQL_recfield *new;

						rec = (PLiSQL_rec *) (plisql_Datums[ns->itemno]);

						if (nnames == 1)
						{
							/*
							 * First word is a record name, so second word
							 * could be a field in this record (and the third,
							 * a sub-field).  We build a RECFIELD datum
							 * whether it is or not --- any error will be
							 * detected later.
							 */
							new = plisql_build_recfield(rec, word2);
							idents = list_make2(makeString(word1),
												makeString(word2));
						}
						else
						{
							/* Block-qualified reference to record variable. */
							new = plisql_build_recfield(rec, word3);
							idents = list_make3(makeString(word1),
												makeString(word2),
												makeString(word3));
						}
						wdatum->datum = (PLiSQL_datum *) new;
						wdatum->ident = NULL;
						wdatum->quoted = false; /* not used */
						wdatum->idents = idents;
						wdatum->nname_used = nnames;
						if (nnames == 1)
							wdatum->subfield = word3;
						return true;
					}

				case PLISQL_NSTYPE_ROWTYPE:
					/* a type declaration is not a datum; emit T_CWORD */
					break;

				default:
					break;
			}
		}
		else
		{
			/*
			 * Handle variables coming from a package; this may be a UDT
			 * constructor function (e.g., udt_type(...)), so parse the
			 * corresponding package entry.
			 */
			PkgEntry   *entry;
			size_t		len = strlen(word1) + strlen(word2) + strlen(word3) + 3;
			char	   *refname = (char *) palloc0(len);

			/*
			 * pkg.coll.method: make pkg.coll known, and let the caller deal
			 * with the method.
			 */
			if (plisql_is_collection_method(word3))
			{
				snprintf(refname, len, "%s.%s", word1, word2);
				idents = list_make2(makeString(word1), makeString(word2));
				entry = plisql_parse_package_entry(refname, -1, idents,
												   true, true);
				if (entry != NULL && entry->type == PKG_VAR &&
					plisql_datum_collection((PLiSQL_datum *) entry->value) != NULL)
				{
					cword->idents = list_make3(makeString(word1),
											   makeString(word2),
											   makeString(word3));
					return false;
				}
			}

			snprintf(refname, len, "%s.%s.%s", word1, word2, word3);
			idents = list_make3(makeString(word1),
								makeString(word2),
								makeString(word3));
			entry = plisql_parse_package_entry(refname, -1, idents, true, false);
			pfree(refname);
			if (entry != NULL)
			{
				switch (entry->type)
				{
					case PKG_VAR:
						wdatum->datum = (PLiSQL_datum *) entry->value;
						wdatum->ident = NULL;
						wdatum->quoted = false; /* not used */
						wdatum->idents = idents;
						wdatum->nname_used = 3;
						pfree(entry);
						return true;
					case PKG_TYPE:
						/* no datum; emit T_CWORD, as for two words */
						break;
					default:
						break;
				}
				pfree(entry);
			}
		}
	}

	/* Nothing found */
	idents = list_make3(makeString(word1),
						makeString(word2),
						makeString(word3));
	cword->idents = idents;
	return false;
}


/* ----------
 * plisql_parse_wordtype	The scanner found word%TYPE. word should be
 *				a pre-existing variable name.
 *
 * Returns datatype struct.  Throws error if no match found for word.
 * ----------
 */
PLiSQL_type *
plisql_parse_wordtype(char *ident)
{
	PLiSQL_nsitem *nse;
	List	   *idents;
	PLiSQL_type *dtype;

	/*
	 * Do a lookup in the current namespace stack
	 */
	nse = plisql_ns_lookup(plisql_ns_top(), false,
					ident, NULL, NULL,
					NULL);

	if (nse != NULL)
	{
		switch (nse->itemtype)
		{
			case PLISQL_NSTYPE_VAR:

				/*
				 * Set the not null attribute of variable with notnull
				 * attribute of dtype. For example, name has a NOT NULL
				 * constraint, surname inherits the NOT NULL constraint.
				 * DECLARE name     VARCHAR(25) NOT NULL := 'Smith'; surname
				 * name%TYPE; BEGIN END;
				 */
				dtype = plisql_copy_type(((PLiSQL_var *) (plisql_Datums[nse->itemno]))->datatype);
				dtype->notnull = ((PLiSQL_var *) (plisql_Datums[nse->itemno]))->notnull;
				return dtype;
			case PLISQL_NSTYPE_REC:
				return ((PLiSQL_rec *) (plisql_Datums[nse->itemno]))->datatype;
			case PLISQL_NSTYPE_ROWTYPE:
			case PLISQL_NSTYPE_TBLTYPE:
			case PLISQL_NSTYPE_CURTYPE:
			case PLISQL_NSTYPE_SUBTYPE:

				/*
				 * A "TYPE ... IS RECORD", "IS TABLE OF / VARRAY" or "IS REF
				 * CURSOR" or SUBTYPE declaration isn't a variable, so "t%TYPE" (where t names
				 * the declaration itself, not a variable of that type)
				 * doesn't resolve here; fall through to the "does not
				 * exist" error below.
				 */
				break;
			default:
				break;
		}
	}
	else
	{
		/* maybe type comes from standard package */
		if (!is_compile_standard_package())
		{
			idents = list_make2(makeString("standard"), makeString(ident));
			if ((dtype = plisql_parse_package_type(makeTypeNameFromNameList(idents),
												   parse_by_var_type, true)) != NULL)
			{
				list_free(idents);
				return dtype;
			}
			list_free(idents);
		}
	}

	/* No match, complain */
	ereport(ERROR,
			(errcode(ERRCODE_UNDEFINED_OBJECT),
			 errmsg("variable \"%s\" does not exist", ident)));
	return NULL;				/* keep compiler quiet */
}


/* ----------
 * plisql_parse_cwordtype		Same lookup for compositeword%TYPE
 *
 * Here, we allow either a block-qualified variable name, or a reference
 * to a column of some table.  (If we must throw error, we assume that the
 * latter case was intended.)
 * ----------
 */
PLiSQL_type *
plisql_parse_cwordtype(List *idents)
{
	PLiSQL_type *dtype = NULL;
	PLiSQL_nsitem *nse;
	int			nnames;
	RangeVar   *relvar = NULL;
	const char *fldname = NULL;
	Oid			classOid;
	HeapTuple	attrtup = NULL;
	HeapTuple	typetup = NULL;
	Form_pg_attribute attrStruct;
	MemoryContext oldCxt;
	TypeName   *typeName;

	/* Avoid memory leaks in the long-term function context */
	oldCxt = MemoryContextSwitchTo(plisql_compile_tmp_cxt);

	if (list_length(idents) == 2)
	{
		/*
		 * Do a lookup in the current namespace stack
		 */
		nse = plisql_ns_lookup(plisql_ns_top(), false,
						strVal(linitial(idents)),
						strVal(lsecond(idents)),
						NULL,
						&nnames);

		if (nse != NULL && nse->itemtype == PLISQL_NSTYPE_VAR)
		{
			dtype = ((PLiSQL_var *) (plisql_Datums[nse->itemno]))->datatype;

			/*
			 * Set the not null attribute of variable with not null attribute
			 * of dtype. For example, name has a NOT NULL constraint, surname
			 * gets the NOT NULL constraint. DECLARE name	  VARCHAR(25) NOT
			 * NULL := 'Steven'; surname  name%TYPE; BEGIN END;
			 */
			MemoryContextSwitchTo(oldCxt);
			dtype = plisql_copy_type(dtype);
			dtype->notnull = ((PLiSQL_var *) (plisql_Datums[nse->itemno]))->notnull;
			goto done;
		}
		else if (nse != NULL && nse->itemtype == PLISQL_NSTYPE_REC &&
				 nnames == 2)
		{
			/* Block-qualified reference to record variable. */
			dtype = ((PLiSQL_rec *) (plisql_Datums[nse->itemno]))->datatype;
			goto done;
		}

		/* maybe type comes from package */
		if ((dtype = plisql_parse_package_type(makeTypeNameFromNameList(idents),
											   parse_by_var_type, false)) != NULL)
		{
			goto done;
		}

		/*
		 * First word could also be a table name
		 */
		relvar = makeRangeVar(NULL,
					  strVal(linitial(idents)),
					  -1);
		fldname = strVal(lsecond(idents));
	}
	else
	{
		/*
		 * We could check for a block-qualified reference to a field of a
		 * record variable, but %TYPE is documented as applying to variables,
		 * not fields of variables.  Things would get rather ambiguous if we
		 * allowed either interpretation.
		 */
		List	   *rvnames;

		Assert(list_length(idents) > 2);

		if (list_length(idents) == 3)
		{
			if ((dtype = plisql_parse_package_type(makeTypeNameFromNameList(idents),
												   parse_by_var_type, false)) != NULL)
			{
				goto done;
			}
		}

		rvnames = list_delete_last(list_copy(idents));
		relvar = makeRangeVarFromNameList(rvnames);
		fldname = strVal(llast(idents));
	}

	/* Look up relation name.  Can't lock it - we might not have privileges. */
	classOid = RangeVarGetRelidExtended(relvar, NoLock, RVR_FOLLOW_SYNONYM,
										NULL, NULL);

	compile_view_for_type(classOid);

	/*
	 * Fetch the named table field and its type
	 */
	attrtup = SearchSysCacheAttName(classOid, fldname);
	if (!HeapTupleIsValid(attrtup) && strcmp(fldname, "rowid") == 0 &&
		relation_has_physical_rowid(classOid))
	{
		/* Most tables have no catalog entry for this pseudocolumn */
		MemoryContextSwitchTo(oldCxt);
		typeName = makeTypeNameFromNameList(idents);
		typeName->pct_type = true;
		typeName->row_type = false;
		dtype = plisql_build_datatype(ROWIDOID, -1, InvalidOid, typeName);
		goto done;
	}
	if (!HeapTupleIsValid(attrtup))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("column \"%s\" of relation \"%s\" does not exist",
						fldname, relvar->relname)));
	attrStruct = (Form_pg_attribute) GETSTRUCT(attrtup);

	typetup = SearchSysCache1(TYPEOID,
					  ObjectIdGetDatum(attrStruct->atttypid));
	if (!HeapTupleIsValid(typetup))
		elog(ERROR, "cache lookup failed for type %u", attrStruct->atttypid);

	/*
	 * Found that - build a compiler type struct in the caller's cxt and
	 * return it.  Note that we treat the type as being found-by-OID; no
	 * attempt to re-look-up the type name will happen during invalidations.
	 */
	MemoryContextSwitchTo(oldCxt);

	typeName = makeTypeNameFromNameList(idents);
	typeName->pct_type = true;
	typeName->row_type = false;

	dtype = build_datatype(typetup,
				   attrStruct->atttypmod,
				   attrStruct->attcollation,
				   typeName);

	/*
	 * declare a variable which datatype is table.column%TYPE or
	 * schema.table.column%TYPE in a function, procedure or package. record
	 * the table or view OID, and column number(or 0 if not used).
	 */
	if (check_referenced_objects)
	{
		ObjectAddress *refobj;

		refobj = (ObjectAddress *) palloc(sizeof(ObjectAddress));
		refobj->classId = RelationRelationId;
		refobj->objectId = classOid;
		refobj->objectSubId = attrStruct->attnum;
		plisql_referenced_objects = lappend(plisql_referenced_objects, (void *) refobj);
	}

	MemoryContextSwitchTo(plisql_compile_tmp_cxt);

done:
	if (HeapTupleIsValid(attrtup))
		ReleaseSysCache(attrtup);
	if (HeapTupleIsValid(typetup))
		ReleaseSysCache(typetup);

	MemoryContextSwitchTo(oldCxt);
	return dtype;
}

/*
 * Find a cursor, or a cursor variable, called name1 or name1.name2, where
 * name1 is the label of a block or the name of the routine or package that is
 * being compiled.  Returns NULL if the name means something else.
 */
static PLiSQL_var *
lookup_cursor(const char *name1, const char *name2)
{
	PLiSQL_nsitem *nse;
	PLiSQL_var *var;
	int			nnames;

	nse = plisql_ns_lookup(plisql_ns_top(), false, name1, name2, NULL, &nnames);
	if (nse == NULL || nse->itemtype != PLISQL_NSTYPE_VAR ||
		nnames != (name2 ? 2 : 1))
		return NULL;

	var = (PLiSQL_var *) plisql_Datums[nse->itemno];
	if (var->dtype != PLISQL_DTYPE_VAR || var->datatype->typoid != REFCURSOROID)
		return NULL;
	return var;
}

/* ----------
 * plisql_parse_wordrowtype		Scanner found word%ROWTYPE.
 *					So word must be a cursor or a table name.
 * ----------
 */
PLiSQL_type *
plisql_parse_wordrowtype(char *ident)
{
	Oid		classOid;
	Oid		typOid;
	PLiSQL_type	*result;
	TypeName	*typname;
	bool		missing_ok = false;
	TypeName   *typeName;
	ObjectAddress *refobj;
    MemoryContext oldCxt;
	PLiSQL_var *cursor = lookup_cursor(ident, NULL);

	if (cursor != NULL)
		return plisql_compile_cursor_rowtype(cursor);

    /* Avoid memory leaks in long-term function context */
	oldCxt = MemoryContextSwitchTo(plisql_compile_tmp_cxt);

	typname = typeStringToTypeNameMode(ident, RAW_PARSE_TYPE_NAME, NULL);
	if (list_length(typname->names) < 2 &&
		!is_compile_standard_package())
	{
		/* may be a standard.type */
		size_t		len = 8 + strlen(ident) + 2;
		char	   *refname = (char *) palloc0(len);

		snprintf(refname, len, "standard.%s", ident);
		pfree(typname);
		typname = typeStringToTypeNameMode(refname, RAW_PARSE_TYPE_NAME, NULL);
		pfree(refname);
		missing_ok = true;
	}
	result = plisql_parse_package_type(typname, parse_by_var_rowtype, missing_ok);
	if (result != NULL)
	{
        MemoryContextSwitchTo(oldCxt);
		pfree(typname);
		return result;
	}
	pfree(typname);

	/*
	 * Look up the relation.  Note that because relation rowtypes have the
	 * same names as their relations, this could be handled as a type lookup
	 * equally well; we use the relation lookup code path only because the
	 * errors thrown here have traditionally referred to relations not types.
	 * But we'll make a TypeName in case we have to do re-look-up of the type.
	 */
	classOid = RelnameGetRelid(ident);
	if (!OidIsValid(classOid))
		classOid = ResolveSynonymRelation(NULL, ident, false);
	if (!OidIsValid(classOid))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("relation \"%s\" does not exist", ident),
				 routine_schema_hint(ident, OBJECT_TABLE)));

	compile_view_for_type(classOid);

	/* Some relkinds lack type OIDs */
	typOid = get_rel_type_id(classOid);
	if (!OidIsValid(typOid))
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("relation \"%s\" does not have a composite type",
						ident)));

	/*
	 * declare a variable which datatype is table%ROWTYPE or
	 * schema.table%ROWTYPE in a function, procedure or package, record the
	 * table or view OID.
	 */
	if (check_referenced_objects)
	{
        MemoryContextSwitchTo(oldCxt);

		refobj = (ObjectAddress *) palloc(sizeof(ObjectAddress));
		refobj->classId = RelationRelationId;
		refobj->objectId = classOid;
		refobj->objectSubId = InvalidAttrNumber;
		plisql_referenced_objects = lappend(plisql_referenced_objects, (void *) refobj);

        MemoryContextSwitchTo(plisql_compile_tmp_cxt);  // 切换回 tmp_cxt 继续
	}

	typeName = makeTypeName(ident);
	typeName->pct_type = false;
	typeName->row_type = true;

    MemoryContextSwitchTo(oldCxt);

	/* Build and return the row type struct */
	return plisql_build_datatype(typOid, -1, InvalidOid,
								 typeName);
}

/* ----------
 * plisql_parse_cwordrowtype		Scanner found compositeword%ROWTYPE.
 *			So word must be a namespace qualified cursor or table name.
 * ----------
 */
PLiSQL_type *
plisql_parse_cwordrowtype(List *idents)
{
	Oid			classOid;
	Oid			typOid;
	RangeVar   *relvar;
	MemoryContext oldCxt;
	PLiSQL_type *result;
	TypeName   *typeName;

	if (list_length(idents) == 2)
	{
		PLiSQL_var *cursor = lookup_cursor(strVal(linitial(idents)),
										   strVal(lsecond(idents)));

		if (cursor != NULL)
			return plisql_compile_cursor_rowtype(cursor);
	}

	result = plisql_parse_package_type(makeTypeNameFromNameList(idents),
									   parse_by_var_rowtype, false);
	if (result != NULL)
		return result;

	/*
	 * As above, this is a relation lookup but could be a type lookup if we
	 * weren't being backwards-compatible about error wording.
	 */

	/* Avoid memory leaks in long-term function context */
	oldCxt = MemoryContextSwitchTo(plisql_compile_tmp_cxt);

	/* Look up relation name.  Can't lock it - we might not have privileges. */
	relvar = makeRangeVarFromNameList(idents);
	classOid = RangeVarGetRelidExtended(relvar, NoLock, RVR_FOLLOW_SYNONYM,
										NULL, NULL);

	compile_view_for_type(classOid);

	/* Some relkinds lack type OIDs */
	typOid = get_rel_type_id(classOid);
	if (!OidIsValid(typOid))
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("relation \"%s\" does not have a composite type",
						relvar->relname)));

	typeName = makeTypeNameFromNameList(idents);
	typeName->pct_type = false;
	typeName->row_type = true;

	MemoryContextSwitchTo(oldCxt);

	/*
	 * declare a variable which datatype is schema.table%ROWTYPE in a
	 * function, procedure or package, record the table or view OID.
	 */
	if (check_referenced_objects)
	{
		ObjectAddress *refobj;

		refobj = (ObjectAddress *) palloc(sizeof(ObjectAddress));
		refobj->classId = RelationRelationId;
		refobj->objectId = classOid;
		refobj->objectSubId = InvalidAttrNumber;
		plisql_referenced_objects = lappend(plisql_referenced_objects, (void *) refobj);
	}

	/* Build and return the row type struct */
	return plisql_build_datatype(typOid, -1, InvalidOid,
								 typeName);
}

/*
 * The package to whose state a variable declared at this point belongs.  That
 * is none for the parameters and variables of a routine of a package: each
 * activation of the routine has its own.
 */
Oid
plisql_current_package(void)
{
	if (plisql_compile_packageitem != NULL &&
		plisql_curr_compile == &plisql_compile_packageitem->source)
		return plisql_curr_compile->fn_oid;
	return InvalidOid;
}

/*
 * plisql_build_variable - build a datum-array entry of a given
 * datatype
 *
 * The returned struct may be a PLiSQL_var or PLiSQL_rec
 * depending on the given datatype, and is allocated via
 * palloc.  The struct is automatically added to the current datum
 * array, and optionally to the current namespace.
 */
PLiSQL_variable *
plisql_build_variable(const char *refname, int lineno, PLiSQL_type * dtype,
					  bool add2namespace)
{
	PLiSQL_variable *result;

	switch (dtype->ttype)
	{
		case PLISQL_TTYPE_SCALAR:
			{
				/* Ordinary scalar datatype */
				PLiSQL_var *var;

				var = palloc0_object(PLiSQL_var);
				var->dtype = PLISQL_DTYPE_VAR;
				var->refname = pstrdup(refname);
				var->lineno = lineno;
				var->datatype = dtype;
				var->is_cursor = (dtype->typoid == REFCURSOROID);
				/* other fields are left as 0, might be changed by caller */

				/* preset to be NULL */
				var->value = 0;
				var->isnull = true;
				var->freeval = false;
				var->pkgoid = plisql_current_package();

				plisql_adddatum((PLiSQL_datum *) var);
				if (add2namespace)
					plisql_ns_additem(PLISQL_NSTYPE_VAR,
									  var->dno,
									  refname);
				result = (PLiSQL_variable *) var;
				break;
			}
		case PLISQL_TTYPE_REC:
			{
				/* Composite type -- build a record variable */
				PLiSQL_rec *rec;

				rec = plisql_build_record(refname, lineno,
							   dtype, dtype->typoid,
							   add2namespace);
				result = (PLiSQL_variable *) rec;
				break;
			}
		case PLISQL_TTYPE_PSEUDO:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("variable \"%s\" has pseudo-type %s",
							refname, format_type_be(dtype->typoid))));
			result = NULL;		/* keep compiler quiet */
			break;
		default:
			elog(ERROR, "unrecognized ttype: %d", dtype->ttype);
			result = NULL;		/* keep compiler quiet */
			break;
	}

	return result;
}

/*
 * Build empty named record variable, and optionally add it to namespace
 */
PLiSQL_rec *
plisql_build_record(const char *refname, int lineno,
					PLiSQL_type * dtype, Oid rectypeid,
					bool add2namespace)
{
	PLiSQL_rec *rec;

	rec = palloc0_object(PLiSQL_rec);
	rec->dtype = PLISQL_DTYPE_REC;
	rec->refname = pstrdup(refname);
	rec->lineno = lineno;
	/* other fields are left as 0, might be changed by caller */
	rec->datatype = dtype;
	rec->rectypeid = rectypeid;
	rec->firstfield = -1;
	rec->erh = NULL;
	rec->lobs = NULL;
	plisql_adddatum((PLiSQL_datum *) rec);
	if (add2namespace)
		plisql_ns_additem(PLISQL_NSTYPE_REC, rec->dno, rec->refname);

	rec->pkgoid = plisql_current_package();

	/*
	 * there, if we compile package, and build a rec like table%rowtype
	 * but other function or package first reference it first filed and then
	 * lookup it in package, but its doesn't find, because compile package
	 * doesn't references it, should we add datum during execution?
	 * this is not good, so we add all recfiled in compile.
	 * maybe it can expand out of package
	 */
	if (OidIsValid(rec->pkgoid))
		plisql_expand_rec_field(rec);

	return rec;
}

/*
 * Build a row-variable data structure given the component variables.
 * Include a rowtupdesc, since we will need to materialize the row result.
 */
PLiSQL_row *
build_row_from_vars(PLiSQL_variable * *vars, int numvars)
{
	PLiSQL_row *row;
	int	i;

	row = palloc0_object(PLiSQL_row);
	row->dtype = PLISQL_DTYPE_ROW;
	row->refname = "(unnamed row)";
	row->lineno = -1;
	row->rowtupdesc = CreateTemplateTupleDesc(numvars);
	row->nfields = numvars;
	row->fieldnames = palloc_array(char *, numvars);
	row->varnos = palloc_array(int, numvars);

	for (i = 0; i < numvars; i++)
	{
		PLiSQL_variable *var = vars[i];
		Oid			typoid;
		int32		typmod;
		Oid			typcoll;

		/* Member vars of a row should never be const */
		Assert(!var->isconst);

		switch (var->dtype)
		{
			case PLISQL_DTYPE_VAR:
			case PLISQL_DTYPE_PROMISE:
				typoid = ((PLiSQL_var *) var)->datatype->typoid;
				typmod = ((PLiSQL_var *) var)->datatype->atttypmod;
				typcoll = ((PLiSQL_var *) var)->datatype->collation;
				break;

			case PLISQL_DTYPE_REC:
				/* shouldn't need to revalidate rectypeid already... */
				typoid = ((PLiSQL_rec *) var)->rectypeid;
				typmod = -1;	/* don't know typmod, if it's used at all */
				typcoll = InvalidOid;	/* composite types have no collation */
				break;

			case PLISQL_DTYPE_EXCEPTION:
				/* Exception variables have no PostgreSQL type */
				typoid = VOIDOID;
				typmod = -1;
				typcoll = InvalidOid;
				break;

			default:
				elog(ERROR, "unrecognized dtype: %d", var->dtype);
				typoid = InvalidOid;	/* keep compiler quiet */
				typmod = 0;
				typcoll = InvalidOid;
				break;
		}

		row->fieldnames[i] = var->refname;
		row->varnos[i] = var->dno;

		TupleDescInitEntry(row->rowtupdesc, i + 1,
						   var->refname,
						   typoid, typmod,
						   0);
		TupleDescInitEntryCollation(row->rowtupdesc, i + 1, typcoll);
	}

	TupleDescFinalize(row->rowtupdesc);

	return row;
}

/*
 * Build a RECFIELD datum for the named field of the specified record variable
 *
 * If there's already such a datum, just return it; we don't need duplicate one
 */
PLiSQL_recfield *
plisql_build_recfield(PLiSQL_rec * rec, const char *fldname)
{
	PLiSQL_recfield *recfield;
	int			i;

	/* search for an existing datum referencing this field */
	i = rec->firstfield;
	while (i >= 0)
	{
		PLiSQL_recfield *fld = (PLiSQL_recfield *) plisql_Datums[i];

		Assert(fld->dtype == PLISQL_DTYPE_RECFIELD &&
			   fld->recparentno == rec->dno);
		if (strcmp(fld->fieldname, fldname) == 0)
			return fld;
		i = fld->nextfield;
	}

	/* nope, so make a new one */
	recfield = palloc0_object(PLiSQL_recfield);
	recfield->dtype = PLISQL_DTYPE_RECFIELD;
	recfield->fieldname = pstrdup(fldname);
	recfield->recparentno = rec->dno;
	recfield->rectupledescid = INVALID_TUPLEDESC_IDENTIFIER;
	recfield->pkgoid = rec->pkgoid;

	plisql_adddatum((PLiSQL_datum *) recfield);

	/* now we can link it into the parent's chain */
	recfield->nextfield = rec->firstfield;
	rec->firstfield = recfield->dno;

	return recfield;
}

/*
 * plisql_build_datatype
 *		Build PLiSQL_type struct with given type OID, typmod, collation,
 *		and type's parsed name.
 *
 * If collation is not InvalidOid then it overrides the type's default
 * collation.  But collation is ignored if the datatype is non-collatable.
 *
 * origtypname is the parsed form of what the user wrote as the type name.
 * It can be NULL if the type could not be a composite type, or if it was
 * identified by OID to begin with (e.g., it's a function argument type).
 */
PLiSQL_type *
plisql_build_datatype(Oid typeOid, int32 typmod,
			   Oid collation, TypeName *origtypname)
{
	HeapTuple	typeTup;
	PLiSQL_type *typ;

	typeTup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typeOid));
	if (!HeapTupleIsValid(typeTup))
		elog(ERROR, "cache lookup failed for type %u", typeOid);

	typ = build_datatype(typeTup, typmod, collation, origtypname);

	ReleaseSysCache(typeTup);

	return typ;
}

/*
 * plisql_build_tbl_datatype
 *		Build the PLiSQL_type of a variable declared with a collection type
 *		("TYPE ... IS TABLE OF / VARRAY"): its backing array type, tagged
 *		with the collection declaration.
 *
 * A collection of a "TYPE ... IS RECORD" element is backed by record[],
 * which on its own is a pseudo-type -- a bare record[] has no element row
 * shape.  The collection supplies that shape (each element tuple carries
 * the record's blessed typmod), so here, and only here, record[] is an
 * ordinary array-typed scalar like any other collection.
 */
PLiSQL_type *
plisql_build_tbl_datatype(PLiSQL_tbl_type * tbltype)
{
	PLiSQL_type *typ;

	typ = plisql_build_datatype(tbltype->arraytypoid, tbltype->arraytypmod,
								tbltype->elemcollation, NULL);
	typ->tbltype = tbltype;
	if (typ->typoid == RECORDARRAYOID)
		typ->ttype = PLISQL_TTYPE_SCALAR;

	return typ;
}

/*
 * plisql_build_bulk_attribute
 *		Get the variable of the current function behind SQL%BULK_ROWCOUNT or
 *		SQL%BULK_EXCEPTIONS
 *
 * They are associative arrays that FORALL fills: "TABLE OF NUMBER(int8)
 * INDEX BY PLS_INTEGER", and the same of a record with ERROR_INDEX and
 * ERROR_CODE.  So their elements and methods need no code of their own.
 */
PLiSQL_var *
plisql_build_bulk_attribute(PLiSQL_cursor_attribute_kind kind)
{
	bool		is_rowcount = (kind == PLISQL_CURSOR_BULK_ROWCOUNT);
	PLiSQL_var **attr = is_rowcount ? &plisql_curr_compile->bulk_rowcount :
		&plisql_curr_compile->bulk_exceptions;
	PLiSQL_tbl_type *tbl;
	PLiSQL_var *var;

	if (*attr != NULL)
		return *attr;

	tbl = palloc0_object(PLiSQL_tbl_type);
	tbl->row.dtype = PLISQL_DTYPE_ROW;
	tbl->row.refname = is_rowcount ? "sql%bulk_rowcount" : "sql%bulk_exceptions";
	tbl->tbl_kind = PLISQL_TBL_ASSOC_INT;
	tbl->varray_limit = -1;
	tbl->keytypoid = INT4OID;
	tbl->keytypmod = -1;
	if (is_rowcount)
	{
		tbl->elemtypoid = INT8OID;
		tbl->elemtypmod = -1;
		tbl->arraytypoid = INT8ARRAYOID;
	}
	else
	{
		TupleDesc	desc = CreateTemplateTupleDesc(2);

		TupleDescInitEntry(desc, 1, "error_index", INT4OID, -1, 0);
		TupleDescInitEntry(desc, 2, "error_code", INT4OID, -1, 0);
		TupleDescFinalize(desc);
		desc = BlessTupleDesc(desc);
		tbl->elemtypoid = RECORDOID;
		tbl->elemtypmod = desc->tdtypmod;
		tbl->arraytypoid = RECORDARRAYOID;
	}
	tbl->arraytypmod = tbl->elemtypmod;
	plisql_adddatum((PLiSQL_datum *) tbl);

	var = (PLiSQL_var *) plisql_build_variable(tbl->row.refname, 0,
											   plisql_build_tbl_datatype(tbl),
											   false);
	var->isconst = true;
	*attr = var;

	return var;
}

/*
 * plisql_build_error_function
 *		Get the variable of the current function behind SQLCODE or SQLERRM
 *		where no exception handler of the function declares it
 */
PLiSQL_var *
plisql_build_error_function(PLiSQL_cursor_attribute_kind kind)
{
	bool		is_sqlcode = (kind == PLISQL_SQLCODE);
	PLiSQL_var **result = is_sqlcode ? &plisql_curr_compile->sqlcode :
		&plisql_curr_compile->sqlerrm;
	PLiSQL_type *type;
	PLiSQL_var *var;

	if (*result != NULL)
		return *result;

	if (is_sqlcode)
		type = plisql_build_datatype(INT4OID, -1, InvalidOid, NULL);
	else
		type = plisql_build_datatype(TEXTOID, -1,
									 plisql_curr_compile->fn_input_collation,
									 NULL);

	var = (PLiSQL_var *) plisql_build_variable(is_sqlcode ? "sqlcode" : "sqlerrm",
											   0, type, false);
	var->isconst = true;
	var->cursor_attribute = kind;
	/* each activation of a routine has its own */
	var->pkgoid = InvalidOid;
	*result = var;

	return var;
}

/*
 * plisql_is_pkg_collection_type
 *		May a routine's argument or result type, stored in pg_proc as the
 *		pseudo-type record[], be a package collection type?
 *
 * pg_proc records a package type, or a %TYPE reference, by the OID it
 * resolves to, and keeps the name it was written with alongside
 * (protypenames / rettypename).  A package "TYPE ... IS TABLE OF <TYPE ...
 * IS RECORD>" resolves to record[], which on its own a PL/iSQL routine can
 * neither accept nor return -- and it is the only thing a stored name can
 * resolve to record[] from, since no variable can be declared with a bare
 * record[].  So record[] with a stored name passes the signature checks;
 * compiling the routine resolves the name and confirms it (see
 * do_compile()).  Not looking the package up here keeps the validator from
 * loading it, which matters while pg_restore is still creating objects.
 */
bool
plisql_is_pkg_collection_type(Oid typeoid, const char *typname)
{
	return typeoid == RECORDARRAYOID && typname != NULL && typname[0] != '\0';
}

/*
 * plisql_proc_returns_pkg_collection
 *		plisql_is_pkg_collection_type() for a pg_proc entry's result type.
 */
bool
plisql_proc_returns_pkg_collection(HeapTuple procTup)
{
	Form_pg_proc proc = (Form_pg_proc) GETSTRUCT(procTup);
	char	   *rettypename;

	get_func_typename_info(procTup, NULL, &rettypename);
	return plisql_is_pkg_collection_type(proc->prorettype, rettypename);
}

/*
 * Utility subroutine to make a PLiSQL_type struct given a pg_type entry
 * and additional details (see comments for plisql_build_datatype).
 */
static PLiSQL_type *
build_datatype(HeapTuple typeTup, int32 typmod,
			   Oid collation, TypeName *origtypname)
{
	Form_pg_type typeStruct = (Form_pg_type) GETSTRUCT(typeTup);
	PLiSQL_type *typ;

	if (!typeStruct->typisdefined)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("type \"%s\" is only a shell",
						NameStr(typeStruct->typname))));

	typ = palloc_object(PLiSQL_type);
	typ->tbltype = NULL;		/* set below for a schema-level collection
								 * type, or by callers that need it (a
								 * declared TABLE OF/VARRAY variable);
								 * palloc_object() does not zero memory, so
								 * every other field below must likewise be
								 * assigned explicitly */
	typ->cursor_rowtype = NULL; /* the same for "TYPE ... IS REF CURSOR" */
	typ->rectype = NULL;		/* and for "TYPE ... IS RECORD" */
	typ->is_subtype = false;	/* see pl_subtype.c for these */
	typ->unsized_name = NULL;
	typ->has_range = false;
	typ->range_low = 0;
	typ->range_high = 0;

	typ->typname = pstrdup(NameStr(typeStruct->typname));
	typ->typoid = typeStruct->oid;
	switch (typeStruct->typtype)
	{
		case TYPTYPE_BASE:
		case TYPTYPE_ENUM:
		case TYPTYPE_RANGE:
		case TYPTYPE_MULTIRANGE:
			typ->ttype = PLISQL_TTYPE_SCALAR;
			break;
		case TYPTYPE_COMPOSITE:
			typ->ttype = PLISQL_TTYPE_REC;
			break;
		case TYPTYPE_DOMAIN:
			if (type_is_rowtype(typeStruct->typbasetype))
				typ->ttype = PLISQL_TTYPE_REC;
			else
				typ->ttype = PLISQL_TTYPE_SCALAR;
			break;
		case TYPTYPE_PSEUDO:
			if (typ->typoid == RECORDOID)
				typ->ttype = PLISQL_TTYPE_REC;
			else
				typ->ttype = PLISQL_TTYPE_PSEUDO;
			break;
		default:
			elog(ERROR, "unrecognized typtype: %d",
				 (int) typeStruct->typtype);
			break;
	}
	typ->typlen = typeStruct->typlen;
	typ->typbyval = typeStruct->typbyval;
	typ->typtype = typeStruct->typtype;
	typ->collation = typeStruct->typcollation;
	if (OidIsValid(collation) && OidIsValid(typ->collation))
		typ->collation = collation;
	/* Detect if type is true array, or domain thereof */
	/* NB: this is only used to decide whether to apply expand_array */
	if (typeStruct->typtype == TYPTYPE_BASE)
	{
		/*
		 * This test should include what get_element_type() checks.  We also
		 * disallow non-toastable array types (i.e. oidvector and int2vector).
		 */
		typ->typisarray = (IsTrueArrayType(typeStruct) &&
						   typeStruct->typstorage != TYPSTORAGE_PLAIN);
	}
	else if (typeStruct->typtype == TYPTYPE_DOMAIN)
	{
		/* we can short-circuit looking up base types if it's not varlena */
		typ->typisarray = (typeStruct->typlen == -1 &&
						   typeStruct->typstorage != TYPSTORAGE_PLAIN &&
						   OidIsValid(get_base_element_type(typeStruct->typbasetype)));
	}
	else
		typ->typisarray = false;
	typ->atttypmod = typmod;

	/*
	 * If it's a named composite type (or domain over one), find the typcache
	 * entry and record the current tupdesc ID, so we can detect changes
	 * (including drops).  We don't currently support on-the-fly replacement
	 * of non-composite types, else we might want to do this for them too.
	 */
	if (typ->ttype == PLISQL_TTYPE_REC && typ->typoid != RECORDOID)
	{
		TypeCacheEntry *typentry;

		typentry = lookup_type_cache(typ->typoid,
						 TYPECACHE_TUPDESC |
						 TYPECACHE_DOMAIN_BASE_INFO);
		if (typentry->typtype == TYPTYPE_DOMAIN)
			typentry = lookup_type_cache(typentry->domainBaseType,
							 TYPECACHE_TUPDESC);
		if (typentry->tupDesc == NULL)
			ereport(ERROR,
					(errcode(ERRCODE_WRONG_OBJECT_TYPE),
					 errmsg("type %s is not composite",
							format_type_be(typ->typoid))));

		typ->origtypname = copyObject(origtypname);
		typ->tcache = typentry;
		typ->tupdesc_id = typentry->tupDesc_identifier;
	}
	else
	{
		typ->origtypname = NULL;
		typ->tcache = NULL;
		typ->tupdesc_id = 0;
	}

	/*
	 * If it's a %TYPE or %ROWTYPE type, save the original type name in
	 * pctrowtypname.
	 */
	typ->notnull = false;
	if (typeStruct->typcollkind != TYPCOLL_NONE)
	{
		typ->tbltype = plisql_schema_collection_type(typ->typoid);
		NoteCollectionTypeUse(typ->typoid);
	}
	else if (typeStruct->typisobject)
		NoteObjectTypeUse(typeStruct->typrelid);
	if (origtypname != NULL &&
		(origtypname->pct_type || origtypname->row_type))
		typ->pctrowtypname = copyObject(origtypname);
	else
		typ->pctrowtypname = NULL;

	return typ;
}

/*
 * plisql_build_cursor_datatype
 *		Build the PLiSQL_type of a variable declared with a type that is a
 *		"TYPE ... IS REF CURSOR" declaration
 */
PLiSQL_type *
plisql_build_cursor_datatype(PLiSQL_cursor_type * curtype)
{
	PLiSQL_type *typ;

	typ = plisql_build_datatype(REFCURSOROID, -1, InvalidOid, NULL);
	typ->cursor_rowtype = curtype->rowtype;
	return typ;
}

/*
 * Build an array type for the element type specified as argument.
 */
PLiSQL_type *
plisql_build_datatype_arrayof(PLiSQL_type * dtype)
{
	Oid			array_typeid;

	/*
	 * If it's already an array type, use it as-is: 
	 * Postgres doesn't do nested arrays.
	 */
	if (dtype->typisarray)
		return dtype;

	array_typeid = get_array_type(dtype->typoid);
	if (!OidIsValid(array_typeid))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("could not find array type for data type %s",
						format_type_be(dtype->typoid))));

	/* Note we inherit typmod and collation, if any, from the element type */
	return plisql_build_datatype(array_typeid, dtype->atttypmod,
								 dtype->collation, NULL);
}

/*
 *	plisql_recognize_err_condition
 *		Check condition name and translate it to SQLSTATE.
 *
 * Note: there are some cases where the same condition name has multiple
 * entries in the table.  We arbitrarily return the first match.
 */
int
plisql_recognize_err_condition(const char *condname, bool allow_sqlstate)
{
	int	i;

	if (allow_sqlstate)
	{
		if (strlen(condname) == 5 &&
			strspn(condname, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 5)
			return MAKE_SQLSTATE(condname[0],
						 condname[1],
						 condname[2],
						 condname[3],
						 condname[4]);
	}

	for (i = 0; exception_label_map[i].label != NULL; i++)
	{
		if (strcmp(condname, exception_label_map[i].label) == 0)
			return exception_label_map[i].sqlerrstate;
	}

	i = plisql_predefined_exception_errnum(condname);
	if (i != 0)
		return plisql_errnum_to_sqlstate(i);

	ereport(ERROR,
			(errcode(ERRCODE_UNDEFINED_OBJECT),
			 errmsg("unrecognized exception condition \"%s\"",
					condname)));
	return 0;					/* keep compiler quiet */
}

/*
 * plisql_parse_err_condition
 *		Generate PLiSQL_condition entry(s) for an exception condition name
 *
 * This has to be able to return a list because there are some duplicated
 * names in the table of error code names.
 */
PLiSQL_condition *
plisql_parse_err_condition(char *condname)
{
	int		i;
	PLiSQL_condition *new;
	PLiSQL_condition *prev;

	/* First check for user-defined exceptions */
	PLiSQL_exception_var *exc = plisql_lookup_exception(condname);
	if (exc != NULL)
		return plisql_exception_conditions(exc, condname);

	/* Check for OTHERS */
	if (strcmp(condname, "others") == 0)
	{
		new = palloc0_object(PLiSQL_condition);
		new->sqlerrstate = PLISQL_OTHERS;
		new->condname = condname;
		new->next = NULL;
		return new;
	}

	prev = NULL;
	for (i = 0; exception_label_map[i].label != NULL; i++)
	{
		if (strcmp(condname, exception_label_map[i].label) == 0)
		{
			new = palloc0_object(PLiSQL_condition);
			new->sqlerrstate = exception_label_map[i].sqlerrstate;
			new->condname = condname;
			new->next = prev;
			prev = new;
		}
	}

	if (!prev)
	{
		int			errnum = plisql_predefined_exception_errnum(condname);

		prev = plisql_errnum_conditions(errnum, condname);
		if (!prev && errnum != 0)
		{
			/* a number without a PostgreSQL counterpart */
			prev = palloc0_object(PLiSQL_condition);
			prev->sqlerrstate = plisql_errnum_to_sqlstate(errnum);
			prev->errnum = errnum;
			prev->condname = condname;
		}
	}

	if (!prev)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("unrecognized exception condition \"%s\"",
						condname)));

	return prev;
}

/* ----------
 * plisql_start_datums			Initialize datum list at compiler startup.
 * ----------
 */
void
plisql_start_datums(void)
{
	datums_alloc = 128;
	plisql_nDatums = 0;
	/* This is short-lived, so needn't allocate in function's cxt */
	plisql_Datums = MemoryContextAlloc(plisql_compile_tmp_cxt,
						sizeof(PLiSQL_datum *) * datums_alloc);
	/* datums_last tracks what's been seen by plisql_add_initdatums() */
	datums_last = 0;
}

/* ----------
 * plisql_adddatum			Add a variable, record or row
 *					to the compiler's datum list.
 * ----------
 */
void
plisql_adddatum(PLiSQL_datum * newdatum)
{
	if (plisql_nDatums == datums_alloc)
	{
		datums_alloc *= 2;
		plisql_Datums = repalloc(plisql_Datums, sizeof(PLiSQL_datum *) * datums_alloc);
	}

	newdatum->dno = plisql_nDatums;
	plisql_Datums[plisql_nDatums++] = newdatum;
}

/* ----------
 * plisql_finish_datums	Copy completed datum info into function struct.
 * ----------
 */
void
plisql_finish_datums(PLiSQL_function * function)
{
	Size		copiable_size = 0;
	int			i;
	bool		datums_updated = false;

	/*
	 * maybe compile a package body which function->ndatums is not null
	 *
	 * Package-body compilation seeds plisql_Datums from function->datums
	 * (see package_body_init()); every other function->item != NULL target
	 * starts with zero datums. So when the count is unchanged here, it's
	 * already the same array we'd be copying back -- skip re-copying it.
	 */
	if (function->item != NULL)
	{
		Assert(function->ndatums <= plisql_nDatums);

		if (function->ndatums != plisql_nDatums)
		{
			if (function->ndatums != 0)
				function->datums = repalloc(function->datums,
									sizeof(PLiSQL_datum *) * plisql_nDatums);
			else
				function->datums = palloc_array(PLiSQL_datum *, plisql_nDatums);
			function->ndatums = plisql_nDatums;
			datums_updated = true;
		}
	}
	else
	{
		function->ndatums = plisql_nDatums;
		function->datums = palloc_array(PLiSQL_datum *, plisql_nDatums);
		datums_updated = true;
	}

	/* Copy datums from global array if they were updated */
	if (datums_updated)
	{
		for (i = 0; i < plisql_nDatums; i++)
			function->datums[i] = plisql_Datums[i];
	}

	/*
	 * A subprogram has only the datums that exist so far.  Its parent will
	 * add more, and may link new RECFIELDs into the records that both use, so
	 * give the subprogram its own copy of the head of that list.  (For a
	 * record that is part of a package's state only that list is ever used,
	 * see get_package_datum_bydno().)
	 */
	if (cur_compile_func_level > 0)
	{
		for (i = 0; i < function->ndatums; i++)
		{
			PLiSQL_datum *datum = function->datums[i];

			if (datum->dtype == PLISQL_DTYPE_REC)
			{
				PLiSQL_rec *rec = palloc_object(PLiSQL_rec);

				memcpy(rec, datum, sizeof(PLiSQL_rec));
				function->datums[i] = (PLiSQL_datum *) rec;
			}
		}
	}

	/*
	 * Always recalculate copiable_size to account for new datums being added.
	 * Those of the enclosing scopes are shared rather than copied.
	 */
	for (i = function->outer_ndatums; i < function->ndatums; i++)
	{
		/* This must agree with copy_plisql_datums on what is copiable */
		switch (function->datums[i]->dtype)
		{
			case PLISQL_DTYPE_VAR:
			case PLISQL_DTYPE_PROMISE:
				copiable_size += MAXALIGN(sizeof(PLiSQL_var));
				break;
			case PLISQL_DTYPE_REC:
				copiable_size += MAXALIGN(sizeof(PLiSQL_rec));
				break;
			default:
				break;
		}
	}
	function->copiable_size = copiable_size;
}


/*
 * plisql_datum_belongs_to_subproc
 *		Check if a datum index falls within any subproc's datum range.
 *
 * Subproc datums (parameters and local variables) should not be initialized
 * by the parent block, as they have their own initialization logic.
 * Each subproc's datum range is [lastassignvardno, lastoutvardno).
 */
static bool
plisql_datum_belongs_to_subproc(int datum_idx)
{
	int		j;

	for (j = 0; j < plisql_nsubprocFuncs; j++)
	{
		PLiSQL_subproc_function *subproc = plisql_subprocFuncs[j];

		/*
		 * Skip subprocs that don't have a function body yet (forward declarations).
		 * Also skip if lastoutvardno is 0 (not yet set).
		 */
		if (subproc->function == NULL || subproc->lastoutvardno == 0)
			continue;

		/*
		 * Skip those of the enclosing scopes.  When a polymorphic subprogram
		 * is compiled for a call, the numbers of its datums can be the same as
		 * those of a subprogram that follows it.
		 */
		if (!plisql_is_package_body(plisql_curr_compile) &&
			subproc->function->outer != plisql_curr_compile)
			continue;

		/*
		 * Check if datum_idx falls within [lastassignvardno, lastoutvardno).
		 * lastassignvardno is set before building subproc args.
		 * lastoutvardno is set after the subproc body is fully compiled.
		 */
		if (datum_idx >= subproc->lastassignvardno &&
			datum_idx < subproc->lastoutvardno)
			return true;
	}

	return false;
}

/*
 * Is this a variable that only describes a field of a record type or a
 * parameter of a cursor?
 */
static bool
datum_has_no_init(int dno)
{
	PLiSQL_datum *datum = plisql_Datums[dno];

	return (datum->dtype == PLISQL_DTYPE_VAR ||
			datum->dtype == PLISQL_DTYPE_REC) &&
		((PLiSQL_variable *) datum)->no_init;
}

/* ----------
 * plisql_add_initdatums		Make an array of the datum numbers of
 *					all the initializable datums created since the last call
 *					to this function.
 *
 * If varnos is NULL, we just forget any datum entries created since the
 * last call.
 *
 * This is used around a DECLARE section to create a list of the datums
 * that have to be initialized at block entry.  Note that datums can also
 * be created elsewhere than DECLARE, eg by a FOR-loop, but it is then
 * the responsibility of special-purpose code to initialize them.
 * ----------
 */
int
plisql_add_initdatums(int **varnos)
{
	int			i;
	int			n = 0;

	/*
	 * The set of dtypes recognized here must match what exec_stmt_block()
	 * cares about (re)initializing at block entry.
	 */
	for (i = datums_last; i < plisql_nDatums; i++)
	{
		/*
		 * Skip datums that belong to subprocs. These datums (parameters and
		 * local variables of nested functions/procedures) should not be
		 * initialized by the parent block. They have their own initialization
		 * logic within the subproc's execution context.
		 *
		 * This prevents crashes when a subproc's local variable has a default
		 * expression that references the subproc's parameters, which don't
		 * exist in the parent's execution context.
		 */
		if (plisql_datum_belongs_to_subproc(i) || datum_has_no_init(i))
			continue;

		switch (plisql_Datums[i]->dtype)
		{
			case PLISQL_DTYPE_VAR:
			case PLISQL_DTYPE_REC:
				n++;
				break;

			default:
				break;
		}
	}

	if (varnos != NULL)
	{
		if (n > 0)
		{
			*varnos = palloc_array(int, n);

			n = 0;
			for (i = datums_last; i < plisql_nDatums; i++)
			{
				/* Skip the same ones as above */
				if (plisql_datum_belongs_to_subproc(i) || datum_has_no_init(i))
					continue;

				switch (plisql_Datums[i]->dtype)
				{
					case PLISQL_DTYPE_VAR:
					case PLISQL_DTYPE_REC:
						(*varnos)[n++] = plisql_Datums[i]->dno;
						break;

					default:
						break;
				}
			}
		}
		else
			*varnos = NULL;
	}

	datums_last = plisql_nDatums;
	return n;
}


/*
 * Compute the hashkey for a given function invocation
 *
 * The hashkey is returned into the caller-provided storage at *hashkey.
 */
static void
compute_function_hashkey(FunctionCallInfo fcinfo,
			 Form_pg_proc procStruct,
			 PLiSQL_func_hashkey *hashkey,
			 bool forValidator, 
			 HeapTuple procTup) 
{
	/* Make sure any unused bytes of the struct are zero */
	MemSet(hashkey, 0, sizeof(PLiSQL_func_hashkey));

	/* get function OID */
	hashkey->funcOid = fcinfo->flinfo->fn_oid;

	/* get call context */
	hashkey->isTrigger = CALLED_AS_TRIGGER(fcinfo);
	hashkey->isEventTrigger = CALLED_AS_EVENT_TRIGGER(fcinfo);

	/*
	 * If DML trigger, include trigger's OID in the hash, so that each trigger
	 * usage gets a different hash entry, allowing for e.g. different relation
	 * rowtypes or transition table names.  In validation mode we do not know
	 * what relation or transition table names are intended to be used, so we
	 * leave trigOid zero; the hash entry built in this case will never be
	 * used for any actual calls.
	 *
	 * Currently We don't need to distinguish different event trigger usages
	 * in the same way, since the special parameter variables don't vary in
	 * type in that case.
	 */
	if (hashkey->isTrigger && !forValidator)
	{
		TriggerData *trigdata = (TriggerData *) fcinfo->context;

		hashkey->trigOid = trigdata->tg_trigger->tgoid;
	}

	/* get input collation, if known */
	hashkey->inputCollation = fcinfo->fncollation;

	if (!OidIsValid(plisql_get_routine_schema(procTup)))
		hashkey->callerSchema = GetRoutineSchema();

	if (procStruct->pronargs > 0)
	{
		/* get the argument types */
		Datum		protypenames;
		bool		isNull;
		Datum	   *elems;
		int	nelems;
		char **argtypenames = NULL;
		int i;

		protypenames = SysCacheGetAttr(PROCOID, procTup,
							Anum_pg_proc_protypenames,
							&isNull);
		if (!isNull)
		{
			deconstruct_array(DatumGetArrayTypeP(protypenames),
							  TEXTOID, -1, false, 'i',
							  &elems, NULL, &nelems);
			argtypenames = (char **) palloc(sizeof(char *) * nelems);
			for (i = 0; i < nelems; i++)
				argtypenames[i] = TextDatumGetCString(elems[i]);
		}
		if (argtypenames != NULL)
		{
			for (i = 0; i < procStruct->pronargs; i++)
			{
				hashkey->argtypes[i] = procStruct->proargtypes.values[i];
				if (strcmp(argtypenames[i], "") != 0)
				{
					TypeName   *tname;
					PkgType    *pkgtype;

					tname = (TypeName *) stringToNode(argtypenames[i]);

					pkgtype = LookupPkgTypeByTypename(tname, false);
					if (pkgtype == NULL)
					{
						Type		typtup;

						typtup = LookupOraTypeName(NULL, tname, NULL, true);
						if (typtup)
						{
							if (!((Form_pg_type) GETSTRUCT(typtup))->typisdefined)
							{
								pfree(tname);
								elog(ERROR, "package, relation or view does not exist");
							}
							hashkey->argtypes[i] = typeTypeId(typtup);
							ReleaseSysCache(typtup);
						}
					}
					else
					{
						hashkey->argtypes[i] = pkgtype->basetypid;
						pfree(pkgtype);
					}

					pfree(tname);
				}
			}
		}
		else
			memcpy(hashkey->argtypes, procStruct->proargtypes.values,
				   procStruct->pronargs * sizeof(Oid));

		/* resolve any polymorphic argument types */
		plisql_resolve_polymorphic_argtypes(procStruct->pronargs,
							 hashkey->argtypes,
							 NULL,
							 fcinfo->flinfo->fn_expr,
							 forValidator,
							 NameStr(procStruct->proname));
	}
}

/*
 * This is the same as the standard resolve_polymorphic_argtypes() function,
 * except that:
 * 1. We go ahead and report the error if we can't resolve the types.
 * 2. We treat RECORD-type input arguments (not output arguments) as if
 *    they were polymorphic, replacing their types with the actual input
 *    types if we can determine those.  This allows us to create a separate
 *    function cache entry for each named composite type passed to such an
 *    argument.
 * 3. In validation mode, we have no inputs to look at, so assume that
 *    polymorphic arguments are integer, integer-array or integer-range.
 */
void
plisql_resolve_polymorphic_argtypes(int numargs,
					 Oid *argtypes, char *argmodes,
					 Node *call_expr, bool forValidator,
					 const char *proname)
{
	int		i;

	if (!forValidator)
	{
		int		inargno;

		/* normal case, pass to standard routine */
		if (!resolve_polymorphic_argtypes(numargs, argtypes, argmodes,
						  call_expr))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("could not determine actual argument "
							"type for polymorphic function \"%s\"",
							proname)));
		/* also, treat RECORD inputs (but not outputs) as polymorphic */
		inargno = 0;
		for (i = 0; i < numargs; i++)
		{
			char		argmode = argmodes ? argmodes[i] : PROARGMODE_IN;

			if (argmode == PROARGMODE_OUT || argmode == PROARGMODE_TABLE)
				continue;
			if (argtypes[i] == RECORDOID || argtypes[i] == RECORDARRAYOID)
			{
				Oid	resolvedtype = get_call_expr_argtype(call_expr,
										 inargno);

				if (OidIsValid(resolvedtype))
					argtypes[i] = resolvedtype;
			}
			inargno++;
		}
	}
	else
	{
		/* special validation case (no need to do anything for RECORD) */
		for (i = 0; i < numargs; i++)
		{
			switch (argtypes[i])
			{
				case ANYELEMENTOID:
				case ANYNONARRAYOID:
				case ANYENUMOID:	/* dubious */
				case ANYCOMPATIBLEOID:
				case ANYCOMPATIBLENONARRAYOID:
					argtypes[i] = INT4OID;
					break;
				case ANYARRAYOID:
				case ANYCOMPATIBLEARRAYOID:
					argtypes[i] = INT4ARRAYOID;
					break;
				case ANYRANGEOID:
				case ANYCOMPATIBLERANGEOID:
					argtypes[i] = INT4RANGEOID;
					break;
				case ANYMULTIRANGEOID:
					argtypes[i] = INT4MULTIRANGEOID;
					break;
				default:
					break;
			}
		}
	}
}

/*
 * delete_function - clean up as much as possible of a stale function cache
 *
 * We can't release the PLiSQL_function struct itself, because of the
 * possibility that there are fn_extra pointers to it.  We can release
 * the subsidiary storage, but only if there are no active evaluations
 * in progress.  Otherwise we'll just leak that storage.  Since the
 * case would only occur if a pg_proc update is detected during a nested
 * recursive call on the function, a leak seems acceptable.
 *
 * Note that this can be called more than once if there are multiple fn_extra
 * pointers to the same function cache.  Hence be careful not to do things
 * twice.
 */
void
delete_function(PLiSQL_function * func)
{
	/* remove function from hash table (might be done already) */
	plisql_HashTableDelete(func);

	/* release the function's storage if safe and not done already */
	if (func->use_count == 0)
		plisql_free_function_memory(func, 0, 0);
}

/* exported so we can call it from _PG_init() */
void
plisql_HashTableInit(void)
{
	HASHCTL		ctl;

	/* don't allow double-initialization */
	Assert(plisql_HashTable == NULL);

	ctl.keysize = sizeof(PLiSQL_func_hashkey);
	ctl.entrysize = sizeof(plisql_HashEnt);
	plisql_HashTable = hash_create("PLiSQL function hash",
					FUNCS_PER_USER,
					&ctl,
					HASH_ELEM | HASH_BLOBS);
}

static PLiSQL_function *
plisql_HashTableLookup(PLiSQL_func_hashkey * func_key)
{
	plisql_HashEnt *hentry;

	hentry = (plisql_HashEnt *) hash_search(plisql_HashTable,
						 func_key,
						 HASH_FIND,
						 NULL);
	if (hentry)
		return hentry->function;
	else
		return NULL;
}

static void
plisql_HashTableInsert(PLiSQL_function *function,
			PLiSQL_func_hashkey *func_key)
{
	plisql_HashEnt *hentry;
	bool		found;

	hentry = (plisql_HashEnt *) hash_search(plisql_HashTable,
						 func_key,
						 HASH_ENTER,
						 &found);
	if (found)
		elog(WARNING, "trying to insert a function that already exists");

	hentry->function = function;
	/* prepare back link from function to hashtable key */
	function->fn_hashkey = &hentry->key;
}

static void
plisql_HashTableDelete(PLiSQL_function * function)
{
	plisql_HashEnt *hentry;

	/* do nothing if not in table */
	if (function->fn_hashkey == NULL)
		return;

	hentry = (plisql_HashEnt *) hash_search(plisql_HashTable,
						 function->fn_hashkey,
						 HASH_REMOVE,
						 NULL);
	if (hentry == NULL)
		elog(WARNING, "trying to delete function that does not exist");

	/* remove back link, which no longer points to allocated storage */
	function->fn_hashkey = NULL;
}

/* ----------
 * plisql_compile_inline_internal
 * Only compile the function, but not store the compiled function.
 * ----------
 */
void
plisql_compile_inline_internal(char *proc_source)
{
	yyscan_t	scanner;
	char	   *func_name = "inline_code_block";
	PLiSQL_function *function;
	struct compile_error_callback_arg cbarg;
	ErrorContextCallback plerrcontext;
	int			parse_rc;
	MemoryContext func_cxt;

	/*
	 * Setup the scanner input and error info.
	 */
	scanner = plisql_scanner_init(proc_source);

	plisql_error_funcname = func_name;

	/*
	 * Setup error traceback support for ereport()
	 */
	cbarg.proc_source = proc_source;
	cbarg.yyscanner = scanner;
	plerrcontext.callback = plisql_compile_error_callback;
	plerrcontext.previous = error_context_stack;
	plerrcontext.arg = &cbarg;
	error_context_stack = &plerrcontext;

	scanner = plisql_conditional_compile(proc_source, scanner, NULL,
										 "ANONYMOUS BLOCK", InvalidOid,
										 InvalidOid);
	cbarg.yyscanner = scanner;

	/* Do extra syntax check if check_function_bodies is on */
	plisql_check_syntax = check_function_bodies;

	/* Function struct does not live passed current statement */
	function = palloc0_object(PLiSQL_function);

	plisql_curr_compile = function;

	/*
	 * Store all the rest of the compile-time storage (e.g. parse tree) in its
	 * own memory context, so it can be reclaimed easily.
	 */
	func_cxt = AllocSetContextCreate(CurrentMemoryContext,
									 "PL/iSQL inline code context",
									 ALLOCSET_DEFAULT_SIZES);

	plisql_compile_tmp_cxt = MemoryContextSwitchTo(func_cxt);

	function->fn_signature = pstrdup(func_name);
	function->fn_is_trigger = PLISQL_NOT_TRIGGER;
	function->fn_input_collation = InvalidOid;
	function->fn_cxt = func_cxt;
	function->out_param_varno = -1; /* set up for no OUT param */
	function->resolve_option = plisql_variable_conflict;
	function->print_strict_params = plisql_print_strict_params;

	function->extra_warnings = 0;
	function->extra_errors = 0;

	function->nstatements = 0;
	function->fn_ret_vardno = -1;
	function->fn_no_return = false;
	function->requires_procedure_resowner = false;

	plisql_ns_init();
	plisql_ns_push(func_name, PLISQL_LABEL_BLOCK);
	plisql_DumpExecTree = false;
	plisql_start_datums();
	cur_compile_func_level = 0;
	plisql_start_subproc_func();

	plisql_compile_packageitem = NULL;
	Assert(plisql_curr_global_proper_level == 0);
	plisql_saved_compile[cur_compile_func_level] = function;

	/* Set up like in a function returning VOID */
	function->fn_retset = false;
	function->fn_retistuple = false;
	function->fn_retisdomain = false;
	function->fn_rettype = VOIDOID;
	function->fn_prokind = PROKIND_FUNCTION;

	function->fn_retbyval = true;
	function->fn_rettyplen = sizeof(int32);

	/*
	 * Remember if function is readonly.
	 */
	function->fn_readonly = false;

	/*
	 * Create the variables for the function's parameters.
	 */
	function->fn_nargs = 0;

	/*
	 * If we only parse an anonymous block, set the prokind to 
	 * PROKIND_ANONYMOUS_BLOCK_ONLY_PARSE,
	 */
	function->fn_prokind = PROKIND_ANONYMOUS_BLOCK_ONLY_PARSE;

	/*
	 * Now parse the function's text
	 */
	parse_rc = plisql_yyparse(&function->action, scanner);

	if (parse_rc != 0)
		elog(ERROR, "plisql parser returned %d", parse_rc);


	/*
	 * Complete the function's info
	 */
	plisql_finish_datums(function);
	plisql_finish_subproc_func(function);
	plisql_check_subproc_define(function, scanner);

	/*
	 * finish scanner after plisql_check_subproc_define for nice error message
	 */
	plisql_scanner_finish(scanner);

	/*
	 * Pop the error context stack
	 */
	error_context_stack = plerrcontext.previous;
	plisql_error_funcname = NULL;

	plisql_check_syntax = false;

	MemoryContextSwitchTo(plisql_compile_tmp_cxt);
	plisql_compile_tmp_cxt = NULL;

	delete_function(function);

	return;
}

/*
 * dynamic_build_func_vars
 * Build the variables dynamically.
 * If find a ORAPARAM token, and the function is PROKIND_ANONYMOUS_BLOCK_ONLY_PARSE,
 * Build the variables dynamically.
 * For example, :x and :y are ORAPARAM,  build two variables, $1 and $2.
 *
 * select * from get_parameter_description('
 * begin
 *	 :x := id;
 *	 :y := 1;
 * end;');
 */
void
dynamic_build_func_vars(PLiSQL_function * *function)
{
	char		buf[32];
	Oid			argtypeid = INT4OID;
	PLiSQL_type *argdtype;
	PLiSQL_variable *argvariable;
	int			argitemtype;
	int			fn_nargs = (*function)->fn_nargs;

	/* Create $n name for variable */
	snprintf(buf, sizeof(buf), "$%d", fn_nargs + 1);

	/* Create datatype info */
	argdtype = plisql_build_datatype(argtypeid,
									 -1,
									 (*function)->fn_input_collation,
									 NULL);

	/* Build variable and add to datum list */
	argvariable = plisql_build_variable(buf, 0, argdtype, false);

	(*function)->fn_argvarnos[fn_nargs++] = argvariable->dno;
	(*function)->fn_nargs = fn_nargs;

	argitemtype = PLISQL_NSTYPE_VAR;

	/* Add the $n name into namespace */
	add_parameter_name(argitemtype, argvariable->dno, buf);
}

/*
 * plisql_free_function
 *		Remove a function from the hash table, in all the versions compiled for
 *		different argument types or triggers.
 *
 * This is called when something that the function refers to is changed or
 * dropped.  So it doesn't look up the types of the arguments to find the
 * entries: a type of a package can't be looked up any more when something that
 * the package needs is missing, and it has to be possible to drop the package
 * then.
 */
void
plisql_free_function(Oid funcOid)
{
	HASH_SEQ_STATUS status;
	plisql_HashEnt *hentry;

	hash_seq_init(&status, plisql_HashTable);
	while ((hentry = (plisql_HashEnt *) hash_seq_search(&status)) != NULL)
	{
		/* dynahash allows to delete the entry that was just returned */
		if (hentry->key.funcOid == funcOid)
			delete_function(hentry->function);
	}
}

/*
 * plisql_add_signature_referenced_objects
 * Check the types of the arguments and the result of a function.
 */
static void
plisql_add_signature_referenced_objects(HeapTuple procTup)
{
	char	  **argtypenames = NULL;
	char	   *rettypename = NULL;

	get_func_typename_info(procTup, &argtypenames, &rettypename);
	if (argtypenames != NULL)
	{
		Oid		   *argtypes;
		char	  **argnames;
		char	   *argmodes;
		int			nargs;

		/* the array of names has the OUT parameters, too */
		nargs = get_func_arg_info(procTup, &argtypes, &argnames, &argmodes);
		for (int i = 0; i < nargs; i++)
		{
			if (argtypenames[i][0] != '\0')
				plisql_add_type_referenced_objects(stringToNode(argtypenames[i]));
		}
		pfree(argtypenames);
	}
	if (rettypename != NULL && rettypename[0] != '\0')
	{
		plisql_add_type_referenced_objects(stringToNode(rettypename));
		pfree(rettypename);
	}
}

/*
 * plisql_record_signature_dependencies
 * Record what the types of the arguments and the result of a function refer
 * to, for a function with a body that can't be compiled yet.
 */
void
plisql_record_signature_dependencies(void *arg)
{
	Oid			funcoid = *(Oid *) arg;
	HeapTuple	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcoid));

	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for function %u", funcoid);

	plisql_referenced_objects = NIL;
	plisql_add_signature_referenced_objects(tuple);
	plisql_record_referenced_objects(ProcedureRelationId, funcoid);
	plisql_referenced_objects = NIL;
	ReleaseSysCache(tuple);
}

/*
 * plisql_record_referenced_objects
 * Record that a function, package or package body depends on the objects in
 * plisql_referenced_objects, i.e. the tables and packages it refers to by
 * %TYPE and %ROWTYPE.
 *
 * This is also done if the code is compiled for execution, because it may
 * have been created before the tables, with check_function_bodies off.
 */
void
plisql_record_referenced_objects(Oid classId, Oid objectId)
{
	ObjectAddresses *addrs;
	ObjectAddress myself;
	Relation	depRel;
	ListCell   *x;

	if (plisql_referenced_objects == NIL)
		return;

	/* on a standby or in a read-only transaction, we have to do without */
	if (RecoveryInProgress() || XactReadOnly || IsInParallelMode())
		return;

	addrs = new_object_addresses();
	ObjectAddressSet(myself, classId, objectId);

	depRel = table_open(DependRelationId, RowExclusiveLock);

	foreach(x, plisql_referenced_objects)
	{
		ObjectAddress *obj = (ObjectAddress *) lfirst(x);
		ScanKeyData key[3];
		int			nkeys = 2;
		SysScanDesc scan;
		HeapTuple	tup;
		bool		isduplicate = false;

		/* Check whether we have this dependency already */
		ScanKeyInit(&key[0],
					Anum_pg_depend_refclassid,
					BTEqualStrategyNumber, F_OIDEQ,
					ObjectIdGetDatum(obj->classId));
		ScanKeyInit(&key[1],
					Anum_pg_depend_refobjid,
					BTEqualStrategyNumber, F_OIDEQ,
					ObjectIdGetDatum(obj->objectId));

		/* Any sub-object will do if the whole object is referenced */
		if (obj->objectSubId != 0)
		{
			ScanKeyInit(&key[2],
						Anum_pg_depend_refobjsubid,
						BTEqualStrategyNumber, F_INT4EQ,
						Int32GetDatum(obj->objectSubId));
			nkeys = 3;
		}

		scan = systable_beginscan(depRel, DependReferenceIndexId, true,
								  NULL, nkeys, key);

		while (HeapTupleIsValid(tup = systable_getnext(scan)))
		{
			Form_pg_depend foundDep = (Form_pg_depend) GETSTRUCT(tup);

			if (foundDep->classid == classId && foundDep->objid == objectId)
			{
				isduplicate = true;
				break;
			}
		}

		systable_endscan(scan);

		if (!isduplicate)
			add_exact_object_address(obj, addrs);
	}

	table_close(depRel, RowExclusiveLock);

	record_object_address_dependencies(&myself, addrs, DEPENDENCY_TYPE);

	free_object_addresses(addrs);
}

/*
 * plisql_add_type_referenced_objects
 * Check %TYPE or %ROWTYPE type which may reference a table, view, package.
 */
static void
plisql_add_type_referenced_objects(TypeName *typeName)
{
	PkgType    *pkgtype;

	pkgtype = LookupPkgTypeByTypename(typeName, false);

	if (pkgtype != NULL)
	{
		ObjectAddress *refobj;

		refobj = (ObjectAddress *) palloc(sizeof(ObjectAddress));
		refobj->classId = PackageRelationId;
		refobj->objectId = pkgtype->pkgoid;
		refobj->objectSubId = InvalidAttrNumber;

		plisql_referenced_objects = lappend(plisql_referenced_objects, refobj);

		pfree(pkgtype);
	}
	else if (typeName != NULL && typeName->pct_type)
	{
		/* Handle %TYPE that reference to the type of an existing field */
		RangeVar   *rel = makeRangeVar(NULL, NULL, typeName->location);
		char	   *field = NULL;
		Oid			relid;
		AttrNumber	attnum;
		ObjectAddress *refobj;

		/* deconstruct the name list */
		switch (list_length(typeName->names))
		{
			case 1:
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("improper %%TYPE reference (too few dotted names): %s",
								NameListToString(typeName->names))));
				break;
			case 2:
				rel->relname = strVal(linitial(typeName->names));
				field = strVal(lsecond(typeName->names));
				break;
			case 3:
				rel->schemaname = strVal(linitial(typeName->names));
				rel->relname = strVal(lsecond(typeName->names));
				field = strVal(lthird(typeName->names));
				break;
			case 4:
				rel->catalogname = strVal(linitial(typeName->names));
				rel->schemaname = strVal(lsecond(typeName->names));
				rel->relname = strVal(lthird(typeName->names));
				field = strVal(lfourth(typeName->names));
				break;
			default:
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("improper %%TYPE reference (too many dotted names): %s",
								NameListToString(typeName->names))));
				break;
		}

		/*
		 * Look up the field.
		 *
		 * As no lock is taken here, this might fail in the presence of
		 * concurrent DDL. But taking a lock would carry a performance penalty
		 * and would also require a permissions check.
		 */
		relid = RangeVarGetRelidExtended(rel, NoLock, RVR_FOLLOW_SYNONYM,
										 NULL, NULL);
		attnum = get_attnum(relid, field);

		if (attnum == InvalidAttrNumber)
		{
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_COLUMN),
					 errmsg("column \"%s\" of relation \"%s\" does not exist",
							field, rel->relname)));
		}

		refobj = (ObjectAddress *) palloc(sizeof(ObjectAddress));
		refobj->classId = RelationRelationId;
		refobj->objectId = relid;
		refobj->objectSubId = attnum;
		plisql_referenced_objects = lappend(plisql_referenced_objects, (void *) refobj);
	}
	else if (typeName != NULL && typeName->row_type)
	{
		char	   *schema_name = NULL;
		char	   *relname = NULL;
		RangeVar   *rel;
		Oid			relid;

		DeconstructQualifiedName(typeName->names, &schema_name, &relname);
		rel = makeRangeVar(schema_name, relname, typeName->location);

		relid = RangeVarGetRelidExtended(rel, NoLock, RVR_FOLLOW_SYNONYM,
										 NULL, NULL);
		if (OidIsValid(relid))
		{
			ObjectAddress *refobj;

			refobj = (ObjectAddress *) palloc(sizeof(ObjectAddress));
			refobj->classId = RelationRelationId;
			refobj->objectId = relid;
			refobj->objectSubId = InvalidAttrNumber;
			plisql_referenced_objects = lappend(plisql_referenced_objects, (void *) refobj);
		}
	}

	pfree(typeName);
}
