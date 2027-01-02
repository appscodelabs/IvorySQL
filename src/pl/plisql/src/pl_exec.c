/*-------------------------------------------------------------------------
 *
 * pl_exec.c		- Executor for the PL/iSQL
 *			  procedural language
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/pl/plisql/src/pl_exec.c
 *
 * add the file for requirement "SQL PARSER"
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <ctype.h>

#include "access/autonomous.h"
#include "access/detoast.h"
#include "access/heaptoast.h"
#include "access/htup_details.h"
#include "access/transam.h"
#include "access/tupconvert.h"
#include "catalog/pg_package.h"
#include "catalog/pg_namespace.h"
#include "commands/ora_ddl_commit.h"
#include "commands/proclang.h"
#include "catalog/pg_proc.h"
#include "commands/packagecmds.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "executor/execExpr.h"
#include "executor/spi.h"
#include "executor/tstoreReceiver.h"
#include "funcapi.h"
#include "mb/stringinfo_mb.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "nodes/supportnodes.h"
#include "optimizer/optimizer.h"
#include "parser/parse_coerce.h"
#include "parser/parser.h"
#include "parser/parse_ora_raw.h"
#include "parser/parse_type.h"
#include "parser/scansup.h"
#include "plisql.h"
#include "pl_subproc_function.h"
#include "pl_package.h"
#include "pl_exception_type.h"
#include "storage/proc.h"
#include "tcop/cmdtag.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "tcop/utility.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/formatting.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/ora_compatible.h"
#include "utils/ora_nls.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/ora_errnum.h"
#include "utils/typcache.h"
#include "parser/parse_param.h"

/*
 * All plisql function executions within a single transaction share the same
 * executor EState for evaluating "simple" expressions.  Each function call
 * creates its own "eval_econtext" ExprContext within this estate for
 * per-evaluation workspace.  eval_econtext is freed at normal function exit,
 * and the EState is freed at transaction end (in case of error, we assume
 * that the abort mechanisms clean it all up).  Furthermore, any exception
 * block within a function has to have its own eval_econtext separate from
 * the containing function's, so that we can clean up ExprContext callbacks
 * properly at subtransaction exit.  We maintain a stack that tracks the
 * individual econtexts so that we can clean up correctly at subxact exit.
 *
 * This arrangement is a bit tedious to maintain, but it's worth the trouble
 * so that we don't have to re-prepare simple expressions on each trip through
 * a function.  (We assume the case to optimize is many repetitions of a
 * function within a transaction.)
 *
 * However, there's no value in trying to amortize simple expression setup
 * across multiple executions of a DO block (inline code block), since there
 * can never be any.  If we use the shared EState for a DO block, the expr
 * state trees are effectively leaked till end of transaction, and that can
 * add up if the user keeps on submitting DO blocks.  Therefore, each DO block
 * has its own simple-expression EState, which is cleaned up at exit from
 * plisql_inline_handler().  DO blocks still use the simple_econtext_stack,
 * though, so that subxact abort cleanup does the right thing.
 *
 * (However, if a DO block executes COMMIT or ROLLBACK, then exec_stmt_commit
 * or exec_stmt_rollback will unlink it from the DO's simple-expression EState
 * and create a new shared EState that will be used thenceforth.  The original
 * EState will be cleaned up when we get back to plisql_inline_handler.  This
 * is a bit ugly, but it isn't worth doing better, since scenarios like this
 * can't result in indefinite accumulation of state trees.)
 */
typedef struct SimpleEcontextStackEntry
{
	ExprContext *stack_econtext;	/* a stacked econtext */
	SubTransactionId xact_subxid;	/* ID for current subxact */
	struct SimpleEcontextStackEntry *next;	/* next stack entry up */
} SimpleEcontextStackEntry;

static EState *shared_simple_eval_estate = NULL;
static SimpleEcontextStackEntry *simple_econtext_stack = NULL;

/*
 * In addition to the shared simple-eval EState, we have a shared resource
 * owner that holds refcounts on the CachedPlans for any "simple" expressions
 * we have evaluated in the current transaction.  This allows us to avoid
 * continually grabbing and releasing a plan refcount when a simple expression
 * is used over and over.  (DO blocks use their own resowner, in exactly the
 * same way described above for shared_simple_eval_estate.)
 */
static ResourceOwner shared_simple_eval_resowner = NULL;

/*
 * Pointer to the estate currently handling an exception. This is used by
 * DBMS_UTILITY.FORMAT_ERROR_BACKTRACE to access the exception context from
 * within the exception handler, even when nested function calls occur.
 */
static PLiSQL_execstate * exception_handling_estate = NULL;

/*
 * Memory management within a plisql function generally works with three
 * contexts:
 *
 * 1. Function-call-lifespan data, such as variable values, is kept in the
 * "main" context, a/k/a the "SPI Proc" context established by SPI_connect().
 * This is usually the CurrentMemoryContext while running code in this module
 * (which is not good, because careless coding can easily cause
 * function-lifespan memory leaks, but we live with it for now).
 *
 * 2. Some statement-execution routines need statement-lifespan workspace.
 * A suitable context is created on-demand by get_stmt_mcontext(), and must
 * be reset at the end of the requesting routine.  Error recovery will clean
 * it up automatically.  Nested statements requiring statement-lifespan
 * workspace will result in a stack of such contexts, see push_stmt_mcontext().
 *
 * 3. We use the eval_econtext's per-tuple memory context for expression
 * evaluation, and as a general-purpose workspace for short-lived allocations.
 * Such allocations usually aren't explicitly freed, but are left to be
 * cleaned up by a context reset, typically done by exec_eval_cleanup().
 *
 * These macros are for use in making short-lived allocations:
 */
#define get_eval_mcontext(estate) \
	((estate)->eval_econtext->ecxt_per_tuple_memory)
#define eval_mcontext_alloc(estate, sz) \
	MemoryContextAlloc(get_eval_mcontext(estate), sz)
#define eval_mcontext_alloc0(estate, sz) \
	MemoryContextAllocZero(get_eval_mcontext(estate), sz)

/*
 * We use two session-wide hash tables for caching cast information.
 *
 * cast_expr_hash entries (of type plisql_CastExprHashEntry) hold compiled
 * expression trees for casts.  These survive for the life of the session and
 * are shared across all PL/pgSQL functions and DO blocks.  At some point it
 * might be worth invalidating them after pg_cast changes, but for the moment
 * we don't bother.
 *
 * There is a separate hash table shared_cast_hash (with entries of type
 * plisql_CastHashEntry) containing evaluation state trees for these
 * expressions, which are managed in the same way as simple expressions
 * (i.e., we assume cast expressions are always simple).
 *
 * As with simple expressions, DO blocks don't use the shared_cast_hash table
 * but must have their own evaluation state trees.  This isn't ideal, but we
 * don't want to deal with multiple simple_eval_estates within a DO block.
 */
typedef struct					/* lookup key for cast info */
{
	/* NB: we assume this struct contains no padding bytes */
	Oid			srctype;		/* source type for cast */
	Oid			dsttype;		/* destination type for cast */
	int32		srctypmod;		/* source typmod for cast */
	int32		dsttypmod;		/* destination typmod for cast */
}			plisql_CastHashKey;

typedef struct					/* cast_expr_hash table entry */
{
	plisql_CastHashKey key;		/* hash key --- MUST BE FIRST */
	Expr	   *cast_expr;		/* cast expression, or NULL if no-op cast */
	CachedExpression *cast_cexpr;	/* cached expression backing the above */
}			plisql_CastExprHashEntry;

typedef struct					/* cast_hash table entry */
{
	plisql_CastHashKey key;		/* hash key --- MUST BE FIRST */
	plisql_CastExprHashEntry *cast_centry;	/* link to matching expr entry */
	/* ExprState is valid only when cast_lxid matches current LXID */
	ExprState  *cast_exprstate; /* expression's eval tree */
	bool		cast_in_use;	/* true while we're executing eval tree */
	LocalTransactionId cast_lxid;
}			plisql_CastHashEntry;

static HTAB *cast_expr_hash = NULL;
static HTAB *shared_cast_hash = NULL;

/*
 * LOOP_RC_PROCESSING encapsulates common logic for looping statements to
 * handle return/exit/continue/goto result codes from the loop body statement(s).
 * It's meant to be used like this:
 *
 *		int rc = PLISQL_RC_OK;
 *		for (...)
 *		{
 *			...
 *			rc = exec_stmts(estate, stmt->body);
 *			LOOP_RC_PROCESSING(stmt->label, break);
 *			...
 *		}
 *		return rc;
 *
 * If execution of the loop should terminate, LOOP_RC_PROCESSING will execute
 * "exit_action" (typically a "break" or "goto"), after updating "rc" to the
 * value the current statement should return.  If execution should continue,
 * LOOP_RC_PROCESSING will do nothing except reset "rc" to PLISQL_RC_OK.
 *
 * estate and rc are implicit arguments to the macro.
 * estate->exitlabel is examined and possibly updated.
 */
#define LOOP_RC_PROCESSING(looplabel, exit_action) \
	if (rc == PLISQL_RC_RETURN || rc == PLISQL_RC_GOTO) \
	{ \
		/* RETURN, or GOTO to a statement outside, so propagate it */ \
		exit_action; \
	} \
	else if (rc == PLISQL_RC_EXIT) \
	{ \
		if (estate->exitlabel == NULL) \
		{ \
			/* unlabeled EXIT terminates this loop */ \
			rc = PLISQL_RC_OK; \
			exit_action; \
		} \
		else if ((looplabel) != NULL && \
				 strcmp(looplabel, estate->exitlabel) == 0) \
		{ \
			/* labeled EXIT matching this loop, so terminate loop */ \
			estate->exitlabel = NULL; \
			rc = PLISQL_RC_OK; \
			exit_action; \
		} \
		else \
		{ \
			/* non-matching labeled EXIT, propagate RC_EXIT out */ \
			exit_action; \
		} \
	} \
	else if (rc == PLISQL_RC_CONTINUE) \
	{ \
		if (estate->exitlabel == NULL) \
		{ \
			/* unlabeled CONTINUE matches this loop, so continue in loop */ \
			rc = PLISQL_RC_OK; \
		} \
		else if ((looplabel) != NULL && \
				 strcmp(looplabel, estate->exitlabel) == 0) \
		{ \
			/* labeled CONTINUE matching this loop, so continue in loop */ \
			estate->exitlabel = NULL; \
			rc = PLISQL_RC_OK; \
		} \
		else \
		{ \
			/* non-matching labeled CONTINUE, propagate RC_CONTINUE out */ \
			exit_action; \
		} \
	} \
	else if (rc == PLISQL_RC_BULK_ERROR) \
	{ \
		/* on its way to an exception handler */ \
		exit_action; \
	} \
	else \
		Assert(rc == PLISQL_RC_OK)

/* ORA-06548 */
#define ERRNUM_NO_DATA_NEEDED	(-6548)

/* State struct for count_param_references */
typedef struct count_param_references_context
{
	int			paramid;
	int			count;
	Param	   *last_param;
} count_param_references_context;


/*
 * An expression that is run in the scope of the routine or package that it is
 * from, see enter_expr_scope()
 */
typedef struct PLiSQL_expr_scope
{
	PLiSQL_execstate estate;
	PLiSQL_function *func;		/* NULL if nothing has been changed */
	PLiSQL_execstate *save_estate;
	ParamListInfoData params;	/* must be last, ends with a flexible array */
}			PLiSQL_expr_scope;

/************************************************************
 * Local function forward declarations
 ************************************************************/
static void check_result(PLiSQL_execstate * estate, PLiSQL_function * func);
static Datum coerce_to_coll_record_elem(PLiSQL_execstate * estate, Datum value,
										int32 typmod);
static void init_out_records(PLiSQL_execstate * estate, PLiSQL_function * func);
static void coerce_function_result_tuple(PLiSQL_execstate * estate,
										 TupleDesc tupdesc);
static void plisql_exec_error_callback(void *arg);
static void plisql_execsql_error_callback(void *arg);
static PLiSQL_execstate *plisql_datum_owner(PLiSQL_execstate * estate,
										   PLiSQL_datum * datum);
static MemoryContext plisql_datum_context(PLiSQL_execstate * estate,
										  PLiSQL_datum * datum);
static void copy_plisql_datums(PLiSQL_execstate * estate,
							   PLiSQL_function * func);
static void plisql_fulfill_promise(PLiSQL_execstate * estate,
								   PLiSQL_var * var);
static MemoryContext get_stmt_mcontext(PLiSQL_execstate * estate);
static void push_stmt_mcontext(PLiSQL_execstate * estate);
static void pop_stmt_mcontext(PLiSQL_execstate * estate);

static void keep_return_value(PLiSQL_execstate * estate, int rc);
static HeapTuple plisql_exec_compound_trigger(PLiSQL_function * func,
											  TriggerData *trigdata);
static void exec_init_block_variables(PLiSQL_execstate * estate,
									  PLiSQL_stmt_block * block);
static int	exec_toplevel_block(PLiSQL_execstate * estate,
								PLiSQL_stmt_block * block);
static int	exec_stmt_block(PLiSQL_execstate * estate,
							PLiSQL_stmt_block * block);
static int	exec_stmts(PLiSQL_execstate * estate,
					   List *stmts);
static int	exec_stmt_assign(PLiSQL_execstate * estate,
							 PLiSQL_stmt_assign * stmt);
static int	exec_stmt_coll_assign(PLiSQL_execstate * estate,
								  PLiSQL_stmt_coll_assign * stmt);
static int	exec_stmt_coll_method(PLiSQL_execstate * estate,
								  PLiSQL_stmt_coll_method * stmt);
static int	exec_stmt_element_target(PLiSQL_execstate * estate,
									 PLiSQL_stmt_element_target * stmt);
static PLiSQL_expanded_collection *import_collection(PLiSQL_execstate * estate,
													 PLiSQL_tbl_type * tbltype,
													 Datum value,
													 MemoryContext parent);
static PLiSQL_rec *recfield_record(PLiSQL_execstate * estate,
								   PLiSQL_recfield * field);
static PLiSQL_expanded_collection *datum_collection(PLiSQL_execstate * estate,
													PLiSQL_datum * datum);
static void free_field_collections(PLiSQL_rec * rec);
static int	exec_stmt_coll_copy(PLiSQL_execstate * estate,
								PLiSQL_stmt_coll_copy * stmt);
static int	exec_stmt_forall(PLiSQL_execstate * estate,
							 PLiSQL_stmt_forall * stmt);
static void enter_routine(PLiSQL_execstate * estate, FunctionCallInfo fcinfo);
static void take_lob_arguments(PLiSQL_execstate * estate,
							   PLiSQL_function * func, FunctionCallInfo fcinfo);
static void return_lob_arguments(PLiSQL_execstate * estate,
								 PLiSQL_function * func,
								 FunctionCallInfo fcinfo);
static void refresh_lobs(PLiSQL_execstate * estate);
static int	exec_stmt_perform(PLiSQL_execstate * estate,
							  PLiSQL_stmt_perform * stmt);
static int	exec_stmt_call(PLiSQL_execstate * estate,
						   PLiSQL_stmt_call * stmt);
static int	exec_stmt_getdiag(PLiSQL_execstate * estate,
							  PLiSQL_stmt_getdiag * stmt);
static int	exec_stmt_if(PLiSQL_execstate * estate,
						 PLiSQL_stmt_if * stmt);
static int	exec_stmt_case(PLiSQL_execstate * estate,
						   PLiSQL_stmt_case * stmt);
static int	exec_stmt_loop(PLiSQL_execstate * estate,
						   PLiSQL_stmt_loop * stmt);
static int	exec_stmt_while(PLiSQL_execstate * estate,
							PLiSQL_stmt_while * stmt);
static int	exec_stmt_fori(PLiSQL_execstate * estate,
						   PLiSQL_stmt_fori * stmt);
static int	exec_stmt_fors(PLiSQL_execstate * estate,
						   PLiSQL_stmt_fors * stmt);
static int	exec_stmt_forc(PLiSQL_execstate * estate,
						   PLiSQL_stmt_forc * stmt);
static int	exec_stmt_foreach_a(PLiSQL_execstate * estate,
								PLiSQL_stmt_foreach_a * stmt);
static int	exec_stmt_open(PLiSQL_execstate * estate,
						   PLiSQL_stmt_open * stmt);
static int	exec_stmt_fetch(PLiSQL_execstate * estate,
							PLiSQL_stmt_fetch * stmt);
static int	exec_stmt_close(PLiSQL_execstate * estate,
							PLiSQL_stmt_close * stmt);
static int	exec_stmt_exit(PLiSQL_execstate * estate,
						   PLiSQL_stmt_exit * stmt);
static int	exec_stmt_return(PLiSQL_execstate * estate,
							 PLiSQL_stmt_return * stmt);
static int	exec_stmt_return_next(PLiSQL_execstate * estate,
								  PLiSQL_stmt_return_next * stmt);
static int	exec_stmt_return_query(PLiSQL_execstate * estate,
								   PLiSQL_stmt_return_query * stmt);
static int	exec_stmt_pipe_row(PLiSQL_execstate * estate,
							   PLiSQL_stmt_pipe_row * stmt);
static void set_bulk_error(PLiSQL_execstate * estate, int sqlerrcode,
						   const char *message, const char *detail);
static bool is_no_data_needed(PLiSQL_execstate * estate, ErrorData *edata);
static int	exec_stmt_raise(PLiSQL_execstate * estate,
							PLiSQL_stmt_raise * stmt);
static int	exec_stmt_assert(PLiSQL_execstate * estate,
							 PLiSQL_stmt_assert * stmt);
static int	exec_stmt_execsql(PLiSQL_execstate * estate,
							  PLiSQL_stmt_execsql * stmt);
static int	exec_stmt_dynexecute(PLiSQL_execstate * estate,
								 PLiSQL_stmt_dynexecute * stmt);
static int	exec_stmt_dynfors(PLiSQL_execstate * estate,
							  PLiSQL_stmt_dynfors * stmt);
static bool static_ddl_commits(PLiSQL_stmt_execsql * stmt);
static void commit_for_ddl(PLiSQL_execstate * estate);
static int	exec_stmt_commit(PLiSQL_execstate * estate,
							 PLiSQL_stmt_commit * stmt);
static int	exec_stmt_rollback(PLiSQL_execstate * estate,
							   PLiSQL_stmt_rollback * stmt);
static void exec_transaction(bool is_commit, bool chain);
static void free_kept_evaluations(PLiSQL_execstate * estate);
static void keep_returned_cursors(PLiSQL_execstate * estate,
								  PLiSQL_function * func);
static void renew_econtext(PLiSQL_execstate * estate);

static void plisql_estate_setup(PLiSQL_execstate * estate,
								PLiSQL_function * func,
								ReturnSetInfo *rsi,
								EState *simple_eval_estate,
								ResourceOwner simple_eval_resowner);
static void exec_eval_cleanup(PLiSQL_execstate * estate);

static void exec_prepare_plan(PLiSQL_execstate * estate,
							  PLiSQL_expr * expr, int cursorOptions);
static void prepare_plan(PLiSQL_execstate * estate, PLiSQL_expr * expr,
						 int cursorOptions, bool lob_references);
static void exec_simple_check_plan(PLiSQL_execstate * estate, PLiSQL_expr * expr);
static bool exec_is_simple_query(PLiSQL_expr * expr);
static void exec_save_simple_expr(PLiSQL_expr * expr, CachedPlan *cplan);
static void exec_check_rw_parameter(PLiSQL_expr * expr, int paramid);
static bool count_param_references(Node *node,
								   count_param_references_context *context);
static void exec_check_assignable(PLiSQL_execstate * estate, int dno);
static bool exec_eval_simple_expr(PLiSQL_execstate * estate,
								  PLiSQL_expr * expr,
								  Datum *result,
								  bool *isNull,
								  Oid *rettype,
								  int32 *rettypmod);

static void exec_assign_expr(PLiSQL_execstate * estate,
							 PLiSQL_datum * target,
							 PLiSQL_expr * expr);
static void exec_assign_c_string(PLiSQL_execstate * estate,
								 PLiSQL_datum * target,
								 const char *str);
static void exec_assign_value(PLiSQL_execstate * estate,
							  PLiSQL_datum * target,
							  Datum value, bool isNull,
							  Oid valtype, int32 valtypmod);
static void exec_eval_datum(PLiSQL_execstate * estate,
							PLiSQL_datum * datum,
							Oid *typeid,
							int32 *typetypmod,
							Datum *value,
							bool *isnull);
static int	exec_eval_integer(PLiSQL_execstate * estate,
							  PLiSQL_expr * expr,
							  bool *isNull);
static bool exec_eval_boolean(PLiSQL_execstate * estate,
							  PLiSQL_expr * expr,
							  bool *isNull);
static Datum exec_eval_expr(PLiSQL_execstate * estate,
							PLiSQL_expr * expr,
							bool *isNull,
							Oid *rettype,
							int32 *rettypmod);
static int	exec_run_select(PLiSQL_execstate * estate,
							PLiSQL_expr * expr, long maxtuples, Portal *portalP);
static int	exec_for_query(PLiSQL_execstate * estate, PLiSQL_stmt_forq * stmt,
						   Portal portal, bool prefetch_ok);
static ParamListInfo setup_param_list(PLiSQL_execstate * estate,
									  PLiSQL_expr * expr);
static Portal exec_open_cursor_query(PLiSQL_execstate *estate, PLiSQL_expr *query,
									 Oid pkgoid, const char *name, int options);
static ParamExternData *plisql_param_fetch(ParamListInfo params,
										   int paramid, bool speculative,
										   ParamExternData *prm);
static void plisql_param_compile(ParamListInfo params, Param *param,
								 ExprState *state,
								 Datum *resv, bool *resnull);
static void plisql_param_eval_var_check(ExprState *state, ExprEvalStep *op,
										ExprContext *econtext);
static void plisql_param_eval_var_transfer(ExprState *state, ExprEvalStep *op,
										   ExprContext *econtext);
static void plisql_param_eval_var(ExprState *state, ExprEvalStep *op,
								  ExprContext *econtext);
static void plisql_param_eval_collection(ExprState *state, ExprEvalStep *op,
										 ExprContext *econtext);
static void plisql_param_eval_collection_flat_copy(ExprState *state, ExprEvalStep *op,
												   ExprContext *econtext);
static bool plisql_func_is_user_defined(Oid funcid, void *context);
static void plisql_param_eval_copy(ExprState *state, ExprEvalStep *op,
								   ExprContext *econtext);
static bool plisql_datum_is_shared(PLiSQL_execstate * estate,
								   PLiSQL_datum * datum);
static bool plisql_param_may_change(PLiSQL_execstate * estate,
									PLiSQL_expr * expr, ExprState *state,
									PLiSQL_datum * datum);
static bool plisql_expr_may_run_user_code(Node *node, void *context);
static void plisql_param_eval_collection_flat(ExprState *state, ExprEvalStep *op,
											  ExprContext *econtext);
static void plisql_param_eval_var_ro(ExprState *state, ExprEvalStep *op,
									 ExprContext *econtext);
static void plisql_param_eval_recfield(ExprState *state, ExprEvalStep *op,
									   ExprContext *econtext);
static void plisql_param_eval_generic(ExprState *state, ExprEvalStep *op,
									  ExprContext *econtext);
static void plisql_param_eval_generic_ro(ExprState *state, ExprEvalStep *op,
										 ExprContext *econtext);
static bool is_whole_object(PLiSQL_variable * target, TupleDesc tupdesc);
static void exec_move_row(PLiSQL_execstate * estate,
						  PLiSQL_variable * target,
						  HeapTuple tup, TupleDesc tupdesc);
static void revalidate_rectypeid(PLiSQL_rec * rec);
static void check_cursor_rowtype(PLiSQL_var *curvar, Portal portal);
static PLiSQL_execstate *enter_expr_scope(PLiSQL_execstate * estate,
										  PLiSQL_function * func,
										  PLiSQL_expr_scope * scope);
static void leave_expr_scope(PLiSQL_expr_scope * scope);
static Datum eval_default_value(PLiSQL_execstate * estate, PLiSQL_expr * expr,
								MemoryContext mcontext, bool *isnull,
								Oid *typeid, int32 *typmod,
								const PLiSQL_lobs **lobs);
static void exec_set_cursor_args(PLiSQL_execstate * estate, PLiSQL_var * curvar,
								 PLiSQL_expr * argquery, List *argdefaults,
								 int lineno);
static bool assign_default_argument(PLiSQL_execstate * estate,
									FunctionCallInfo fcinfo, int argno);
static Datum make_default_record(PLiSQL_execstate * estate, PLiSQL_row * rectype,
								 MemoryContext mcontext, const PLiSQL_lobs **lobs);
static bool init_record_var(PLiSQL_execstate * estate, PLiSQL_rec * rec);
static void get_declared_field_type(PLiSQL_execstate * estate,
									PLiSQL_recfield * recfield,
									Oid *typeId, int32 *typMod, Oid *collation);
static bool record_has_declared_fields(PLiSQL_rec * rec);
static bool record_accepts_type(PLiSQL_rec * rec, Oid typeid, int32 typmod);
static void check_rowid_source(PLiSQL_execstate * estate, PLiSQL_row * row,
							   TupleDesc tupdesc);
static ExpandedRecordHeader *make_expanded_record_for_rec(PLiSQL_execstate * estate,
														  PLiSQL_rec * rec,
														  TupleDesc srctupdesc,
														  ExpandedRecordHeader *srcerh);
static void exec_move_row_from_fields(PLiSQL_execstate * estate,
									  PLiSQL_variable * target,
									  ExpandedRecordHeader *newerh,
									  Datum *values, bool *nulls,
									  TupleDesc tupdesc);
static bool compatible_tupdescs(TupleDesc src_tupdesc, TupleDesc dst_tupdesc);
static HeapTuple make_tuple_from_row(PLiSQL_execstate * estate,
									 PLiSQL_row * row,
									 TupleDesc tupdesc);
static void check_record_tupdescs_match(ExpandedRecordHeader *srcerh,
										ExpandedRecordHeader *dsterh);
static TupleDesc deconstruct_composite_datum(Datum value,
											 HeapTupleData *tmptup);
static void exec_move_row_from_datum(PLiSQL_execstate * estate,
									 PLiSQL_variable * target,
									 Datum value);
static void instantiate_empty_record_variable(PLiSQL_execstate * estate,
											  PLiSQL_rec * rec);
static char *convert_value_to_string(PLiSQL_execstate * estate,
									 Datum value, Oid valtype);
static inline Datum exec_cast_value(PLiSQL_execstate * estate,
									Datum value, bool *isnull,
									Oid valtype, int32 valtypmod,
									Oid reqtype, int32 reqtypmod);
static Datum do_cast_value(PLiSQL_execstate * estate,
						   Datum value, bool *isnull,
						   Oid valtype, int32 valtypmod,
						   Oid reqtype, int32 reqtypmod);
static plisql_CastHashEntry * get_cast_hashentry(PLiSQL_execstate * estate,
												 Oid srctype, int32 srctypmod,
												 Oid dsttype, int32 dsttypmod);
static void exec_init_tuple_store(PLiSQL_execstate * estate);
static void exec_set_found(PLiSQL_execstate * estate, bool state);
static void assign_simple_var(PLiSQL_execstate * estate, PLiSQL_var * var,
							  Datum newvalue, bool isnull, bool freeable);
static void plisql_var_collection_ensure(PLiSQL_execstate * estate,
										 PLiSQL_var * var);
static void plisql_var_collection_flatten_sql(PLiSQL_execstate * estate,
											  PLiSQL_var * var);
static void plisql_var_collection_assign(PLiSQL_execstate * estate,
										 PLiSQL_var * var,
										 PLiSQL_expanded_collection * coll);
static PLiSQL_expanded_collection *plisql_var_collection_import(PLiSQL_execstate * estate,
																PLiSQL_var * var,
																Datum value,
																bool isnull);
static void assign_text_var(PLiSQL_execstate * estate, PLiSQL_var * var,
							const char *str);
static void assign_record_var(PLiSQL_execstate * estate, PLiSQL_rec * rec,
							  ExpandedRecordHeader *erh);
static ParamListInfo exec_eval_using_params(PLiSQL_execstate * estate,
											List *params);
static Portal exec_dynquery_with_params(PLiSQL_execstate * estate,
										PLiSQL_expr * dynquery, List *params,
										const char *portalname, int cursorOptions);
static char *format_expr_params(PLiSQL_execstate * estate,
								const PLiSQL_expr * expr);
static char *format_preparedparamsdata(PLiSQL_execstate * estate,
									   ParamListInfo paramLI);
static void keep_target(PLiSQL_execstate * estate, PLiSQL_variable * target,
						TupleDesc tupdesc, bool keep);
static bool exec_dynamic_transaction(PLiSQL_execstate * estate,
									 const char *querystr);
static bool find_element_outargs(PLiSQL_execstate * estate, PLiSQL_expr * expr,
								 bool *has_outargs);
static PLiSQL_variable * make_callstmt_target(PLiSQL_execstate * estate,
											  PLiSQL_expr * expr);
static void plisql_out_param_setup(void *s);
static void plisql_out_param(ExprState *state, ExprEvalStep *op);

static void plisql_anonymous_return_out_parameter(PLiSQL_execstate * estate, PLiSQL_function * func,
												  FunctionCallInfo fcinfo);



/**
 * Execute a PL/iSQL function or anonymous DO block and produce its return Datum.
 *
 * Sets up execution state, initializes local datums from the function definition
 * and call arguments, executes the top-level PL/iSQL block (including support
 * for set-returning results), coerces the return
 * value to the declared result type as required, handles OUT/INOUT parameters
 * for anonymous blocks, and performs necessary cleanup of evaluation contexts
 * and temporary state.
 *
 * @param func The PLiSQL_function descriptor to execute.
 * @param fcinfo Call context and argument/return storage (FunctionCallInfo).
 *               Must be non-NULL for executable calls.
 * @param simple_eval_estate Optional EState to use for simple-expression
 *               evaluation; pass NULL to use the session-shared evaluator.
 * @param simple_eval_resowner Optional ResourceOwner associated with
 *               simple_eval_estate; pass NULL when using the shared evaluator.
 * @param procedure_resowner Optional ResourceOwner that will survive for the
 *               duration of non-atomic CALL/DO execution; may be NULL.
 * @param atomic True when execution should be treated as atomic (no persistent
 *               procedure-level resources are retained).
 *
 * @returns The Datum holding the function's return value. The nullness of the
 *          result is indicated by fcinfo->isnull.
 */
Datum
plisql_exec_function(PLiSQL_function * func, FunctionCallInfo fcinfo,
					 EState *simple_eval_estate,
					 ResourceOwner simple_eval_resowner,
					 ResourceOwner procedure_resowner,
					 bool atomic)
{
	PLiSQL_execstate estate;
	PLiSQL_execstate *outer_estate;
	ErrorContextCallback plerrcontext;
	int			i;
	int			rc;

	bool		anonymous_have_outparam = false;

	/* fcinfo must be non-NULL for executable calls */
	Assert(fcinfo != NULL);

	/* This looks at func->cur_estate, which the next step changes */
	outer_estate = plisql_find_outer_estate(func, fcinfo);

	/*
	 * Setup the execution state
	 */
	plisql_estate_setup(&estate, func, (ReturnSetInfo *) fcinfo->resultinfo,
						simple_eval_estate, simple_eval_resowner);
	estate.outer_estate = outer_estate;
	estate.procedure_resowner = procedure_resowner;
	estate.atomic = atomic;

	/*
	 * Setup error traceback support for ereport()
	 */
	plerrcontext.callback = plisql_exec_error_callback;
	plerrcontext.arg = &estate;
	plerrcontext.previous = error_context_stack;
	error_context_stack = &plerrcontext;

	/*
	 * Make local execution copies of all the datums
	 */
	estate.err_text = gettext_noop("during initialization of execution state");
	copy_plisql_datums(&estate, func);

	/*
	 * Store the actual call argument values into the appropriate variables
	 */
	estate.err_text = gettext_noop("while storing call arguments into local variables");
	for (i = 0; i < func->fn_nargs; i++)
	{
		int			n = func->fn_argvarnos[i];

		if (assign_default_argument(&estate, fcinfo, i))
			continue;

		switch (estate.datums[n]->dtype)
		{
			case PLISQL_DTYPE_VAR:
				{
					PLiSQL_var *var = (PLiSQL_var *) estate.datums[n];

					if (var->info != PROARGMODE_OUT)
					{
						/*
						 * SITE 1 OF THE STORAGE MIGRATION.  A collection
						 * argument becomes this variable's own expanded
						 * collection immediately, rather than being left as
						 * a bare elem[] for some later read to import.  It
						 * has to happen before the expanded-object
						 * heuristics below, which would otherwise force the
						 * value into an expanded ARRAY -- a representation
						 * the collection path must never be handed.
						 *
						 * The value is copied rather than commandeered even
						 * when it arrives as a R/W expanded object: the
						 * argument may be the caller's own variable, and a
						 * collection argument is passed by value.
						 */
						if (var->datatype->tbltype != NULL)
						{
							PLiSQL_expanded_collection *coll;

							coll = plisql_var_collection_import(&estate, var,
																fcinfo->args[i].value,
																fcinfo->args[i].isnull);
							plisql_var_collection_assign(&estate, var, coll);
							break;	/* out of the switch: nothing below
									 * applies to a collection */
						}

						assign_simple_var(&estate, var,
										  fcinfo->args[i].value,
										  fcinfo->args[i].isnull,
										  false);

						/*
						 * If it's a varlena type, check to see if we received
						 * a R/W expanded-object pointer.  If so, we can
						 * commandeer the object rather than having to copy
						 * it.  If passed a R/O expanded pointer, just keep it
						 * as the value of the variable for the moment.  (We
						 * can change it to R/W if the variable gets modified,
						 * but that may very well never happen.)
						 *
						 * Also, force any flat array value to be stored in
						 * expanded form in our local variable, in hopes of
						 * improving efficiency of uses of the variable. (This
						 * is a hack, really: why only arrays? Need more
						 * thought about which cases are likely to win.  See
						 * also typisarray-specific heuristic in
						 * exec_assign_value.)
						 */
						if (!var->isnull && var->datatype->typlen == -1)
						{
							if (VARATT_IS_EXTERNAL_EXPANDED_RW(DatumGetPointer(var->value)))
							{
								/* take ownership of R/W object */
								assign_simple_var(&estate, var,
												  TransferExpandedObject(var->value,
																		 estate.datum_context),
												  false,
												  true);
							}
							else if (VARATT_IS_EXTERNAL_EXPANDED_RO(DatumGetPointer(var->value)))
							{
								/*
								 * R/O pointer, keep it as-is until assigned
								 * to
								 */
							}
							else if (var->datatype->typisarray)
							{
								/* flat array, so force to expanded form */
								assign_simple_var(&estate, var,
												  expand_array(var->value,
															   estate.datum_context,
															   NULL),
												  false,
												  true);
							}
						}
					}
				}
				break;

			case PLISQL_DTYPE_REC:
				{
					PLiSQL_rec *rec = (PLiSQL_rec *) estate.datums[n];

					if (rec->info != PROARGMODE_OUT)
					{
						if (!fcinfo->args[i].isnull)
						{
							/* Assign row value from composite datum */
							exec_move_row_from_datum(&estate,
													 (PLiSQL_variable *) rec,
													 fcinfo->args[i].value);
						}
						else
						{
							/* If arg is null, set variable to null */
							exec_move_row(&estate, (PLiSQL_variable *) rec,
										  NULL, NULL);
						}

						/* clean up after exec_move_row() */
						exec_eval_cleanup(&estate);
					}
				}
				break;

			default:
				/* Anything else should not be an argument variable */
				elog(ERROR, "unrecognized dtype: %d", func->datums[i]->dtype);
		}

		/* The type of a parameter can be a subtype with constraints */
		if (estate.datums[n]->dtype == PLISQL_DTYPE_VAR)
		{
			PLiSQL_var *var = (PLiSQL_var *) estate.datums[n];

			if (var->info != PROARGMODE_OUT &&
				plisql_type_has_constraints(var->datatype) &&
				(var->datatype->tbltype == NULL || var->isnull))
				plisql_check_type_constraints(var->datatype, var->value,
											  var->isnull,
											  PLISQL_TARGET_VARIABLE,
											  var->refname);
		}
	}

	take_lob_arguments(&estate, func, fcinfo);

	estate.err_text = gettext_noop("during function entry");

	/*
	 * Initialize the magic variable FOUND to false.  A nested subprogram
	 * starts with the value of the enclosing routine.
	 */
	if (outer_estate == NULL)
		exec_set_found(&estate, false);

	/*
	 * Let the instrumentation plugin peek at this function
	 */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_beg)
		((*plisql_plugin_ptr)->func_beg) (&estate, func);

	init_out_records(&estate, func);

	/*
	 * Now call the toplevel block of statements
	 */
	estate.err_text = NULL;
	rc = exec_toplevel_block(&estate, func->action);
	if (rc != PLISQL_RC_RETURN)
	{
		estate.err_text = NULL;
		ereport(ERROR,
				(errcode(ERRCODE_S_R_E_FUNCTION_EXECUTED_NO_RETURN_STATEMENT),
				 errmsg("control reached end of function without RETURN")));
	}

	keep_returned_cursors(&estate, func);

	/*
	 * Anonymous block has out parameters
	 */
	if (func->fn_prokind == PROKIND_ANONYMOUS_BLOCK &&
		func->fn_nargs > 0)
	{
		plisql_anonymous_return_out_parameter(&estate, func, fcinfo);
		anonymous_have_outparam = true;
	}

	return_lob_arguments(&estate, func, fcinfo);

	/*
	 * We got a return value - process it
	 */
	estate.err_text = gettext_noop("while casting return value to function's return type");

	fcinfo->isnull = estate.retisnull;
	if (func->ret_datatype != NULL && !estate.retisset)
		check_result(&estate, func);

	if (estate.piped_elements != NULL)
	{
		Oid			colltype = func->fn_rowcoll->schematypoid;
		Datum		result;

		/* No rows are an empty collection and not NULL. */
		result = makeArrayResult(estate.piped_elements, CurrentMemoryContext);
		if (OidIsValid(colltype))
			domain_check(result, false, colltype, NULL, NULL);
		else if (func->fn_rowcoll->tbl_kind == PLISQL_TBL_VARRAY &&
				 func->fn_rowcoll->varray_limit >= 0 &&
				 estate.piped_elements->nelems > func->fn_rowcoll->varray_limit)
			ereport(ERROR,
					(errcode(errnum_to_oracle_class_sqlstate(-6532)),
					 errmsg("the limit of the VARRAY type is %d elements, but the value has %d",
							func->fn_rowcoll->varray_limit,
							estate.piped_elements->nelems)));
		estate.retval = SPI_datumTransfer(result, false, -1);
		fcinfo->isnull = false;
	}
	else if (estate.retisset)
	{
		ReturnSetInfo *rsi = estate.rsi;

		/* Check caller can handle a set result */
		if (!rsi || !IsA(rsi, ReturnSetInfo))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("set-valued function called in context that cannot accept a set")));

		if (!(rsi->allowedModes & SFRM_Materialize))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("materialize mode required, but it is not allowed in this context")));

		rsi->returnMode = SFRM_Materialize;

		/* If we produced any tuples, send back the result */
		if (estate.tuple_store)
		{
			MemoryContext oldcxt;

			rsi->setResult = estate.tuple_store;
			oldcxt = MemoryContextSwitchTo(estate.tuple_store_cxt);
			rsi->setDesc = CreateTupleDescCopy(estate.tuple_store_desc);
			MemoryContextSwitchTo(oldcxt);
		}
		estate.retval = (Datum) 0;
		fcinfo->isnull = true;
	}
	else if (!estate.retisnull)
	{
		/*
		 * Cast result value to function's declared result type, and copy it
		 * out to the upper executor memory context.  We must treat tuple
		 * results specially in order to deal with cases like rowtypes
		 * involving dropped columns.
		 */
		if (estate.retistuple)
		{
			if (!anonymous_have_outparam)
			{
				/* Don't need coercion if rowtype is known to match */
				if (func->fn_rettype == estate.rettype &&
					func->fn_rettype != RECORDOID)
				{
					/*
					 * Copy the tuple result into upper executor memory
					 * context. However, if we have a R/W expanded datum, we
					 * can just transfer its ownership out to the upper
					 * context.
					 */
					if (estate.retpkgvar)
						estate.retval = package_datumTransfer(estate.retval,
															  false,
															  -1,
															  estate.retisnull);
					else
						estate.retval = SPI_datumTransfer(estate.retval,
														  false,
														  -1);
				}
				else
				{
					/*
					 * Need to look up the expected result type.  XXX would be
					 * better to cache the tupdesc instead of repeating
					 * get_call_result_type(), but the only easy place to save
					 * it is in the PLiSQL_function struct, and that's too
					 * long-lived: composite types could change during the
					 * existence of a PLiSQL_function.
					 */
					Oid			resultTypeId;
					TupleDesc	tupdesc;

					switch (get_call_result_type(fcinfo, &resultTypeId, &tupdesc))
					{
						case TYPEFUNC_COMPOSITE:
							/* got the expected result rowtype, now coerce it */
							coerce_function_result_tuple(&estate, tupdesc);
							break;
						case TYPEFUNC_COMPOSITE_DOMAIN:
							/* got the expected result rowtype, now coerce it */
							coerce_function_result_tuple(&estate, tupdesc);
							/* and check domain constraints */
							/* XXX allowing caching here would be good, too */
							domain_check(estate.retval, false, resultTypeId,
										 NULL, NULL);
							break;
						case TYPEFUNC_RECORD:

							/*
							 * Failed to determine actual type of RECORD.  We
							 * could raise an error here, but what this means
							 * in practice is that the caller is expecting any
							 * old generic rowtype, so we don't really need to
							 * be restrictive.  Pass back the generated result
							 * as-is.
							 */
							if (estate.retpkgvar)
								estate.retval = package_datumTransfer(estate.retval,
																	  false,
																	  -1,
																	  estate.retisnull);
							else
								estate.retval = SPI_datumTransfer(estate.retval,
																  false,
																  -1);
							break;
						default:
							/* shouldn't get here if retistuple is true ... */
							elog(ERROR, "return type must be a row type");
							break;
					}
				}
			}
			else
			{
				estate.rettype = RECORDOID;
				coerce_function_result_tuple(&estate, estate.tuple_store_desc);
			}
		}
		else
		{
			/* Scalar case: use exec_cast_value */
			estate.retval = exec_cast_value(&estate,
											estate.retval,
											&fcinfo->isnull,
											estate.rettype,
											-1,
											func->fn_rettype,
											-1);

			/*
			 * If the function's return type isn't by value, copy the value
			 * into upper executor memory context.  However, if we have a R/W
			 * expanded datum, we can just transfer its ownership out to the
			 * upper executor context.
			 */
			if (!fcinfo->isnull && !func->fn_retbyval)
			{
				/* Another function in the expression can end the transaction */
				if (!estate.atomic && func->fn_rettyplen == -1 &&
					VARATT_IS_EXTERNAL_ONDISK(DatumGetPointer(estate.retval)))
					estate.retval =
						PointerGetDatum(detoast_external_attr((varlena *) DatumGetPointer(estate.retval)));
				if (estate.retpkgvar)
					estate.retval = package_datumTransfer(estate.retval,
														  false,
														  func->fn_rettyplen,
														  estate.retisnull);
				else
					estate.retval = SPI_datumTransfer(estate.retval,
													  false,
													  func->fn_rettyplen);
			}

		}
	}
	else
	{
		/*
		 * We're returning a NULL, which normally requires no conversion work
		 * regardless of datatypes.  But, if we are casting it to a domain
		 * return type, we'd better check that the domain's constraints pass.
		 */
		if (func->fn_retisdomain)
			estate.retval = exec_cast_value(&estate,
											estate.retval,
											&fcinfo->isnull,
											estate.rettype,
											-1,
											func->fn_rettype,
											-1);
	}

	estate.err_text = gettext_noop("during function exit");

	/*
	 * Let the instrumentation plugin peek at this function
	 */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_end)
		((*plisql_plugin_ptr)->func_end) (&estate, func);

	/* Clean up any leftover temporary memory */
	plisql_destroy_econtext(&estate);
	exec_eval_cleanup(&estate);
	/* stmt_mcontext will be destroyed when function's main context is */

	/*
	 * Pop the error context stack
	 */
	error_context_stack = plerrcontext.previous;

	if (anonymous_have_outparam)
	{
		for (i = 0; i < func->fn_nargs; i++)
		{
			int			n = func->fn_argvarnos[i];
			Oid			typid = InvalidOid;

			switch (estate.datums[n]->dtype)
			{
				case PLISQL_DTYPE_VAR:
					{
						PLiSQL_var *var = (PLiSQL_var *) estate.datums[n];

						fcinfo->args[i].value = var->value;
						fcinfo->args[i].isnull = var->isnull;
						typid = var->datatype->typoid;
					}
					break;
				case PLISQL_DTYPE_REC:
					{
						int32		typmod;

						exec_eval_datum(&estate, estate.datums[n],
										&typid, &typmod,
										&fcinfo->args[i].value,
										&fcinfo->args[i].isnull);
					}
					break;
				case PLISQL_DTYPE_ROW:
					fcinfo->args[i].isnull = false;
					break;
				case PLISQL_DTYPE_EXCEPTION:

					/* Exception variables cannot be used here */

					elog(ERROR, "exception variables cannot be used in this context");

					break;


				default:
					elog(ERROR, "unrecognized dtype: %d", func->datums[i]->dtype);
			}

			/*
			 * The handler copies the values to where they are needed.  But
			 * the memory of an autonomous transaction doesn't last that long.
			 */
			if (func->fn_is_autonomous && OidIsValid(typid) &&
				!fcinfo->args[i].isnull)
			{
				int16		typlen;
				bool		typbyval;

				get_typlenbyval(typid, &typlen, &typbyval);
				fcinfo->args[i].value = SPI_datumTransfer(fcinfo->args[i].value,
														  typbyval, typlen);
			}
		}
	}

	/*
	 * Return the function's result
	 */
	return estate.retval;
}

/*
 * Helper for plisql_exec_function: OUT parameters are NULL at the start, but
 * records have the default values of their type.
 */
static void
init_out_records(PLiSQL_execstate * estate, PLiSQL_function * func)
{
	PLiSQL_row *row;

	if (func->out_param_varno < 0)
		return;
	row = (PLiSQL_row *) estate->datums[func->out_param_varno];
	if (row->dtype != PLISQL_DTYPE_ROW)
		return;

	for (int i = 0; i < row->nfields; i++)
	{
		PLiSQL_rec *rec = (PLiSQL_rec *) estate->datums[row->varnos[i]];

		if (rec->dtype == PLISQL_DTYPE_REC && rec->info == PROARGMODE_OUT)
			init_record_var(estate, rec);
	}
}

/*
 * Helper for plisql_exec_function: check a result whose declared type has
 * constraints.
 */
static void
check_result(PLiSQL_execstate * estate, PLiSQL_function * func)
{
	PLiSQL_type *type = func->ret_datatype;
	Datum		value = estate->retval;
	bool		isnull = estate->retisnull;

	if (!isnull && type->typoid == RECORDOID && type->rectype != NULL)
		value = coerce_to_coll_record_elem(estate, value, type->atttypmod);
	else if (!isnull)
		value = exec_cast_value(estate, value, &isnull, estate->rettype, -1,
								type->typoid, -1);
	plisql_check_type_constraints(type, value, isnull, PLISQL_TARGET_RESULT,
								  func->fn_signature);
}

/*
 * Helper for plisql_exec_function: coerce composite result to the specified
 * tuple descriptor, and copy it out to upper executor memory.  This is split
 * out mostly for cosmetic reasons --- the logic would be very deeply nested
 * otherwise.
 *
 * estate->retval is updated in-place.
 */
static void
coerce_function_result_tuple(PLiSQL_execstate * estate, TupleDesc tupdesc)
{
	HeapTuple	rettup;
	TupleDesc	retdesc;
	TupleConversionMap *tupmap;

	/* We assume exec_stmt_return verified that result is composite */
	Assert(type_is_rowtype(estate->rettype));

	/* We can special-case expanded records for speed */
	if (VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(estate->retval)))
	{
		ExpandedRecordHeader *erh = (ExpandedRecordHeader *) DatumGetEOHP(estate->retval);

		Assert(erh->er_magic == ER_MAGIC);

		/* Extract record's TupleDesc */
		retdesc = expanded_record_get_tupdesc(erh);

		/* check rowtype compatibility */
		tupmap = convert_tuples_by_position(retdesc,
											tupdesc,
											gettext_noop("returned record type does not match expected record type"));

		/* it might need conversion */
		if (tupmap)
		{
			rettup = expanded_record_get_tuple(erh);
			Assert(rettup);
			rettup = execute_attr_map_tuple(rettup, tupmap);

			/*
			 * Copy tuple to upper executor memory, as a tuple Datum.  Make
			 * sure it is labeled with the caller-supplied tuple type.
			 */
			estate->retval = PointerGetDatum(SPI_returntuple(rettup, tupdesc));
			/* no need to free map, we're about to return anyway */
		}
		else if (!(tupdesc->tdtypeid == erh->er_decltypeid ||
				   (tupdesc->tdtypeid == RECORDOID &&
					!ExpandedRecordIsDomain(erh))))
		{
			/*
			 * The expanded record has the right physical tupdesc, but the
			 * wrong type ID.  (Typically, the expanded record is RECORDOID
			 * but the function is declared to return a named composite type.
			 * As in exec_move_row_from_datum, we don't allow returning a
			 * composite-domain record from a function declared to return
			 * RECORD.)  So we must flatten the record to a tuple datum and
			 * overwrite its type fields with the right thing.  spi.c doesn't
			 * provide any easy way to deal with this case, so we end up
			 * duplicating the guts of datumCopy() :-(
			 */
			Size		resultsize;
			HeapTupleHeader tuphdr;

			resultsize = EOH_get_flat_size(&erh->hdr);
			tuphdr = (HeapTupleHeader) SPI_palloc(resultsize);
			EOH_flatten_into(&erh->hdr, tuphdr, resultsize);
			heap_datum_update_type(tuphdr, tupdesc);
			estate->retval = PointerGetDatum(tuphdr);
		}
		else
		{
			/*
			 * We need only copy result into upper executor memory context.
			 * However, if we have a R/W expanded datum, we can just transfer
			 * its ownership out to the upper executor context.
			 */
			if (estate->retpkgvar)
				estate->retval = package_datumTransfer(estate->retval,
													   false,
													   -1,
													   estate->retisnull);
			else
				estate->retval = SPI_datumTransfer(estate->retval,
												   false,
												   -1);
		}
	}
	else
	{
		/* Convert composite datum to a HeapTuple and TupleDesc */
		HeapTupleData tmptup;

		retdesc = deconstruct_composite_datum(estate->retval, &tmptup);
		rettup = &tmptup;

		/* check rowtype compatibility */
		tupmap = convert_tuples_by_position(retdesc,
											tupdesc,
											gettext_noop("returned record type does not match expected record type"));

		/* it might need conversion */
		if (tupmap)
			rettup = execute_attr_map_tuple(rettup, tupmap);

		/*
		 * Copy tuple to upper executor memory, as a tuple Datum.  Make sure
		 * it is labeled with the caller-supplied tuple type.
		 */
		estate->retval = PointerGetDatum(SPI_returntuple(rettup, tupdesc));

		/* no need to free map, we're about to return anyway */

		ReleaseTupleDesc(retdesc);
	}
}


/*
 * Put the rows of a trigger into the records for NEW and OLD.
 */
static void
set_trigger_rows(PLiSQL_rec *rec_new, PLiSQL_rec *rec_old, TriggerEvent event,
				 HeapTuple trigtuple, HeapTuple newtuple, TupleDesc tupdesc)
{
	if (!TRIGGER_FIRED_FOR_ROW(event))
	{
		/*
		 * Per-statement triggers don't use OLD/NEW variables
		 */
	}
	else if (TRIGGER_FIRED_BY_INSERT(event))
	{
		expanded_record_set_tuple(rec_new->erh, trigtuple,
								  false, false);
	}
	else if (TRIGGER_FIRED_BY_UPDATE(event))
	{
		expanded_record_set_tuple(rec_new->erh, newtuple,
								  false, false);
		expanded_record_set_tuple(rec_old->erh, trigtuple,
								  false, false);

		/*
		 * In BEFORE trigger, stored generated columns are not computed yet,
		 * so make them null in the NEW row.  (Only needed in UPDATE branch;
		 * in the INSERT case, they are already null, but in UPDATE, the field
		 * still contains the old value.)  Alternatively, we could construct a
		 * whole new row structure without the generated columns, but this way
		 * seems more efficient and potentially less confusing.
		 */
		if (tupdesc->constr && tupdesc->constr->has_generated_stored &&
			TRIGGER_FIRED_BEFORE(event))
		{
			for (int i = 0; i < tupdesc->natts; i++)
				if (TupleDescAttr(tupdesc, i)->attgenerated == ATTRIBUTE_GENERATED_STORED)
					expanded_record_set_field_internal(rec_new->erh,
													   i + 1,
													   (Datum) 0,
													   true,	/* isnull */
													   false, false);
		}
	}
	else if (TRIGGER_FIRED_BY_DELETE(event))
	{
		expanded_record_set_tuple(rec_old->erh, trigtuple,
								  false, false);
	}
	else
		elog(ERROR, "unrecognized trigger action: not INSERT, DELETE, or UPDATE");
}

/* ----------
 * plisql_exec_trigger		Called by the call handler for
 *				trigger execution.
 * ----------
 */
HeapTuple
plisql_exec_trigger(PLiSQL_function * func,
					TriggerData *trigdata)
{
	PLiSQL_execstate estate;
	ErrorContextCallback plerrcontext;
	int			rc;
	TupleDesc	tupdesc;
	PLiSQL_rec *rec_new,
			   *rec_old;
	HeapTuple	rettup;

	if (func->trigrefs != NULL && func->trigrefs->sections != 0)
		return plisql_exec_compound_trigger(func, trigdata);

	/*
	 * Setup the execution state
	 */
	plisql_estate_setup(&estate, func, NULL, NULL, NULL);
	estate.trigdata = trigdata;
	enter_routine(&estate, NULL);

	/*
	 * Setup error traceback support for ereport()
	 */
	plerrcontext.callback = plisql_exec_error_callback;
	plerrcontext.arg = &estate;
	plerrcontext.previous = error_context_stack;
	error_context_stack = &plerrcontext;

	/*
	 * Make local execution copies of all the datums
	 */
	estate.err_text = gettext_noop("during initialization of execution state");
	copy_plisql_datums(&estate, func);

	/*
	 * Put the OLD and NEW tuples into record variables
	 *
	 * We set up expanded records for both variables even though only one may
	 * have a value.  This allows record references to succeed in functions
	 * that are used for multiple trigger types.  For example, we might have a
	 * test like "if (TG_OP = 'INSERT' and NEW.foo = 'xyz')", which should
	 * work regardless of the current trigger type.  If a value is actually
	 * fetched from an unsupplied tuple, it will read as NULL.
	 */
	tupdesc = RelationGetDescr(trigdata->tg_relation);

	rec_new = (PLiSQL_rec *) (estate.datums[func->new_varno]);
	rec_old = (PLiSQL_rec *) (estate.datums[func->old_varno]);

	rec_new->erh = make_expanded_record_from_tupdesc(tupdesc,
													 estate.datum_context);
	rec_old->erh = make_expanded_record_from_exprecord(rec_new->erh,
													   estate.datum_context);

	set_trigger_rows(rec_new, rec_old, trigdata->tg_event,
					 trigdata->tg_trigtuple, trigdata->tg_newtuple, tupdesc);

	/* A trigger for several events may change NEW only for some of them. */
	if (func->fn_inline_trigger &&
		TRIGGER_FIRED_BY_DELETE(trigdata->tg_event))
		rec_new->trigrec = PLISQL_TRIGREC_NEW_READONLY;

	/* Make transition tables visible to this SPI connection */
	rc = SPI_register_trigger_data(trigdata);
	Assert(rc >= 0);

	estate.err_text = gettext_noop("during function entry");

	/*
	 * Set the magic variable FOUND to false
	 */
	exec_set_found(&estate, false);

	/*
	 * Let the instrumentation plugin peek at this function
	 */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_beg)
		((*plisql_plugin_ptr)->func_beg) (&estate, func);

	/*
	 * Now call the toplevel block of statements
	 */
	estate.err_text = NULL;
	rc = exec_toplevel_block(&estate, func->action);
	if (func->fn_inline_trigger)
	{
		/*
		 * An Oracle-style trigger has nothing to return.  The operation goes
		 * on with the row as the trigger left it.
		 */
		PLiSQL_rec *rec = TRIGGER_FIRED_BY_DELETE(trigdata->tg_event) ?
			rec_old : rec_new;

		estate.retval = ExpandedRecordGetRODatum(rec->erh);
		estate.retisnull = false;
		estate.rettype = RECORDOID;
	}
	else if (rc != PLISQL_RC_RETURN)
	{
		estate.err_text = NULL;
		ereport(ERROR,
				(errcode(ERRCODE_S_R_E_FUNCTION_EXECUTED_NO_RETURN_STATEMENT),
				 errmsg("control reached end of trigger procedure without RETURN")));
	}

	estate.err_text = gettext_noop("during function exit");

	if (estate.retisset)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("trigger procedure cannot return a set")));

	/*
	 * Check that the returned tuple structure has the same attributes, the
	 * relation that fired the trigger has. A per-statement trigger always
	 * needs to return NULL, so we ignore any return value the function itself
	 * produces (XXX: is this a good idea?)
	 *
	 * XXX This way it is possible, that the trigger returns a tuple where
	 * attributes don't have the correct atttypmod's length. It's up to the
	 * trigger's programmer to ensure that this doesn't happen. Jan
	 */
	if (estate.retisnull || !TRIGGER_FIRED_FOR_ROW(trigdata->tg_event))
		rettup = NULL;
	else
	{
		TupleDesc	retdesc;
		TupleConversionMap *tupmap;

		/* We assume exec_stmt_return verified that result is composite */
		Assert(type_is_rowtype(estate.rettype));

		/* We can special-case expanded records for speed */
		if (VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(estate.retval)))
		{
			ExpandedRecordHeader *erh = (ExpandedRecordHeader *) DatumGetEOHP(estate.retval);

			Assert(erh->er_magic == ER_MAGIC);

			/* Extract HeapTuple and TupleDesc */
			rettup = expanded_record_get_tuple(erh);
			Assert(rettup);
			retdesc = expanded_record_get_tupdesc(erh);

			if (retdesc != RelationGetDescr(trigdata->tg_relation))
			{
				/* check rowtype compatibility */
				tupmap = convert_tuples_by_position(retdesc,
													RelationGetDescr(trigdata->tg_relation),
													gettext_noop("returned row structure does not match the structure of the triggering table"));
				/* it might need conversion */
				if (tupmap)
					rettup = execute_attr_map_tuple(rettup, tupmap);
				/* no need to free map, we're about to return anyway */
			}

			/*
			 * Copy tuple to upper executor memory.  But if user just did
			 * "return new" or "return old" without changing anything, there's
			 * no need to copy; we can return the original tuple (which will
			 * save a few cycles in trigger.c as well as here).
			 */
			if (rettup != trigdata->tg_newtuple &&
				rettup != trigdata->tg_trigtuple)
				rettup = SPI_copytuple(rettup);
		}
		else
		{
			/* Convert composite datum to a HeapTuple and TupleDesc */
			HeapTupleData tmptup;

			retdesc = deconstruct_composite_datum(estate.retval, &tmptup);
			rettup = &tmptup;

			/* check rowtype compatibility */
			tupmap = convert_tuples_by_position(retdesc,
												RelationGetDescr(trigdata->tg_relation),
												gettext_noop("returned row structure does not match the structure of the triggering table"));
			/* it might need conversion */
			if (tupmap)
				rettup = execute_attr_map_tuple(rettup, tupmap);

			ReleaseTupleDesc(retdesc);
			/* no need to free map, we're about to return anyway */

			/* Copy tuple to upper executor memory */
			rettup = SPI_copytuple(rettup);
		}
	}

	/*
	 * Let the instrumentation plugin peek at this function
	 */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_end)
		((*plisql_plugin_ptr)->func_end) (&estate, func);

	/* Clean up any leftover temporary memory */
	plisql_destroy_econtext(&estate);
	exec_eval_cleanup(&estate);
	/* stmt_mcontext will be destroyed when function's main context is */

	/*
	 * Pop the error context stack
	 */
	error_context_stack = plerrcontext.previous;

	/*
	 * Return the trigger's result
	 */
	return rettup;
}

/*
 * The variables of a compound trigger, for one statement that fires it.
 */
typedef struct CompoundTriggerVars
{
	PLiSQL_function *func;		/* its use_count is 1 higher for this */
	PLiSQL_datum **datums;		/* all variables, like in an execstate */
	TupleDesc	tupdesc;		/* row type of the table of the trigger */
	List	   *partitions;		/* list of CompoundTriggerPartition */
	int			done_events;	/* events whose AFTER STATEMENT section ran */
	MemoryContextCallback callback;
}			CompoundTriggerVars;

/* How to convert the rows of a partition to those of the table, and back */
typedef struct CompoundTriggerPartition
{
	Oid			relid;
	TupleConversionMap *to_table;	/* or NULL if there is nothing to do */
	TupleConversionMap *from_table;
}			CompoundTriggerPartition;

static void
release_compound_trigger(void *arg)
{
	((CompoundTriggerVars *) arg)->func->use_count--;
}

/*
 * If a compound trigger has already run for the current statement, return the
 * compiled function that did.
 */
PLiSQL_function *
plisql_active_compound_trigger(Oid funcoid)
{
	CompoundTriggerState *state = GetCompoundTriggerState(funcoid, false);

	if (state == NULL || state->data == NULL)
		return NULL;
	return ((CompoundTriggerVars *) state->data)->func;
}

static CompoundTriggerPartition *
get_compound_trigger_partition(CompoundTriggerState *state, Relation rel)
{
	CompoundTriggerVars *vars = (CompoundTriggerVars *) state->data;
	CompoundTriggerPartition *result;
	MemoryContext oldcontext;
	TupleDesc	tupdesc;

	foreach_ptr(CompoundTriggerPartition, part, vars->partitions)
	{
		if (part->relid == RelationGetRelid(rel))
			return part;
	}

	oldcontext = MemoryContextSwitchTo(state->cxt);
	tupdesc = CreateTupleDescCopyConstr(RelationGetDescr(rel));
	result = palloc_object(CompoundTriggerPartition);
	result->relid = RelationGetRelid(rel);
	result->to_table = convert_tuples_by_name(tupdesc, vars->tupdesc);
	result->from_table = convert_tuples_by_name(vars->tupdesc, tupdesc);
	vars->partitions = lappend(vars->partitions, result);
	MemoryContextSwitchTo(oldcontext);

	return result;
}

/*
 * Run a section of a compound trigger.  Returns the new row if the section has
 * changed it, or NULL.
 */
static HeapTuple
exec_trigger_section(PLiSQL_execstate * estate, PLiSQL_stmt_block * section,
					 TriggerData *trigdata)
{
	PLiSQL_function *func = estate->func;
	CompoundTriggerState *state = GetCompoundTriggerState(func->fn_oid, false);
	CompoundTriggerVars *vars = (CompoundTriggerVars *) state->data;
	CompoundTriggerPartition *part = NULL;
	HeapTuple	trigtuple = trigdata->tg_trigtuple;
	HeapTuple	newtuple = trigdata->tg_newtuple;
	HeapTuple	rettup = NULL;
	PLiSQL_rec *rec_new = (PLiSQL_rec *) estate->datums[func->new_varno];
	PLiSQL_rec *rec_old = (PLiSQL_rec *) estate->datums[func->old_varno];

	estate->trigdata = trigdata;

	/* INSERTING etc. are about this event */
	for (int i = func->outer_ndatums; i < func->ndatums; i++)
	{
		PLiSQL_var *var = (PLiSQL_var *) estate->datums[i];

		if (func->datums[i]->dtype != PLISQL_DTYPE_PROMISE)
			continue;
		assign_simple_var(estate, var, (Datum) 0, true, false);
		var->promise = ((PLiSQL_var *) func->datums[i])->promise;
	}

	/* The rows of a partition have to look like those of the table. */
	if (TRIGGER_FIRED_FOR_ROW(trigdata->tg_event) &&
		RelationGetRelid(trigdata->tg_relation) != func->trigrefs->relid)
	{
		part = get_compound_trigger_partition(state, trigdata->tg_relation);
		if (part->to_table != NULL)
		{
			trigtuple = execute_attr_map_tuple(trigtuple, part->to_table);
			if (newtuple != NULL)
				newtuple = execute_attr_map_tuple(newtuple, part->to_table);
		}
	}

	rec_new->erh = make_expanded_record_from_tupdesc(vars->tupdesc,
													 CurrentMemoryContext);
	rec_old->erh = make_expanded_record_from_exprecord(rec_new->erh,
													   CurrentMemoryContext);
	set_trigger_rows(rec_new, rec_old, trigdata->tg_event,
					 trigtuple, newtuple, vars->tupdesc);
	rec_new->trigrec = (TRIGGER_FIRED_BEFORE(trigdata->tg_event) &&
						!TRIGGER_FIRED_BY_DELETE(trigdata->tg_event)) ?
		PLISQL_TRIGREC_NEW : PLISQL_TRIGREC_NEW_READONLY;

	exec_set_found(estate, false);

	estate->err_text = NULL;
	(void) exec_toplevel_block(estate, section);
	estate->err_text = gettext_noop("during function exit");

	if (TRIGGER_FIRED_FOR_ROW(trigdata->tg_event) &&
		rec_new->trigrec == PLISQL_TRIGREC_NEW)
	{
		rettup = expanded_record_get_tuple(rec_new->erh);
		if (rettup == trigtuple || rettup == newtuple)
			rettup = NULL;
		else if (part != NULL && part->from_table != NULL)
			rettup = execute_attr_map_tuple(rettup, part->from_table);
	}

	/* These were only for this call; let nobody find the pointers later. */
	rec_new->erh = NULL;
	rec_old->erh = NULL;

	return rettup;
}

/*
 * Run the section of a compound trigger for an event.
 *
 * The variables that the trigger declares outside its sections live as long as
 * the statement that fires it, and each execution of a statement has its own,
 * also when a trigger runs a statement that fires the same trigger.  So they
 * are not in the memory of this call, but in the CompoundTriggerState.  They
 * are initialized before the first section runs.
 *
 * A cascading foreign key can make changes after the AFTER STATEMENT section
 * ran.  These count as another statement.
 */
static HeapTuple
plisql_exec_compound_trigger(PLiSQL_function * func, TriggerData *trigdata)
{
	CompoundTriggerState *state = GetCompoundTriggerState(func->fn_oid, true);
	CompoundTriggerVars *vars = (CompoundTriggerVars *) state->data;
	int			event = 1 << (trigdata->tg_event & TRIGGER_EVENT_OPMASK);
	PLiSQL_execstate estate;
	ErrorContextCallback plerrcontext;
	PLiSQL_stmt_block *section;
	HeapTuple	rettup;
	bool		restarted = false;

	if (vars != NULL && (vars->done_events & event) != 0)
	{
		state->data = vars = NULL;
		MemoryContextReset(state->cxt);
		restarted = true;
	}

	/*
	 * Setup the execution state
	 */
	plisql_estate_setup(&estate, func, NULL, NULL, NULL);
	estate.trigdata = trigdata;
	enter_routine(&estate, NULL);
	estate.datum_context = state->cxt;

	plerrcontext.callback = plisql_exec_error_callback;
	plerrcontext.arg = &estate;
	plerrcontext.previous = error_context_stack;
	error_context_stack = &plerrcontext;

	estate.err_text = gettext_noop("during initialization of execution state");
	if (vars == NULL)
	{
		MemoryContext oldcontext = MemoryContextSwitchTo(state->cxt);

		vars = palloc0_object(CompoundTriggerVars);
		vars->func = func;
		func->use_count++;
		vars->callback.func = release_compound_trigger;
		vars->callback.arg = vars;
		MemoryContextRegisterResetCallback(state->cxt, &vars->callback);

		vars->tupdesc =
			lookup_rowtype_tupdesc_copy(get_rel_type_id(func->trigrefs->relid),
										-1);
		copy_plisql_datums(&estate, func);
		vars->datums = estate.datums;
		state->data = vars;
		MemoryContextSwitchTo(oldcontext);

		exec_init_block_variables(&estate, func->action);
	}
	else
		estate.datums = vars->datums;
	Assert(vars->func == func);

	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_beg)
		((*plisql_plugin_ptr)->func_beg) (&estate, func);

	/* The executor fires BEFORE STATEMENT triggers only once. */
	if (restarted)
	{
		TriggerData before = {0};

		before.type = T_TriggerData;
		before.tg_event = (trigdata->tg_event & TRIGGER_EVENT_OPMASK) |
			TRIGGER_EVENT_BEFORE;
		before.tg_relation = trigdata->tg_relation;
		before.tg_trigger = trigdata->tg_trigger;
		before.tg_updatedcols = trigdata->tg_updatedcols;
		section = plisql_get_trigger_section(func, before.tg_event);
		if (section != NULL && !(TRIGGER_FIRED_BEFORE(trigdata->tg_event) &&
								 TRIGGER_FIRED_FOR_STATEMENT(trigdata->tg_event)))
			(void) exec_trigger_section(&estate, section, &before);
	}

	section = plisql_get_trigger_section(func, trigdata->tg_event);
	if (section == NULL)
		elog(ERROR, "trigger function %u has no section for event %u",
			 func->fn_oid, trigdata->tg_event);
	rettup = exec_trigger_section(&estate, section, trigdata);

	if (TRIGGER_FIRED_AFTER(trigdata->tg_event) &&
		TRIGGER_FIRED_FOR_STATEMENT(trigdata->tg_event))
		vars->done_events |= event;

	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_end)
		((*plisql_plugin_ptr)->func_end) (&estate, func);

	/* Clean up any leftover temporary memory */
	plisql_destroy_econtext(&estate);
	exec_eval_cleanup(&estate);

	error_context_stack = plerrcontext.previous;

	/*
	 * Nothing is returned for a statement, and for a row the one that the
	 * operation goes on with.
	 */
	if (!TRIGGER_FIRED_FOR_ROW(trigdata->tg_event))
		return NULL;
	if (rettup != NULL)
		return SPI_copytuple(rettup);
	return TRIGGER_FIRED_BY_UPDATE(trigdata->tg_event) ?
		trigdata->tg_newtuple : trigdata->tg_trigtuple;
}

/* ----------
 * plisql_exec_event_trigger		Called by the call handler for
 *				event trigger execution.
 * ----------
 */
void
plisql_exec_event_trigger(PLiSQL_function * func, EventTriggerData *trigdata)
{
	PLiSQL_execstate estate;
	ErrorContextCallback plerrcontext;
	int			rc;

	/*
	 * Setup the execution state
	 */
	plisql_estate_setup(&estate, func, NULL, NULL, NULL);
	enter_routine(&estate, NULL);
	estate.evtrigdata = trigdata;

	/*
	 * Setup error traceback support for ereport()
	 */
	plerrcontext.callback = plisql_exec_error_callback;
	plerrcontext.arg = &estate;
	plerrcontext.previous = error_context_stack;
	error_context_stack = &plerrcontext;

	/*
	 * Make local execution copies of all the datums
	 */
	estate.err_text = gettext_noop("during initialization of execution state");
	copy_plisql_datums(&estate, func);

	estate.err_text = gettext_noop("during function entry");

	/*
	 * Set the magic variable FOUND to false
	 */
	exec_set_found(&estate, false);

	/*
	 * Let the instrumentation plugin peek at this function
	 */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_beg)
		((*plisql_plugin_ptr)->func_beg) (&estate, func);

	/*
	 * Now call the toplevel block of statements
	 */
	estate.err_text = NULL;
	rc = exec_toplevel_block(&estate, func->action);
	if (rc != PLISQL_RC_RETURN && !func->fn_inline_trigger)
	{
		estate.err_text = NULL;
		ereport(ERROR,
				(errcode(ERRCODE_S_R_E_FUNCTION_EXECUTED_NO_RETURN_STATEMENT),
				 errmsg("control reached end of trigger procedure without RETURN")));
	}

	estate.err_text = gettext_noop("during function exit");

	/*
	 * Let the instrumentation plugin peek at this function
	 */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->func_end)
		((*plisql_plugin_ptr)->func_end) (&estate, func);

	/* Clean up any leftover temporary memory */
	plisql_destroy_econtext(&estate);
	exec_eval_cleanup(&estate);
	/* stmt_mcontext will be destroyed when function's main context is */

	/*
	 * Pop the error context stack
	 */
	error_context_stack = plerrcontext.previous;
}

/*
 * If func belongs to a package, return its package-qualified name for use in
 * error context messages.  Package members are rendered as
 * "schema"."package".funcname, while the package initialization block is
 * rendered as just "schema"."package".  Otherwise return NULL.
 *
 * A package member's fn_signature is only ever the bare routine name (see
 * quote_qualified_identifier(NULL, funcname) in
 * plisql_build_subproc_function_internal()), because nothing else about the
 * package is known at parse time of that string. But the compiler already
 * resolved and attached the owning package's PackageCacheItem to the
 * function (func->item, set in pl_subproc_function.c), so we can look the
 * package up by oid here instead of ever needing to search package body
 * source text for a matching declaration. Callers that walk
 * PG_EXCEPTION_CONTEXT (e.g. contrib/pg_owa_util's who_called_me) benefit
 * directly: the package identity is now in the text they already parse.
 */
static char *
plisql_package_qualified_signature(PLiSQL_function * func)
{
	HeapTuple	pkgTup;
	Form_pg_package pkgStruct;
	char	   *nspname;
	char	   *pkgqual;
	char	   *result;

	if (func->item == NULL)
		return NULL;

	pkgTup = SearchSysCache1(PKGOID, ObjectIdGetDatum(func->item->pkey));
	if (!HeapTupleIsValid(pkgTup))
		return NULL;			/* package concurrently dropped; fall back */

	pkgStruct = (Form_pg_package) GETSTRUCT(pkgTup);
	nspname = get_namespace_name(pkgStruct->pkgnamespace);
	if (nspname == NULL)
	{
		ReleaseSysCache(pkgTup);
		return NULL;			/* namespace concurrently dropped */
	}

	pkgqual = quote_qualified_identifier(nspname, NameStr(pkgStruct->pkgname));
	ReleaseSysCache(pkgTup);
	pfree(nspname);

	/* The package initialization block is represented by package->source. */
	if (func == &((PLiSQL_package *) func->item->source)->source)
		result = pstrdup(pkgqual);
	else
		result = psprintf("%s.%s", pkgqual, func->fn_signature);
	pfree(pkgqual);

	return result;
}

/*
 * A failed conversion is VALUE_ERROR in PL/SQL, but INVALID_NUMBER or an error
 * of its own if it happens in an SQL statement.  The functions that convert
 * values report the error for SQL, so change it if it comes from an expression
 * of PL/iSQL or from the assignment of a result to a variable.
 */
static void
report_value_error(PLiSQL_execstate * estate)
{
	const char *message;

	/* Only the innermost routine knows, the others pass the error on. */
	for (ErrorContextCallback *cb = error_context_stack; cb != NULL; cb = cb->previous)
	{
		if (cb->callback == plisql_exec_error_callback)
		{
			if (cb->arg != (void *) estate)
				return;
			break;
		}
	}

	if (estate->err_stmt != NULL && estate->err_var == NULL)
	{
		switch (estate->err_stmt->cmd_type)
		{
			case PLISQL_STMT_RAISE:
				return;
			case PLISQL_STMT_EXECSQL:
			case PLISQL_STMT_DYNEXECUTE:
			case PLISQL_STMT_FORALL:
			case PLISQL_STMT_FORS:
			case PLISQL_STMT_FORC:
			case PLISQL_STMT_DYNFORS:
			case PLISQL_STMT_OPEN:
			case PLISQL_STMT_FETCH:
			case PLISQL_STMT_PERFORM:
			case PLISQL_STMT_RETURN_QUERY:
				if (!estate->in_cast)
					return;
				break;
			default:
				break;
		}
	}

	(void) ora_message_errnum(geterrmessage(), &message);
	errmsg("ORA-06502: PL/SQL: numeric or value error: %s",
		   message ? pstrdup(message) : "");
}

/*
 * error context callback to let us supply a call-stack traceback
 */
static void
plisql_exec_error_callback(void *arg)
{
	PLiSQL_execstate *estate = (PLiSQL_execstate *) arg;
	int			err_lineno;
	char	   *funcname;
	char	   *qualified_funcname;

	if (geterrcode() == ERRCODE_INVALID_TEXT_REPRESENTATION)
		report_value_error(estate);

	/*
	 * If err_var is set, report the variable's declaration line number.
	 * Otherwise, if err_stmt is set, report the err_stmt's line number.  When
	 * err_stmt is not set, we're in function entry/exit, or some such place
	 * not attached to a specific line number.
	 */
	if (estate->err_var != NULL)
		err_lineno = estate->err_var->lineno;
	else if (estate->err_stmt != NULL)
		err_lineno = estate->err_stmt->lineno;
	else
		err_lineno = 0;

	/*
	 * qualified_funcname, when non-NULL, is a fresh palloc'd string we own
	 * and must free below; the fn_signature fallback is borrowed from the
	 * long-lived function cache and must never be freed.
	 */
	qualified_funcname = plisql_package_qualified_signature(estate->func);
	funcname = qualified_funcname != NULL ? qualified_funcname : estate->func->fn_signature;

	if (estate->err_text != NULL)
	{
		/*
		 * We don't expend the cycles to run gettext() on err_text unless we
		 * actually need it.  Therefore, places that set up err_text should
		 * use gettext_noop() to ensure the strings get recorded in the
		 * message dictionary.
		 *
		 * If both err_text and err_stmt are set, use the err_text as
		 * description, but report the err_stmt's line number.  When err_stmt
		 * is not set, we're in function entry/exit, or some such place not
		 * attached to a specific line number.
		 */
		if (err_lineno > 0)
		{
			/*
			 * translator: last %s is a phrase such as "during statement block
			 * local variable initialization"
			 */
			errcontext("PL/iSQL function %s line %d %s",
					   funcname,
					   err_lineno,
					   _(estate->err_text));
		}
		else
		{
			/*
			 * translator: last %s is a phrase such as "while storing call
			 * arguments into local variables"
			 */
			errcontext("PL/iSQL function %s %s",
					   funcname,
					   _(estate->err_text));
		}
	}
	else if (estate->err_stmt != NULL)
	{
		/* translator: last %s is a plisql statement type name */
		errcontext("PL/iSQL function %s line %d at %s",
				   funcname,
				   err_lineno,
				   plisql_stmt_typename(estate->err_stmt));
	}
	else
		errcontext("PL/iSQL function %s",
				   funcname);

	if (qualified_funcname != NULL)
		pfree(qualified_funcname);
}

/*
 * error context callback used for "SELECT simple-expr INTO var"
 *
 * This should match the behavior of spi.c's _SPI_error_callback(),
 * so that the construct still reports errors the same as it did
 * before we optimized it with the simple-expression code path.
 */
static void
plisql_execsql_error_callback(void *arg)
{
	PLiSQL_expr *expr = (PLiSQL_expr *) arg;
	const char *query = expr->query;
	int			syntaxerrposition;

	/*
	 * If there is a syntax error position, convert to internal syntax error;
	 * otherwise treat the query as an item of context stack
	 */
	syntaxerrposition = geterrposition();
	if (syntaxerrposition > 0)
	{
		errposition(0);
		internalerrposition(syntaxerrposition);
		internalerrquery(query);
	}
	else
	{
		errcontext("SQL statement \"%s\"", query);
	}
}


/*
 * Find the activation that a variable belongs to: that of the executing
 * function or, for a variable of an enclosing routine, the one in the chain of
 * outer activations.  This is not meaningful for the variables of a package.
 */
static PLiSQL_execstate *
plisql_datum_owner(PLiSQL_execstate * estate, PLiSQL_datum * datum)
{
	while (datum->dno < estate->func->outer_ndatums &&
		   estate->outer_estate != NULL)
		estate = estate->outer_estate;
	return estate;
}

/*
 * The memory context for the value of a variable.  It has to live as long as
 * the variable, which can be longer than the executing function.
 */
static MemoryContext
plisql_datum_context(PLiSQL_execstate * estate, PLiSQL_datum * datum)
{
	if (OidIsValid(datum->pkgoid))
		return plisql_get_relevantContext(datum->pkgoid,
										  estate->datum_context);
	return plisql_datum_owner(estate, datum)->datum_context;
}

/* ----------
 * Support function for initializing local execution variables
 *
 * Each activation has its own copy of what the function declares.  Variables
 * of a package or an enclosing routine are shared.
 * ----------
 */
static void
copy_plisql_datums(PLiSQL_execstate * estate,
				   PLiSQL_function * func)
{
	int			ndatums = estate->ndatums;
	int			nshared = func->outer_ndatums;
	PLiSQL_datum **indatums;
	PLiSQL_datum **outdatums;
	char	   *workspace;
	char	   *ws_next;
	int			i;

	/* Allocate local datum-pointer array */
	estate->datums = palloc_array(PLiSQL_datum *, ndatums);

	/* All variables of a package are its state */
	if (plisql_is_package_body(func))
	{
		memcpy(estate->datums, func->datums, ndatums * sizeof(PLiSQL_datum *));
		return;
	}

	/*
	 * The datums of the enclosing scopes.  Some of these belong to other
	 * routines of a package or an enclosing routine, but nothing in func
	 * refers to those.
	 */
	if (estate->outer_estate != NULL)
	{
		Assert(nshared <= estate->outer_estate->ndatums);
		memcpy(estate->datums, estate->outer_estate->datums,
			   nshared * sizeof(PLiSQL_datum *));
	}
	else
	{
		for (i = 0; i < nshared; i++)
		{
			PLiSQL_datum *datum = func->datums[i];

			if (datum->dtype == PLISQL_DTYPE_REC && OidIsValid(datum->pkgoid))
				datum = get_package_datum_bydno(estate, datum->pkgoid, i);
			estate->datums[i] = datum;
		}
	}

	/* FOUND is declared by the outermost scope, but each routine has its own */
	if (nshared > 0)
	{
		PLiSQL_var *found = palloc_object(PLiSQL_var);

		memcpy(found, estate->datums[estate->found_varno], sizeof(PLiSQL_var));
		estate->datums[estate->found_varno] = (PLiSQL_datum *) found;
	}

	/*
	 * To reduce palloc overhead, we make a single palloc request for all the
	 * space needed for locally-instantiated datums.
	 */
	workspace = palloc(func->copiable_size);
	ws_next = workspace;

	/* Fill datum-pointer array, copying datums into workspace as needed */
	indatums = func->datums;
	outdatums = estate->datums;
	for (i = nshared; i < ndatums; i++)
	{
		PLiSQL_datum *indatum = indatums[i];
		PLiSQL_datum *outdatum;

		/* This must agree with plisql_finish_datums on what is copiable */
		switch (indatum->dtype)
		{
			case PLISQL_DTYPE_VAR:
			case PLISQL_DTYPE_PROMISE:
				outdatum = (PLiSQL_datum *) ws_next;
				memcpy(outdatum, indatum, sizeof(PLiSQL_var));

				/*
				 * The copy must not inherit a collection pointer: memcpy
				 * would leave two PLiSQL_var structs pointing at one
				 * expanded collection, and whichever was assigned to first
				 * would free an object the other still holds.  A local
				 * collection variable starts each execution with no
				 * representation and builds one on first assignment.
				 * Variables of a package or an enclosing routine are shared
				 * by reference and do not come through here.
				 */
				((PLiSQL_var *) outdatum)->collection = NULL;
				((PLiSQL_var *) outdatum)->collection_flat_valid = false;
				ws_next += MAXALIGN(sizeof(PLiSQL_var));
				break;

			case PLISQL_DTYPE_REC:
				outdatum = (PLiSQL_datum *) ws_next;
				memcpy(outdatum, indatum, sizeof(PLiSQL_rec));
				ws_next += MAXALIGN(sizeof(PLiSQL_rec));
				break;

			case PLISQL_DTYPE_ROW:
			case PLISQL_DTYPE_RECFIELD:

				/*
				 * These datum records are read-only at runtime, so no need to
				 * copy them (well, RECFIELD contains cached data, but we'd
				 * just as soon centralize the caching anyway).
				 */
				outdatum = indatum;
				break;

			case PLISQL_DTYPE_PACKAGE_DATUM:

				/*
				 * package is a reference, so we don't copy it
				 */
				outdatum = indatum;
				break;

			case PLISQL_DTYPE_EXCEPTION:

				/*
				 * Exception variables - nothing to do
				 */
				outdatum = indatum;
				break;



			default:
				elog(ERROR, "unrecognized dtype: %d", indatum->dtype);
				outdatum = NULL;	/* keep compiler quiet */
				break;
		}

		outdatums[i] = outdatum;
	}

	Assert(ws_next == workspace + func->copiable_size);
}

/*
 * If the variable has an armed "promise", compute the promised value
 * and assign it to the variable.
 * The assignment automatically disarms the promise.
 */
static void
plisql_fulfill_promise(PLiSQL_execstate * estate,
					   PLiSQL_var * var)
{
	MemoryContext oldcontext;

	if (var->promise == PLISQL_PROMISE_NONE)
		return;					/* nothing to do */

	/* In a subprogram of a trigger, the trigger has the data */
	estate = plisql_datum_owner(estate, (PLiSQL_datum *) var);

	/*
	 * This will typically be invoked in a short-lived context such as the
	 * mcontext.  We must create variable values in the estate's datum
	 * context.  This quick-and-dirty solution risks leaking some additional
	 * cruft there, but since any one promise is honored at most once per
	 * function call, it's probably not worth being more careful.
	 */
	oldcontext = MemoryContextSwitchTo(estate->datum_context);

	switch (var->promise)
	{
		case PLISQL_PROMISE_TG_NAME:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  DirectFunctionCall1(namein,
												  CStringGetDatum(estate->trigdata->tg_trigger->tgname)),
							  false, true);
			break;

		case PLISQL_PROMISE_TG_WHEN:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			if (TRIGGER_FIRED_BEFORE(estate->trigdata->tg_event))
				assign_text_var(estate, var, "BEFORE");
			else if (TRIGGER_FIRED_AFTER(estate->trigdata->tg_event))
				assign_text_var(estate, var, "AFTER");
			else if (TRIGGER_FIRED_INSTEAD(estate->trigdata->tg_event))
				assign_text_var(estate, var, "INSTEAD OF");
			else
				elog(ERROR, "unrecognized trigger execution time: not BEFORE, AFTER, or INSTEAD OF");
			break;

		case PLISQL_PROMISE_TG_LEVEL:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			if (TRIGGER_FIRED_FOR_ROW(estate->trigdata->tg_event))
				assign_text_var(estate, var, "ROW");
			else if (TRIGGER_FIRED_FOR_STATEMENT(estate->trigdata->tg_event))
				assign_text_var(estate, var, "STATEMENT");
			else
				elog(ERROR, "unrecognized trigger event type: not ROW or STATEMENT");
			break;

		case PLISQL_PROMISE_TG_OP:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			if (TRIGGER_FIRED_BY_INSERT(estate->trigdata->tg_event))
				assign_text_var(estate, var, "INSERT");
			else if (TRIGGER_FIRED_BY_UPDATE(estate->trigdata->tg_event))
				assign_text_var(estate, var, "UPDATE");
			else if (TRIGGER_FIRED_BY_DELETE(estate->trigdata->tg_event))
				assign_text_var(estate, var, "DELETE");
			else if (TRIGGER_FIRED_BY_TRUNCATE(estate->trigdata->tg_event))
				assign_text_var(estate, var, "TRUNCATE");
			else
				elog(ERROR, "unrecognized trigger action: not INSERT, DELETE, UPDATE, or TRUNCATE");
			break;

		case PLISQL_PROMISE_TG_RELID:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  ObjectIdGetDatum(estate->trigdata->tg_relation->rd_id),
							  false, false);
			break;

		case PLISQL_PROMISE_TG_TABLE_NAME:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  DirectFunctionCall1(namein,
												  CStringGetDatum(RelationGetRelationName(estate->trigdata->tg_relation))),
							  false, true);
			break;

		case PLISQL_PROMISE_TG_TABLE_SCHEMA:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  DirectFunctionCall1(namein,
												  CStringGetDatum(get_namespace_name(RelationGetNamespace(estate->trigdata->tg_relation)))),
							  false, true);
			break;

		case PLISQL_PROMISE_TG_NARGS:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  Int16GetDatum(estate->trigdata->tg_trigger->tgnargs),
							  false, false);
			break;

		case PLISQL_PROMISE_TG_ARGV:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			if (estate->trigdata->tg_trigger->tgnargs > 0)
			{
				/*
				 * For historical reasons, tg_argv[] subscripts start at zero
				 * not one.  So we can't use construct_array().
				 */
				int			nelems = estate->trigdata->tg_trigger->tgnargs;
				Datum	   *elems;
				int			dims[1];
				int			lbs[1];
				int			i;

				elems = palloc_array(Datum, nelems);
				for (i = 0; i < nelems; i++)
					elems[i] = CStringGetTextDatum(estate->trigdata->tg_trigger->tgargs[i]);
				dims[0] = nelems;
				lbs[0] = 0;

				assign_simple_var(estate, var,
								  PointerGetDatum(construct_md_array(elems, NULL,
																	 1, dims, lbs,
																	 TEXTOID,
																	 -1, false, TYPALIGN_INT)),
								  false, true);
			}
			else
			{
				assign_simple_var(estate, var, (Datum) 0, true, false);
			}
			break;

		case PLISQL_PROMISE_TG_EVENT:
			if (estate->evtrigdata == NULL)
				elog(ERROR, "event trigger promise is not in an event trigger function");
			assign_text_var(estate, var, estate->evtrigdata->event);
			break;

		case PLISQL_PROMISE_TG_TAG:
			if (estate->evtrigdata == NULL)
				elog(ERROR, "event trigger promise is not in an event trigger function");
			assign_text_var(estate, var, GetCommandTagName(estate->evtrigdata->tag));
			break;

		case PLISQL_PROMISE_INSERTING:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  BoolGetDatum(TRIGGER_FIRED_BY_INSERT(estate->trigdata->tg_event)),
							  false, false);
			break;

		case PLISQL_PROMISE_UPDATING:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  BoolGetDatum(TRIGGER_FIRED_BY_UPDATE(estate->trigdata->tg_event)),
							  false, false);
			break;

		case PLISQL_PROMISE_DELETING:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  BoolGetDatum(TRIGGER_FIRED_BY_DELETE(estate->trigdata->tg_event)),
							  false, false);
			break;

		case PLISQL_PROMISE_UPDATED_COLUMNS:
			if (estate->trigdata == NULL)
				elog(ERROR, "trigger promise is not in a trigger function");
			assign_simple_var(estate, var,
							  plisql_trigger_updated_columns(estate->trigdata),
							  false, true);
			break;

		default:
			elog(ERROR, "unrecognized promise type: %d", var->promise);
	}

	MemoryContextSwitchTo(oldcontext);
}

/*
 * Create a memory context for statement-lifespan variables, if we don't
 * have one already.  It will be a child of stmt_mcontext_parent, which is
 * either the function's main context or a pushed-down outer stmt_mcontext.
 */
static MemoryContext
get_stmt_mcontext(PLiSQL_execstate * estate)
{
	if (estate->stmt_mcontext == NULL)
	{
		estate->stmt_mcontext =
			AllocSetContextCreate(estate->stmt_mcontext_parent,
								  "PLiSQL per-statement data",
								  ALLOCSET_DEFAULT_SIZES);
	}
	return estate->stmt_mcontext;
}

/*
 * Push down the current stmt_mcontext so that called statements won't use it.
 * This is needed by statements that have statement-lifespan data and need to
 * preserve it across some inner statements.  The caller should eventually do
 * pop_stmt_mcontext().
 */
static void
push_stmt_mcontext(PLiSQL_execstate * estate)
{
	/* Should have done get_stmt_mcontext() first */
	Assert(estate->stmt_mcontext != NULL);
	/* Assert we've not messed up the stack linkage */
	Assert(MemoryContextGetParent(estate->stmt_mcontext) == estate->stmt_mcontext_parent);
	/* Push it down to become the parent of any nested stmt mcontext */
	estate->stmt_mcontext_parent = estate->stmt_mcontext;
	/* And make it not available for use directly */
	estate->stmt_mcontext = NULL;
}

/*
 * Undo push_stmt_mcontext().  We assume this is done just before or after
 * resetting the caller's stmt_mcontext; since that action will also delete
 * any child contexts, there's no need to explicitly delete whatever context
 * might currently be estate->stmt_mcontext.
 */
static void
pop_stmt_mcontext(PLiSQL_execstate * estate)
{
	/* We need only pop the stack */
	estate->stmt_mcontext = estate->stmt_mcontext_parent;
	estate->stmt_mcontext_parent = MemoryContextGetParent(estate->stmt_mcontext);
}


/*
 * Subroutine for exec_stmt_block: does any condition in the condition list
 * match the current exception?
 */
static bool
exception_matches_conditions(ErrorData *edata, PLiSQL_condition * cond)
{
	int			errnum = plisql_message_errnum(edata);

	for (; cond != NULL; cond = cond->next)
	{
		int			sqlerrstate = cond->sqlerrstate;

		/*
		 * OTHERS matches everything *except* query-canceled and
		 * assert-failure.  If you're foolish enough, you can match those
		 * explicitly.
		 */
		if (sqlerrstate == PLISQL_OTHERS)
		{
			if (edata->sqlerrcode != ERRCODE_QUERY_CANCELED &&
				edata->sqlerrcode != ERRCODE_ASSERT_FAILURE)
				return true;
		}
		/* The number in the message is more precise than the SQLSTATE */
		else if (cond->errnum != 0 && errnum != 0)
		{
			if (cond->errnum == errnum)
				return true;
		}
		/* Exact match? */
		else if (edata->sqlerrcode == sqlerrstate)
		{
			if (cond->exception_id == 0 ||
				cond->exception_id == edata->ora_exception_id)
				return true;
		}
		/* Category match? */
		else if (ERRCODE_IS_CATEGORY(sqlerrstate) &&
				 ERRCODE_TO_CATEGORY(edata->sqlerrcode) == sqlerrstate)
			return true;
	}
	return false;
}


/*
 * Is this the error that PIPE ROW made because the caller needs no more rows?
 */
static bool
is_no_data_needed(PLiSQL_execstate * estate, ErrorData *edata)
{
	return estate->rows_done &&
		edata->sqlerrcode == errnum_to_oracle_class_sqlstate(ERRNUM_NO_DATA_NEEDED);
}

/*
 * If a block or routine ended with RETURN, we may need to copy the return
 * value out of the eval_context of a subtransaction that is about to end.  We
 * can avoid a physical copy if the value happens to be a R/W expanded object.
 */
static void
keep_return_value(PLiSQL_execstate * estate, int rc)
{
	if (rc == PLISQL_RC_RETURN &&
		!estate->retisset &&
		!estate->retisnull)
	{
		int16		resTypLen;
		bool		resTypByVal;

		get_typlenbyval(estate->rettype, &resTypLen, &resTypByVal);
		estate->retval = datumTransfer(estate->retval,
									   resTypByVal, resTypLen);
	}
}

/* ----------
 * exec_toplevel_block			Execute the toplevel block
 *
 * This is intentionally equivalent to executing exec_stmts() with a
 * list consisting of the one statement.  One tiny difference is that
 * we do not bother to save the entry value of estate->err_stmt;
 * that's assumed to be NULL.
 * ----------
 */
static int
exec_toplevel_block(PLiSQL_execstate * estate, PLiSQL_stmt_block * block)
{
	int			rc;

	estate->err_stmt = (PLiSQL_stmt *) block;

	/* Let the plugin know that we are about to execute this statement */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->stmt_beg)
		((*plisql_plugin_ptr)->stmt_beg) (estate, (PLiSQL_stmt *) block);

	CHECK_FOR_INTERRUPTS();

	rc = exec_stmt_block(estate, block);

	/* After an error, this is done by the block that handles it */
	if (unlikely(plisql_has_savepoints(estate)) &&
		(rc != PLISQL_RC_BULK_ERROR ||
		 is_no_data_needed(estate, estate->bulk_error)))
	{
		keep_return_value(estate, rc);
		plisql_end_savepoints(estate);
	}

	/* Let the plugin know that we have finished executing this statement */
	if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->stmt_end)
		((*plisql_plugin_ptr)->stmt_end) (estate, (PLiSQL_stmt *) block);

	/*
	 * No handler for the error of a FORALL: now it is an ordinary one.  But a
	 * pipelined function that is not needed any more just ends.
	 */
	if (rc == PLISQL_RC_BULK_ERROR)
	{
		if (!is_no_data_needed(estate, estate->bulk_error))
			ReThrowError(estate->bulk_error);
		rc = PLISQL_RC_RETURN;
	}

	estate->err_stmt = NULL;

	return rc;
}


/*
 * Errors in an error stack below the one that is being handled, or on their way
 * to a handler: an error that is raised in a handler doesn't replace the one
 * that the handler is for.  This is only for DBMS_UTILITY.  Each list has its
 * own memory context.
 */
typedef struct PLiSQL_former_error
{
	MemoryContext context;
	char	   *text;
	char	   *backtrace;
	bool		with_handler;	/* has it left the routine with its handler? */
	struct PLiSQL_former_error *next;
} PLiSQL_former_error;

/*
 * Those of an error that leaves an exception handler.  If nothing in PL/iSQL
 * handles it, this stays behind, so remember which error it is.
 */
static struct
{
	bool		valid;
	int			sqlerrcode;
	char	   *message;
	PLiSQL_execstate *estate;	/* the routine with the handler */
	PLiSQL_former_error *former;
}			escaping_error;

static void
free_former_errors(PLiSQL_former_error *former)
{
	if (former != NULL)
		MemoryContextDelete(former->context);
}

/*
 * Make a copy of a list, with the error that is being handled in front of it if
 * that is not NULL.
 */
static PLiSQL_former_error *
copy_former_errors(const ErrorData *error, bool with_handler,
				   const PLiSQL_former_error *former)
{
	MemoryContext context;
	MemoryContext oldcontext;
	PLiSQL_former_error *result = NULL;
	PLiSQL_former_error **last = &result;

	if (error == NULL && former == NULL)
		return NULL;

	context = AllocSetContextCreate(TopMemoryContext, "PL/iSQL former errors",
									ALLOCSET_SMALL_SIZES);
	oldcontext = MemoryContextSwitchTo(context);
	if (error != NULL)
	{
		*last = palloc0_object(PLiSQL_former_error);
		(*last)->context = context;
		(*last)->text = plisql_error_stack_text(error);
		(*last)->backtrace = plisql_get_current_exception_context();
		(*last)->with_handler = with_handler;
		last = &(*last)->next;
	}
	for (; former != NULL; former = former->next)
	{
		*last = palloc0_object(PLiSQL_former_error);
		(*last)->context = context;
		(*last)->text = pstrdup(former->text);
		(*last)->backtrace = former->backtrace ? pstrdup(former->backtrace) : NULL;
		(*last)->with_handler = former->with_handler;
		last = &(*last)->next;
	}
	MemoryContextSwitchTo(oldcontext);

	return result;
}

/*
 * Forget the error that has left a handler.  When PL/iSQL runs something again,
 * somebody else has got it, such as the client or PL/pgSQL.
 */
static void
forget_escaping_error(void)
{
	if (!escaping_error.valid)
		return;
	escaping_error.valid = false;
	pfree(escaping_error.message);
	free_former_errors(escaping_error.former);
}

/* Is this the error that has left a handler? */
static bool
is_escaping_error(const ErrorData *edata)
{
	return escaping_error.valid &&
		escaping_error.sqlerrcode == edata->sqlerrcode &&
		strcmp(escaping_error.message, edata->message ? edata->message : "") == 0;
}

/* Remember what belongs to an error that leaves a handler. */
static void
set_escaping_error(PLiSQL_execstate * estate, const ErrorData *edata,
				   PLiSQL_former_error *former)
{
	forget_escaping_error();
	escaping_error.message =
		MemoryContextStrdup(TopMemoryContext, edata->message ? edata->message : "");
	escaping_error.sqlerrcode = edata->sqlerrcode;
	escaping_error.estate = estate;
	escaping_error.former = former;
	escaping_error.valid = true;
}

/*
 * Get the errors below one that a handler of the routine is for.  The caller has
 * to free them.  *from_handler tells whether it has left a handler there.
 */
static PLiSQL_former_error *
get_former_errors(PLiSQL_execstate * estate, const ErrorData *edata,
				  bool *from_handler)
{
	PLiSQL_former_error *former;

	*from_handler = false;
	if (is_escaping_error(edata))
	{
		*from_handler = escaping_error.estate == estate;
		former = escaping_error.former;
		pfree(escaping_error.message);
		escaping_error.valid = false;
		return former;
	}

	/* The block can be in a handler itself, or be called by one. */
	if (plisql_routine_state.error == NULL || exception_handling_estate == NULL ||
		exception_handling_estate->cur_error == NULL ||
		plisql_replaces_former_errors(edata))
		return NULL;
	return copy_former_errors(exception_handling_estate->cur_error,
							  exception_handling_estate->cur_from_handler,
							  exception_handling_estate->cur_former);
}

/*
 * An error leaves the handler for "handled", by the way of PG_CATCH.
 */
static void
handler_has_failed(PLiSQL_execstate * estate, ErrorData *handled)
{
	/* FreeErrorData() doesn't free all of the copy */
	MemoryContext context = AllocSetContextCreate(TopMemoryContext, "PL/iSQL error",
												  ALLOCSET_SMALL_SIZES);
	MemoryContext oldcontext = MemoryContextSwitchTo(context);
	ErrorData  *edata = CopyErrorData();

	/* If it was raised again, or comes out of a handler in here, we know it. */
	estate->cur_error = handled;
	if (!is_escaping_error(edata))
		set_escaping_error(estate, edata,
						   plisql_replaces_former_errors(edata) ? NULL :
						   copy_former_errors(handled, true,
											  estate->cur_former));
	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(context);
}

/*
 * Run the exception handler of the block that matches the error, if any.
 * Returns false if there is none, else *rc is the result of its statements.
 */
static bool
exec_exception_handler(PLiSQL_execstate * estate, PLiSQL_stmt_block * block,
					   ErrorData *edata, int *rc)
{
	ErrorData  *save_cur_error = estate->cur_error;
	PLiSQL_former_error *save_cur_former = estate->cur_former;
	bool		save_cur_from_handler = estate->cur_from_handler;
	PLiSQL_execstate *save_exception_handling_estate = exception_handling_estate;
	ErrorData  *save_error = plisql_routine_state.error;
	MemoryContext oldcontext = CurrentMemoryContext;
	ListCell   *e;

	/* This can hide a mistake, so help to find it. */
	if (block->exceptions->ends_function)
	{
		if (edata->sqlerrcode != ERRCODE_NO_DATA_FOUND)
			return false;
		forget_escaping_error();
		estate->err_text = NULL;
		ereport(DEBUG1,
				(estate->func->fn_pipelined ?
				 errmsg_internal("unhandled NO_DATA_FOUND ends pipelined function \"%s\"",
								 estate->func->fn_signature) :
				 errmsg_internal("unhandled NO_DATA_FOUND makes the result of function \"%s\" null",
								 estate->func->fn_signature),
				 errdetail_internal("%s\n%s", edata->message,
									edata->context ? edata->context : "")));

		/* An exception that leaves an autonomous routine rolls it back. */
		if (estate->func->fn_is_autonomous && AutonomousTransactionHasChanges())
		{
			plisql_release_savepoints(estate);
			exec_transaction(false, false);
			renew_econtext(estate);
		}
		if (estate->func->fn_pipelined)
		{
			*rc = PLISQL_RC_OK;
			return true;
		}

		/* as RETURN NULL; the type matters if the result is of a domain */
		estate->retval = (Datum) 0;
		estate->retisnull = true;
		estate->rettype = TEXTOID;
		estate->retpkgvar = false;
		estate->ret_lobs = NULL;
		*rc = PLISQL_RC_RETURN;
		return true;
	}

	foreach(e, block->exceptions->exc_list)
	{
		PLiSQL_exception *exception = (PLiSQL_exception *) lfirst(e);

		if (exception_matches_conditions(edata, exception->conditions))
		{
			/*
			 * Initialize the magic SQLSTATE, SQLERRM and SQLCODE
			 * variables for the exception block; this also frees
			 * values from any prior use of the same exception. We
			 * needn't do this until we have found a matching
			 * exception.
			 */
			PLiSQL_var *state_var;
			PLiSQL_var *errm_var;
			PLiSQL_var *code_var;

			state_var = (PLiSQL_var *)
				estate->datums[block->exceptions->sqlstate_varno];
			errm_var = (PLiSQL_var *)
				estate->datums[block->exceptions->sqlerrm_varno];
			code_var = (PLiSQL_var *)
				estate->datums[block->exceptions->sqlcode_varno];

			assign_text_var(estate, state_var,
							unpack_sql_state(edata->sqlerrcode));
			MemoryContextSwitchTo(get_eval_mcontext(estate));
			assign_text_var(estate, errm_var, plisql_sqlerrm(edata));
			MemoryContextSwitchTo(oldcontext);
			assign_simple_var(estate, code_var,
							  Int32GetDatum(plisql_error_to_errnum(edata)),
							  false, false);

			/*
			 * Also set up cur_error so the error data is accessible
			 * inside the handler.
			 */
			estate->cur_former = get_former_errors(estate, edata,
												   &estate->cur_from_handler);
			estate->cur_error = edata;

			/* A failed statement has processed no row. */
			if (plisql_routine_state.sql_running)
			{
				plisql_sql_rowcount = plisql_routine_state.forall_rows;
				plisql_routine_state.sql_running = false;
			}
			plisql_routine_state.forall_rows = 0;

			estate->err_text = NULL;
			estate->in_cast = false;

			/*
			 * Set exception_handling_estate so that functions called
			 * from within the exception handler (like DBMS_UTILITY
			 * package functions) can access the exception context.
			 */
			exception_handling_estate = estate;

			/* and SQLCODE and SQLERRM in the routines that it calls */
			plisql_routine_state.error = edata;

			/*
			 * Restore it after handler execution, even if the handler fails:
			 * the function may be gone then.
			 */
			PG_TRY();
			{
				*rc = exec_stmts(estate, exception->action);
			}
			PG_CATCH();
			{
				handler_has_failed(estate, edata);
				exception_handling_estate = save_exception_handling_estate;
				plisql_routine_state.error = save_error;
				free_former_errors(estate->cur_former);
				estate->cur_former = save_cur_former;
				estate->cur_from_handler = save_cur_from_handler;
				PG_RE_THROW();
			}
			PG_END_TRY();
			exception_handling_estate = save_exception_handling_estate;
			plisql_routine_state.error = save_error;
			free_former_errors(estate->cur_former);

			break;
		}
	}

	estate->cur_error = save_cur_error;
	estate->cur_former = save_cur_former;
	estate->cur_from_handler = save_cur_from_handler;

	return e != NULL;
}

/*
 * The mode is changed for the whole session, and so also for the rest of the
 * routine.  But PL/iSQL needs Oracle mode.  Its expressions could only be parsed
 * if that had happened before, with the types and functions of the other mode.
 * So don't let it go on, nor leave it to chance which statement fails.
 */
static inline void
check_oracle_mode(PLiSQL_execstate *estate)
{
	if (unlikely(compatible_db != ORA_PARSER) && estate->oracle_mode)
		ereport(ERROR,
				(errcode(ERRCODE_CANT_CHANGE_RUNTIME_PARAM),
				 errmsg("PL/iSQL code cannot change \"%s\" to \"%s\"",
						"ivorysql.compatible_mode", "pg"),
				 errhint("Use SET outside of PL/iSQL, or call a function in another language that has a SET clause.")));
}

/*
 * Initialize the variables that a block declares.
 */
static void
exec_init_block_variables(PLiSQL_execstate * estate, PLiSQL_stmt_block * block)
{
	estate->err_text = gettext_noop("during statement block local variable initialization");

	for (int i = 0; i < block->n_initvars; i++)
	{
		int			n = block->initvarnos[i];
		PLiSQL_datum *datum = estate->datums[n];

		/*
		 * The set of dtypes handled here must match plisql_add_initdatums().
		 *
		 * Note that we currently don't support promise datums within blocks,
		 * only at a function's outermost scope, so we needn't handle those
		 * here.
		 *
		 * Since RECFIELD isn't a supported case either, it's okay to cast the
		 * PLiSQL_datum to PLiSQL_variable.
		 */
		estate->err_var = (PLiSQL_variable *) datum;

		switch (datum->dtype)
		{
			case PLISQL_DTYPE_VAR:
				{
					PLiSQL_var *var = (PLiSQL_var *) datum;

					/*
					 * Free any old value, in case re-entering block, and
					 * initialize to NULL
					 */
					assign_simple_var(estate, var, (Datum) 0, true, false);

					if (var->default_val == NULL)
					{
						/*
						 * If needed, give the datatype a chance to reject
						 * NULLs, by assigning a NULL to the variable.  We
						 * claim the value is of type UNKNOWN, not the var's
						 * datatype, else coercion will be skipped.
						 */
						if (var->datatype->typtype == TYPTYPE_DOMAIN)
							exec_assign_value(estate,
											  (PLiSQL_datum *) var,
											  (Datum) 0,
											  true,
											  UNKNOWNOID,
											  -1);

						/* parser should have rejected NOT NULL */
						Assert(!var->notnull);
					}
					else
					{
						exec_assign_expr(estate, (PLiSQL_datum *) var,
										 var->default_val);
					}
				}
				break;

			case PLISQL_DTYPE_REC:
				{
					PLiSQL_rec *rec = (PLiSQL_rec *) datum;

					/*
					 * Deletion of any existing object will be handled during
					 * the assignments below, and in some cases it's more
					 * efficient for us not to get rid of it beforehand.
					 */
					if (rec->default_val == NULL && init_record_var(estate, rec))
					{
						/* the type has default values for the fields */
					}
					else if (rec->default_val == NULL)
					{
						/*
						 * If needed, give the datatype a chance to reject
						 * NULLs, by assigning a NULL to the variable.
						 */
						exec_move_row(estate, (PLiSQL_variable *) rec,
									  NULL, NULL);

						/* parser should have rejected NOT NULL */
						Assert(!rec->notnull);
					}
					else
					{
						exec_assign_expr(estate, (PLiSQL_datum *) rec,
										 rec->default_val);
					}
				}
				break;

			case PLISQL_DTYPE_PACKAGE_DATUM:
				/* package'var doesn't need init */
				break;

			case PLISQL_DTYPE_EXCEPTION:

				/*
				 * Exception variables - nothing to do
				 */
				break;



			default:
				elog(ERROR, "unrecognized dtype: %d", datum->dtype);
		}
	}

	estate->err_var = NULL;
}


/* ----------
 * exec_stmt_block			Execute a block of statements
 * ----------
 */
static int
exec_stmt_block(PLiSQL_execstate * estate, PLiSQL_stmt_block * block)
{
	volatile int rc = -1;

	/*
	 * First initialize all variables declared in this block
	 */
	exec_init_block_variables(estate, block);
	check_oracle_mode(estate);
	forget_escaping_error();

	/*
	 * The block of add_no_data_block() only matters for a query.  Client programs
	 * call a function in FROM to get what an assignment would give, which Oracle
	 * doesn't have, so there an exception stays one.
	 */
	if (block->exceptions &&
		(!block->exceptions->ends_function ||
		 (estate->called_by_query &&
		  (estate->func->fn_pipelined || estate->rsi == NULL))))
	{
		/*
		 * Execute the statements in the block's body inside a sub-transaction
		 */
		MemoryContext oldcontext = CurrentMemoryContext;
		ErrorData  *save_cur_error = estate->cur_error;
		PLiSQL_subxact *subxact;
		OraParamScope *save_oraparam_scope = CurrentOraParamScope;
		volatile bool bulk_error = false;
		MemoryContext stmt_mcontext;
		int			loop_level = plisql_routine_state.loop_level;
		struct PLiSQL_loop_rows *loop_rows = estate->loop_rows;

		estate->err_text = gettext_noop("during statement block entry");

		/*
		 * We will need a stmt_mcontext to hold the error data if an error
		 * occurs.  It seems best to force it to exist before entering the
		 * subtransaction, so that we reduce the risk of out-of-memory during
		 * error recovery, and because this greatly simplifies restoring the
		 * stmt_mcontext stack to the correct state after an error.  We can
		 * ameliorate the cost of this by allowing the called statements to
		 * use this mcontext too; so we don't push it down here.
		 */
		stmt_mcontext = get_stmt_mcontext(estate);

		subxact = plisql_begin_block(estate);

		PG_TRY();
		{
			/*
			 * We need to run the block's statements with a new eval_econtext
			 * that belongs to the current subtransaction; if we try to use
			 * the outer econtext then ExprContext shutdown callbacks will be
			 * called at the wrong times.
			 */
			plisql_create_econtext(estate);

			estate->err_text = NULL;

			/* Run the block's statements */
			rc = exec_stmts(estate, block->body);
			bulk_error = (rc == PLISQL_RC_BULK_ERROR);

			estate->err_text = gettext_noop("during statement block exit");

			keep_return_value(estate, rc);

			/*
			 * Commit the inner transaction, return to outer xact context and
			 * eval_econtext.  (The inner one is automatically cleaned up
			 * during subxact exit.)  If there are savepoints that were set in
			 * the block, these stay.
			 */
			plisql_release_block(estate, subxact);

			/* Assert that the stmt_mcontext stack is unchanged */
			Assert(stmt_mcontext == estate->stmt_mcontext);
		}
		PG_CATCH();
		{
			ErrorData  *edata;
			int			handler_rc;

			bulk_error = false;

			CurrentOraParamScope = save_oraparam_scope;
			plisql_routine_state.call = NULL;
			plisql_routine_state.estate = estate;
			plisql_routine_state.in_query = false;
			estate->running_expr = NULL;
			estate->paramLI->callArg = NULL;
			estate->loop_rows = loop_rows;

			estate->err_text = gettext_noop("during exception cleanup");

			/* Save error info in our stmt_mcontext */
			MemoryContextSwitchTo(stmt_mcontext);
			edata = CopyErrorData();
			FlushErrorState();

			/*
			 * Abort the inner transaction, which undoes the statement that
			 * failed.  This also reverts to the outer eval_econtext and cleans
			 * it up, except if there are savepoints in the block.
			 */
			MemoryContextSwitchTo(oldcontext);
			plisql_abort_block(estate, subxact);
			plisql_routine_state.loop_level = loop_level;
			DropAbandonedLoops(loop_level);

			/*
			 * Set up the stmt_mcontext stack as though we had restored our
			 * previous state and then done push_stmt_mcontext().  The push is
			 * needed so that statements in the exception handler won't
			 * clobber the error data that's in our stmt_mcontext.
			 */
			estate->stmt_mcontext_parent = stmt_mcontext;
			estate->stmt_mcontext = NULL;

			/*
			 * Now we can delete any nested stmt_mcontexts that might have
			 * been created as children of ours.  (Note: we do not immediately
			 * release any statement-lifespan data that might have been left
			 * behind in stmt_mcontext itself.  We could attempt that by doing
			 * a MemoryContextReset on it before collecting the error data
			 * above, but it seems too risky to do any significant amount of
			 * work before collecting the error.)
			 */
			MemoryContextDeleteChildren(stmt_mcontext);

			/*
			 * An error in the handler of an inner block, or in a FORALL, left
			 * these behind.
			 */
			estate->cur_error = save_cur_error;
			estate->forall_bulk = NULL;
			estate->lob_params = NULL;

			/* The error can have left a package that was replaced meanwhile. */
			plisql_close_unused_package_cursors();

			/* If no handler matches, re-throw the error */
			if (!exec_exception_handler(estate, block, edata, &handler_rc))
				ReThrowError(edata);
			rc = handler_rc;

			/* Restore stmt_mcontext stack and release the error data */
			pop_stmt_mcontext(estate);
			MemoryContextReset(stmt_mcontext);
		}
		PG_END_TRY();

		/*
		 * The error of a FORALL ... SAVE EXCEPTIONS gets here without an
		 * abort: the work of the iterations without errors has to be kept,
		 * which is what the clause is for.  The rest is as above.
		 */
		if (bulk_error)
		{
			ErrorData  *edata = estate->bulk_error;
			int			handler_rc;

			push_stmt_mcontext(estate);
			if (exec_exception_handler(estate, block, edata, &handler_rc))
			{
				FreeErrorData(edata);
				rc = handler_rc;
			}
			pop_stmt_mcontext(estate);
			MemoryContextReset(stmt_mcontext);
		}

		Assert(save_cur_error == estate->cur_error);
	}
	else
	{
		/*
		 * Just execute the statements in the block's body
		 */
		estate->err_text = NULL;

		rc = exec_stmts(estate, block->body);
	}

	estate->err_text = NULL;

	/*
	 * Handle the return code.  This is intentionally different from
	 * LOOP_RC_PROCESSING(): CONTINUE never matches a block, and EXIT matches
	 * a block only if there is a label match.
	 */
	switch (rc)
	{
		case PLISQL_RC_OK:
		case PLISQL_RC_RETURN:
		case PLISQL_RC_CONTINUE:
		case PLISQL_RC_GOTO:
		case PLISQL_RC_BULK_ERROR:
			return rc;

		case PLISQL_RC_EXIT:
			if (estate->exitlabel == NULL)
				return PLISQL_RC_EXIT;
			if (block->label == NULL)
				return PLISQL_RC_EXIT;
			if (strcmp(block->label, estate->exitlabel) != 0)
				return PLISQL_RC_EXIT;
			estate->exitlabel = NULL;
			return PLISQL_RC_OK;

		default:
			elog(ERROR, "unrecognized rc: %d", rc);
	}

	return PLISQL_RC_OK;
}


/*
 * Is it an assignment that calls no function that could change something?  In
 * loops that only calculate, looking for changes would take a part of the time
 * that can be noticed.
 */
static inline bool
only_calculates(PLiSQL_stmt * stmt)
{
	PLiSQL_expr *expr;

	if (stmt->cmd_type != PLISQL_STMT_ASSIGN)
		return false;
	expr = ((PLiSQL_stmt_assign *) stmt)->expr;
	return expr->expr_simple_expr != NULL && !expr->expr_simple_mutable;
}

/* ----------
 * exec_stmts			Iterate over a list of statements
 *				as long as their return code is OK
 * ----------
 */
static int
exec_stmts(PLiSQL_execstate * estate, List *stmts)
{
	PLiSQL_stmt *save_estmt = estate->err_stmt;

	if (stmts == NIL)
	{
		/*
		 * Ensure we do a CHECK_FOR_INTERRUPTS() even though there is no
		 * statement.  This prevents hangup in a tight loop if, for instance,
		 * there is a LOOP construct with an empty body.
		 */
		CHECK_FOR_INTERRUPTS();
		return PLISQL_RC_OK;
	}

	for (int i = 0; i < list_length(stmts); i++)
	{
		PLiSQL_stmt *stmt = (PLiSQL_stmt *) list_nth(stmts, i);
		int			rc;

		estate->err_stmt = stmt;

		/* Let the plugin know that we are about to execute this statement */
		if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->stmt_beg)
			((*plisql_plugin_ptr)->stmt_beg) (estate, stmt);

		CHECK_FOR_INTERRUPTS();

		/* One test for all, because this runs for each statement */
		if (unlikely((ora_lob_rollback.from | estate->lob_rollback.from |
					  plisql_savepoints_left) != 0))
		{
			if (plisql_savepoints_left)
				plisql_adopt_savepoints(estate);
			if (ora_lob_rollback.from != 0 || estate->lob_rollback.from != 0)
				refresh_lobs(estate);
		}

		switch (stmt->cmd_type)
		{
			case PLISQL_STMT_BLOCK:
				rc = exec_stmt_block(estate, (PLiSQL_stmt_block *) stmt);
				break;

			case PLISQL_STMT_ASSIGN:
				rc = exec_stmt_assign(estate, (PLiSQL_stmt_assign *) stmt);
				break;

			case PLISQL_STMT_COLL_ASSIGN:
				rc = exec_stmt_coll_assign(estate, (PLiSQL_stmt_coll_assign *) stmt);
				break;

			case PLISQL_STMT_COLL_METHOD:
				rc = exec_stmt_coll_method(estate, (PLiSQL_stmt_coll_method *) stmt);
				break;

			case PLISQL_STMT_ELEMENT_TARGET:
				rc = exec_stmt_element_target(estate, (PLiSQL_stmt_element_target *) stmt);
				break;

			case PLISQL_STMT_COLL_COPY:
				rc = exec_stmt_coll_copy(estate, (PLiSQL_stmt_coll_copy *) stmt);
				break;

			case PLISQL_STMT_FORALL:
				rc = exec_stmt_forall(estate, (PLiSQL_stmt_forall *) stmt);
				break;

			case PLISQL_STMT_PERFORM:
				rc = exec_stmt_perform(estate, (PLiSQL_stmt_perform *) stmt);
				break;

			case PLISQL_STMT_CALL:
				rc = exec_stmt_call(estate, (PLiSQL_stmt_call *) stmt);
				break;

			case PLISQL_STMT_GETDIAG:
				rc = exec_stmt_getdiag(estate, (PLiSQL_stmt_getdiag *) stmt);
				break;

			case PLISQL_STMT_IF:
				rc = exec_stmt_if(estate, (PLiSQL_stmt_if *) stmt);
				break;

			case PLISQL_STMT_CASE:
				rc = exec_stmt_case(estate, (PLiSQL_stmt_case *) stmt);
				break;

			case PLISQL_STMT_LOOP:
				rc = exec_stmt_loop(estate, (PLiSQL_stmt_loop *) stmt);
				break;

			case PLISQL_STMT_WHILE:
				rc = exec_stmt_while(estate, (PLiSQL_stmt_while *) stmt);
				break;

			case PLISQL_STMT_FORI:
				rc = exec_stmt_fori(estate, (PLiSQL_stmt_fori *) stmt);
				break;

			case PLISQL_STMT_FORS:
				rc = exec_stmt_fors(estate, (PLiSQL_stmt_fors *) stmt);
				break;

			case PLISQL_STMT_FORC:
				rc = exec_stmt_forc(estate, (PLiSQL_stmt_forc *) stmt);
				break;

			case PLISQL_STMT_FOREACH_A:
				rc = exec_stmt_foreach_a(estate, (PLiSQL_stmt_foreach_a *) stmt);
				break;

			case PLISQL_STMT_EXIT:
				rc = exec_stmt_exit(estate, (PLiSQL_stmt_exit *) stmt);
				break;

			case PLISQL_STMT_RETURN:
				rc = exec_stmt_return(estate, (PLiSQL_stmt_return *) stmt);
				break;

			case PLISQL_STMT_RETURN_NEXT:
				rc = exec_stmt_return_next(estate, (PLiSQL_stmt_return_next *) stmt);
				break;

			case PLISQL_STMT_PIPE_ROW:
				rc = exec_stmt_pipe_row(estate, (PLiSQL_stmt_pipe_row *) stmt);
				break;

			case PLISQL_STMT_RETURN_QUERY:
				rc = exec_stmt_return_query(estate, (PLiSQL_stmt_return_query *) stmt);
				break;

			case PLISQL_STMT_RAISE:
				rc = exec_stmt_raise(estate, (PLiSQL_stmt_raise *) stmt);
				break;

			case PLISQL_STMT_ASSERT:
				rc = exec_stmt_assert(estate, (PLiSQL_stmt_assert *) stmt);
				break;

			case PLISQL_STMT_EXECSQL:
				rc = exec_stmt_execsql(estate, (PLiSQL_stmt_execsql *) stmt);
				break;

			case PLISQL_STMT_DYNEXECUTE:
				rc = exec_stmt_dynexecute(estate, (PLiSQL_stmt_dynexecute *) stmt);
				break;

			case PLISQL_STMT_DYNFORS:
				rc = exec_stmt_dynfors(estate, (PLiSQL_stmt_dynfors *) stmt);
				break;

			case PLISQL_STMT_OPEN:
				rc = exec_stmt_open(estate, (PLiSQL_stmt_open *) stmt);
				break;

			case PLISQL_STMT_FETCH:
				rc = exec_stmt_fetch(estate, (PLiSQL_stmt_fetch *) stmt);
				break;

			case PLISQL_STMT_CLOSE:
				rc = exec_stmt_close(estate, (PLiSQL_stmt_close *) stmt);
				break;

			case PLISQL_STMT_COMMIT:
				rc = exec_stmt_commit(estate, (PLiSQL_stmt_commit *) stmt);
				break;

			case PLISQL_STMT_ROLLBACK:
				rc = exec_stmt_rollback(estate, (PLiSQL_stmt_rollback *) stmt);
				break;

			case PLISQL_STMT_SAVEPOINT:
				rc = plisql_exec_savepoint(estate, (PLiSQL_stmt_savepoint *) stmt);
				break;

			case PLISQL_STMT_ROLLBACK_TO:
				rc = plisql_exec_rollback_to(estate, (PLiSQL_stmt_savepoint *) stmt);
				break;

			case PLISQL_STMT_LABEL:
				rc = exec_stmts(estate, ((PLiSQL_stmt_label *) stmt)->body);
				break;

			case PLISQL_STMT_GOTO:
				estate->goto_target = ((PLiSQL_stmt_goto *) stmt)->target;
				rc = PLISQL_RC_GOTO;
				break;

			default:
				/* point err_stmt to parent, since this one seems corrupt */
				estate->err_stmt = save_estmt;
				elog(ERROR, "unrecognized cmd_type: %d", stmt->cmd_type);
				rc = -1;		/* keep compiler quiet */
		}

		/* Let the plugin know that we have finished executing this statement */
		if (*plisql_plugin_ptr && (*plisql_plugin_ptr)->stmt_end)
			((*plisql_plugin_ptr)->stmt_end) (estate, stmt);

		check_oracle_mode(estate);

		if (!only_calculates(stmt))
			plisql_keep_statement(estate);

		if (rc == PLISQL_RC_GOTO &&
			list_member_ptr(stmts, estate->goto_target))
		{
			/* go on with the target */
			i = -1;
			while (list_nth(stmts, i + 1) != estate->goto_target)
				i++;
			continue;
		}

		if (rc != PLISQL_RC_OK)
		{
			estate->err_stmt = save_estmt;
			return rc;
		}
	}							/* end of loop over statements */

	estate->err_stmt = save_estmt;
	return PLISQL_RC_OK;
}


/* ----------
 * exec_stmt_assign			Evaluate an expression and
 *					put the result into a variable.
 * ----------
 */
static int
exec_stmt_assign(PLiSQL_execstate * estate, PLiSQL_stmt_assign * stmt)
{
	Assert(stmt->varno >= 0);

	exec_assign_expr(estate, estate->datums[stmt->varno], stmt->expr);

	return PLISQL_RC_OK;
}

/*
 * Convert a composite value to the row shape of a collection whose element
 * type is an anonymous record ("TYPE ... IS RECORD"), identified by RECORDOID
 * plus a blessed typmod.  exec_cast_value() cannot do this: a record
 * variable reports RECORD with whatever typmod its own value carries (often
 * -1), and with the typmods differing it would fall back to I/O conversion,
 * which anonymous records don't support.  Instead match the fields by
 * position and cast each one to the element's field type -- a record
 * variable takes on the column types of whatever row was last assigned to
 * it (SELECT ... INTO, say), so those need not match exactly.  The result
 * is formed with the element's own tupdesc, which stamps the element's
 * (type, typmod) into its header: readers find the row shape through that.
 *
 * A value that has the shape already is returned as it is.  Only its header
 * tells: the type that an expression declares can be that of an earlier value.
 *
 * The result is allocated in the eval memory context.
 */
static Datum
coerce_to_coll_record_elem(PLiSQL_execstate * estate, Datum value,
						   int32 elemtypmod)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
	TupleDesc	srcdesc;
	TupleDesc	elemdesc;
	HeapTupleData tmptup;
	HeapTuple	srctup;
	Datum	   *srcvalues;
	bool	   *srcnulls;
	Datum	   *values;
	bool	   *nulls;
	int			nsrcfields = 0;
	int			srcatt = 0;
	bool		release_src = false;

	if (VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(value)))
	{
		ExpandedRecordHeader *erh = (ExpandedRecordHeader *) DatumGetEOHP(value);

		if (erh->er_typeid == RECORDOID && erh->er_typmod == elemtypmod)
		{
			MemoryContextSwitchTo(oldcxt);
			return value;
		}
		srcdesc = expanded_record_get_tupdesc(erh);
		srctup = expanded_record_get_tuple(erh);
	}
	else
	{
		HeapTupleHeader td = DatumGetHeapTupleHeader(value);

		value = HeapTupleHeaderGetDatum(td);
		if (HeapTupleHeaderGetTypeId(td) == RECORDOID &&
			HeapTupleHeaderGetTypMod(td) == elemtypmod)
		{
			MemoryContextSwitchTo(oldcxt);
			return value;
		}
		srcdesc = deconstruct_composite_datum(value, &tmptup);
		release_src = true;
		srctup = &tmptup;
	}

	elemdesc = lookup_rowtype_tupdesc(RECORDOID, elemtypmod);

	/*
	 * The source may be a table row with dropped columns; the element, an
	 * anonymous record, never has any.
	 */
	for (int i = 0; i < srcdesc->natts; i++)
		if (!TupleDescAttr(srcdesc, i)->attisdropped)
			nsrcfields++;
	if (nsrcfields != elemdesc->natts)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("record value does not match the collection element type"),
				 errdetail("The record has %d fields, but the element type has %d.",
						   nsrcfields, elemdesc->natts)));

	srcvalues = palloc_array(Datum, srcdesc->natts);
	srcnulls = palloc_array(bool, srcdesc->natts);
	heap_deform_tuple(srctup, srcdesc, srcvalues, srcnulls);

	values = palloc_array(Datum, elemdesc->natts);
	nulls = palloc_array(bool, elemdesc->natts);

	for (int i = 0; i < elemdesc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(elemdesc, i);
		Form_pg_attribute srcattr;

		Assert(!attr->attisdropped);
		while (TupleDescAttr(srcdesc, srcatt)->attisdropped)
			srcatt++;
		srcattr = TupleDescAttr(srcdesc, srcatt);

		nulls[i] = srcnulls[srcatt];
		values[i] = exec_cast_value(estate, srcvalues[srcatt], &nulls[i],
									srcattr->atttypid, srcattr->atttypmod,
									attr->atttypid, attr->atttypmod);
		srcatt++;
	}

	value = HeapTupleGetDatum(heap_form_tuple(elemdesc, values, nulls));

	ReleaseTupleDesc(elemdesc);
	if (release_src)
		ReleaseTupleDesc(srcdesc);
	MemoryContextSwitchTo(oldcxt);

	return value;
}

/*
 * Check a new element of a collection.
 */
static void
check_collection_element(PLiSQL_tbl_type * tbltype, Datum value, bool isnull)
{
	if (tbltype->row.constrained)
		plisql_check_type_constraints(tbltype->elemtype, value, isnull,
									  PLISQL_TARGET_ELEMENT,
									  tbltype->row.refname);
}

/*
 * Check all elements of a collection that comes from somewhere else.
 */
static void
check_collection_elements(PLiSQL_tbl_type * tbltype,
						  PLiSQL_expanded_collection * coll)
{
	if (!tbltype->row.constrained)
		return;
	for (int i = 0; i < coll->nentries; i++)
		check_collection_element(tbltype, coll->entries[i].value,
								 coll->entries[i].isnull);
}

/*
 * Evaluate a collection subscript, converted to the subscript type of the
 * collection.  Returns false if it is null.
 *
 * A string is copied into the statement-lifespan context, which the caller
 * has to reset.
 */
static bool
exec_eval_coll_key(PLiSQL_execstate * estate, PLiSQL_tbl_type * tbltype,
				   PLiSQL_expr * expr, PLiSQL_coll_key * key)
{
	bool		isnull;

	key->index = 0;
	key->string = NULL;

	if (tbltype->tbl_kind != PLISQL_TBL_ASSOC_STRING)
		key->index = exec_eval_integer(estate, expr, &isnull);
	else
	{
		Datum		value;
		Oid			valtype;
		int32		valtypmod;

		value = exec_eval_expr(estate, expr, &isnull, &valtype, &valtypmod);
		value = exec_cast_value(estate, value, &isnull, valtype, valtypmod,
								tbltype->keytypoid, tbltype->keytypmod);
		if (!isnull)
		{
			MemoryContext oldcxt = MemoryContextSwitchTo(get_stmt_mcontext(estate));

			key->string = DatumGetTextPCopy(value);
			MemoryContextSwitchTo(oldcxt);
		}
	}
	exec_eval_cleanup(estate);

	return !isnull;
}

/*
 * The change of what a path leads to: a new value, or a method of the
 * collection that it is.  See change_path().
 */
typedef struct PathChange
{
	PLiSQL_path *path;
	PLiSQL_coll_key *keys;		/* the subscripts, by step */
	Datum	   *defaults;		/* by step: value of a record that the change
								 * creates, or 0 */
	bool		check_only;		/* only look for errors */

	/* the value, of the declared type; a collection is an expanded one */
	Datum		value;
	bool		isnull;

	const PLiSQL_lobs *lobs;	/* LOBs of tables in the value */

	PLiSQL_stmt_coll_method *stmt;	/* if it is a method */
	PLiSQL_coll_key key;		/* its arguments */
	PLiSQL_coll_key key2;
	Datum	   *newelems;		/* values for EXTEND, or NULL */
	const PLiSQL_lobs *newelem_lobs;	/* LOBs of tables that each of them has */
	bool		defaults_have_lobs;
	bool		default_lobs_used;	/* they are in the value now */

	/* keys and defaults of most paths; so don't copy this struct */
	PLiSQL_coll_key keybuf[2];
	Datum		defaultbuf[2];
}			PathChange;

static char *path_prefix_name(PLiSQL_execstate * estate, PathChange * change,
							  int nsteps);
static PLiSQL_rec *lob_field(PLiSQL_execstate * estate,
							 PLiSQL_recfield * recfield, int *fnumber);
static const PLiSQL_lobs *get_lobs(PLiSQL_execstate * estate, PLiSQL_datum * datum);
static const PLiSQL_lobs *get_own_lobs(PLiSQL_execstate * estate, PLiSQL_datum * datum,
									   bool *has_elements);
static void set_lobs(PLiSQL_execstate * estate, PLiSQL_datum * datum,
					 const PLiSQL_lobs *lobs);
static void replace_field_lobs(PLiSQL_rec * rec, int fnumber,
							   const PLiSQL_lobs *lobs);
static void mark_collection(PLiSQL_expanded_collection *coll);
static void set_entry_lobs(PLiSQL_expanded_collection *coll,
						   PLiSQL_collection_entry *entry, PLiSQL_type * type,
						   const PLiSQL_lobs *lobs);
static void set_element_lobs(PLiSQL_expanded_collection *coll,
							 const PLiSQL_lobs *lobs);
static void free_var_old_value(PLiSQL_var * var);
static bool is_collection_element(Node *node);
static bool is_constructor(Node *node);
static Datum eval_expr(PLiSQL_execstate * estate, PLiSQL_expr * expr,
					   bool *isNull, Oid *rettype, int32 *rettypmod);
static const PLiSQL_lobs *value_lobs(PLiSQL_execstate * estate,
									 PLiSQL_expr * expr, Datum value,
									 Oid valtype, bool isnull);
static bool branch_lobs(PLiSQL_execstate * estate, Node *node, Datum value,
						const PLiSQL_lobs **lobs);
static const PLiSQL_lobs *constructor_lobs(PLiSQL_execstate * estate, Node *node);
static bool is_lob_writer(FuncExpr *func);
static bool may_have_seen_lobs(PLiSQL_execstate * estate, Node *node);
static bool is_value_of(PLiSQL_var * var, NullableDatum arg);
static bool same_call(const FuncExpr *a, const FuncExpr *b);

/*
 * Evaluate the subscripts of a path.  The result is in the statement-lifespan
 * context.
 */
static void
start_path(PLiSQL_execstate * estate, PLiSQL_path * path, PathChange * change)
{
	PLiSQL_type *type = path->basetype;

	memset(change, 0, sizeof(PathChange));
	change->path = path;
	change->keys = change->keybuf;
	change->defaults = change->defaultbuf;
	if (path->nsteps > lengthof(change->keybuf))
	{
		MemoryContext stmt_mcontext = get_stmt_mcontext(estate);

		change->keys = MemoryContextAllocZero(stmt_mcontext,
											  path->nsteps * sizeof(PLiSQL_coll_key));
		change->defaults = MemoryContextAllocZero(stmt_mcontext,
												  path->nsteps * sizeof(Datum));
	}
	for (int i = 0; i < path->nsteps; i++)
	{
		if (path->steps[i].subscript != NULL)
		{
			PLiSQL_type *keytype = type->tbltype->keytype;

			if (!exec_eval_coll_key(estate, type->tbltype,
									path->steps[i].subscript, &change->keys[i]))
				ereport(ERROR,
						(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
						 errmsg("collection subscript must not be null")));
			if (keytype != NULL && keytype->has_range)
				plisql_check_type_constraints(keytype,
											  Int32GetDatum(change->keys[i].index),
											  false, PLISQL_TARGET_SUBSCRIPT,
											  path_prefix_name(estate, change, i));
		}
		type = path->steps[i].type;
	}
}

/*
 * Assigning to a field can create the record, which then has the default
 * values in the other fields.  Evaluating them can run any code, so it is done
 * before looking at the collection.
 */
static void
eval_path_defaults(PLiSQL_execstate * estate, PathChange * change)
{
	PLiSQL_path *path = change->path;
	PLiSQL_type *type = path->basetype;

	for (int i = 0; i < path->nsteps; i++)
	{
		if (path->steps[i].fieldname != NULL && plisql_type_has_defaults(type))
		{
			const PLiSQL_lobs *lobs;

			change->defaults[i] = make_default_record(estate, type->rectype,
													  get_stmt_mcontext(estate),
													  &lobs);
			if (lobs != NULL)
				change->defaults_have_lobs = true;
		}
		type = path->steps[i].type;
	}
}

/*
 * Describe what the first nsteps steps of a path lead to, for a message.
 */
static char *
path_prefix_name(PLiSQL_execstate * estate, PathChange * change, int nsteps)
{
	PLiSQL_path *path = change->path;
	PLiSQL_datum *datum = plisql_get_datum(estate, estate->datums[path->varno]);
	StringInfoData name;

	initStringInfo(&name);
	if (datum->dtype == PLISQL_DTYPE_RECFIELD)
	{
		PLiSQL_recfield *field = (PLiSQL_recfield *) datum;

		appendStringInfo(&name, "%s.%s", recfield_record(estate, field)->refname,
						 field->fieldname);
	}
	else
		appendStringInfoString(&name, ((PLiSQL_variable *) datum)->refname);

	for (int i = 0; i < nsteps; i++)
	{
		if (path->steps[i].fieldname != NULL)
			appendStringInfo(&name, ".%s", path->steps[i].fieldname);
		else if (change->keys[i].string != NULL)
			appendStringInfo(&name, "('%s')",
							 text_to_cstring(change->keys[i].string));
		else
			appendStringInfo(&name, "(%d)", change->keys[i].index);
	}

	return name.data;
}

/*
 * Convert an elem[] to a collection.
 */
static PLiSQL_expanded_collection *
import_collection(PLiSQL_execstate * estate, PLiSQL_tbl_type * tbltype,
				  Datum value, MemoryContext parent)
{
	PLiSQL_coll_meta meta;
	PLiSQL_expanded_collection *coll;
	MemoryContext oldcxt;

	plisql_coll_meta_from_tbltype(tbltype, &meta);

	oldcxt = MemoryContextSwitchTo(parent);
	coll = plisql_collection_from_datum(value, false, &meta, parent);
	MemoryContextSwitchTo(oldcxt);

	/*
	 * The elements of a record[] can have any shape, and the caller of a
	 * routine can pass whatever it wants.
	 */
	if (meta.elemtypoid == RECORDOID)
	{
		for (int i = 0; i < coll->nentries; i++)
		{
			PLiSQL_collection_entry *entry = &coll->entries[i];
			Datum		elem;

			if (entry->isnull)
				continue;
			elem = coerce_to_coll_record_elem(estate, entry->value,
											  meta.elemtypmod);
			if (elem != entry->value)
				plisql_collection_set_entry(coll, i, elem);
		}
	}
	check_collection_elements(tbltype, coll);

	return coll;
}

/*
 * The record variable that a field belongs to
 */
static PLiSQL_rec *
recfield_record(PLiSQL_execstate * estate, PLiSQL_recfield * field)
{
	if (OidIsValid(field->pkgoid))
		return (PLiSQL_rec *) get_package_datum_bydno(estate, field->pkgoid,
													  field->recparentno);
	return (PLiSQL_rec *) estate->datums[field->recparentno];
}

/*
 * Get the record variable that a field belongs to, for an assignment to the
 * field.  This fills field->finfo.
 */
static PLiSQL_rec *
recfield_target(PLiSQL_execstate * estate, PLiSQL_recfield * field)
{
	PLiSQL_rec *rec = recfield_record(estate, field);

	if (plisql_trigger_rec_is_readonly(rec))
		ereport(ERROR, plisql_trigger_rec_errmsg(rec));

	/*
	 * If record variable is NULL, instantiate it if it has a named composite
	 * type, else complain.  (This won't change the logical state of the
	 * record, but if we successfully assign below, the unassigned fields will
	 * all become NULLs.)
	 */
	if (rec->erh == NULL)
		instantiate_empty_record_variable(estate, rec);

	/*
	 * Look up the field's properties if we have not already, or if the tuple
	 * descriptor ID changed since last time.
	 */
	if (unlikely(field->rectupledescid != rec->erh->er_tupdesc_id))
	{
		if (!expanded_record_lookup_field(rec->erh, field->fieldname,
										  &field->finfo))
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_COLUMN),
					 errmsg("record \"%s\" has no field \"%s\"",
							rec->refname, field->fieldname)));
		field->rectupledescid = rec->erh->er_tupdesc_id;
	}

	/* We don't support assignments to system columns. */
	if (field->finfo.fnumber <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot assign to system column \"%s\"",
						field->fieldname)));

	return rec;
}

/*
 * Get the collection in a field of a record variable.
 */
static PLiSQL_field_coll *
recfield_collection(PLiSQL_execstate * estate, PLiSQL_recfield * field)
{
	PLiSQL_rec *rec = recfield_record(estate, field);
	MemoryContext mcontext = plisql_datum_context(estate, (PLiSQL_datum *) rec);
	PLiSQL_field_coll *result = NULL;
	Datum		value;
	bool		isnull;
	Oid			valtype;
	int32		valtypmod;

	foreach_ptr(PLiSQL_field_coll, entry, rec->field_colls)
	{
		if (entry->fieldno == field->dno)
			result = entry;
	}
	if (result != NULL && rec->erh != NULL && result->version != 0 &&
		result->version == rec->erh->er_version)
		return result;

	exec_eval_datum(estate, (PLiSQL_datum *) field, &valtype, &valtypmod,
					&value, &isnull);
	if (result == NULL)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(mcontext);

		result = palloc0_object(PLiSQL_field_coll);
		result->fieldno = field->dno;
		rec->field_colls = lappend(rec->field_colls, result);
		MemoryContextSwitchTo(oldcxt);
	}
	if (result->typoid != valtype)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(mcontext);
		PLiSQL_type *type = plisql_record_field_type(rec, field->fieldname);

		if (type == NULL || type->tbltype == NULL)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("record field \"%s\" is not a collection any more",
							field->fieldname)));
		plisql_coll_meta_from_tbltype(type->tbltype, &result->meta);
		result->typoid = valtype;
		MemoryContextSwitchTo(oldcxt);
	}

	result->version = 0;
	plisql_collection_free(result->coll);
	result->coll = NULL;
	if (!isnull)
		result->coll = plisql_collection_from_datum(value, false, &result->meta,
													mcontext);
	else if (PLISQL_TBL_IS_ASSOC(result->meta.tbl_kind))
		result->coll = plisql_collection_new(&result->meta, mcontext);
	result->version = rec->erh->er_version;

	return result;
}

/*
 * A field was assigned to, which doesn't matter for the collections in the
 * other ones.  fieldno is its datum number, or -1 if the collection in it is
 * up to date, too.
 */
static void
keep_field_collections(PLiSQL_rec * rec, int fieldno, uint64 oldversion)
{
	foreach_ptr(PLiSQL_field_coll, entry, rec->field_colls)
	{
		if (entry->fieldno != fieldno && entry->version == oldversion)
			entry->version = rec->erh->er_version;
	}
}

/*
 * The record wants to know the value of a field with a collection that has
 * been changed; see ExpandedRecordHeader.er_pending.
 */
static Datum
fetch_field_collection(ExpandedRecordHeader *erh, int fnumber, void *arg,
					   bool *isnull)
{
	foreach_ptr(PLiSQL_field_coll, entry, ((PLiSQL_rec *) arg)->field_colls)
	{
		if (entry->fnumber != fnumber || entry->version != erh->er_version)
			continue;
		if (entry->open == NULL)
			return plisql_collection_flatten_sql(entry->coll, isnull);
		*isnull = false;
		return plisql_open_record_datum(entry->open);
	}
	elog(ERROR, "no collection found for field %d of a record", fnumber);
}

/*
 * Can a field get its new value only when somebody asks for it?  Making the
 * elem[] of a collection, or a record, for each change would be expensive.  But
 * this is not possible if there is something to check or to convert for the
 * whole value.
 */
static bool
can_defer_field(PLiSQL_rec * rec, PLiSQL_recfield * field, PLiSQL_type * type)
{
	return !ExpandedRecordIsDomain(rec->erh) &&
		field->finfo.ftypeid == type->typoid &&
		(field->finfo.ftypmod == type->atttypmod ||
		 field->finfo.ftypmod == -1) &&
		(type->tbltype != NULL || !plisql_type_has_constraints(type));
}

static void
free_field_collections(PLiSQL_rec * rec)
{
	foreach_ptr(PLiSQL_field_coll, entry, rec->field_colls)
	{
		entry->version = 0;
		plisql_collection_free(entry->coll);
		entry->coll = NULL;
		plisql_open_record_free(entry->open);
		entry->open = NULL;
	}
}

/*
 * Get the record in a field of a record variable as an open one, or NULL if it
 * is a NULL value or not worth opening.
 */
static PLiSQL_field_coll *
recfield_open_record(PLiSQL_execstate * estate, PLiSQL_recfield * field,
					 PLiSQL_type * type)
{
	PLiSQL_rec *rec = recfield_target(estate, field);
	MemoryContext mcontext = plisql_datum_context(estate, (PLiSQL_datum *) rec);
	MemoryContext oldcxt;
	PLiSQL_field_coll *result = NULL;
	Datum		value;
	bool		isnull;
	Oid			valtype;
	int32		valtypmod;

	if (!can_defer_field(rec, field, type))
		return NULL;

	foreach_ptr(PLiSQL_field_coll, entry, rec->field_colls)
	{
		if (entry->fieldno == field->dno)
			result = entry;
	}
	if (result != NULL && result->open != NULL &&
		result->version == rec->erh->er_version &&
		plisql_open_record_is_valid(result->open))
		return result;

	exec_eval_datum(estate, (PLiSQL_datum *) field, &valtype, &valtypmod,
					&value, &isnull);
	if (isnull)
		return NULL;
	oldcxt = MemoryContextSwitchTo(mcontext);
	if (result == NULL)
	{
		result = palloc0_object(PLiSQL_field_coll);
		result->fieldno = field->dno;
		rec->field_colls = lappend(rec->field_colls, result);
	}
	result->version = 0;
	plisql_open_record_free(result->open);
	result->open = NULL;
	MemoryContextSwitchTo(get_eval_mcontext(estate));
	result->open = plisql_open_record(value, type->typoid, type->atttypmod,
									  mcontext);
	MemoryContextSwitchTo(oldcxt);
	if (result->open == NULL)
		return NULL;
	result->fnumber = field->finfo.fnumber;
	result->version = rec->erh->er_version;

	return result;
}

/*
 * A collection, or an open record, in a field is going to be changed.  This
 * comes before the change, as it can fail.
 */
static void
field_collection_changes(PLiSQL_rec * rec, PLiSQL_field_coll * field_coll)
{
	uint64		oldversion = rec->erh->er_version;

	expanded_record_set_pending(rec->erh, field_coll->fnumber,
								fetch_field_collection, rec);
	if (rec->erh->er_version != oldversion)
		keep_field_collections(rec, -1, oldversion);
}

/*
 * Get the collection that a variable, or a field of a record variable, holds,
 * or NULL if it is a NULL value.  It must not be changed, except by
 * change_path().
 */
static PLiSQL_expanded_collection *
datum_collection(PLiSQL_execstate * estate, PLiSQL_datum * datum)
{
	PLiSQL_var *var;

	datum = plisql_get_datum(estate, datum);
	if (datum->dtype == PLISQL_DTYPE_RECFIELD)
		return recfield_collection(estate, (PLiSQL_recfield *) datum)->coll;

	var = (PLiSQL_var *) datum;
	Assert(var->dtype == PLISQL_DTYPE_VAR && var->datatype->tbltype != NULL);
	plisql_var_collection_ensure(estate, var);
	return var->isnull ? NULL : var->collection;
}

/*
 * Get a collection as an expanded one, or NULL if it is null.  If copy is
 * false, it can be the one that value refers to, which must not be changed.
 */
static PLiSQL_expanded_collection *
expand_collection(PLiSQL_execstate * estate, PLiSQL_type * type, Datum value,
				  bool isnull, bool copy)
{
	MemoryContext mcontext = get_eval_mcontext(estate);
	PLiSQL_coll_meta meta;

	if (!isnull && DatumIsExpandedCollection(value))
	{
		PLiSQL_expanded_collection *coll;

		coll = (PLiSQL_expanded_collection *) DatumGetEOHP(value);
		return copy ? plisql_collection_copy(coll, mcontext) : coll;
	}

	if (isnull && !PLISQL_TBL_IS_ASSOC(type->tbltype->tbl_kind))
		return NULL;
	plisql_coll_meta_from_tbltype(type->tbltype, &meta);
	return isnull ? plisql_collection_new(&meta, mcontext) :
		plisql_collection_from_datum(value, false, &meta, mcontext);
}

/*
 * Convert a value for an assignment to an element, or to a field in one, of
 * the given type.  A collection becomes an expanded one.  The result is
 * allocated in the eval memory context.
 */
static Datum
coerce_to_path_type(PLiSQL_execstate * estate, PLiSQL_type * type, Datum value,
					bool *isnull, Oid valtype, int32 valtypmod)
{
	if (type->tbltype != NULL)
	{
		Datum		array;

		/* a schema type for a type that is declared in PL/iSQL */
		if (valtype != type->typoid && !OidIsValid(type->tbltype->schematypoid))
			plisql_check_collection_type(plisql_schema_collection_type(valtype),
										 type->tbltype);

		array = exec_cast_value(estate, value, isnull, valtype, valtypmod,
								type->typoid, type->atttypmod);
		if (*isnull)
			return (Datum) 0;
		if (type_is_array_domain(valtype))
			array = plisql_collection_array_keep_subscripts(array, value);
		return EOHPGetRODatum(&import_collection(estate, type->tbltype, array,
												 get_eval_mcontext(estate))->hdr);
	}
	if (type->typoid == RECORDOID && !*isnull && type_is_rowtype(valtype))
		return coerce_to_coll_record_elem(estate, value, type->atttypmod);
	return exec_cast_value(estate, value, isnull, valtype, valtypmod,
						   type->typoid, type->atttypmod);
}

/*
 * The same for an element of a collection.
 */
static Datum
coerce_to_element(PLiSQL_execstate * estate, PLiSQL_tbl_type * tbltype,
				  Datum value, bool *isnull, Oid valtype, int32 valtypmod)
{
	if (tbltype->elemtype != NULL && tbltype->elemtype->tbltype != NULL)
		return coerce_to_path_type(estate, tbltype->elemtype, value, isnull,
								   valtype, valtypmod);
	if (tbltype->elemtypoid == RECORDOID && !*isnull && type_is_rowtype(valtype))
		return coerce_to_coll_record_elem(estate, value, tbltype->elemtypmod);
	return exec_cast_value(estate, value, isnull, valtype, valtypmod,
						   tbltype->elemtypoid, tbltype->elemtypmod);
}

/*
 * Do EXTEND, TRIM or DELETE.  All that can fail does so before the collection
 * is changed.
 */
static void
apply_coll_method(PathChange * change, PLiSQL_expanded_collection * coll,
				  PLiSQL_tbl_type * tbltype)
{
	PLiSQL_stmt_coll_method *stmt = change->stmt;
	PLiSQL_coll_key key = change->key;

	switch (stmt->method)
	{
		case PLISQL_COLL_METHOD_EXTEND:
			plisql_collection_check_initialized(coll, "EXTEND");
			if (stmt->arg2 != NULL)
			{
				plisql_collection_extend_copy(coll, key.index, change->key2.index);
				return;
			}
			if (key.index > 0 && change->newelems == NULL)
				check_collection_element(tbltype, (Datum) 0, true);
			plisql_collection_extend(coll, key.index);
			if (change->newelems != NULL)
			{
				PLiSQL_coll_key newkey = {.index = coll->ec_maxindex - key.index};

				for (int32 i = 0; i < key.index; i++)
				{
					newkey.index++;
					plisql_collection_set_key(coll, &newkey, change->newelems[i],
											  false);
					if (change->newelem_lobs != NULL)
						set_entry_lobs(coll, plisql_collection_find_entry(coll, &newkey),
									   tbltype->elemtype, change->newelem_lobs);
				}
			}
			break;
		case PLISQL_COLL_METHOD_TRIM:
			plisql_collection_trim(coll, key.index);
			break;
		case PLISQL_COLL_METHOD_DELETE_ALL:
			plisql_collection_delete_all(coll);
			break;
		case PLISQL_COLL_METHOD_DELETE_AT:
			plisql_collection_delete_key(coll, &key);
			break;
		case PLISQL_COLL_METHOD_DELETE_RANGE:
			plisql_collection_delete_range(coll, &key, &change->key2);
			break;
	}
}

static Datum changed_value(PLiSQL_execstate * estate, PathChange * change,
						   int step, PLiSQL_type * type, Datum value,
						   bool *isnull);
static void change_open_record(PLiSQL_execstate * estate, PathChange * change,
							   int step, PLiSQL_type * type,
							   PLiSQL_open_record * rec);

/*
 * Is a change, from the given step of its path on, one of something in a
 * collection, or of a collection by a method?
 */
static bool
path_has_collection(PathChange * change, int step)
{
	if (change->stmt != NULL)
		return true;
	for (; step < change->path->nsteps; step++)
	{
		if (change->path->steps[step].fieldname == NULL)
			return true;
	}
	return false;
}

/*
 * Follow the path from step on, which is a subscript of coll, and do the
 * change there.
 *
 * What is inside of coll as an expanded collection is changed in place.
 * Anything else is replaced by a changed copy.  That happens at only one
 * place, as the last thing, so an error leaves everything as it was.
 */
static void
change_collection(PLiSQL_execstate * estate, PathChange * change, int step,
				  PLiSQL_type * type, PLiSQL_expanded_collection * coll)
{
	PLiSQL_path *path = change->path;
	PLiSQL_coll_key *key = &change->keys[step];
	PLiSQL_type *elemtype = path->steps[step].type;
	PLiSQL_coll_meta meta;
	bool		exists;
	Datum		value = (Datum) 0;
	bool		isnull = true;

	plisql_collection_check_initialized(coll, "coll(i) := ...");
	plisql_coll_meta_from_tbltype(type->tbltype, &meta);
	plisql_collection_check_subscript(&meta, key->index);

	/*
	 * A nested table or VARRAY cannot be grown by assigning to a subscript it
	 * does not have; that takes EXTEND.  A deleted element keeps its place,
	 * though, and assigning to it brings it back.
	 */
	exists = plisql_collection_exists_key(coll, key);
	if (!exists && !PLISQL_TBL_IS_ASSOC(meta.tbl_kind) &&
		!plisql_collection_was_deleted(coll, key->index))
		ereport(ERROR,
				(errcode(ERRCODE_SUBSCRIPT_BEYOND_COUNT),
				 errmsg("subscript %d is beyond the count of collection \"%s\"",
						key->index, path_prefix_name(estate, change, step)),
				 errdetail("The collection has %d element(s).",
						   plisql_collection_count(coll)),
				 errhint("Use EXTEND to add elements before assigning to them.")));

	/*
	 * What is not there can only be assigned to as a whole, except that an
	 * associative array is empty then, and that a record is created.  This
	 * raises NO_DATA_FOUND.
	 */
	if (exists ||
		(elemtype->tbltype != NULL &&
		 !PLISQL_TBL_IS_ASSOC(elemtype->tbltype->tbl_kind) &&
		 (step + 1 < path->nsteps || change->stmt != NULL)))
		value = plisql_collection_get_key(coll, key, &isnull);

	/* there is no need to create an array only to delete from it */
	if (!exists && change->stmt != NULL &&
		change->stmt->method != PLISQL_COLL_METHOD_EXTEND &&
		change->stmt->method != PLISQL_COLL_METHOD_TRIM)
		return;

	if (!isnull && elemtype->tbltype != NULL)
	{
		PLiSQL_expanded_collection *child;

		child = (PLiSQL_expanded_collection *) DatumGetEOHP(value);
		if (step + 1 < path->nsteps)
			change_collection(estate, change, step + 1, elemtype, child);
		else if (change->stmt != NULL)
			apply_coll_method(change, child, elemtype->tbltype);
		if (step + 1 < path->nsteps || change->stmt != NULL)
		{
			if (!change->check_only)
				plisql_collection_child_changes(coll);
			return;
		}
	}
	if (!isnull && elemtype->tbltype == NULL && step + 1 < path->nsteps &&
		!type->tbltype->row.constrained)
	{
		PLiSQL_collection_entry *entry = plisql_collection_find_entry(coll, key);
		PLiSQL_open_record *rec = plisql_datum_open_record(value);

		if (path_has_collection(change, step + 1) || rec != NULL)
		{
			MemoryContext oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));

			rec = plisql_collection_open_entry(coll, entry);
			MemoryContextSwitchTo(oldcxt);
		}
		if (rec != NULL)
		{
			change_open_record(estate, change, step + 1, elemtype, rec);
			if (!change->check_only)
			{
				plisql_collection_child_changes(coll);
				/* change_path() sets it again if it is still one */
				plisql_collection_set_lobs(coll, entry, NULL);
			}
			return;
		}
	}

	value = changed_value(estate, change, step + 1, elemtype, value, &isnull);
	check_collection_element(type->tbltype, value, isnull);
	if (!change->check_only)
		plisql_collection_set_key(coll, key, value, isnull);
}

/*
 * Get the row type of a record, and the index of the field that a step of a
 * path leads to.  The caller has to release the row type.
 */
static TupleDesc
find_path_field(PLiSQL_type * type, PLiSQL_path_step * pathstep, int *fieldno)
{
	TupleDesc	tupdesc = lookup_rowtype_tupdesc(type->typoid, type->atttypmod);

	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(tupdesc, i);

		if (!attr->attisdropped &&
			attr->atttypid == pathstep->type->typoid &&
			strcmp(NameStr(attr->attname), pathstep->fieldname) == 0)
		{
			*fieldno = i;
			return tupdesc;
		}
	}

	/* it was there when the function was compiled */
	ereport(ERROR,
			(errcode(ERRCODE_UNDEFINED_COLUMN),
			 errmsg("type %s has been changed since this routine was compiled",
					format_type_be(type->typoid))));
}

/*
 * Follow the path from step on, which is a field of a record, and return the
 * record with the change.
 *
 * A record that is NULL as a whole starts with its default values or with all
 * fields NULL, as an Oracle record does.
 */
static Datum
changed_record(PLiSQL_execstate * estate, PathChange * change, int step,
			   PLiSQL_type * type, Datum value, bool isnull)
{
	PLiSQL_path_step *pathstep = &change->path->steps[step];
	PLiSQL_type *fieldtype = pathstep->type;
	MemoryContext oldcxt;
	TupleDesc	tupdesc;
	Datum	   *values;
	bool	   *nulls;
	int			fieldno;

	tupdesc = find_path_field(type, pathstep, &fieldno);
	oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
	values = palloc0_array(Datum, tupdesc->natts);
	nulls = palloc_array(bool, tupdesc->natts);
	if (isnull && change->defaults[step] != (Datum) 0)
	{
		value = change->defaults[step];
		isnull = false;
		change->default_lobs_used = change->defaults_have_lobs;
	}
	if (isnull)
		memset(nulls, true, tupdesc->natts * sizeof(bool));
	else
	{
		HeapTupleHeader td = DatumGetHeapTupleHeader(value);
		HeapTupleData tuple;

		tuple.t_len = HeapTupleHeaderGetDatumLength(td);
		ItemPointerSetInvalid(&tuple.t_self);
		tuple.t_tableOid = InvalidOid;
		tuple.t_data = td;
		heap_deform_tuple(&tuple, tupdesc, values, nulls);
	}
	MemoryContextSwitchTo(oldcxt);

	values[fieldno] = changed_value(estate, change, step + 1, fieldtype,
									values[fieldno], &nulls[fieldno]);

	oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
	if (fieldtype->tbltype != NULL && !nulls[fieldno])
		values[fieldno] =
			plisql_collection_flatten_sql((PLiSQL_expanded_collection *)
										  DatumGetEOHP(values[fieldno]),
										  &nulls[fieldno]);
	value = HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls));
	MemoryContextSwitchTo(oldcxt);
	ReleaseTupleDesc(tupdesc);

	return value;
}

/*
 * Follow the path from step on, which is a field of an open record, and do the
 * change there.  As in change_collection(), an error leaves everything as it
 * was.
 */
static void
change_open_record(PLiSQL_execstate * estate, PathChange * change, int step,
				   PLiSQL_type * type, PLiSQL_open_record * rec)
{
	PLiSQL_path *path = change->path;
	PLiSQL_path_step *pathstep = &path->steps[step];
	PLiSQL_type *fieldtype = pathstep->type;
	TupleDesc	tupdesc;
	int			fnumber;
	Datum		value = (Datum) 0;
	bool		isnull = true;

	check_stack_depth();

	tupdesc = find_path_field(type, pathstep, &fnumber);
	ReleaseTupleDesc(tupdesc);
	fnumber++;

	if (fieldtype->tbltype != NULL &&
		(step + 1 < path->nsteps || change->stmt != NULL))
	{
		PLiSQL_coll_meta meta;
		PLiSQL_expanded_collection *coll;

		plisql_coll_meta_from_tbltype(fieldtype->tbltype, &meta);
		coll = plisql_open_record_collection(rec, fnumber, &meta);
		/* without a collection, there is an error below */
		if (!change->check_only && coll != NULL)
			plisql_open_record_change(rec, fnumber);
		if (step + 1 < path->nsteps)
			change_collection(estate, change, step + 1, fieldtype, coll);
		else
			apply_coll_method(change, coll, fieldtype->tbltype);
		if (!change->check_only)
			plisql_open_record_changed(rec, fnumber);
		return;
	}

	if (step + 1 < path->nsteps)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
		PLiSQL_open_record *child;

		child = plisql_open_record_record(rec, fnumber, fieldtype->typoid,
										  fieldtype->atttypmod);
		MemoryContextSwitchTo(oldcxt);
		if (child != NULL)
		{
			if (!change->check_only)
				plisql_open_record_change(rec, fnumber);
			change_open_record(estate, change, step + 1, fieldtype, child);
			return;
		}
		value = expanded_record_get_field(rec->erh, fnumber, &isnull);
	}

	value = changed_value(estate, change, step + 1, fieldtype, value, &isnull);
	if (change->check_only)
		return;
	if (fieldtype->tbltype != NULL && !isnull)
		value = plisql_collection_flatten_sql((PLiSQL_expanded_collection *)
											  DatumGetEOHP(value), &isnull);
	plisql_open_record_set(rec, fnumber, value, isnull);
}

/*
 * Return value, which the path up to step leads to, with the change.  It is of
 * the given type; a collection is returned as an expanded one, which can be
 * the argument.
 */
static Datum
changed_value(PLiSQL_execstate * estate, PathChange * change, int step,
			  PLiSQL_type * type, Datum value, bool *isnull)
{
	PLiSQL_expanded_collection *coll;

	check_stack_depth();

	if (step == change->path->nsteps && change->stmt == NULL)
	{
		*isnull = change->isnull;
		return change->value;
	}
	if (step < change->path->nsteps &&
		change->path->steps[step].fieldname != NULL)
	{
		value = changed_record(estate, change, step, type, value, *isnull);
		*isnull = false;
		return value;
	}

	coll = expand_collection(estate, type, value, *isnull, true);
	if (step < change->path->nsteps)
		change_collection(estate, change, step, type, coll);
	else
		apply_coll_method(change, coll, type->tbltype);
	*isnull = false;
	return EOHPGetRWDatum(&coll->hdr);
}

/*
 * Get the innermost element of a collection that a path leads to or through,
 * or NULL.  An element that is a collection doesn't count, as its elements have
 * their own LOBs.  *nsteps is the number of steps to it, and *collp is the
 * collection that it is in.
 */
static PLiSQL_collection_entry *
path_lob_entry(PLiSQL_execstate * estate, PathChange * change, int *nsteps,
			   PLiSQL_expanded_collection **collp, bool mark)
{
	PLiSQL_path *path = change->path;
	PLiSQL_expanded_collection *coll;

	*nsteps = 0;
	*collp = NULL;
	if (path->basetype->tbltype == NULL || path->nsteps == 0)
		return NULL;

	coll = datum_collection(estate, estate->datums[path->varno]);
	for (int i = 0; i < path->nsteps && coll != NULL; i++)
	{
		PLiSQL_collection_entry *entry;

		if (mark)
			coll->has_lobs = true;
		else if (!coll->has_lobs)
			return NULL;
		entry = plisql_collection_find_entry(coll, &change->keys[i]);
		if (entry == NULL || entry->isnull)
			return NULL;
		if (path->steps[i].type->tbltype == NULL)
		{
			*nsteps = i + 1;
			*collp = coll;
			return entry;
		}
		coll = (PLiSQL_expanded_collection *) DatumGetEOHP(entry->value);
	}
	return NULL;
}

/* Get the position of the field that a step leads to, and the type */
static int
path_field(PLiSQL_path * path, int step, Oid *typid)
{
	PLiSQL_type *type = step > 0 ? path->steps[step - 1].type : path->basetype;
	TupleDesc	tupdesc = lookup_rowtype_tupdesc_domain(type->typoid, type->atttypmod, false);
	int			result = 0;

	for (int i = 0; i < tupdesc->natts; i++)
	{
		if (!TupleDescAttr(tupdesc, i)->attisdropped &&
			strcmp(NameStr(TupleDescAttr(tupdesc, i)->attname), path->steps[step].fieldname) == 0)
		{
			result = plisql_field_position(tupdesc, i + 1);
			*typid = TupleDescAttr(tupdesc, i)->atttypid;
		}
	}
	ReleaseTupleDesc(tupdesc);
	return result;
}

/*
 * Which LOBs of tables does the thing have that a path leads to?
 */
static const PLiSQL_lobs *
path_lobs(PLiSQL_execstate * estate, PathChange * change)
{
	PLiSQL_path *path = change->path;
	PLiSQL_datum *datum = plisql_get_datum(estate, estate->datums[path->varno]);
	PLiSQL_collection_entry *entry;
	PLiSQL_expanded_collection *coll;
	const PLiSQL_lobs *lobs;
	int			nsteps;

	if (path->nsteps == 0)
		return get_lobs(estate, datum);

	entry = path_lob_entry(estate, change, &nsteps, &coll, false);
	if (entry != NULL)
		lobs = entry->lobs;
	else
		lobs = datum->dtype == PLISQL_DTYPE_RECFIELD ? get_lobs(estate, datum) : NULL;

	for (; nsteps < path->nsteps && lobs != NULL; nsteps++)
	{
		Oid			typid = InvalidOid;
		int			field;

		if (path->steps[nsteps].fieldname == NULL)
			return plisql_unknown_lobs();
		field = path_field(path, nsteps, &typid);
		lobs = plisql_lobs_of_field(lobs, field, typid);
	}
	return lobs;
}

static void change_path_value(PLiSQL_execstate * estate, PathChange * change);

/*
 * Do a change at the end of a path.
 */
static void
change_path(PLiSQL_execstate * estate, PathChange * change)
{
	PLiSQL_path *path = change->path;
	PLiSQL_datum *datum = plisql_get_datum(estate, estate->datums[path->varno]);
	PLiSQL_collection_entry *entry;
	PLiSQL_expanded_collection *coll;
	const PLiSQL_lobs *field_lobs;
	const PLiSQL_lobs *entry_lobs;
	int			nsteps;

	if (change->check_only)
	{
		change_path_value(estate, change);
		return;
	}

	/* A change of something else keeps what we know about LOBs */
	field_lobs = datum->dtype == PLISQL_DTYPE_RECFIELD && path->nsteps > 0 ?
		get_own_lobs(estate, datum, NULL) : NULL;
	entry = path_lob_entry(estate, change, &nsteps, &coll, false);
	entry_lobs = entry ? plisql_copy_lobs(get_eval_mcontext(estate), entry->lobs) : NULL;

	change_path_value(estate, change);

	if (field_lobs == NULL && entry_lobs == NULL && change->lobs == NULL &&
		!change->default_lobs_used)
		return;

	entry = path_lob_entry(estate, change, &nsteps, &coll, true);
	if (entry != NULL)
	{
		const PLiSQL_lobs *lobs = entry_lobs;

		if (change->stmt == NULL && nsteps == path->nsteps)
			lobs = change->lobs;
		else if (change->stmt == NULL && path->steps[nsteps].fieldname != NULL)
		{
			Oid			typid = InvalidOid;
			int			field = path_field(path, nsteps, &typid);
			const PLiSQL_lobs *new = change->lobs;

			/* of a record in the record, we don't know more */
			if (nsteps + 1 < path->nsteps &&
				(new != NULL || plisql_lobs_of_field(lobs, field, typid) != NULL))
				new = plisql_unknown_lobs();
			lobs = plisql_replace_lobs_of_field(get_eval_mcontext(estate), lobs, field, new);
		}
		if (change->default_lobs_used)
			lobs = plisql_unknown_lobs();
		set_entry_lobs(coll, entry, path->steps[nsteps - 1].type, lobs);
	}
	if (datum->dtype == PLISQL_DTYPE_RECFIELD)
	{
		if (path->nsteps == 0)
			set_lobs(estate, datum, change->lobs);
		else if (field_lobs != NULL ||
				 (entry == NULL && (change->lobs != NULL || change->default_lobs_used)))
			set_lobs(estate, datum, plisql_unknown_lobs());
	}
}

static void
change_path_value(PLiSQL_execstate * estate, PathChange * change)
{
	PLiSQL_path *path = change->path;
	PLiSQL_datum *datum = plisql_get_datum(estate, estate->datums[path->varno]);
	PLiSQL_expanded_collection *coll = NULL;
	PLiSQL_field_coll *field_coll = NULL;
	PLiSQL_rec *rec = NULL;
	Datum		value;
	bool		isnull;
	Oid			valtype;
	int32		valtypmod;

	if (path->nsteps == 0 && change->stmt == NULL)
	{
		/* a whole collection in a field of a record variable */
		Assert(datum->dtype == PLISQL_DTYPE_RECFIELD);
		if (change->check_only)
			return;
		value = change->value;
		isnull = change->isnull;
		if (!isnull)
			value = plisql_collection_flatten_sql((PLiSQL_expanded_collection *)
												  DatumGetEOHP(value), &isnull);
		exec_assign_value(estate, datum, value, isnull,
						  path->basetype->typoid, path->basetype->atttypmod);
		return;
	}
	if (path->basetype->tbltype == NULL)
	{
		/* a record in a field of a record variable */
		PLiSQL_recfield *field = (PLiSQL_recfield *) datum;

		Assert(datum->dtype == PLISQL_DTYPE_RECFIELD);
		if (path_has_collection(change, 0))
			field_coll = recfield_open_record(estate, field, path->basetype);
		if (field_coll != NULL)
		{
			rec = recfield_record(estate, field);
			if (!change->check_only)
				field_collection_changes(rec, field_coll);
			change_open_record(estate, change, 0, path->basetype,
							   field_coll->open);
			if (!change->check_only)
				replace_field_lobs(rec, field_coll->fnumber, NULL);
			return;
		}
		exec_eval_datum(estate, datum, &valtype, &valtypmod, &value, &isnull);
		value = changed_value(estate, change, 0, path->basetype, value, &isnull);
		if (!change->check_only)
			exec_assign_value(estate, datum, value, isnull,
							  path->basetype->typoid, path->basetype->atttypmod);
		return;
	}

	coll = datum_collection(estate, datum);
	if (datum->dtype == PLISQL_DTYPE_RECFIELD)
	{
		PLiSQL_recfield *field = (PLiSQL_recfield *) datum;

		field_coll = recfield_collection(estate, field);
		if (!change->check_only)
		{
			rec = recfield_target(estate, field);
			field_coll->fnumber = field->finfo.fnumber;

			if (can_defer_field(rec, field, path->basetype))
				field_collection_changes(rec, field_coll);
			else
			{
				rec = NULL;
				/* until the change is in the record, too */
				field_coll->version = 0;
			}
		}
	}

	if (path->nsteps > 0)
		change_collection(estate, change, 0, path->basetype, coll);
	else
		apply_coll_method(change, coll, path->type->tbltype);
	if (change->check_only)
		return;

	/*
	 * The elem[] cache in var->value no longer reflects the collection.
	 * Leaving it to exec_eval_datum() to rebuild on demand is the whole
	 * point: refreshing it here would mean to go through all elements.
	 */
	if (field_coll == NULL)
	{
		((PLiSQL_var *) datum)->collection_flat_valid = false;
		return;
	}

	if (rec != NULL)
	{
		replace_field_lobs(rec, field_coll->fnumber, NULL);
		return;
	}

	/* a record only has the elem[] */
	value = plisql_collection_flatten_sql(coll, &isnull);
	exec_assign_value(estate, datum, value, isnull, path->basetype->typoid,
					  path->basetype->atttypmod);
	field_coll->version =
		recfield_record(estate, (PLiSQL_recfield *) datum)->erh->er_version;
}

/*
 * Get what a path leads to.  A collection can be an expanded one.  The result
 * can refer to the storage of the variable.
 */
static Datum
read_path_value(PLiSQL_execstate * estate, PathChange * change, bool *isnull)
{
	PLiSQL_path *path = change->path;
	PLiSQL_datum *datum = estate->datums[path->varno];
	PLiSQL_type *type = path->basetype;
	Datum		value;
	Oid			valtype;
	int32		valtypmod;

	if (type->tbltype != NULL)
		value = plisql_collection_get_expanded_ro(datum_collection(estate, datum),
												  isnull);
	else
		exec_eval_datum(estate, datum, &valtype, &valtypmod, &value, isnull);

	for (int i = 0; i < path->nsteps; i++)
	{
		if (type->tbltype != NULL)
		{
			PLiSQL_expanded_collection *coll;

			coll = expand_collection(estate, type, value, *isnull, false);
			value = plisql_collection_get_key(coll, &change->keys[i], isnull);
		}
		else if (!*isnull)
		{
			MemoryContext oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
			int			fieldno;
			TupleDesc	tupdesc = find_path_field(type, &path->steps[i], &fieldno);
			PLiSQL_open_record *rec = plisql_datum_open_record(value);

			ReleaseTupleDesc(tupdesc);
			if (rec != NULL && plisql_open_record_is_valid(rec))
				value = plisql_open_record_get(rec, fieldno + 1, isnull);
			else
				value = GetAttributeByNum(DatumGetHeapTupleHeader(value),
										  fieldno + 1, isnull);
			MemoryContextSwitchTo(oldcxt);
		}
		type = path->steps[i].type;
	}

	return value;
}

/* ----------
 * exec_stmt_coll_assign		"coll(i) := value"
 *
 * Writes one element through the collection runtime instead of building a
 * whole new elem[] and storing it.  That is what makes a fill loop linear
 * rather than quadratic, and it is also the only form that can leave holes
 * intact, since a dense array cannot represent them.
 * ----------
 */
static int
exec_stmt_coll_assign(PLiSQL_execstate * estate, PLiSQL_stmt_coll_assign * stmt)
{
	PLiSQL_path *path = stmt->path;
	PathChange	change;
	Oid			valtype;
	int32		valtypmod;

	start_path(estate, path, &change);
	eval_path_defaults(estate, &change);
	change.value = exec_eval_expr(estate, stmt->val, &change.isnull, &valtype,
								  &valtypmod);
	change.lobs = value_lobs(estate, stmt->val, change.value, valtype, change.isnull);

	/*
	 * Oracle's error order: uninitialized first, then an out-of-range or
	 * over-limit subscript, and only then "beyond count".  These two checks
	 * must run before the value is coerced below: neither depends on the
	 * coerced value, and running them first is what makes "v(1) := bogus"
	 * on an uninitialized or out-of-range v report the uninitialized/
	 * subscript error rather than a coercion failure.
	 */
	if (path->basetype->tbltype != NULL)
	{
		PLiSQL_coll_meta meta;

		plisql_collection_check_initialized(datum_collection(estate,
															 estate->datums[path->varno]),
											"coll(i) := ...");
		plisql_coll_meta_from_tbltype(path->basetype->tbltype, &meta);
		plisql_collection_check_subscript(&meta, change.keys[0].index);
	}

	/* This can run any code, so it comes before looking at the collection. */
	change.value = coerce_to_path_type(estate, path->type, change.value,
									   &change.isnull, valtype, valtypmod);
	if (change.lobs != NULL && !change.isnull && path->type->tbltype != NULL)
		set_element_lobs((PLiSQL_expanded_collection *) DatumGetEOHP(change.value),
						 change.lobs);
	change_path(estate, &change);

	exec_eval_cleanup(estate);
	if (estate->stmt_mcontext != NULL)
		MemoryContextReset(estate->stmt_mcontext);

	return PLISQL_RC_OK;
}

/*
 * Evaluate the default values of the records that EXTEND adds.
 */
static void
eval_extend_defaults(PLiSQL_execstate * estate, PathChange * change)
{
	PLiSQL_tbl_type *tbltype = change->path->type->tbltype;
	int32		count = change->key.index;
	MemoryContext stmt_mcontext = get_stmt_mcontext(estate);

	if (change->stmt->arg2 != NULL || tbltype->elemtype == NULL ||
		!plisql_type_has_defaults(tbltype->elemtype))
		return;

	/* there will be an error if the count is not valid */
	if (count <= 0 || count > MaxArraySize ||
		(tbltype->tbl_kind == PLISQL_TBL_VARRAY && count > tbltype->varray_limit))
		return;

	change->newelems = MemoryContextAllocHuge(stmt_mcontext,
											  count * sizeof(Datum));
	for (int32 i = 0; i < count; i++)
	{
		CHECK_FOR_INTERRUPTS();
		change->newelems[i] = make_default_record(estate,
												  tbltype->elemtype->rectype,
												  stmt_mcontext,
												  &change->newelem_lobs);
	}
}

/* ----------
 * exec_stmt_coll_method		EXTEND, TRIM and DELETE() as statements
 *
 * Calls the runtime directly on the collection that the path leads to.  That
 * is what makes EXTEND amortized O(1) instead of O(n) -- the previous route
 * mutated a copy and densified it back into elem[] on every call -- and it is
 * what lets holes survive a mutation at all.
 *
 * Failure atomicity comes from the runtime rather than from copying: each of
 * these operations validates everything it can before it touches the
 * collection, and the mutation that follows cannot fail except by running
 * out of memory while growing the entry vector, which happens before the
 * size changes.  So there is no window in which a raised error leaves the
 * collection half-updated.
 * ----------
 */
static int
exec_stmt_coll_method(PLiSQL_execstate * estate, PLiSQL_stmt_coll_method * stmt)
{
	PLiSQL_path *path = stmt->path;
	PathChange	change;
	bool		is_delete = (stmt->method != PLISQL_COLL_METHOD_EXTEND &&
							 stmt->method != PLISQL_COLL_METHOD_TRIM);
	bool		isnull = false;
	bool		isnull2 = false;

	start_path(estate, path, &change);
	change.stmt = stmt;
	change.key.index = 1;

	/* the count of EXTEND and TRIM is an integer just like a subscript */
	if (stmt->arg != NULL)
		isnull = !exec_eval_coll_key(estate, path->type->tbltype,
									 stmt->arg, &change.key);
	if (stmt->arg2 != NULL)
		isnull2 = !exec_eval_coll_key(estate, path->type->tbltype,
									  stmt->arg2, &change.key2);

	if (isnull || isnull2)
	{
		Datum		value;
		bool		collisnull;

		value = read_path_value(estate, &change, &collisnull);
		plisql_collection_check_initialized(expand_collection(estate, path->type,
															  value, collisnull,
															  false),
											is_delete ? "DELETE" :
											stmt->method == PLISQL_COLL_METHOD_EXTEND ?
											"EXTEND" : "TRIM");

		/* Oracle defines DELETE with a null subscript to do nothing */
		if (!is_delete && isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("%s count must not be null",
							stmt->method == PLISQL_COLL_METHOD_EXTEND ?
							"EXTEND" : "TRIM")));
		if (!is_delete)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("collection subscript must not be null")));
	}
	else
	{
		if (stmt->method == PLISQL_COLL_METHOD_EXTEND)
			eval_extend_defaults(estate, &change);
		change_path(estate, &change);
	}

	exec_eval_cleanup(estate);
	if (estate->stmt_mcontext != NULL)
		MemoryContextReset(estate->stmt_mcontext);

	return PLISQL_RC_OK;
}

/*
 * Evaluate the subscripts of the paths that a statement assigns to, and
 * initialize the hidden variables that it uses instead.
 *
 * The result is in the statement-lifespan context.
 */
static PathChange *
start_element_targets(PLiSQL_execstate * estate, List *targets)
{
	PathChange *changes;
	int			i = 0;

	changes = MemoryContextAlloc(get_stmt_mcontext(estate),
								 list_length(targets) * sizeof(PathChange));
	foreach_ptr(PLiSQL_element_target, target, targets)
	{
		if (!target->is_input)
			start_path(estate, target->path, &changes[i]);
		i++;
	}

	/* as in Oracle, all subscripts come before any value */
	i = 0;
	foreach_ptr(PLiSQL_element_target, target, targets)
	{
		PLiSQL_datum *datum = estate->datums[target->varno];
		PLiSQL_type *type = target->path->type;
		Datum		value = (Datum) 0;
		bool		isnull = true;

		if (target->is_input)
		{
			i++;
			continue;
		}
		if (target->copyin)
			value = read_path_value(estate, &changes[i], &isnull);

		/*
		 * Do not check any constraint, which could be one that forbids NULL.
		 */
		if (type->tbltype != NULL)
		{
			PLiSQL_expanded_collection *coll;

			coll = isnull ? NULL :
				expand_collection(estate, type, value, false, false);
			if (coll != NULL)
				coll = plisql_collection_copy(coll,
											  plisql_datum_context(estate, datum));
			plisql_var_collection_assign(estate, (PLiSQL_var *) datum, coll);
		}
		else if (datum->dtype == PLISQL_DTYPE_VAR)
		{
			PLiSQL_var *var = (PLiSQL_var *) datum;
			MemoryContext oldcxt;

			oldcxt = MemoryContextSwitchTo(plisql_datum_context(estate, datum));
			if (!isnull)
				value = datumCopy(value, type->typbyval, type->typlen);
			MemoryContextSwitchTo(oldcxt);
			assign_simple_var(estate, var, value, isnull,
							  !isnull && !type->typbyval);
		}
		else if (!isnull)
			exec_move_row_from_datum(estate, (PLiSQL_variable *) datum, value);
		else
		{
			PLiSQL_rec *rec = (PLiSQL_rec *) datum;

			Assert(rec->dtype == PLISQL_DTYPE_REC);
			if (rec->erh != NULL)
				DeleteExpandedObject(ExpandedRecordGetDatum(rec->erh));
			rec->erh = NULL;
		}
		if (target->copyin && !isnull)
			set_lobs(estate, datum, path_lobs(estate, &changes[i]));
		exec_eval_cleanup(estate);
		i++;
	}

	return changes;
}

/*
 * Assign the values that the hidden variables have got to the paths.  Nothing
 * is changed if that fails for any of them.
 */
static void
finish_element_targets(PLiSQL_execstate * estate, List *targets,
					   PathChange * changes)
{
	int			i = 0;

	foreach_ptr(PLiSQL_element_target, target, targets)
	{
		if (!target->is_input)
			eval_path_defaults(estate, &changes[i]);
		i++;
	}

	/* the first pass is only a check */
	for (int pass = list_length(targets) > 1 ? 0 : 1; pass < 2; pass++)
	{
		i = 0;
		foreach_ptr(PLiSQL_element_target, target, targets)
		{
			PathChange *change = &changes[i++];
			PLiSQL_datum *datum = estate->datums[target->varno];

			if (target->is_input)
				continue;
			change->check_only = (pass == 0);
			change->lobs = get_lobs(estate, datum);
			if (target->path->type->tbltype != NULL)
				change->value =
					plisql_collection_get_expanded_ro(((PLiSQL_var *) datum)->collection,
													  &change->isnull);
			else
			{
				Oid			valtype;
				int32		valtypmod;

				exec_eval_datum(estate, datum, &valtype, &valtypmod,
								&change->value, &change->isnull);
				change->value = coerce_to_path_type(estate, target->path->type,
													change->value,
													&change->isnull,
													valtype, valtypmod);
			}
			change_path(estate, change);
			exec_eval_cleanup(estate);
		}
	}
}

/* ----------
 * exec_stmt_element_target		a statement that assigns to elements
 *
 * See PLiSQL_element_target.
 * ----------
 */
static int
exec_stmt_element_target(PLiSQL_execstate * estate,
						 PLiSQL_stmt_element_target * stmt)
{
	PLiSQL_stmt *body = (PLiSQL_stmt *) linitial(stmt->body);
	MemoryContext stmt_mcontext;
	PathChange *changes;
	int			rc;

	/* A subscript can't be the index of the FORALL: that has no value yet. */
	if (body->cmd_type == PLISQL_STMT_FORALL)
		assign_simple_var(estate,
						  (PLiSQL_var *) estate->datums[((PLiSQL_stmt_forall *) body)->var->dno],
						  (Datum) 0, true, false);

	changes = start_element_targets(estate, stmt->targets);
	stmt_mcontext = get_stmt_mcontext(estate);
	push_stmt_mcontext(estate);

	estate->no_row_for_target = false;
	rc = exec_stmts(estate, stmt->body);

	pop_stmt_mcontext(estate);

	/* without a row, the targets keep their values */
	if (!estate->no_row_for_target)
		finish_element_targets(estate, stmt->targets, changes);
	MemoryContextReset(stmt_mcontext);

	return rc;
}

/* ----------
 * exec_stmt_coll_copy		"target := source" between collection variables
 *
 * Copies the collection itself rather than routing the value through its
 * SQL form, so holes survive.  See PLiSQL_stmt_coll_copy.
 * ----------
 */
static int
exec_stmt_coll_copy(PLiSQL_execstate * estate, PLiSQL_stmt_coll_copy * stmt)
{
	PLiSQL_var *target = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->varno]);
	PLiSQL_var *src = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->srcvarno]);
	PLiSQL_expanded_collection *coll;

	Assert(target->datatype->tbltype != NULL);
	Assert(src->datatype->tbltype != NULL);

	plisql_var_collection_ensure(estate, src);
	if (src->isnull)
	{
		if (target->notnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("null value cannot be assigned to variable \"%s\" declared NOT NULL",
							target->refname)));
		plisql_check_type_constraints(target->datatype, (Datum) 0, true,
									  PLISQL_TARGET_VARIABLE, target->refname);
		plisql_var_collection_assign(estate, target, NULL);
		return PLISQL_RC_OK;
	}

	/*
	 * Copy before installing.  plisql_var_collection_assign() frees the
	 * target's old collection last, but the copy has to be taken while the
	 * source is still intact -- and for "t := t" the source IS the old
	 * target.
	 */
	/*
	 * src->isnull was already handled above, so per the contract on
	 * PLiSQL_var.collection this must be non-NULL.  An Assert alone would
	 * compile out in a release build and leave plisql_collection_copy() to
	 * dereference a NULL collection's meta field, so check explicitly.
	 */
	if (src->collection == NULL)
		elog(ERROR, "collection variable \"%s\" has no collection representation",
			 src->refname);
	if (target->datatype->tbltype != src->datatype->tbltype)
		check_collection_elements(target->datatype->tbltype, src->collection);
	coll = plisql_collection_copy(src->collection,
								  plisql_datum_context(estate,
													   (PLiSQL_datum *) target));

	plisql_var_collection_assign(estate, target, coll);

	return PLISQL_RC_OK;
}

/* ----------
 * LOBs of a table
 *
 * In Oracle, a CLOB or BLOB variable has a locator, and DBMS_LOB changes the
 * LOB that it stands for.  If the locator is from a query, this is a LOB in a
 * table.  Here, the variable has a copy of the value, and with it a reference
 * to where the value comes from (see pl_lob.c).
 *
 * References follow their values: into variables, fields of records and
 * elements of collections, and through arguments and results of PL/iSQL
 * routines.  Everything else that computes a LOB makes a new one, which is only
 * in memory.  If a value is from a table, but we lost track of where it was,
 * the reference is an unknown one, and writing is an error.  Without that, the
 * write would change the copy and not the table, and nobody would notice.
 *
 * When a procedure of DBMS_LOB is called that changes its first argument, and
 * this has a reference, then the argument gets the current value of the LOB
 * first, as others can have written to it, too.  When the procedure is done,
 * the new value is the new content of the LOB, see OraLobSetCurrent().
 * ----------
 */

/*
 * The arguments of a call that is about to happen.  Evaluating them can call
 * other routines, so the routine that is entered has to find out whether it is
 * the one.
 */
typedef struct LobCall
{
	FuncExpr	func;			/* only to compare it */
	bool		active;			/* false after the routine took them */
	bool		writes_lob;		/* DBMS_LOB is going to change args[0] */
	PLiSQL_execstate *estate;	/* of the caller */
	List	   *exprs;			/* the arguments */
	MemoryContext context;		/* for args */
	int			nargs;
	const PLiSQL_lobs **args;	/* NULL if no argument has a LOB */
	PLiSQL_var **vars;			/* arguments that are variables */
} LobCall;

/* What the routine returned that ended last */
static struct
{
	bool		valid;
	FuncExpr	func;			/* only to compare it */
	bool		in_place;		/* the first variable has its new value */
	PLiSQL_lobs *result;
	int			nargs;			/* number of OUT and IN OUT arguments */
	PLiSQL_lobs **args;
	ParamListInfo params;		/* of the CALL statement, only to compare it */
	MemoryContext context;
} returned_lobs = {0};

PLiSQL_routine_state plisql_routine_state = {0};
int64		plisql_sql_rowcount = -1;
uint64		plisql_blocks_run = 0;

/* Has this session ever had a reference in a variable? */
static bool lobs_used = false;

/*
 * How often has a routine that was called by a query returned a LOB of a table?
 * If this changes during a query, then the LOBs that it got from functions can
 * be such LOBs.
 */
static uint64 table_lobs_returned = 0;

/*
 * The same for all routines, for the parts of an expression of PL/iSQL.  These
 * are the last calls that did, only to compare them.
 */
static uint64 routine_lobs_returned = 0;
static FuncExpr routines_with_lobs[16];

/* Parameters of the anonymous block that is about to start */
ParamListInfo plisql_block_params = NULL;

/* Variables of packages may have LOBs with writes that were rolled back */
static OraLobRollback package_rollback = {0};

/* Find the record of a field, and the number of the field (0 if unknown) */
static PLiSQL_rec *
lob_field(PLiSQL_execstate * estate, PLiSQL_recfield * recfield, int *fnumber)
{
	PLiSQL_rec *rec;

	if (OidIsValid(recfield->pkgoid))
		rec = (PLiSQL_rec *) get_package_datum_bydno(estate, recfield->pkgoid,
													 recfield->recparentno);
	else
		rec = (PLiSQL_rec *) estate->datums[recfield->recparentno];

	*fnumber = 0;
	if (rec->erh != NULL)
	{
		ExpandedRecordFieldInfo finfo;

		if (expanded_record_lookup_field(rec->erh, recfield->fieldname, &finfo) &&
			finfo.fnumber > 0)
			*fnumber = finfo.fnumber;
	}
	return rec;
}

/*
 * Does the collection in a field of a record have elements with LOBs of
 * tables?
 */
static bool
field_collection_has_lobs(PLiSQL_rec * rec, int fnumber)
{
	if (rec->erh == NULL || fnumber <= 0)
		return false;
	foreach_ptr(PLiSQL_field_coll, entry, rec->field_colls)
	{
		if (entry->fnumber == fnumber && entry->coll != NULL &&
			entry->version == rec->erh->er_version && entry->coll->has_lobs)
			return true;
	}
	return false;
}

/*
 * Get the LOBs of tables that a variable or a record field has.  The result
 * can belong to the variable.
 *
 * The elements of collections know themselves which LOBs they have.  For a
 * field with such a collection, *has_elements is set to true.
 */
static const PLiSQL_lobs *
get_own_lobs(PLiSQL_execstate * estate, PLiSQL_datum * datum, bool *has_elements)
{
	if (!lobs_used)
		return NULL;

	datum = plisql_get_datum(estate, datum);

	if (datum->dtype == PLISQL_DTYPE_VAR)
	{
		PLiSQL_var *var = (PLiSQL_var *) datum;

		if (var->collection != NULL && var->collection->has_lobs)
			return plisql_unknown_lobs();
		return var->lobs;
	}
	if (datum->dtype == PLISQL_DTYPE_REC)
		return ((PLiSQL_rec *) datum)->lobs;
	if (datum->dtype == PLISQL_DTYPE_RECFIELD)
	{
		int			fnumber;
		PLiSQL_rec *rec = lob_field(estate, (PLiSQL_recfield *) datum, &fnumber);

		if (fnumber > 0 && has_elements != NULL &&
			field_collection_has_lobs(rec, fnumber))
			*has_elements = true;
		if (fnumber > 0 && rec->lobs != NULL)
		{
			TupleDesc	tupdesc = expanded_record_get_tupdesc(rec->erh);
			MemoryContext oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
			PLiSQL_lobs *result;

			result = plisql_lobs_of_field(rec->lobs,
										  plisql_field_position(tupdesc, fnumber),
										  TupleDescAttr(tupdesc, fnumber - 1)->atttypid);
			MemoryContextSwitchTo(oldcontext);
			return result;
		}
	}
	return NULL;
}

/*
 * The same for somebody who gets a copy of the whole value, and with it only
 * the contents of the elements of collections, but not their LOBs.
 */
static const PLiSQL_lobs *
get_lobs(PLiSQL_execstate * estate, PLiSQL_datum * datum)
{
	bool		has_elements = false;
	const PLiSQL_lobs *lobs = get_own_lobs(estate, datum, &has_elements);

	if (has_elements)
		return plisql_unknown_lobs();

	if (!lobs_used)
		return NULL;
	datum = plisql_get_datum(estate, datum);
	if (datum->dtype == PLISQL_DTYPE_REC)
	{
		PLiSQL_rec *rec = (PLiSQL_rec *) datum;

		foreach_ptr(PLiSQL_field_coll, entry, rec->field_colls)
		{
			if (!field_collection_has_lobs(rec, entry->fnumber))
				continue;
			lobs = plisql_replace_lobs_of_field(get_eval_mcontext(estate), lobs,
												plisql_field_position(expanded_record_get_tupdesc(rec->erh),
																	  entry->fnumber),
												plisql_unknown_lobs());
		}
	}
	return lobs;
}

/* Say that we don't know which LOBs the elements of a collection have */
static void
mark_collection(PLiSQL_expanded_collection *coll)
{
	if (coll->has_lobs)
		return;					/* it still has its own */
	coll->has_lobs = true;
	for (int i = 0; i < coll->nentries; i++)
	{
		if (coll->entries[i].isnull)
			continue;
		if (PLISQL_COLL_IS_NESTED(&coll->meta))
			mark_collection((PLiSQL_expanded_collection *)
							DatumGetEOHP(coll->entries[i].value));
		else
			plisql_collection_set_lobs(coll, &coll->entries[i],
									   plisql_unknown_lobs());
	}
}

/*
 * Say which LOBs the elements of a new collection have.  Each field in "lobs"
 * is the number of an element then, see constructor_lobs().
 */
static void
set_element_lobs(PLiSQL_expanded_collection *coll, const PLiSQL_lobs *lobs)
{
	if (lobs->refs[0].field == PLISQL_LOB_ANY_FIELD || lobs->refs[0].field == 0)
	{
		mark_collection(coll);
		return;
	}
	for (int i = 0; i < lobs->nrefs; i++)
	{
		PLiSQL_collection_entry *entry;
		const PLiSQL_lobs *element;

		if (lobs->refs[i].field > coll->nentries)
			continue;
		entry = &coll->entries[lobs->refs[i].field - 1];
		if (entry->isnull)
			continue;
		if (PLISQL_COLL_IS_NESTED(&coll->meta))
		{
			mark_collection((PLiSQL_expanded_collection *) DatumGetEOHP(entry->value));
			coll->has_lobs = true;
			continue;
		}
		element = plisql_lobs_of_field(lobs, lobs->refs[i].field, coll->meta.elemtypoid);
		if (element != NULL)
			plisql_collection_set_lobs(coll, entry, element);
	}
	lobs_used = true;
}

/* "lobs" is what the value of the entry has, which is of the type */
static void
set_entry_lobs(PLiSQL_expanded_collection *coll, PLiSQL_collection_entry *entry,
			   PLiSQL_type * type, const PLiSQL_lobs *lobs)
{
	PLiSQL_lobs *new = NULL;

	if (lobs != NULL && !entry->isnull)
	{
		TupleDesc	tupdesc = NULL;

		if (type_is_rowtype(type->typoid))
			tupdesc = lookup_rowtype_tupdesc_domain(type->typoid, type->atttypmod, false);
		new = plisql_lobs_for_type(CurrentMemoryContext, type->typoid, tupdesc, lobs);
		if (tupdesc != NULL)
			ReleaseTupleDesc(tupdesc);
		lobs_used = true;
	}
	plisql_collection_set_lobs(coll, entry, new);
	if (new != NULL)
		pfree(new);
}

/* The same for a record */
static void
set_record_lobs(PLiSQL_rec * rec, const PLiSQL_lobs *lobs)
{
	PLiSQL_lobs *old = rec->lobs;

	rec->lobs = NULL;
	if (lobs != NULL && rec->erh != NULL)
	{
		rec->lobs = plisql_lobs_for_type(rec->erh->hdr.eoh_context, InvalidOid,
										 expanded_record_get_tupdesc(rec->erh), lobs);
		lobs_used = true;
	}
	if (old != NULL)
		pfree(old);
}

/* ... and for a field of a record */
static void
replace_field_lobs(PLiSQL_rec * rec, int fnumber, const PLiSQL_lobs *lobs)
{
	PLiSQL_lobs *old = rec->lobs;

	if (old == NULL && lobs == NULL)
		return;
	rec->lobs =
		plisql_replace_lobs_of_field(rec->erh->hdr.eoh_context, old,
									 plisql_field_position(expanded_record_get_tupdesc(rec->erh),
														   fnumber),
									 lobs);
	if (old != NULL)
		pfree(old);
}

/*
 * A value was assigned to a variable or a record field: this is what it has.
 */
static void
set_lobs(PLiSQL_execstate * estate, PLiSQL_datum * datum, const PLiSQL_lobs *lobs)
{
	if (lobs == NULL)
		return;					/* the assignment has removed the old ones */

	datum = plisql_get_datum(estate, datum);

	if (datum->dtype == PLISQL_DTYPE_VAR)
	{
		PLiSQL_var *var = (PLiSQL_var *) datum;
		PLiSQL_lobs *old = var->lobs;

		if (var->isnull)
			return;
		if (var->datatype->tbltype != NULL)
		{
			if (var->collection != NULL)
				set_element_lobs(var->collection, lobs);
			return;
		}

		/* in a string, it is only a copy for Oracle, too */
		var->lobs = plisql_lobs_for_type(plisql_datum_context(estate, datum),
										 var->datatype->typoid, NULL, lobs);
		if (old != NULL)
			pfree(old);
		lobs_used = true;
	}
	else if (datum->dtype == PLISQL_DTYPE_REC)
		set_record_lobs((PLiSQL_rec *) datum,
						lobs->refs[0].field == 0 ? plisql_unknown_lobs() : lobs);
	else if (datum->dtype == PLISQL_DTYPE_RECFIELD)
	{
		int			fnumber;
		PLiSQL_rec *rec = lob_field(estate, (PLiSQL_recfield *) datum, &fnumber);

		if (fnumber > 0)
		{
			Oid			typid = TupleDescAttr(expanded_record_get_tupdesc(rec->erh),
											  fnumber - 1)->atttypid;
			bool		is_clob;

			if (!plisql_can_have_lob(typid))
				return;
			if (!OraTypeIsLob(typid, &is_clob) || lobs->refs[0].field != 0 ||
				(bool) lobs->refs[0].lob.ref.is_clob != is_clob)
				lobs = plisql_unknown_lobs();
			replace_field_lobs(rec, fnumber, lobs);
			lobs_used = true;
		}
	}
}

/*
 * After a row with these columns was assigned to the target: what it has.
 */
static void
set_row_lobs(PLiSQL_execstate * estate, PLiSQL_variable * target,
			 TupleDesc tupdesc, const PLiSQL_lobs *lobs)
{
	if (lobs != NULL && is_whole_object(target, tupdesc))
		lobs = plisql_unknown_lobs();
	if (target->dtype == PLISQL_DTYPE_REC)
		set_record_lobs((PLiSQL_rec *) target, lobs);
	else if (lobs != NULL)
	{
		PLiSQL_row *row = (PLiSQL_row *) target;
		bool		is_row = target->dtype == PLISQL_DTYPE_ROW;

		for (int i = 0; i < lobs->nrefs; i++)
		{
			int			field = lobs->refs[i].field;
			PLiSQL_lob_ref ref = lobs->refs[i];
			union
			{
				PLiSQL_lobs lobs;
				char		space[offsetof(PLiSQL_lobs, refs) + sizeof(PLiSQL_lob_ref)];
			}			one;

			one.lobs.nrefs = 1;
			ref.field = 0;
			memcpy(one.lobs.refs, &ref, sizeof(ref));
			if (!is_row)
				set_lobs(estate, (PLiSQL_datum *) target, &one.lobs);
			else if (field <= row->nfields && row->varnos[field - 1] >= 0)
				set_lobs(estate, estate->datums[row->varnos[field - 1]], &one.lobs);
		}
	}
}

/*
 * The number of rows that INTO gets.  SPI_processed is the number of changed
 * rows, which differs if the RETURNING clause has aggregates.
 */
static uint64
returned_rows(SPITupleTable *tuptab)
{
	return tuptab != NULL ? tuptab->numvals : SPI_processed;
}

/*
 * Take the columns with references from the result of a query, see
 * plisql_take_lob_columns().  If a column is just a parameter, it has what the
 * variable has.  "is_static" tells that the parameters are our variables, else
 * they are in "params", if that is not NULL.  "returned" is table_lobs_returned
 * before the query was executed.
 */
static PLiSQL_lobs **
take_lob_columns(PLiSQL_execstate * estate, SPITupleTable *tuptab, bool is_static,
				 ParamListInfo params, uint64 returned)
{
	PLiSQL_lobs **rows = plisql_take_lob_columns(tuptab);

	for (uint64 i = 0; rows != NULL && i < tuptab->numvals; i++)
	{
		int			n = 0;

		if (rows[i] == NULL)
			continue;
		for (int j = 0; j < rows[i]->nrefs; j++)
		{
			PLiSQL_lob_ref ref = rows[i]->refs[j];
			uint64		paramid = ref.lob.ref.id;

			if (ref.lob.ref.format == ORA_LOB_REF_FUNCTION)
			{
				if (table_lobs_returned == returned)
					continue;
				memset(&ref.lob, 0, sizeof(ref.lob));
			}
			else if (ref.lob.ref.format == ORA_LOB_REF_PARAM)
			{
				const PLiSQL_lobs *lobs;

				memset(&ref.lob, 0, sizeof(ref.lob));
				if (!lobs_used)
					continue;
				if (is_static && paramid > 0 && paramid <= estate->ndatums)
				{
					lobs = get_lobs(estate, estate->datums[paramid - 1]);
					if (lobs == NULL)
						continue;
					if (lobs->refs[0].field == 0)
						ref.lob = lobs->refs[0].lob;
				}
				else if (params != NULL && params->paramlobs != NULL &&
						 paramid > 0 && paramid <= params->numParams)
				{
					lobs = params->paramlobs[paramid - 1];
					if (lobs == NULL)
						continue;
					if (lobs->refs[0].field == 0)
						ref.lob = lobs->refs[0].lob;
				}
			}
			rows[i]->refs[n++] = ref;
		}
		rows[i]->nrefs = n;
		if (n == 0)
			rows[i] = NULL;
	}
	return rows;
}

/*
 * A cursor was opened.  The portal has a copy of the values of the parameters.
 * Remember which LOBs they have, for fetch_rows().  The parameters are those in
 * "params", or else the variables in "expr".
 */
static void
remember_cursor_lobs(PLiSQL_execstate * estate, Portal portal,
					 PLiSQL_expr * expr, ParamListInfo params)
{
	ParamListInfo copy = portal->portalParams;
	int			dno = -1;

	if (copy == NULL)
		return;
	copy->paramlobs = MemoryContextAllocZero(portal->portalContext,
											 copy->numParams * sizeof(void *));
	if (!lobs_used)
		return;

	if (params != NULL)
	{
		for (int i = 0; i < Min(copy->numParams, params->numParams); i++)
		{
			if (params->paramlobs != NULL)
				copy->paramlobs[i] = plisql_copy_lobs(portal->portalContext,
													  params->paramlobs[i]);
		}
		return;
	}

	while ((dno = bms_next_member(expr->paramnos, dno)) >= 0)
	{
		const PLiSQL_lobs *lobs = get_lobs(estate, estate->datums[dno]);

		/* a collection can have two numbers, see make_datum_param() */
		for (int i = dno; lobs != NULL && i < copy->numParams; i += estate->ndatums)
			copy->paramlobs[i] = plisql_copy_lobs(portal->portalContext, lobs);
	}
}

/*
 * Get the next rows of a cursor into SPI_tuptable, and what they have.
 */
static PLiSQL_lobs **
fetch_rows(PLiSQL_execstate * estate, Portal portal, FetchDirection direction,
		   long count)
{
	uint64		returned = table_lobs_returned;
	ParamListInfo params = portal->portalParams;
	ParamListInfo saved_params = estate->lob_params;

	if (params != NULL && params->paramlobs != NULL)
		estate->lob_params = params;
	portal->showLobRefs = true;
	plisql_routine_state.in_query = true;
	SPI_scroll_cursor_fetch(portal, direction, count);
	plisql_routine_state.in_query = false;
	portal->showLobRefs = false;
	estate->lob_params = saved_params;

	if (portal->lobRefs > 0)
		return take_lob_columns(estate, SPI_tuptable, false, params, returned);

	/* it was not opened by PL/iSQL, or has no LOB of a table */
	foreach_node(PlannedStmt, pstmt, portal->stmts)
	{
		if (pstmt->commandType == CMD_SELECT && SPI_tuptable != NULL)
			return plisql_unknown_lob_columns(SPI_tuptable, pstmt->planTree->targetlist);
	}
	return NULL;
}

/*
 * Is the value one of the values of its branches?  NVL returns a copy, as in
 * Oracle.
 */
static bool
has_branches(Node *node)
{
	return IsA(node, CaseExpr) ||
		(IsA(node, CoalesceExpr) && !((CoalesceExpr *) node)->isnvl);
}

/*
 * What does an argument or a part of a value have?
 *
 * Only for elements of collections: "element" is the one that was just read, and
 * plisql_element_lobs tells what it has.
 */
static const PLiSQL_lobs *
node_lobs(PLiSQL_execstate * estate, Node *node, PLiSQL_var **var, Node *element)
{
	node = strip_implicit_coercions(node);

	if (IsA(node, FieldSelect))
	{
		FieldSelect *fselect = (FieldSelect *) node;
		Node	   *arg = (Node *) fselect->arg;
		const PLiSQL_lobs *lobs = node_lobs(estate, arg, NULL, element);
		TupleDesc	tupdesc;
		int			field;

		if (lobs == NULL)
			return NULL;
		tupdesc = lookup_rowtype_tupdesc_domain(exprType(arg), exprTypmod(arg), true);
		if (tupdesc == NULL)
			return plisql_unknown_lobs();
		field = plisql_field_position(tupdesc, fselect->fieldnum);
		ReleaseTupleDesc(tupdesc);
		return plisql_lobs_of_field(lobs, field, fselect->resulttype);
	}
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXTERN)
	{
		int			dno = ((Param *) node)->paramid - 1;
		PLiSQL_datum *datum;

		/* See make_datum_param() */
		if (((Param *) node)->paramtype == PLISQL_COLLECTIONOID)
			dno -= estate->ndatums;
		if (dno < 0 || dno >= estate->ndatums)
			return NULL;
		datum = estate->datums[dno];

		if (var != NULL)
		{
			datum = plisql_get_datum(estate, datum);
			if (datum->dtype == PLISQL_DTYPE_VAR)
				*var = (PLiSQL_var *) datum;
		}
		return get_lobs(estate, datum);
	}
	if (has_branches(node))
	{
		const PLiSQL_lobs *lobs = NULL;

		/* we can't tell yet which one it will be */
		(void) branch_lobs(estate, node, (Datum) 0, &lobs);
		return lobs ? plisql_unknown_lobs() : NULL;
	}
	if (element != NULL && is_collection_element(node) && equal(node, element))
		return plisql_element_lobs;
	if (is_constructor(node))
		return constructor_lobs(estate, node);
	return NULL;
}

/*
 * For a part of an expression: can it be a LOB of a table that an element of a
 * collection had, or that a routine has returned?  For elements, we only know
 * whether there was any.
 */
static bool
may_have_seen_lobs(PLiSQL_execstate * estate, Node *node)
{
	node = strip_implicit_coercions(node);
	while (IsA(node, FieldSelect))
		node = strip_implicit_coercions((Node *) ((FieldSelect *) node)->arg);

	if (IsA(node, CaseExpr))
	{
		foreach_node(CaseWhen, when, ((CaseExpr *) node)->args)
		{
			if (may_have_seen_lobs(estate, (Node *) when->result))
				return true;
		}
		return ((CaseExpr *) node)->defresult != NULL &&
			may_have_seen_lobs(estate, (Node *) ((CaseExpr *) node)->defresult);
	}
	if (has_branches(node))
	{
		foreach_ptr(Node, arg, ((CoalesceExpr *) node)->args)
		{
			if (may_have_seen_lobs(estate, arg))
				return true;
		}
		return false;
	}
	if (is_collection_element(node))
		return plisql_element_lobs_read != estate->element_lobs_read;
	if (IsA(node, FuncExpr) && !is_constructor(node))
	{
		uint64		n = routine_lobs_returned - estate->routine_lobs_returned;

		if (n > lengthof(routines_with_lobs))
			return true;
		for (uint64 i = 1; i <= n; i++)
		{
			if (same_call((FuncExpr *) node,
						  &routines_with_lobs[(routine_lobs_returned - i) %
											  lengthof(routines_with_lobs)]))
				return true;
		}
	}
	return false;
}

/*
 * A collection or a record that is made of other values has the LOBs of all of
 * them.  Each field of the result is the number of an element or a field.
 */
static const PLiSQL_lobs *
constructor_lobs(PLiSQL_execstate * estate, Node *node)
{
	List	   *args;
	PLiSQL_lobs *result = NULL;
	TupleDesc	tupdesc = NULL;
	int			argno = 0;

	if (IsA(node, FuncExpr))
	{
		FuncExpr   *func = (FuncExpr *) node;

		if (func_expr_proc_oid(func) == F_PLISQL_COLL_CONSTRUCT)
			args = list_make1(linitial(func->args));
		else
			args = func->args;

		/* These take whole collections, so we don't know the elements */
		if (!IsA(linitial(args), ArrayExpr) ||
			func_expr_proc_oid(func) != F_PLISQL_COLL_CONSTRUCT)
		{
			foreach_ptr(Node, arg, args)
			{
				if (plisql_can_have_lob(exprType(arg)) &&
					(node_lobs(estate, arg, NULL, NULL) != NULL ||
					 may_have_seen_lobs(estate, arg)))
					return plisql_unknown_lobs();
			}
			return NULL;
		}
		args = ((ArrayExpr *) linitial(args))->elements;
	}
	else if (IsA(node, ArrayExpr))
		args = ((ArrayExpr *) node)->elements;
	else
	{
		args = ((RowExpr *) node)->args;
		tupdesc = lookup_rowtype_tupdesc_domain(((RowExpr *) node)->row_typeid, -1, true);
	}

	foreach_ptr(Node, arg, args)
	{
		const PLiSQL_lobs *lobs = NULL;
		PLiSQL_lobs *new;

		argno++;
		arg = strip_implicit_coercions(arg);
		if (!plisql_can_have_lob(exprType(arg)))
			continue;
		lobs = node_lobs(estate, arg, NULL, NULL);
		if (lobs == NULL && may_have_seen_lobs(estate, arg))
			lobs = plisql_unknown_lobs();
		if (lobs == NULL)
			continue;
		if (lobs->refs[0].field != 0)
			lobs = plisql_unknown_lobs();
		new = plisql_replace_lobs_of_field(CurrentMemoryContext, result,
										   tupdesc ? plisql_field_position(tupdesc, argno) : argno,
										   lobs);
		if (result != NULL)
			pfree(result);
		result = new;
	}
	if (tupdesc != NULL)
		ReleaseTupleDesc(tupdesc);
	return result;
}

/*
 * *lobs is set to what the result of a CASE or COALESCE has, which is what
 * DECODE is, too.  We find out which branch it was by comparing the value.
 * Returns false if this isn't clear; then *lobs is NULL only if no branch has
 * any.
 */
static bool
branch_lobs(PLiSQL_execstate * estate, Node *node, Datum value, const PLiSQL_lobs **lobs)
{
	List	   *branches = NIL;
	bool		clear = true;

	if (IsA(node, CaseExpr))
	{
		foreach_node(CaseWhen, when, ((CaseExpr *) node)->args)
			branches = lappend(branches, when->result);
		if (((CaseExpr *) node)->defresult != NULL)
			branches = lappend(branches, ((CaseExpr *) node)->defresult);
	}
	else
		branches = ((CoalesceExpr *) node)->args;

	foreach_ptr(Node, arg, branches)
	{
		Node	   *branch = strip_implicit_coercions(arg);
		const PLiSQL_lobs *branch_has = NULL;
		PLiSQL_var *var = NULL;

		if (has_branches(branch))
			clear &= branch_lobs(estate, branch, value, lobs);
		else if (is_collection_element(branch))
		{
			if (plisql_element_lobs != NULL)
				branch_has = plisql_unknown_lobs();
		}
		else if (IsA(branch, FuncExpr))
		{
			if (returned_lobs.valid && same_call((FuncExpr *) branch, &returned_lobs.func) &&
				returned_lobs.result != NULL)
				branch_has = plisql_unknown_lobs();
		}
		else
			branch_has = node_lobs(estate, branch, &var, NULL);

		if (branch_has == NULL)
			continue;
		if (value != (Datum) 0 && var != NULL && !is_value_of(var, (NullableDatum) {.value = value}))
			continue;
		if (var == NULL || (*lobs != NULL &&
							memcmp(branch_has->refs, (*lobs)->refs, sizeof(PLiSQL_lob_ref)) != 0))
			clear = false;
		*lobs = branch_has;
	}
	return clear;
}

/*
 * Does this make a collection or a record of its arguments, or return one of
 * them?
 */
static bool
is_constructor(Node *node)
{
	return IsA(node, RowExpr) || IsA(node, ArrayExpr) ||
		(IsA(node, FuncExpr) &&
		 FUNC_EXPR_FROM_PG_PROC(((FuncExpr *) node)->function_from) &&
		 (((FuncExpr *) node)->funcid == F_PLISQL_COLL_CONSTRUCT ||
		  ((FuncExpr *) node)->funcid == F_PLISQL_COLL_FROM_ARRAY_INTERNAL ||
		  ((FuncExpr *) node)->funcid == F_PLISQL_COLL_TO_ARRAY_INTERNAL ||
		  ((FuncExpr *) node)->funcid == F_PLISQL_COLL_GET_COLL_INTERNAL ||
		  ((FuncExpr *) node)->funcid == F_PLISQL_COLL_GET_COLL_STRING_INTERNAL ||
		  ((FuncExpr *) node)->funcid == F_ORA_MULTISET_OP ||
		  ((FuncExpr *) node)->funcid == F_ORA_COLLECTION_SET));
}

static bool
is_collection_element(Node *node)
{
	return IsA(node, FuncExpr) &&
		(func_expr_proc_oid((FuncExpr *) node) == F_PLISQL_COLL_GET_INTERNAL ||
		 func_expr_proc_oid((FuncExpr *) node) == F_PLISQL_COLL_GET_STRING_INTERNAL);
}

static bool
same_call(const FuncExpr *a, const FuncExpr *b)
{
	return a->funcid == b->funcid && a->pkgoid == b->pkgoid &&
		a->function_from == b->function_from && a->location == b->location;
}

static void
copy_call(FuncExpr *dst, const FuncExpr *src)
{
	dst->funcid = src->funcid;
	dst->pkgoid = src->pkgoid;
	dst->function_from = src->function_from;
	dst->location = src->location;
}

/*
 * Can the value of this expression of a query be a LOB of a table or have one?
 */
static bool
is_query_lob(PLiSQL_execstate * estate, Node *node)
{
	node = strip_implicit_coercions(node);
	if (node == NULL || !plisql_can_have_lob(exprType(node)))
		return false;

	if (IsA(node, Var))
		return true;
	if (IsA(node, FieldSelect))
		return is_query_lob(estate, (Node *) ((FieldSelect *) node)->arg);
	if (IsA(node, Param))
		return lobs_used && node_lobs(estate, node, NULL, NULL) != NULL;
	if (IsA(node, SubLink))
	{
		Query	   *query = castNode(Query, ((SubLink *) node)->subselect);

		if (query->commandType != CMD_SELECT)
			return true;
		return is_query_lob(estate, (Node *) linitial_node(TargetEntry, query->targetList)->expr);
	}
	if (IsA(node, CaseExpr))
	{
		foreach_node(CaseWhen, when, ((CaseExpr *) node)->args)
		{
			if (is_query_lob(estate, (Node *) when->result))
				return true;
		}
		return is_query_lob(estate, (Node *) ((CaseExpr *) node)->defresult);
	}
	if (has_branches(node) || is_constructor(node))
	{
		List	   *args;

		if (IsA(node, CoalesceExpr))
			args = ((CoalesceExpr *) node)->args;
		else if (IsA(node, RowExpr))
			args = ((RowExpr *) node)->args;
		else if (IsA(node, ArrayExpr))
			args = ((ArrayExpr *) node)->elements;
		else
			args = ((FuncExpr *) node)->args;
		foreach_ptr(Node, arg, args)
		{
			if (is_query_lob(estate, arg))
				return true;
		}
		return false;
	}
	if (is_collection_element(node))
		return plisql_element_lobs_read != estate->element_lobs_read;
	if (IsA(node, FuncExpr))
		return table_lobs_returned != estate->table_lobs_returned;
	return false;
}

/*
 * Which LOBs of tables does the value have that the expression has just
 * returned?  Only an expression that is a variable, an element of a collection,
 * a field of one of these, a call of a PL/iSQL function or a constructor with
 * such arguments can have any.  Others make a new LOB.
 */
static const PLiSQL_lobs *
value_lobs(PLiSQL_execstate * estate, PLiSQL_expr * expr, Datum value,
		   Oid valtype, bool isnull)
{
	Node	   *node;
	FieldSelect *fields[8];
	int			nfields = 0;
	const PLiSQL_lobs *lobs;
	MemoryContext oldcontext;

	if (isnull || (!lobs_used && expr->expr_simple_expr != NULL) ||
		!plisql_can_have_lob(valtype))
		return NULL;

	/* An expression with a subquery returns only the value */
	if (expr->expr_simple_expr == NULL)
	{
		CachedPlanSource *source = linitial(SPI_plan_get_plan_sources(expr->plan));
		Query	   *query = linitial_node(Query, source->query_list);

		if (query->commandType == CMD_SELECT &&
			!is_query_lob(estate, (Node *) linitial_node(TargetEntry, query->targetList)->expr))
			return NULL;
		return plisql_unknown_lobs();
	}

	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	node = strip_implicit_coercions((Node *) expr->expr_simple_expr);
	while (IsA(node, FieldSelect))
	{
		if (nfields < lengthof(fields))
			fields[nfields] = (FieldSelect *) node;
		nfields++;
		node = strip_implicit_coercions((Node *) ((FieldSelect *) node)->arg);
	}

	if (has_branches(node))
	{
		lobs = NULL;
		if (!branch_lobs(estate, node, value, &lobs) || nfields > 0)
			lobs = lobs ? plisql_unknown_lobs() : NULL;
		nfields = 0;
	}
	else if (is_collection_element(node))
		lobs = plisql_element_lobs;
	else if (is_constructor(node))
		lobs = constructor_lobs(estate, node);
	else if (IsA(node, FuncExpr))
		lobs = returned_lobs.valid && same_call((FuncExpr *) node, &returned_lobs.func) ?
			returned_lobs.result : NULL;
	else
	{
		lobs = node_lobs(estate, (Node *) expr->expr_simple_expr, NULL, NULL);
		nfields = 0;
	}

	if (lobs != NULL && nfields > lengthof(fields))
		lobs = plisql_unknown_lobs();
	else
	{
		while (lobs != NULL && nfields-- > 0)
		{
			Node	   *arg = (Node *) fields[nfields]->arg;
			TupleDesc	tupdesc;

			tupdesc = lookup_rowtype_tupdesc_domain(exprType(arg), exprTypmod(arg), true);
			if (tupdesc == NULL)
				lobs = plisql_unknown_lobs();
			else
			{
				lobs = plisql_lobs_of_field(lobs,
											plisql_field_position(tupdesc, fields[nfields]->fieldnum),
											fields[nfields]->resulttype);
				ReleaseTupleDesc(tupdesc);
			}
		}
	}

	/* the source can be the target of the assignment that follows */
	lobs = plisql_copy_lobs(CurrentMemoryContext, lobs);
	MemoryContextSwitchTo(oldcontext);
	return lobs;
}

/* Does this procedure of a package change the LOB that is its first argument? */
static bool
is_lob_writer(FuncExpr *func)
{
	static const char *const writers[] = {
		"append", "converttoblob", "converttoclob", "copy", "erase", "trim",
		"write", "writeappend"
	};
	char	   *procname;
	size_t		len;

	if (!FUNC_EXPR_FROM_PACKAGE(func->function_from) ||
		get_package_namespace(func->pkgoid) != PG_SYS_NAMESPACE ||
		strcmp(get_package_name(func->pkgoid), "dbms_lob") != 0)
		return false;

	/* this is the qualified name, and a part of it can have quotes */
	procname = get_internal_function_name(func);
	if (strrchr(procname, '.') != NULL)
		procname = strrchr(procname, '.') + 1;
	if (*procname == '"')
		procname++;
	len = strcspn(procname, "\"");

	for (int i = 0; i < lengthof(writers); i++)
	{
		if (len == strlen(writers[i]) && pg_strncasecmp(procname, writers[i], len) == 0)
			return true;
	}
	return false;
}

static void
alloc_call_arguments(LobCall * call)
{
	if (call->args != NULL)
		return;
	call->nargs = list_length(call->exprs);
	call->args = MemoryContextAllocZero(call->context,
										call->nargs * sizeof(PLiSQL_lobs *));
	call->vars = MemoryContextAllocZero(call->context,
										call->nargs * sizeof(PLiSQL_var *));
}

/*
 * Before a call: look for arguments with LOBs of tables.  "call" has to exist
 * until it is over, and the caller has to reset plisql_routine_state.call.
 */
static void
start_lob_call(PLiSQL_execstate * estate, FuncExpr *func, bool writes_lob,
			   LobCall * call)
{
	int			argno = 0;

	returned_lobs.valid = false;
	estate->element_lobs_read = plisql_element_lobs_read;
	estate->routine_lobs_returned = routine_lobs_returned;
	memset(call, 0, sizeof(LobCall));
	copy_call(&call->func, func);
	call->active = true;
	call->writes_lob = writes_lob;
	call->estate = estate;
	call->exprs = func->args;
	call->context = get_eval_mcontext(estate);
	plisql_routine_state.call = call;
	if (!lobs_used && !writes_lob)
		return;

	foreach_ptr(Node, arg, func->args)
	{
		PLiSQL_var *var = NULL;
		const PLiSQL_lobs *lobs;
		MemoryContext oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

		lobs = plisql_can_have_lob(exprType(arg)) ? node_lobs(estate, arg, &var, NULL) : NULL;
		if (lobs != NULL || (writes_lob && argno == 0))
		{
			alloc_call_arguments(call);
			call->args[argno] = plisql_copy_lobs(CurrentMemoryContext, lobs);
			call->vars[argno] = var;
		}
		argno++;
		MemoryContextSwitchTo(oldcontext);
	}
}

/*
 * The arguments of a call are evaluated, and an element of a collection that has
 * LOBs of tables was read.
 */
void
plisql_note_element_lobs(Node *node)
{
	LobCall    *call = plisql_routine_state.call;
	int			argno = 0;

	if (call == NULL || !call->active || node == NULL)
		return;

	foreach_ptr(Node, arg, call->exprs)
	{
		if (!IsA(arg, Param) && plisql_can_have_lob(exprType(arg)))
		{
			MemoryContext oldcontext = MemoryContextSwitchTo(call->context);
			const PLiSQL_lobs *lobs = node_lobs(call->estate, arg, NULL, node);

			if (lobs != NULL)
			{
				alloc_call_arguments(call);
				call->args[argno] = plisql_copy_lobs(CurrentMemoryContext, lobs);
			}
			MemoryContextSwitchTo(oldcontext);
		}
		argno++;
	}
}

static bool
call_writes_lob(PLiSQL_expr * expr)
{
	CachedPlan *cplan = SPI_plan_get_cached_plan(expr->plan);
	bool		result = false;

	if (cplan == NULL)
		return false;
	if (list_length(cplan->stmt_list) == 1)
	{
		Node	   *stmt = linitial_node(PlannedStmt, cplan->stmt_list)->utilityStmt;

		if (stmt != NULL && IsA(stmt, CallStmt))
			result = is_lob_writer(((CallStmt *) stmt)->funcexpr);
	}
	ReleaseCachedPlan(cplan, CurrentResourceOwner);
	return result;
}

/* The same for a CALL statement */
static void
start_call_statement(PLiSQL_execstate * estate, PLiSQL_stmt_call * stmt, LobCall * call)
{
	CachedPlan *cplan = SPI_plan_get_cached_plan(stmt->expr->plan);

	memset(call, 0, sizeof(LobCall));
	plisql_routine_state.call = NULL;
	returned_lobs.valid = false;
	if (cplan == NULL)
		return;
	if (list_length(cplan->stmt_list) == 1)
	{
		Node	   *call_stmt = linitial_node(PlannedStmt, cplan->stmt_list)->utilityStmt;

		if (call_stmt != NULL && IsA(call_stmt, CallStmt))
			start_lob_call(estate, ((CallStmt *) call_stmt)->funcexpr,
						   stmt->writes_lob, call);
	}
	ReleaseCachedPlan(cplan, CurrentResourceOwner);
}

/* ... and after it, for the variables that are OUT and IN OUT arguments */
static void
set_returned_lobs(PLiSQL_execstate * estate, PLiSQL_row * row, LobCall * call)
{
	if (!returned_lobs.valid || !same_call(&call->func, &returned_lobs.func))
		return;
	for (int i = 0; i < Min(row->nfields, returned_lobs.nargs); i++)
	{
		if (row->varnos[i] >= 0)
			set_lobs(estate, estate->datums[row->varnos[i]], returned_lobs.args[i]);
	}
	returned_lobs.valid = false;
}

static bool
contains_node(Node *node, void *wanted)
{
	if (node == NULL)
		return false;
	if (node == wanted)
		return true;
	return expression_tree_walker(node, contains_node, wanted);
}

/*
 * Is it PL/iSQL that calls this routine, and not SQL or another language that
 * the PL/iSQL routine "caller" has called?
 *
 * That's the case if it's the procedure of the CALL statement that runs in the
 * caller, or if the call is in the expression that the caller is evaluating.
 * The latter can also be an argument of CALL.  A block or CALL that is run by
 * EXECUTE IMMEDIATE counts as well, but not the functions in the arguments of that.
 */
static bool
is_called_by(PLiSQL_execstate * caller, FunctionCallInfo fcinfo)
{
	Node	   *call = fcinfo->flinfo ? fcinfo->flinfo->fn_expr : NULL;

	if (fcinfo->context != NULL && IsA(fcinfo->context, CallContext))
	{
		ParamListInfo params = castNode(CallContext, fcinfo->context)->params;

		return params != NULL && params->plCaller == caller;
	}
	if (fcinfo->context != NULL && IsA(fcinfo->context, InlineCodeBlock))
		return castNode(InlineCodeBlock, fcinfo->context)->plCaller == caller;

	return call != NULL &&
		(contains_node((Node *) caller->running_expr, call) ||
		 contains_node((Node *) caller->paramLI->callArg, call));
}

/*
 * Can the routine that is being called end the transaction?
 *
 * CALL tells that.  As in Oracle, a function can do it if no SQL statement is
 * involved: if it is called in an expression of a PL/iSQL routine that can do it
 * itself.
 */
bool
plisql_is_nonatomic_call(FunctionCallInfo fcinfo)
{
	PLiSQL_execstate *caller = plisql_routine_state.estate;
	Oid			userid;
	int			sec_context;

	if (fcinfo->context != NULL)
		return IsA(fcinfo->context, CallContext) &&
			!castNode(CallContext, fcinfo->context)->atomic;

	if (caller == NULL || caller->atomic || !is_called_by(caller, fcinfo))
		return false;

	/* These are the restrictions that ExecuteCallStmt() has for procedures */
	if (GetGUCNestLevel() != caller->eval_guc_level)
		return false;			/* the function has a SET clause */
	GetUserIdAndSecContext(&userid, &sec_context);
	return (sec_context & ~SECURITY_LOCAL_USERID_CHANGE) == 0;
}

/*
 * The PL/iSQL routine that has called this one, or NULL if it was SQL.
 */
PLiSQL_execstate *
plisql_direct_caller(PLiSQL_execstate * estate)
{
	if (estate->caller != NULL && estate->fcinfo != NULL &&
		is_called_by(estate->caller, estate->fcinfo))
		return estate->caller;
	return NULL;
}

/*
 * Has the client called this routine, or one that has called it, as a statement
 * of its own?
 */
bool
plisql_called_by_client(PLiSQL_execstate * estate)
{
	PLiSQL_execstate *caller;
	Node	   *context;

	while ((caller = plisql_direct_caller(estate)) != NULL)
		estate = caller;
	context = estate->fcinfo ? estate->fcinfo->context : NULL;

	return context != NULL &&
		((IsA(context, CallContext) && ((CallContext *) context)->toplevel) ||
		 (IsA(context, InlineCodeBlock) && ((InlineCodeBlock *) context)->toplevel));
}

/*
 * A routine starts.  The handlers restore plisql_routine_state at the end.
 * fcinfo is NULL for triggers and anonymous blocks.
 */
static void
enter_routine(PLiSQL_execstate * estate, FunctionCallInfo fcinfo)
{
	PLiSQL_execstate *caller = plisql_routine_state.estate;

	estate->caller = caller;
	estate->fcinfo = fcinfo;

	/* If the levels are the same, it makes no difference */
	if (caller != NULL && fcinfo != NULL &&
		caller->chain_level < estate->chain_level &&
		is_called_by(caller, fcinfo))
		estate->chain_level = caller->chain_level;

	/* As in Oracle, SQL does not pass SQLCODE on to the functions it calls */
	if (plisql_routine_state.sql_running || plisql_routine_state.in_query)
		plisql_routine_state.error = NULL;

	plisql_routine_state.estate = estate;

	/* The levels of an autonomous transaction are not those of the caller */
	plisql_routine_state.chain_level =
		estate->func->fn_is_autonomous ? PG_INT32_MAX : estate->chain_level;
	plisql_routine_state.call = NULL;
	plisql_routine_state.sql_running = false;
	plisql_routine_state.forall_rows = 0;
	plisql_routine_state.in_query = false;
	plisql_routine_state.autonomous_call = false;
}

/*
 * A routine has ended, the caller goes on.  If it "failed" because of an SQL
 * statement, a handler of the caller has to know that.
 */
void
plisql_leave_routine(const PLiSQL_routine_state *caller, bool failed)
{
	PLiSQL_routine_state routine = plisql_routine_state;

	plisql_routine_state = *caller;

	/* COMMIT can have changed the levels */
	if (caller->estate != NULL && !caller->estate->func->fn_is_autonomous)
		plisql_routine_state.chain_level = caller->estate->chain_level;
	if (failed && routine.estate != caller->estate)
		plisql_abort_savepoints(caller->estate, routine.chain_level);
	if (failed && routine.sql_running && !caller->sql_running)
	{
		plisql_routine_state.sql_running = true;
		plisql_routine_state.forall_rows = routine.forall_rows;
	}
}

/* Is this argument the value that the variable still has? */
static bool
is_value_of(PLiSQL_var * var, NullableDatum arg)
{
	return var != NULL && !var->isnull && !arg.isnull &&
		OraTypeIsLob(var->datatype->typoid, NULL) &&
		(var->value == arg.value ||
		 datum_image_eq(var->value, arg.value, false, -1));
}

/*
 * A procedure of DBMS_LOB is going to change the LOB that the variable "src" of
 * its caller has.  Let its parameter have the same value, and not a copy.  All
 * those parameters are NOCOPY.
 *
 * Nobody else uses the value: if other routines can see the variable, calls get
 * a copy, see plisql_param_fetch().
 */
static void
share_lob_buffer(PLiSQL_execstate * caller, PLiSQL_var * src, PLiSQL_var * param)
{
	if (src->notnull || src->isconst || param->isnull ||
		plisql_type_has_constraints(src->datatype) ||
		src->datatype->typoid != param->datatype->typoid)
		return;

	if (src->lob_buffer == NULL)
	{
		OraLobBuffer *buffer = OraLobMakeBuffer(plisql_datum_context(caller, (PLiSQL_datum *) src),
												&src->value);

		free_var_old_value(src);
		src->value = PointerGetDatum(buffer->value);
		src->freeval = true;
		src->lob_buffer = buffer;
	}
	free_var_old_value(param);
	param->value = src->value;
	param->freeval = false;
	ora_lob_buffer = src->lob_buffer;
	ora_lob_buffer->changed = false;
}

/* Can the argument of a function in a query be a LOB of a table? */
static bool
is_table_lob_argument(PLiSQL_execstate * caller, Node *node, NullableDatum arg)
{
	node = strip_implicit_coercions(node);
	if (IsA(node, Var))
		return true;

	/* These can be columns of other tables or of a subquery */
	if (IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) ||
		(IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC))
		return true;
	if (lobs_used && caller != NULL && may_have_seen_lobs(caller, node))
		return true;
	if (has_branches(node))
	{
		List	   *branches = NIL;

		if (IsA(node, CaseExpr))
		{
			foreach_node(CaseWhen, when, ((CaseExpr *) node)->args)
				branches = lappend(branches, when->result);
			if (((CaseExpr *) node)->defresult != NULL)
				branches = lappend(branches, ((CaseExpr *) node)->defresult);
		}
		else
			branches = ((CoalesceExpr *) node)->args;
		foreach_ptr(Node, branch, branches)
		{
			if (is_table_lob_argument(caller, branch, arg))
				return true;
		}
	}

	/* The planner replaces the parameters of a dynamic statement */
	if (IsA(node, Const) && lobs_used && caller != NULL &&
		caller->lob_params != NULL && caller->lob_params->paramlobs != NULL)
	{
		ParamListInfo params = caller->lob_params;

		for (int i = 0; i < params->numParams; i++)
		{
			if (params->paramlobs[i] != NULL && !params->params[i].isnull &&
				OraTypeIsLob(params->params[i].ptype, NULL) &&
				datum_image_eq(params->params[i].value, arg.value, false, -1))
				return true;
		}
	}

	/* A variable? */
	if (IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXTERN &&
		lobs_used && caller != NULL)
	{
		int			paramid = ((Param *) node)->paramid;

		if (caller->lob_params != NULL)
		{
			if (caller->lob_params->paramlobs != NULL && paramid > 0 &&
				paramid <= caller->lob_params->numParams &&
				caller->lob_params->paramlobs[paramid - 1] != NULL)
				return true;
		}
		else if (paramid > 0 && paramid <= caller->ndatums &&
				 caller->datums[paramid - 1] != NULL &&
				 caller->datums[paramid - 1]->dtype != PLISQL_DTYPE_VAR &&
				 get_lobs(caller, caller->datums[paramid - 1]) != NULL)
			return true;

		/* In a cursor for dynamic SQL we don't know which one */
		for (int i = 0; i < caller->ndatums; i++)
		{
			PLiSQL_var *var = (PLiSQL_var *) caller->datums[i];

			if (var != NULL && var->dtype == PLISQL_DTYPE_VAR && var->lobs != NULL &&
				is_value_of(var, arg))
				return true;
		}
	}
	return false;
}

/* The same for a collection or a record */
static bool
has_table_lobs(PLiSQL_execstate * caller, Node *node)
{
	node = strip_implicit_coercions(node);
	if (IsA(node, Var) || IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) ||
		(IsA(node, Param) && ((Param *) node)->paramkind == PARAM_EXEC))
		return true;
	if (!lobs_used || caller == NULL)
		return false;
	if (caller->lob_params == NULL)
		return node_lobs(caller, node, NULL, NULL) != NULL ||
			may_have_seen_lobs(caller, node);

	/* a dynamic statement: it can be any of its parameters */
	for (int i = 0; i < caller->lob_params->numParams; i++)
	{
		if (caller->lob_params->paramlobs != NULL &&
			caller->lob_params->paramlobs[i] != NULL &&
			!OraTypeIsLob(caller->lob_params->params[i].ptype, NULL))
			return true;
	}
	return may_have_seen_lobs(caller, node);
}

/*
 * A procedure of DBMS_LOB is going to change the LOB in its parameter.  If this
 * is one of a table, let it start with what the LOB has now, and return true if
 * that is a new value.
 */
static bool
start_lob_write(PLiSQL_execstate * estate, PLiSQL_var * var)
{
	MemoryContext oldcontext;
	varlena    *value;
	bool		result;

	estate->lob_argument = var;
	if (var->lobs == NULL)
		return false;

	oldcontext = MemoryContextSwitchTo(estate->datum_context);
	estate->written_lob = plisql_copy_lobs(CurrentMemoryContext, var->lobs);
	result = OraLobGetCurrent(&estate->written_lob->refs[0].lob, &value);
	if (result)
		assign_simple_var(estate, var, PointerGetDatum(value), false, true);
	MemoryContextSwitchTo(oldcontext);
	return result;
}

/*
 * A query has called a routine, and not an expression of PL/iSQL.  It passes
 * the value of a LOB only, so we can't write to it.  For those of a table this
 * must be an error, and not only change the variable.
 */
static void
mark_query_arguments(PLiSQL_execstate * estate, PLiSQL_function * func,
					 FunctionCallInfo fcinfo)
{
	List	   *args;

	estate->called_by_sql = true;
	if (!IsA(fcinfo->flinfo->fn_expr, FuncExpr))
		return;
	args = ((FuncExpr *) fcinfo->flinfo->fn_expr)->args;

	for (int i = 0; i < Min(func->fn_nargs, list_length(args)); i++)
	{
		PLiSQL_datum *datum = estate->datums[func->fn_argvarnos[i]];
		const PLiSQL_lobs *lobs;

		if (!fcinfo->args[i].isnull &&
			(datum->dtype == PLISQL_DTYPE_REC ||
			 (datum->dtype == PLISQL_DTYPE_VAR &&
			  ((PLiSQL_var *) datum)->datatype->tbltype != NULL)))
		{
			if (plisql_can_have_lob(exprType(list_nth(args, i))) &&
				has_table_lobs(estate->caller, list_nth(args, i)))
				set_lobs(estate, datum, plisql_unknown_lobs());
			continue;
		}
		if (datum->dtype != PLISQL_DTYPE_VAR || fcinfo->args[i].isnull ||
			!OraTypeIsLob(((PLiSQL_var *) datum)->datatype->typoid, NULL) ||
			!is_table_lob_argument(estate->caller, list_nth(args, i), fcinfo->args[i]))
			continue;

		lobs = plisql_unknown_lobs();

		/* A dynamic CALL gives us the parameters */
		if (fcinfo->context != NULL && IsA(fcinfo->context, CallContext))
		{
			ParamListInfo params = castNode(CallContext, fcinfo->context)->params;
			Node	   *arg = strip_implicit_coercions(list_nth(args, i));

			if (params != NULL && params->paramlobs != NULL && IsA(arg, Param) &&
				((Param *) arg)->paramkind == PARAM_EXTERN &&
				((Param *) arg)->paramid > 0 &&
				((Param *) arg)->paramid <= params->numParams &&
				params->paramlobs[((Param *) arg)->paramid - 1] != NULL)
				lobs = params->paramlobs[((Param *) arg)->paramid - 1];
		}

		/* DBMS_LOB and the like only read the others */
		if (func->item != NULL &&
			get_package_namespace(func->item->pkey) == PG_SYS_NAMESPACE)
		{
			if (i > 0 || !is_lob_writer((FuncExpr *) fcinfo->flinfo->fn_expr))
				return;
			set_lobs(estate, datum, lobs);
			(void) start_lob_write(estate, (PLiSQL_var *) datum);
			return;
		}
		set_lobs(estate, datum, lobs);
	}
}

/* On entry of a routine: is it the one that was called with LOBs of tables? */
static void
take_lob_arguments(PLiSQL_execstate * estate, PLiSQL_function * func,
				   FunctionCallInfo fcinfo)
{
	Node	   *expr = fcinfo->flinfo ? (Node *) fcinfo->flinfo->fn_expr : NULL;
	LobCall    *call = plisql_routine_state.call;

	enter_routine(estate, fcinfo);

	if (func->fn_prokind == PROKIND_ANONYMOUS_BLOCK)
	{
		ParamListInfo params = plisql_block_params;

		plisql_block_params = NULL;
		if (params == NULL || params->paramlobs == NULL)
			return;
		estate->block_params = params;
		for (int i = 0; i < Min(func->fn_nargs, params->numParams); i++)
			set_lobs(estate, estate->datums[func->fn_argvarnos[i]],
					 params->paramlobs[i]);
		return;
	}

	if (call == NULL || !call->active || expr == NULL || !IsA(expr, FuncExpr) ||
		!same_call((FuncExpr *) expr, &call->func))
	{
		if (expr != NULL)
			mark_query_arguments(estate, func, fcinfo);
		return;
	}
	call->active = false;

	/* Other calls in the arguments can have returned LOBs of tables */
	if (call->estate->routine_lobs_returned != routine_lobs_returned ||
		call->estate->element_lobs_read != plisql_element_lobs_read)
	{
		int			argno = 0;

		foreach_ptr(Node, arg, call->exprs)
		{
			if ((call->args == NULL || call->args[argno] == NULL) &&
				plisql_can_have_lob(exprType(arg)) &&
				may_have_seen_lobs(call->estate, arg))
			{
				alloc_call_arguments(call);
				call->args[argno] = plisql_unknown_lobs();
			}
			argno++;
		}
	}

	for (int i = 0; i < Min(func->fn_nargs, call->nargs); i++)
	{
		PLiSQL_datum *datum = estate->datums[func->fn_argvarnos[i]];
		const PLiSQL_lobs *lobs = call->args[i];

		if (lobs == NULL)
		{
			if (call->writes_lob && i == 0 && !is_value_of(call->vars[i], fcinfo->args[i]))
				call->vars[i] = NULL;
			continue;
		}

		/*
		 * Something can have changed the variable while the other arguments
		 * were evaluated, and then it's not clear which value this is.
		 */
		if (call->vars[i] != NULL && !fcinfo->args[i].isnull &&
			OraTypeIsLob(call->vars[i]->datatype->typoid, NULL))
		{
			PLiSQL_var *var = call->vars[i];

			if (!is_value_of(var, fcinfo->args[i]) || var->lobs == NULL ||
				memcmp(var->lobs->refs, lobs->refs, sizeof(PLiSQL_lob_ref)) != 0)
			{
				lobs = plisql_unknown_lobs();
				call->vars[i] = NULL;
			}
		}
		set_lobs(estate, datum, lobs);
	}

	if (call->writes_lob && func->fn_nargs > 0)
	{
		PLiSQL_var *var = (PLiSQL_var *) estate->datums[func->fn_argvarnos[0]];

		if (start_lob_write(estate, var))
			call->vars[0] = NULL;
		if (call->nargs > 0 && call->vars[0] != NULL)
		{
			/*
			 * The source can be the same variable.  It is going to have
			 * another value, so let other parameters have a copy of this one.
			 */
			for (int i = 1; i < func->fn_nargs; i++)
			{
				PLiSQL_var *other = (PLiSQL_var *) estate->datums[func->fn_argvarnos[i]];

				if (other->dtype == PLISQL_DTYPE_VAR && !other->isnull &&
					!other->datatype->typbyval &&
					other->value == call->vars[0]->value)
				{
					MemoryContext oldcontext = MemoryContextSwitchTo(estate->datum_context);

					assign_simple_var(estate, other,
									  datumCopy(other->value, false,
												other->datatype->typlen),
									  false, true);
					MemoryContextSwitchTo(oldcontext);
				}
			}
			share_lob_buffer(call->estate, call->vars[0], var);
		}
	}
}

/*
 * Before the value is returned: if this is a procedure of DBMS_LOB, then the LOB
 * in the table gets its new value, too.
 */
static void
finish_lob_write(PLiSQL_execstate * estate)
{
	PLiSQL_var *var = estate->lob_argument;
	bool		in_place;

	if (var == NULL || var->isnull)
		return;
	in_place = ora_lob_buffer != NULL &&
		DatumGetPointer(var->value) == (Pointer) ora_lob_buffer->value;

	if (estate->written_lob != NULL)
	{
		OraLobSetCurrent(&estate->written_lob->refs[0].lob,
						 (varlena *) DatumGetPointer(var->value),
						 in_place ? ora_lob_buffer : NULL);
		if (!in_place)
			set_lobs(estate, (PLiSQL_datum *) var, estate->written_lob);
	}
	if (in_place)
	{
		/* the variable of the caller has the value already, so don't copy it */
		var->value = (Datum) 0;
		var->isnull = true;
	}
	estate->lob_in_place = in_place;
	estate->lob_argument = NULL;
	ora_lob_buffer = NULL;
}

/* On exit of a routine: does it return LOBs of tables? */
static void
return_lob_arguments(PLiSQL_execstate * estate, PLiSQL_function * func,
					 FunctionCallInfo fcinfo)
{
	Node	   *expr = fcinfo->flinfo ? (Node *) fcinfo->flinfo->fn_expr : NULL;
	PLiSQL_row *row = NULL;
	int			nargs = 0;
	MemoryContext oldcontext;

	if (lobs_used && estate->called_by_sql && estate->ret_lobs != NULL)
		table_lobs_returned++;

	if (estate->ret_lobs != NULL)
	{
		FuncExpr   *last = &routines_with_lobs[routine_lobs_returned++ %
											   lengthof(routines_with_lobs)];

		memset(last, 0, sizeof(FuncExpr));
		if (expr != NULL && IsA(expr, FuncExpr))
			copy_call(last, (FuncExpr *) expr);
	}

	/* The parameters of a block go back to where they came from */
	if (estate->block_params != NULL && estate->block_params->haveout)
	{
		ParamListInfo params = estate->block_params;

		for (int i = 0; i < Min(func->fn_nargs, params->numParams); i++)
			params->paramlobs[i] =
				plisql_copy_lobs(params->outctext,
								 get_lobs(estate, estate->datums[func->fn_argvarnos[i]]));
	}

	returned_lobs.valid = false;
	returned_lobs.params = NULL;
	if ((!lobs_used && !estate->lob_in_place) || expr == NULL || !IsA(expr, FuncExpr))
		return;

	if (func->out_param_varno >= 0)
	{
		PLiSQL_datum *out = estate->datums[func->out_param_varno];

		if (out->dtype == PLISQL_DTYPE_ROW)
		{
			row = (PLiSQL_row *) out;
			nargs = row->nfields;
		}
		else
			nargs = 1;
	}

	if (returned_lobs.context == NULL)
		returned_lobs.context = AllocSetContextCreate(TopMemoryContext,
													  "PL/iSQL returned LOBs",
													  ALLOCSET_SMALL_SIZES);
	else
		MemoryContextReset(returned_lobs.context);
	oldcontext = MemoryContextSwitchTo(returned_lobs.context);
	returned_lobs.result = plisql_copy_lobs(CurrentMemoryContext, estate->ret_lobs);
	returned_lobs.nargs = nargs;
	returned_lobs.args = palloc0_array(PLiSQL_lobs *, nargs + 1);
	for (int i = 0; i < nargs; i++)
	{
		int			varno = row ? row->varnos[i] : func->out_param_varno;

		if (varno >= 0)
			returned_lobs.args[i] = plisql_copy_lobs(CurrentMemoryContext,
													 get_lobs(estate, estate->datums[varno]));
	}
	returned_lobs.in_place = estate->lob_in_place;
	if (estate->lob_in_place && nargs > 0)
		returned_lobs.args[0] = plisql_copy_lobs(CurrentMemoryContext, estate->written_lob);
	MemoryContextSwitchTo(oldcontext);
	copy_call(&returned_lobs.func, (FuncExpr *) expr);
	if (fcinfo->context != NULL && IsA(fcinfo->context, CallContext))
		returned_lobs.params = castNode(CallContext, fcinfo->context)->params;
	returned_lobs.valid = true;
}

/*
 * After writes to LOBs were rolled back, the variables that made them must not
 * show them any longer.  As in Oracle, they get the value back that the LOB had
 * then.
 */
static bool
is_rolled_back(const PLiSQL_lob_ref *ref, const OraLobRollback *rollback)
{
	return ref->lob.version >= rollback->from && ref->lob.ref.lxid == rollback->lxid;
}

static bool
have_rolled_back(const PLiSQL_lobs *lobs, const OraLobRollback *rollback)
{
	for (int i = 0; lobs != NULL && i < lobs->nrefs; i++)
	{
		if (is_rolled_back(&lobs->refs[i], rollback))
			return true;
	}
	return false;
}

/* The number of the column at a position */
static int
column_at(TupleDesc tupdesc, int field)
{
	for (int i = 0; i < tupdesc->natts; i++)
	{
		if (!TupleDescAttr(tupdesc, i)->attisdropped && --field == 0)
			return i + 1;
	}
	elog(ERROR, "field not found");
}

static void
refresh_collection(PLiSQL_expanded_collection *coll, const OraLobRollback *rollback)
{
	if (!coll->has_lobs)
		return;
	for (int pos = 0; pos < coll->nentries; pos++)
	{
		PLiSQL_collection_entry *entry = &coll->entries[pos];

		if (entry->isnull)
			continue;
		if (PLISQL_COLL_IS_NESTED(&coll->meta))
		{
			refresh_collection((PLiSQL_expanded_collection *) DatumGetEOHP(entry->value),
							   rollback);
			continue;
		}
		if (!have_rolled_back(entry->lobs, rollback))
			continue;
		if (entry->lobs->refs[0].field == 0)
		{
			varlena    *value = OraLobRestore(&entry->lobs->refs[0].lob, rollback);

			if (value != NULL)
				plisql_collection_set_entry(coll, pos, PointerGetDatum(value));
			else
			{
				PLiSQL_coll_key key = {.index = entry->index, .string = entry->string};

				plisql_collection_set_key(coll, &key, (Datum) 0, true);
			}
		}
		else
		{
			HeapTupleHeader header = DatumGetHeapTupleHeader(entry->value);
			TupleDesc	tupdesc = lookup_rowtype_tupdesc(HeapTupleHeaderGetTypeId(header),
														 HeapTupleHeaderGetTypMod(header));
			HeapTupleData tuple = {.t_len = HeapTupleHeaderGetDatumLength(header),
			.t_data = header};
			Datum	   *values = palloc_array(Datum, tupdesc->natts);
			bool	   *nulls = palloc_array(bool, tupdesc->natts);

			heap_deform_tuple(&tuple, tupdesc, values, nulls);
			for (int i = 0; i < entry->lobs->nrefs; i++)
			{
				PLiSQL_lob_ref *ref = &entry->lobs->refs[i];
				int			column;

				if (!is_rolled_back(ref, rollback))
					continue;
				column = column_at(tupdesc, ref->field);
				values[column - 1] = PointerGetDatum(OraLobRestore(&ref->lob, rollback));
				nulls[column - 1] = values[column - 1] == (Datum) 0;
			}
			plisql_collection_set_entry(coll, pos,
										HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
			ReleaseTupleDesc(tupdesc);
		}
	}
}

static void
refresh_datum(PLiSQL_execstate * estate, PLiSQL_datum * datum,
			  const OraLobRollback *rollback)
{
	if (datum->dtype == PLISQL_DTYPE_VAR)
	{
		PLiSQL_var *var = (PLiSQL_var *) datum;

		if (var->datatype->tbltype != NULL)
		{
			if (var->collection != NULL)
				refresh_collection(var->collection, rollback);
		}
		else if (have_rolled_back(var->lobs, rollback))
		{
			PLiSQL_lobs *lobs = var->lobs;
			varlena    *value = OraLobRestore(&lobs->refs[0].lob, rollback);
			Datum		copy = (Datum) 0;

			if (value != NULL)
			{
				MemoryContext oldcontext;

				oldcontext = MemoryContextSwitchTo(plisql_datum_context(estate, datum));
				copy = datumCopy(PointerGetDatum(value), false, -1);
				MemoryContextSwitchTo(oldcontext);
			}
			var->lobs = NULL;
			assign_simple_var(estate, var, copy, value == NULL, value != NULL);
			if (value != NULL)
				var->lobs = lobs;
			else
				pfree(lobs);
		}
	}
	else if (datum->dtype == PLISQL_DTYPE_REC)
	{
		PLiSQL_rec *rec = (PLiSQL_rec *) datum;

		if (rec->erh == NULL || !have_rolled_back(rec->lobs, rollback))
			return;
		for (int i = 0; i < rec->lobs->nrefs; i++)
		{
			PLiSQL_lob_ref *ref = &rec->lobs->refs[i];
			varlena    *value;

			if (!is_rolled_back(ref, rollback))
				continue;
			value = OraLobRestore(&ref->lob, rollback);
			expanded_record_set_field(rec->erh,
									  column_at(expanded_record_get_tupdesc(rec->erh), ref->field),
									  PointerGetDatum(value), value == NULL, false);
		}
	}
}

static void
add_rollback(OraLobRollback *dst)
{
	if (dst->from == 0)
		*dst = ora_lob_rollback;
	else if (dst->lxid == ora_lob_rollback.lxid)
		dst->from = Min(dst->from, ora_lob_rollback.from);
}

/*
 * Each routine does it when it runs its next statement, as the routines that it
 * called can use the values of its variables until they end.
 */
static void
refresh_lobs(PLiSQL_execstate * estate)
{
	MemoryContext oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

	if (ora_lob_rollback.from != 0)
	{
		for (PLiSQL_execstate *e = plisql_routine_state.estate; e != NULL; e = e->caller)
			add_rollback(&e->lob_rollback);
		add_rollback(&package_rollback);
		ora_lob_rollback.from = 0;
	}

	if (lobs_used && estate->lob_rollback.from != 0)
	{
		for (int i = 0; i < estate->ndatums; i++)
			refresh_datum(estate, estate->datums[i], &estate->lob_rollback);
	}
	estate->lob_rollback.from = 0;

	if (lobs_used && package_rollback.from != 0)
	{
		foreach_ptr(PackageCacheItem, item, PackageCacheListItems())
		{
			PLiSQL_package *package = (PLiSQL_package *) item->source;

			for (int i = 0; package != NULL && i < package->source.ndatums; i++)
				refresh_datum(estate, package->source.datums[i], &package_rollback);
		}
	}
	package_rollback.from = 0;

	MemoryContextSwitchTo(oldcontext);
	exec_eval_cleanup(estate);
}

/* ----------
 * exec_stmt_perform		Evaluate query and discard result (but set
 *							FOUND depending on whether at least one row
 *							was returned).
 * ----------
 */
static int
exec_stmt_perform(PLiSQL_execstate * estate, PLiSQL_stmt_perform * stmt)
{
	PLiSQL_expr *expr = stmt->expr;

	(void) exec_run_select(estate, expr, 0, NULL);
	exec_set_found(estate, (estate->eval_processed != 0));
	exec_eval_cleanup(estate);

	return PLISQL_RC_OK;
}

/*
 * exec_stmt_call
 *
 * NOTE: this is used for both CALL and DO statements.
 */
static int
exec_stmt_call(PLiSQL_execstate * estate, PLiSQL_stmt_call * stmt)
{
	PLiSQL_expr *expr = stmt->expr;
	ParamListInfo paramLI;
	SPIExecuteOptions options;
	MemoryContext stmt_mcontext = NULL;
	PathChange *changes = NULL;
	LobCall		lob_call;
	int			rc;

	/*
	 * The grammar can't conveniently set expr->func while building the parse
	 * tree, so make sure it's set before parser hooks need it.
	 */
	expr->func = estate->func;

	/*
	 * Make a plan if we don't have one already.
	 */
	if (expr->plan == NULL)
		exec_prepare_plan(estate, expr, 0);

	/*
	 * A CALL or DO can never be a simple expression.
	 */
	Assert(!expr->expr_simple_expr);

	/*
	 * Also construct a DTYPE_ROW datum representing the plisql variables
	 * associated with the procedure's output arguments.  Then we can use
	 * exec_move_row() to do the assignments.
	 */
	if (stmt->is_call && stmt->target == NULL)
	{
		if (expr->element_targets != NIL &&
			find_element_outargs(estate, expr, &stmt->has_element_targets))
		{
			/* read the others where the arguments are evaluated */
			SPI_freeplan(expr->plan);
			expr->plan = NULL;
			exec_prepare_plan(estate, expr, 0);
		}
		stmt->target = make_callstmt_target(estate, expr);
		stmt->writes_lob = call_writes_lob(expr);
	}

	if (stmt->has_element_targets)
	{
		changes = start_element_targets(estate, expr->element_targets);
		stmt_mcontext = get_stmt_mcontext(estate);
		push_stmt_mcontext(estate);
	}

	start_call_statement(estate, stmt, &lob_call);

	/*
	 * Always pass our own to CALL, so that the procedure knows who calls it.
	 * DO would take them for the parameters of the block.
	 */
	paramLI = setup_param_list(estate, expr);
	if (paramLI == NULL && stmt->is_call)
	{
		paramLI = estate->paramLI;
		paramLI->parserSetupArg = expr;
	}

	estate->eval_guc_level = GetGUCNestLevel();

	/*
	 * If we have a procedure-lifespan resowner, use that to hold the refcount
	 * for the plan.  This avoids refcount leakage complaints if the called
	 * procedure ends the current transaction.
	 *
	 * Also, tell SPI to allow non-atomic execution.
	 */
	memset(&options, 0, sizeof(options));
	options.params = paramLI;
	/* the procedure can be harmless, like RAISE_APPLICATION_ERROR */
	options.read_only = estate->readonly_func && !estate->func->fn_deterministic;
	options.allow_nonatomic = true;
	options.owner = estate->procedure_resowner;

	rc = SPI_execute_plan_extended(expr->plan, &options);

	if (rc < 0)
		elog(ERROR, "SPI_execute_plan_extended failed executing query \"%s\": %s",
			 expr->query, SPI_result_code_string(rc));
	plisql_routine_state.call = NULL;
	if (lob_call.writes_lob && lob_call.args != NULL && lob_call.active)
		elog(ERROR, "reference to a LOB got lost");

	/* We can be in a new transaction after the call */
	renew_econtext(estate);

	/*
	 * Check result rowcount; if there's one row, assign procedure's output
	 * values back to the appropriate variables.
	 */
	if (SPI_processed == 1)
	{
		SPITupleTable *tuptab = SPI_tuptable;

		if (!stmt->is_call)
			elog(ERROR, "DO statement returned a row");

		((PLiSQL_row *) stmt->target)->first_is_done =
			returned_lobs.valid && returned_lobs.in_place &&
			same_call(&lob_call.func, &returned_lobs.func);
		exec_move_row(estate, stmt->target, tuptab->vals[0], tuptab->tupdesc);
		((PLiSQL_row *) stmt->target)->first_is_done = false;
		set_returned_lobs(estate, (PLiSQL_row *) stmt->target, &lob_call);
	}
	else if (SPI_processed > 1)
		elog(ERROR, "procedure call returned more than one row");

	if (stmt->has_element_targets)
	{
		pop_stmt_mcontext(estate);
		finish_element_targets(estate, expr->element_targets, changes);
		MemoryContextReset(stmt_mcontext);
	}

	exec_eval_cleanup(estate);
	SPI_freetuptable(SPI_tuptable);

	return PLISQL_RC_OK;
}

/*
 * Find out which elements of collections in a CALL are OUT arguments.  For the
 * others, set is_input, and return true if there are any.
 */
static bool
find_element_outargs(PLiSQL_execstate * estate, PLiSQL_expr * expr,
					 bool *has_outargs)
{
	CachedPlan *cplan = SPI_plan_get_cached_plan(expr->plan);
	CallStmt   *stmt;
	FuncExpr   *funcexpr;
	Oid		   *argtypes;
	char	  **argnames;
	char	   *argmodes;
	int			numargs;
	int			outargno = 0;
	bool		any_input = false;

	if (cplan == NULL || list_length(cplan->stmt_list) != 1)
		elog(ERROR, "query for CALL statement is not a CallStmt");
	stmt = (CallStmt *) linitial_node(PlannedStmt, cplan->stmt_list)->utilityStmt;
	if (stmt == NULL || !IsA(stmt, CallStmt))
		elog(ERROR, "query for CALL statement is not a CallStmt");
	funcexpr = stmt->funcexpr;

	if (FUNC_EXPR_FROM_PG_PROC(funcexpr->function_from))
	{
		HeapTuple	func_tuple = SearchSysCache1(PROCOID,
												 ObjectIdGetDatum(funcexpr->funcid));

		if (!HeapTupleIsValid(func_tuple))
			elog(ERROR, "cache lookup failed for function %u",
				 funcexpr->funcid);
		numargs = get_func_arg_info(func_tuple, &argtypes, &argnames, &argmodes);
		ReleaseSysCache(func_tuple);
	}
	else
		numargs = get_subprocfunc_arg_info(funcexpr, &argtypes, &argnames, &argmodes);

	foreach_ptr(PLiSQL_element_target, target, expr->element_targets)
		target->is_input = true;
	*has_outargs = false;
	for (int i = 0; argmodes != NULL && i < numargs; i++)
	{
		Node	   *arg;

		if (argmodes[i] != PROARGMODE_INOUT && argmodes[i] != PROARGMODE_OUT)
			continue;
		arg = strip_implicit_coercions(list_nth(stmt->outargs, outargno++));
		if (!IsA(arg, Param))
			continue;
		foreach_ptr(PLiSQL_element_target, target, expr->element_targets)
		{
			if (target->varno == ((Param *) arg)->paramid - 1)
			{
				target->is_input = false;
				target->copyin = (argmodes[i] == PROARGMODE_INOUT);
				*has_outargs = true;
			}
		}
	}
	ReleaseCachedPlan(cplan, CurrentResourceOwner);

	foreach_ptr(PLiSQL_element_target, target, expr->element_targets)
		any_input |= target->is_input;
	return any_input;
}

/*
 * We construct a DTYPE_ROW datum representing the plisql variables
 * associated with the procedure's output arguments.  Then we can use
 * exec_move_row() to do the assignments.
 */
static PLiSQL_variable *
make_callstmt_target(PLiSQL_execstate * estate, PLiSQL_expr * expr)
{
	CachedPlan *cplan;
	PlannedStmt *pstmt;
	CallStmt   *stmt;
	FuncExpr   *funcexpr;
	HeapTuple	func_tuple;
	Oid		   *argtypes;
	char	  **argnames;
	char	   *argmodes;
	int			numargs;
	MemoryContext oldcontext;
	PLiSQL_row *row;
	int			nfields;
	int			i;

	/* Use eval_mcontext for any cruft accumulated here */
	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

	/*
	 * Get the parsed CallStmt, and look up the called procedure.  We use
	 * SPI_plan_get_cached_plan to cover the edge case where expr->plan is
	 * already stale and needs to be updated.
	 */
	cplan = SPI_plan_get_cached_plan(expr->plan);
	if (cplan == NULL || list_length(cplan->stmt_list) != 1)
		elog(ERROR, "query for CALL statement is not a CallStmt");
	pstmt = linitial_node(PlannedStmt, cplan->stmt_list);
	stmt = (CallStmt *) pstmt->utilityStmt;
	if (stmt == NULL || !IsA(stmt, CallStmt))
		elog(ERROR, "query for CALL statement is not a CallStmt");

	funcexpr = stmt->funcexpr;

	if (FUNC_EXPR_FROM_PG_PROC(funcexpr->function_from))
	{
		func_tuple = SearchSysCache1(PROCOID,
									 ObjectIdGetDatum(funcexpr->funcid));
		if (!HeapTupleIsValid(func_tuple))
			elog(ERROR, "cache lookup failed for function %u",
				 funcexpr->funcid);

		/*
		 * Get the argument names and modes, so that we can deliver on-point
		 * error messages when something is wrong.
		 */
		numargs = get_func_arg_info(func_tuple, &argtypes, &argnames, &argmodes);
		ReleaseSysCache(func_tuple);
	}
	else
		numargs = get_subprocfunc_arg_info(funcexpr, &argtypes, &argnames, &argmodes);

	/*
	 * Begin constructing row Datum; keep it in fn_cxt so it's adequately
	 * long-lived.
	 */
	MemoryContextSwitchTo(estate->func->fn_cxt);

	row = palloc0_object(PLiSQL_row);
	row->dtype = PLISQL_DTYPE_ROW;
	row->refname = "(unnamed row)";
	row->lineno = -1;
	row->varnos = palloc_array(int, numargs);
	row->is_call_args = true;

	MemoryContextSwitchTo(get_eval_mcontext(estate));

	/*
	 * Examine procedure's argument list.  Each output arg position should be
	 * an unadorned plisql variable (Datum), which we can insert into the row
	 * Datum.
	 */
	nfields = 0;
	for (i = 0; i < numargs; i++)
	{
		if (argmodes &&
			(argmodes[i] == PROARGMODE_INOUT ||
			 argmodes[i] == PROARGMODE_OUT))
		{
			Node	   *n = list_nth(stmt->outargs, nfields);

			/*
			 * I'm not sure if this is a bug, so I'm only temporarily fixing
			 * it for scenarios that I care about.
			 */
			if (estate->func && estate->func->do_from_call &&
				strcmp(estate->func->fn_signature, "inline_code_block") == 0)
				n = ParseParamVariable(n);

			/*
			 * The argument had to be coerced if the variable is not of the
			 * type of the parameter.  The value is converted back when it is
			 * assigned to the variable.
			 */
			n = strip_implicit_coercions(n);

			if (IsA(n, Param))
			{
				Param	   *param = (Param *) n;
				int			dno;

				/* paramid is offset by 1 (see make_datum_param()) */
				dno = param->paramid - 1;
				/* must check assignability now, because grammar can't */
				exec_check_assignable(estate, dno);
				row->varnos[nfields++] = dno;
			}
			else
			{
				/* report error using parameter name, if available */
				if (argnames && argnames[i] && argnames[i][0])
					ereport(ERROR,
							(errcode(ERRCODE_SYNTAX_ERROR),
							 errmsg("procedure parameter \"%s\" is an output parameter but corresponding argument is not writable",
									argnames[i])));
				else
					ereport(ERROR,
							(errcode(ERRCODE_SYNTAX_ERROR),
							 errmsg("procedure parameter %d is an output parameter but corresponding argument is not writable",
									i + 1)));
			}
		}
	}

	Assert(nfields == list_length(stmt->outargs));

	row->nfields = nfields;

	ReleaseCachedPlan(cplan, CurrentResourceOwner);

	MemoryContextSwitchTo(oldcontext);

	return (PLiSQL_variable *) row;
}

/* ----------
 * exec_stmt_getdiag					Put internal PG information into
 *										specified variables.
 * ----------
 */
static int
exec_stmt_getdiag(PLiSQL_execstate * estate, PLiSQL_stmt_getdiag * stmt)
{
	ListCell   *lc;

	/*
	 * GET STACKED DIAGNOSTICS is only valid inside an exception handler.
	 *
	 * Note: we trust the grammar to have disallowed the relevant item kinds
	 * if not is_stacked, otherwise we'd dump core below.
	 */
	if (stmt->is_stacked && estate->cur_error == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_STACKED_DIAGNOSTICS_ACCESSED_WITHOUT_ACTIVE_HANDLER),
				 errmsg("GET STACKED DIAGNOSTICS cannot be used outside an exception handler")));

	foreach(lc, stmt->diag_items)
	{
		PLiSQL_diag_item *diag_item = (PLiSQL_diag_item *) lfirst(lc);
		PLiSQL_datum *var;

		var = plisql_get_datum(estate, estate->datums[diag_item->target]);

		switch (diag_item->kind)
		{
			case PLISQL_GETDIAG_ROW_COUNT:
				exec_assign_value(estate, var,
								  UInt64GetDatum(estate->eval_processed),
								  false, INT8OID, -1);
				break;

			case PLISQL_GETDIAG_ROUTINE_OID:
				exec_assign_value(estate, var,
								  ObjectIdGetDatum(estate->func->fn_oid),
								  false, OIDOID, -1);
				break;

			case PLISQL_GETDIAG_ERROR_CONTEXT:
				exec_assign_c_string(estate, var,
									 estate->cur_error->context);
				break;

			case PLISQL_GETDIAG_ERROR_DETAIL:
				exec_assign_c_string(estate, var,
									 estate->cur_error->detail);
				break;

			case PLISQL_GETDIAG_ERROR_HINT:
				exec_assign_c_string(estate, var,
									 estate->cur_error->hint);
				break;

			case PLISQL_GETDIAG_RETURNED_SQLSTATE:
				exec_assign_c_string(estate, var,
									 unpack_sql_state(estate->cur_error->sqlerrcode));
				break;

			case PLISQL_GETDIAG_COLUMN_NAME:
				exec_assign_c_string(estate, var,
									 estate->cur_error->column_name);
				break;

			case PLISQL_GETDIAG_CONSTRAINT_NAME:
				exec_assign_c_string(estate, var,
									 estate->cur_error->constraint_name);
				break;

			case PLISQL_GETDIAG_DATATYPE_NAME:
				exec_assign_c_string(estate, var,
									 estate->cur_error->datatype_name);
				break;

			case PLISQL_GETDIAG_MESSAGE_TEXT:
				exec_assign_c_string(estate, var,
									 estate->cur_error->message);
				break;

			case PLISQL_GETDIAG_TABLE_NAME:
				exec_assign_c_string(estate, var,
									 estate->cur_error->table_name);
				break;

			case PLISQL_GETDIAG_SCHEMA_NAME:
				exec_assign_c_string(estate, var,
									 estate->cur_error->schema_name);
				break;

			case PLISQL_GETDIAG_CONTEXT:
				{
					char	   *contextstackstr;
					MemoryContext oldcontext;

					/* Use eval_mcontext for short-lived string */
					oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
					contextstackstr = GetErrorContextStack();
					MemoryContextSwitchTo(oldcontext);

					exec_assign_c_string(estate, var, contextstackstr);
				}
				break;

			default:
				elog(ERROR, "unrecognized diagnostic item kind: %d",
					 diag_item->kind);
		}
	}

	exec_eval_cleanup(estate);

	return PLISQL_RC_OK;
}

/* ----------
 * exec_stmt_if				Evaluate a bool expression and
 *					execute the true or false body
 *					conditionally.
 * ----------
 */
static int
exec_stmt_if(PLiSQL_execstate * estate, PLiSQL_stmt_if * stmt)
{
	bool		value;
	bool		isnull;
	ListCell   *lc;

	value = exec_eval_boolean(estate, stmt->cond, &isnull);
	exec_eval_cleanup(estate);
	if (!isnull && value)
		return exec_stmts(estate, stmt->then_body);

	foreach(lc, stmt->elsif_list)
	{
		PLiSQL_if_elsif *elif = (PLiSQL_if_elsif *) lfirst(lc);

		value = exec_eval_boolean(estate, elif->cond, &isnull);
		exec_eval_cleanup(estate);
		if (!isnull && value)
			return exec_stmts(estate, elif->stmts);
	}

	return exec_stmts(estate, stmt->else_body);
}


/*-----------
 * exec_stmt_case
 *-----------
 */
static int
exec_stmt_case(PLiSQL_execstate * estate, PLiSQL_stmt_case * stmt)
{
	PLiSQL_var *t_var = NULL;
	bool		isnull;
	ListCell   *l;

	if (stmt->t_expr != NULL)
	{
		/* simple case */
		Datum		t_val;
		Oid			t_typoid;
		int32		t_typmod;

		t_val = exec_eval_expr(estate, stmt->t_expr,
							   &isnull, &t_typoid, &t_typmod);

		t_var = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->t_varno]);

		/*
		 * When expected datatype is different from real, change it. Note that
		 * what we're modifying here is an execution copy of the datum, so
		 * this doesn't affect the originally stored function parse tree. (In
		 * theory, if the expression datatype keeps changing during execution,
		 * this could cause a function-lifespan memory leak.  Doesn't seem
		 * worth worrying about though.)
		 */
		if (t_var->datatype->typoid != t_typoid ||
			t_var->datatype->atttypmod != t_typmod)
		{
			MemoryContext oldctx = NULL;

			/*
			 * package'var doesn't use plisql_copy_datum, so we should switch
			 * its function memory context. maybe save origin datatype, but no
			 * place to store it and when to recover, we must not free its
			 * origin datatype, maybe it is referenced by other place like
			 * user defined type.
			 */
			if (OidIsValid(t_var->pkgoid))
			{
				oldctx = MemoryContextSwitchTo(plisql_get_relevantContext(t_var->pkgoid,
																		  CurrentMemoryContext));
			}

			t_var->datatype = plisql_build_datatype(t_typoid,
													t_typmod,
													estate->func->fn_input_collation,
													NULL);
			if (oldctx != NULL)
				MemoryContextSwitchTo(oldctx);
		}

		/* now we can assign to the variable */
		exec_assign_value(estate,
						  (PLiSQL_datum *) t_var,
						  t_val,
						  isnull,
						  t_typoid,
						  t_typmod);

		exec_eval_cleanup(estate);
	}

	/* Now search for a successful WHEN clause */
	foreach(l, stmt->case_when_list)
	{
		PLiSQL_case_when *cwt = (PLiSQL_case_when *) lfirst(l);
		bool		value;

		value = exec_eval_boolean(estate, cwt->expr, &isnull);
		exec_eval_cleanup(estate);
		if (!isnull && value)
		{
			/* Found it */

			/* We can now discard any value we had for the temp variable */
			if (t_var != NULL)
				assign_simple_var(estate, t_var, (Datum) 0, true, false);

			/* Evaluate the statement(s), and we're done */
			return exec_stmts(estate, cwt->stmts);
		}
	}

	/* We can now discard any value we had for the temp variable */
	if (t_var != NULL)
		assign_simple_var(estate, t_var, (Datum) 0, true, false);

	/* SQL2003 mandates this error if there was no ELSE clause */
	if (!stmt->have_else)
		ereport(ERROR,
				(errcode(ERRCODE_CASE_NOT_FOUND),
				 errmsg("case not found"),
				 errhint("CASE statement is missing ELSE part.")));

	/* Evaluate the ELSE statements, and we're done */
	return exec_stmts(estate, stmt->else_stmts);
}


/* ----------
 * exec_stmt_loop			Loop over statements until
 *					an exit occurs.
 * ----------
 */
static int
exec_stmt_loop(PLiSQL_execstate * estate, PLiSQL_stmt_loop * stmt)
{
	int			rc = PLISQL_RC_OK;

	for (;;)
	{
		rc = exec_stmts(estate, stmt->body);

		LOOP_RC_PROCESSING(stmt->label, break);
	}

	return rc;
}


/* ----------
 * exec_stmt_while			Loop over statements as long
 *					as an expression evaluates to
 *					true or an exit occurs.
 * ----------
 */
static int
exec_stmt_while(PLiSQL_execstate * estate, PLiSQL_stmt_while * stmt)
{
	int			rc = PLISQL_RC_OK;

	for (;;)
	{
		bool		value;
		bool		isnull;

		value = exec_eval_boolean(estate, stmt->cond, &isnull);
		exec_eval_cleanup(estate);

		if (isnull || !value)
			break;

		rc = exec_stmts(estate, stmt->body);

		LOOP_RC_PROCESSING(stmt->label, break);
	}

	return rc;
}


/* ----------
 * exec_stmt_fori			Iterate an integer variable
 *					from a lower to an upper value
 *					incrementing or decrementing by the BY value
 * ----------
 */
static int
exec_stmt_fori(PLiSQL_execstate * estate, PLiSQL_stmt_fori * stmt)
{
	PLiSQL_var *var;
	Datum		value;
	bool		isnull;
	Oid			valtype;
	int32		valtypmod;
	int32		loop_value;
	int32		end_value;
	int32		step_value;
	bool		found = false;
	int			rc = PLISQL_RC_OK;

	var = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->var->dno]);

	/*
	 * Get the value of the lower bound
	 */
	value = exec_eval_expr(estate, stmt->lower,
						   &isnull, &valtype, &valtypmod);
	value = exec_cast_value(estate, value, &isnull,
							valtype, valtypmod,
							var->datatype->typoid,
							var->datatype->atttypmod);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("lower bound of FOR loop cannot be null")));
	loop_value = DatumGetInt32(value);
	exec_eval_cleanup(estate);

	/*
	 * Get the value of the upper bound
	 */
	value = exec_eval_expr(estate, stmt->upper,
						   &isnull, &valtype, &valtypmod);
	value = exec_cast_value(estate, value, &isnull,
							valtype, valtypmod,
							var->datatype->typoid,
							var->datatype->atttypmod);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("upper bound of FOR loop cannot be null")));
	end_value = DatumGetInt32(value);
	exec_eval_cleanup(estate);

	/*
	 * Get the step value
	 */
	if (stmt->step)
	{
		value = exec_eval_expr(estate, stmt->step,
							   &isnull, &valtype, &valtypmod);
		value = exec_cast_value(estate, value, &isnull,
								valtype, valtypmod,
								var->datatype->typoid,
								var->datatype->atttypmod);
		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("BY value of FOR loop cannot be null")));
		step_value = DatumGetInt32(value);
		exec_eval_cleanup(estate);
		if (step_value <= 0)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("BY value of FOR loop must be greater than zero")));
	}
	else
		step_value = 1;

	/*
	 * Unlike in PL/pgSQL, the lower bound is the first one with REVERSE, too:
	 * REVERSE 1..3 counts from 3 down to 1.
	 */
	if (stmt->reverse)
	{
		int32		lower_value = loop_value;

		loop_value = end_value;
		end_value = lower_value;
	}

	/*
	 * Now do the loop
	 */
	for (;;)
	{
		/*
		 * Check against the last value
		 */
		if (stmt->reverse)
		{
			if (loop_value < end_value)
				break;
		}
		else
		{
			if (loop_value > end_value)
				break;
		}

		found = true;			/* looped at least once */

		/*
		 * Assign current value to loop var
		 */
		assign_simple_var(estate, var, Int32GetDatum(loop_value), false, false);

		/*
		 * Execute the statements
		 */
		rc = exec_stmts(estate, stmt->body);

		LOOP_RC_PROCESSING(stmt->label, break);

		/*
		 * Increase/decrease loop value, unless it would overflow, in which
		 * case exit the loop.
		 */
		if (stmt->reverse)
		{
			if (loop_value < (PG_INT32_MIN + step_value))
				break;
			loop_value -= step_value;
		}
		else
		{
			if (loop_value > (PG_INT32_MAX - step_value))
				break;
			loop_value += step_value;
		}
	}

	/*
	 * Set the FOUND variable to indicate the result of executing the loop
	 * (namely, whether we looped one or more times). This must be set here so
	 * that it does not interfere with the value of the FOUND variable inside
	 * the loop processing itself.
	 */
	exec_set_found(estate, found);

	return rc;
}


/* ----------
 * exec_stmt_fors			Execute a query, assign each
 *					tuple to a record or row and
 *					execute a group of statements
 *					for it.
 * ----------
 */
static int
exec_stmt_fors(PLiSQL_execstate * estate, PLiSQL_stmt_fors * stmt)
{
	Portal		portal;
	int			rc;

	/*
	 * Open the implicit cursor for the statement using exec_run_select
	 */
	exec_run_select(estate, stmt->query, 0, &portal);

	/*
	 * Execute the loop
	 */
	rc = exec_for_query(estate, (PLiSQL_stmt_forq *) stmt, portal, true);

	/*
	 * Close the implicit cursor
	 */
	SPI_cursor_close(portal);

	return rc;
}


/* ----------
 * exec_stmt_forc			Execute a loop for each row from a cursor.
 * ----------
 */
static int
exec_stmt_forc(PLiSQL_execstate * estate, PLiSQL_stmt_forc * stmt)
{
	PLiSQL_var *curvar;
	MemoryContext stmt_mcontext = NULL;
	char	   *curname = NULL;
	Portal		portal;
	int			rc;

	/* ----------
	 * Get the cursor variable and if it has an assigned name, check
	 * that it's not in use currently.
	 * ----------
	 */
	curvar = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->curvar]);
	if (!curvar->isnull)
	{
		MemoryContext oldcontext;

		/* We only need stmt_mcontext to hold the cursor name string */
		stmt_mcontext = get_stmt_mcontext(estate);
		oldcontext = MemoryContextSwitchTo(stmt_mcontext);
		curname = TextDatumGetCString(curvar->value);
		MemoryContextSwitchTo(oldcontext);

		if (SPI_cursor_find(curname) != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_CURSOR),
					 errmsg("cursor \"%s\" already in use", curname)));
	}

	/* ----------
	 * Open the cursor just like an OPEN command
	 * ----------
	 */
	exec_set_cursor_args(estate, curvar, stmt->argquery, stmt->argdefaults,
						 stmt->lineno);

	portal = exec_open_cursor_query(estate, curvar->cursor_explicit_expr,
									curvar->pkgoid, curname,
									curvar->cursor_options);
	plisql_check_cursor_rowdesc(curvar, PortalVisibleTupleDesc(portal));

	/*
	 * If cursor variable was NULL, store the generated portal name in it
	 */
	if (curname == NULL)
	{
		exec_check_assignable(estate, stmt->curvar);
		assign_text_var(estate, curvar, portal->name);
	}

	/*
	 * Clean up before entering exec_for_query
	 */
	exec_eval_cleanup(estate);
	if (stmt_mcontext)
		MemoryContextReset(stmt_mcontext);

	/*
	 * Execute the loop.  We can't prefetch because the cursor is accessible
	 * to the user, for instance via UPDATE WHERE CURRENT OF within the loop.
	 */
	rc = exec_for_query(estate, (PLiSQL_stmt_forq *) stmt, portal, false);

	/* ----------
	 * Close portal, and restore cursor variable if it was initially NULL.
	 * ----------
	 */
	SPI_cursor_close(portal);

	if (curname == NULL)
		assign_simple_var(estate, curvar, (Datum) 0, true, false);

	return rc;
}


/* ----------
 * exec_stmt_foreach_a			Loop over elements or slices of an array
 *
 * When looping over elements, the loop variable is the same type that the
 * array stores (eg: integer), when looping through slices, the loop variable
 * is an array of size and dimensions to match the size of the slice.
 * ----------
 */
static int
exec_stmt_foreach_a(PLiSQL_execstate * estate, PLiSQL_stmt_foreach_a * stmt)
{
	ArrayType  *arr;
	Oid			arrtype;
	int32		arrtypmod;
	PLiSQL_datum *loop_var;
	Oid			loop_var_elem_type;
	bool		found = false;
	int			rc = PLISQL_RC_OK;
	MemoryContext stmt_mcontext;
	MemoryContext oldcontext;
	ArrayIterator array_iterator;
	Oid			iterator_result_type;
	int32		iterator_result_typmod;
	Datum		value;
	bool		isnull;

	/* get the value of the array expression */
	value = exec_eval_expr(estate, stmt->expr, &isnull, &arrtype, &arrtypmod);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("FOREACH expression must not be null")));

	/*
	 * Do as much as possible of the code below in stmt_mcontext, to avoid any
	 * leaks from called subroutines.  We need a private stmt_mcontext since
	 * we'll be calling arbitrary statement code.
	 */
	stmt_mcontext = get_stmt_mcontext(estate);
	push_stmt_mcontext(estate);
	oldcontext = MemoryContextSwitchTo(stmt_mcontext);

	/* check the type of the expression - must be an array */
	if (!OidIsValid(get_element_type(arrtype)))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("FOREACH expression must yield an array, not type %s",
						format_type_be(arrtype))));

	/*
	 * We must copy the array into stmt_mcontext, else it will disappear in
	 * exec_eval_cleanup.  This is annoying, but cleanup will certainly happen
	 * while running the loop body, so we have little choice.
	 */
	arr = DatumGetArrayTypePCopy(value);

	/* Clean up any leftover temporary memory */
	exec_eval_cleanup(estate);

	/* Slice dimension must be less than or equal to array dimension */
	if (stmt->slice < 0 || stmt->slice > ARR_NDIM(arr))
		ereport(ERROR,
				(errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
				 errmsg("slice dimension (%d) is out of the valid range 0..%d",
						stmt->slice, ARR_NDIM(arr))));

	/* Set up the loop variable and see if it is of an array type */
	loop_var = plisql_get_datum(estate, estate->datums[stmt->varno]);
	if (loop_var->dtype == PLISQL_DTYPE_REC ||
		loop_var->dtype == PLISQL_DTYPE_ROW)
	{
		/*
		 * Record/row variable is certainly not of array type, and might not
		 * be initialized at all yet, so don't try to get its type
		 */
		loop_var_elem_type = InvalidOid;
	}
	else
		loop_var_elem_type = get_element_type(plisql_exec_get_datum_type(estate,
																		 loop_var));

	/*
	 * Sanity-check the loop variable type.  We don't try very hard here, and
	 * should not be too picky since it's possible that exec_assign_value can
	 * coerce values of different types.  But it seems worthwhile to complain
	 * if the array-ness of the loop variable is not right.
	 */
	if (stmt->slice > 0 && loop_var_elem_type == InvalidOid)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("FOREACH ... SLICE loop variable must be of an array type")));
	if (stmt->slice == 0 && loop_var_elem_type != InvalidOid)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("FOREACH loop variable must not be of an array type")));

	/* Create an iterator to step through the array */
	array_iterator = array_create_iterator(arr, stmt->slice, NULL);

	/* Identify iterator result type */
	if (stmt->slice > 0)
	{
		/* When slicing, nominal type of result is same as array type */
		iterator_result_type = arrtype;
		iterator_result_typmod = arrtypmod;
	}
	else
	{
		/* Without slicing, results are individual array elements */
		iterator_result_type = ARR_ELEMTYPE(arr);
		iterator_result_typmod = arrtypmod;
	}

	/* Iterate over the array elements or slices */
	while (array_iterate(array_iterator, &value, &isnull))
	{
		found = true;			/* looped at least once */

		/* exec_assign_value and exec_stmts must run in the main context */
		MemoryContextSwitchTo(oldcontext);

		/* Assign current element/slice to the loop variable */
		exec_assign_value(estate, loop_var, value, isnull,
						  iterator_result_type, iterator_result_typmod);

		/* In slice case, value is temporary; must free it to avoid leakage */
		if (stmt->slice > 0)
			pfree(DatumGetPointer(value));

		/*
		 * Execute the statements
		 */
		rc = exec_stmts(estate, stmt->body);

		LOOP_RC_PROCESSING(stmt->label, break);

		MemoryContextSwitchTo(stmt_mcontext);
	}

	/* Restore memory context state */
	MemoryContextSwitchTo(oldcontext);
	pop_stmt_mcontext(estate);

	/* Release temporary memory, including the array value */
	MemoryContextReset(stmt_mcontext);

	/*
	 * Set the FOUND variable to indicate the result of executing the loop
	 * (namely, whether we looped one or more times). This must be set here so
	 * that it does not interfere with the value of the FOUND variable inside
	 * the loop processing itself.
	 */
	exec_set_found(estate, found);

	return rc;
}


/* ----------
 * exec_stmt_exit			Implements EXIT and CONTINUE
 *
 * This begins the process of exiting / restarting a loop.
 * ----------
 */
static int
exec_stmt_exit(PLiSQL_execstate * estate, PLiSQL_stmt_exit * stmt)
{
	/*
	 * If the exit / continue has a condition, evaluate it
	 */
	if (stmt->cond != NULL)
	{
		bool		value;
		bool		isnull;

		value = exec_eval_boolean(estate, stmt->cond, &isnull);
		exec_eval_cleanup(estate);
		if (isnull || value == false)
			return PLISQL_RC_OK;
	}

	estate->exitlabel = stmt->label;
	if (stmt->is_exit)
		return PLISQL_RC_EXIT;
	else
		return PLISQL_RC_CONTINUE;
}


/* ----------
 * exec_stmt_return			Evaluate an expression and start
 *					returning from the function.
 *
 * Note: The result may be in the eval_mcontext.  Therefore, we must not
 * do exec_eval_cleanup while unwinding the control stack.
 * ----------
 */
static int
exec_stmt_return(PLiSQL_execstate * estate, PLiSQL_stmt_return * stmt)
{
	/*
	 * If processing a set-returning PL/iSQL function, the final RETURN
	 * indicates that the function is finished producing tuples.  The rest of
	 * the work will be done at the top level.
	 */
	if (estate->retisset)
		return PLISQL_RC_RETURN;

	/* initialize for null result */
	estate->retval = (Datum) 0;
	estate->retisnull = true;
	estate->rettype = InvalidOid;
	estate->retpkgvar = false;
	estate->ret_lobs = NULL;

	if (estate->lob_argument != NULL)
		finish_lob_write(estate);

	/*
	 * Special case path when the RETURN expression is a simple variable
	 * reference; in particular, this path is always taken in functions with
	 * one or more OUT parameters.
	 *
	 * This special case is especially efficient for returning variables that
	 * have R/W expanded values: we can put the R/W pointer directly into
	 * estate->retval, leading to transferring the value to the caller's
	 * context cheaply.  If we went through exec_eval_expr we'd end up with a
	 * R/O pointer.  It's okay to skip MakeExpandedObjectReadOnly here since
	 * we know we won't need the variable's value within the function anymore.
	 */
	if (stmt->retvarno >= 0)
	{
		PLiSQL_datum *retvar;

		/*
		 * maybe a package var
		 */
		retvar = plisql_get_datum(estate, estate->datums[stmt->retvarno]);
		estate->retpkgvar = (OidIsValid(retvar->pkgoid));
		estate->ret_lobs = (PLiSQL_lobs *) get_lobs(estate, retvar);

		if (estate->func &&
			stmt->retvarno == estate->func->fn_ret_vardno)
		{
			/*
			 * assign stmt->expr expression value to the function returned
			 * variable
			 */
			exec_assign_expr(estate, retvar, stmt->expr);

			/*
			 * the return stmt is constructed combinding all OUT parameters
			 * and function return value
			 */
			return exec_stmt_return(estate, (PLiSQL_stmt_return *)
									llast(estate->func->action->body));
		}

		/*
		 * When compile a function with out arguments and the return type is
		 * not VOIDOID, build a RETURN statement which combines all OUT
		 * parameters and function return value, and put it as the last
		 * statement of function body. If there is no explicit RETURN statement
		 * in function body, raise error.
		 */
		if (estate->func &&
			stmt->retvarno != estate->func->fn_ret_vardno &&
			estate->func->fn_no_return)
		{
			estate->err_text = NULL;
			ereport(ERROR,
					(errcode(ERRCODE_S_R_E_FUNCTION_EXECUTED_NO_RETURN_STATEMENT),
					 errmsg("Function returned without value")));
		}

		switch (retvar->dtype)
		{
			case PLISQL_DTYPE_PROMISE:
				/* fulfill promise if needed, then handle like regular var */
				plisql_fulfill_promise(estate, (PLiSQL_var *) retvar);

				pg_fallthrough;

			case PLISQL_DTYPE_VAR:
				{
					PLiSQL_var *var = (PLiSQL_var *) retvar;

					/*
					 * A collection variable's storage holds an expanded
					 * COLLECTION, but the declared result type is elem[], so
					 * the value must be flattened before it leaves as a
					 * SQL-visible result.  Handing the expanded object out
					 * raw makes array code read it as an ExpandedArrayHeader.
					 *
					 * This is the RETURN half of the same two-path contract
					 * the Param sites implement; it is here rather than
					 * deferred because migrating storage (site 2) is what
					 * makes it reachable.
					 */
					/*
					 * The declared result type is elem[], so a collection
					 * variable returns its densified cache.  Make it current
					 * first: indexed assignment leaves it stale deliberately.
					 */
					plisql_var_collection_flatten_sql(estate, var);

					estate->retval = var->value;
					estate->retisnull = var->isnull;
					estate->rettype = var->datatype->typoid;

					/*
					 * A PLiSQL_var could not be of composite type, so
					 * conversion must fail if retistuple.  We throw a custom
					 * error mainly for consistency with historical behavior.
					 * For the same reason, we don't throw error if the result
					 * is NULL.  (Note that plisql_exec_trigger assumes that
					 * any non-null result has been verified to be composite.)
					 */
					if (estate->retistuple && !estate->retisnull)
						ereport(ERROR,
								(errcode(ERRCODE_DATATYPE_MISMATCH),
								 errmsg("cannot return non-composite value from function returning composite type")));
				}
				break;

			case PLISQL_DTYPE_ROW:
			case PLISQL_DTYPE_REC:
				{
					/* exec_eval_datum can handle these cases */
					int32		rettypmod;

					exec_eval_datum(estate,
									retvar,
									&estate->rettype,
									&rettypmod,
									&estate->retval,
									&estate->retisnull);
				}
				break;

				/*
				 * there may return a package.var.id, handle it specially.
				 */
			case PLISQL_DTYPE_RECFIELD:
				{
					int32		rettypmod;

					exec_eval_datum(estate,
									retvar,
									&estate->rettype,
									&rettypmod,
									&estate->retval,
									&estate->retisnull);
				}
				break;

			case PLISQL_DTYPE_EXCEPTION:

				/*
				 * Exception variables - nothing to do
				 */
				break;



			default:
				elog(ERROR, "unrecognized dtype: %d", retvar->dtype);
		}

		/*
		 * A variable of an enclosing routine keeps its value, so a R/W
		 * pointer to that must not get out.
		 */
		if (!OidIsValid(retvar->pkgoid) &&
			retvar->dno < estate->func->outer_ndatums &&
			(retvar->dtype == PLISQL_DTYPE_REC ||
			 (retvar->dtype == PLISQL_DTYPE_VAR &&
			  ((PLiSQL_var *) retvar)->datatype->typlen == -1)))
			estate->retval = MakeExpandedObjectReadOnly(estate->retval,
														estate->retisnull,
														-1);

		return PLISQL_RC_RETURN;
	}

	if (stmt->expr != NULL)
	{
		int32		rettypmod;

		estate->retval = exec_eval_expr(estate, stmt->expr,
										&(estate->retisnull),
										&(estate->rettype),
										&rettypmod);
		estate->ret_lobs = plisql_copy_lobs(estate->datum_context,
											value_lobs(estate, stmt->expr, estate->retval,
													   estate->rettype,
													   estate->retisnull));

		/*
		 * As in the DTYPE_VAR case above, throw a custom error if a non-null,
		 * non-composite value is returned in a function returning tuple.
		 */
		if (estate->retistuple && !estate->retisnull &&
			!type_is_rowtype(estate->rettype))
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("cannot return non-composite value from function returning composite type")));

		return PLISQL_RC_RETURN;
	}

	/*
	 * Special hack for function returning VOID: instead of NULL, return a
	 * non-null VOID value.  This is of dubious importance but is kept for
	 * backwards compatibility.  We don't do it for procedures, though.
	 */
	if (estate->fn_rettype == VOIDOID &&
		estate->func->fn_prokind != PROKIND_PROCEDURE)
	{
		estate->retval = (Datum) 0;
		estate->retisnull = false;
		estate->rettype = VOIDOID;
	}

	return PLISQL_RC_RETURN;
}

/*
 * Add a value of any type to the result of a set-returning function, as the
 * next row.
 */
static void
put_result_row(PLiSQL_execstate * estate, Datum retval, bool isNull,
			   Oid rettype, int32 rettypmod)
{
	TupleDesc	tupdesc = estate->tuple_store_desc;
	int			natts = tupdesc->natts;
	HeapTuple	tuple;
	MemoryContext oldcontext;

	if (estate->retistuple)
	{
		/* Expression should be of RECORD or composite type */
		if (!isNull)
		{
			HeapTupleData tmptup;
			TupleDesc	retvaldesc;
			TupleConversionMap *tupmap;

			if (!type_is_rowtype(rettype))
				ereport(ERROR,
						(errcode(ERRCODE_DATATYPE_MISMATCH),
						 errmsg("cannot return non-composite value from function returning composite type")));

			/* Use eval_mcontext for tuple conversion work */
			oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
			retvaldesc = deconstruct_composite_datum(retval, &tmptup);
			tuple = &tmptup;
			tupmap = convert_tuples_by_position(retvaldesc, tupdesc,
												gettext_noop("returned record type does not match expected record type"));
			if (tupmap)
				tuple = execute_attr_map_tuple(tuple, tupmap);
			tuplestore_puttuple(estate->tuple_store, tuple);
			ReleaseTupleDesc(retvaldesc);
			MemoryContextSwitchTo(oldcontext);
		}
		else
		{
			/* Composite NULL --- store a row of nulls */
			Datum	   *nulldatums;
			bool	   *nullflags;

			nulldatums = (Datum *)
				eval_mcontext_alloc0(estate, natts * sizeof(Datum));
			nullflags = (bool *)
				eval_mcontext_alloc(estate, natts * sizeof(bool));
			memset(nullflags, true, natts * sizeof(bool));
			tuplestore_putvalues(estate->tuple_store, tupdesc,
								 nulldatums, nullflags);
		}
	}
	else
	{
		Form_pg_attribute attr;

		/* Simple scalar result */
		if (natts != 1)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("wrong result type supplied in RETURN NEXT")));

		/* coerce type if needed */
		attr = TupleDescAttr(tupdesc, 0);
		retval = exec_cast_value(estate,
								 retval,
								 &isNull,
								 rettype,
								 rettypmod,
								 attr->atttypid,
								 attr->atttypmod);

		tuplestore_putvalues(estate->tuple_store, tupdesc,
							 &retval, &isNull);
	}
}

/*
 * The caller of a pipelined function needs no more rows: leave the function.
 *
 * Oracle raises NO_DATA_NEEDED in the PIPE ROW statement then, so that the
 * function can clean up, and nobody sees the error if there is no handler.
 * For us it is not a real error either, as that would undo what was done since
 * the beginning of a block with a handler.
 */
static int
no_data_needed(PLiSQL_execstate * estate)
{
	estate->rows_done = true;
	estate->rsi->stoppedEarly = true;
	set_bulk_error(estate, errnum_to_oracle_class_sqlstate(ERRNUM_NO_DATA_NEEDED),
				   "no more rows needed", NULL);

	return PLISQL_RC_BULK_ERROR;
}

/*
 * Make an object of this type from a record, for a collection of the rows.
 * The fields are converted by position, like in put_result_row().
 */
static Datum
make_piped_object(PLiSQL_execstate * estate, Datum value, Oid valtype,
				  Oid objtype)
{
	MemoryContext oldcontext;
	HeapTupleData tmptup;
	HeapTuple	tuple = &tmptup;
	TupleDesc	valdesc;
	TupleDesc	objdesc;
	TupleConversionMap *tupmap;
	Datum		result;

	if (getBaseType(valtype) == getBaseType(objtype))
		return value;

	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	valdesc = deconstruct_composite_datum(value, &tmptup);
	objdesc = lookup_rowtype_tupdesc(getBaseType(objtype), -1);
	tupmap = convert_tuples_by_position(valdesc, objdesc,
										gettext_noop("returned record type does not match expected record type"));
	if (tupmap)
		tuple = execute_attr_map_tuple(tuple, tupmap);
	result = heap_copy_tuple_as_datum(tuple, objdesc);
	ReleaseTupleDesc(objdesc);
	ReleaseTupleDesc(valdesc);
	MemoryContextSwitchTo(oldcontext);

	return result;
}

/* ----------
 * exec_stmt_pipe_row		Return a row from a pipelined function
 * ----------
 */
static int
exec_stmt_pipe_row(PLiSQL_execstate * estate, PLiSQL_stmt_pipe_row * stmt)
{
	Datum		retval;
	bool		isNull;
	Oid			rettype;
	int32		rettypmod;
	int64		max_rows;
	PLiSQL_tbl_type *tbltype = estate->func->fn_rowcoll;

	if (estate->piped_elements == NULL && estate->tuple_store == NULL)
		exec_init_tuple_store(estate);

	/* A handler for NO_DATA_NEEDED may have gone on. */
	if (estate->rows_done)
		return no_data_needed(estate);

	retval = exec_eval_expr(estate, stmt->expr, &isNull, &rettype, &rettypmod);

	/* Convert and check it like a new element of the collection. */
	if (tbltype->elemtypoid == RECORDOID && !isNull && type_is_rowtype(rettype))
	{
		retval = coerce_to_coll_record_elem(estate, retval, tbltype->elemtypmod);
		rettype = RECORDOID;
	}
	else if (estate->retistuple)
	{
		/*
		 * Rows are converted by position.  That is right for records, but two
		 * object types are different even if the attributes look the same.
		 */
		if (!isNull && rettype != RECORDOID &&
			getBaseType(rettype) != getBaseType(tbltype->elemtypoid))
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("cannot pipe a value of type %s from a function that returns rows of type %s",
							format_type_be(rettype),
							format_type_be(tbltype->elemtypoid))));
	}
	else
	{
		/* The type of the elements can have a length that SQL doesn't know. */
		retval = exec_cast_value(estate, retval, &isNull, rettype, rettypmod,
								 tbltype->elemtypoid, tbltype->elemtypmod);
		rettype = tbltype->elemtypoid;
		rettypmod = -1;
	}
	check_collection_element(tbltype, retval, isNull);

	if (estate->piped_elements != NULL)
	{
		if (estate->retistuple && !isNull)
			retval = make_piped_object(estate, retval, rettype,
									   tbltype->elemtypoid);
		accumArrayResult(estate->piped_elements, retval, isNull,
						 tbltype->elemtypoid, CurrentMemoryContext);
		exec_eval_cleanup(estate);

		return PLISQL_RC_OK;
	}

	put_result_row(estate, retval, isNull, rettype, rettypmod);
	exec_eval_cleanup(estate);

	estate->rows_piped++;
	max_rows = estate->rsi->maxRows;
	if (max_rows > 0 && estate->rows_piped >= max_rows)
		return no_data_needed(estate);

	return PLISQL_RC_OK;
}

/* ----------
 * exec_stmt_return_next		Evaluate an expression and add it to the
 *								list of tuples returned by the current
 *								SRF.
 * ----------
 */
static int
exec_stmt_return_next(PLiSQL_execstate * estate,
					  PLiSQL_stmt_return_next * stmt)
{
	TupleDesc	tupdesc;
	int			natts;
	HeapTuple	tuple;
	MemoryContext oldcontext;

	if (!estate->retisset)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("cannot use RETURN NEXT in a non-SETOF function")));

	if (estate->tuple_store == NULL)
		exec_init_tuple_store(estate);

	/* tuple_store_desc will be filled by exec_init_tuple_store */
	tupdesc = estate->tuple_store_desc;
	natts = tupdesc->natts;

	/*
	 * Special case path when the RETURN NEXT expression is a simple variable
	 * reference; in particular, this path is always taken in functions with
	 * one or more OUT parameters.
	 *
	 * Unlike exec_stmt_return, there's no special win here for R/W expanded
	 * values, since they'll have to get flattened to go into the tuplestore.
	 * Indeed, we'd better make them R/O to avoid any risk of the casting step
	 * changing them in-place.
	 */
	if (stmt->retvarno >= 0)
	{
		PLiSQL_datum *retvar;

		retvar = plisql_get_datum(estate, estate->datums[stmt->retvarno]);

		switch (retvar->dtype)
		{
			case PLISQL_DTYPE_PROMISE:
				/* fulfill promise if needed, then handle like regular var */
				plisql_fulfill_promise(estate, (PLiSQL_var *) retvar);

				pg_fallthrough;

			case PLISQL_DTYPE_VAR:
				{
					PLiSQL_var *var = (PLiSQL_var *) retvar;
					Datum		retval;
					bool		isNull;
					Form_pg_attribute attr;

					/*
					 * Reads var->value directly, so a collection variable's
					 * elem[] cache has to be current first -- indexed
					 * assignment leaves it stale on purpose.
					 */
					plisql_var_collection_flatten_sql(estate, var);

					retval = var->value;
					isNull = var->isnull;

					if (natts != 1)
						ereport(ERROR,
								(errcode(ERRCODE_DATATYPE_MISMATCH),
								 errmsg("wrong result type supplied in RETURN NEXT")));

					/* let's be very paranoid about the cast step */
					retval = MakeExpandedObjectReadOnly(retval,
														isNull,
														var->datatype->typlen);

					/* coerce type if needed */
					attr = TupleDescAttr(tupdesc, 0);
					retval = exec_cast_value(estate,
											 retval,
											 &isNull,
											 var->datatype->typoid,
											 var->datatype->atttypmod,
											 attr->atttypid,
											 attr->atttypmod);

					tuplestore_putvalues(estate->tuple_store, tupdesc,
										 &retval, &isNull);
				}
				break;

			case PLISQL_DTYPE_REC:
				{
					PLiSQL_rec *rec = (PLiSQL_rec *) retvar;
					TupleDesc	rec_tupdesc;
					TupleConversionMap *tupmap;

					/* If rec is null, try to convert it to a row of nulls */
					if (rec->erh == NULL)
						instantiate_empty_record_variable(estate, rec);
					if (ExpandedRecordIsEmpty(rec->erh))
						deconstruct_expanded_record(rec->erh);

					/* Use eval_mcontext for tuple conversion work */
					oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
					rec_tupdesc = expanded_record_get_tupdesc(rec->erh);
					tupmap = convert_tuples_by_position(rec_tupdesc,
														tupdesc,
														gettext_noop("wrong record type supplied in RETURN NEXT"));
					tuple = expanded_record_get_tuple(rec->erh);
					if (tupmap)
						tuple = execute_attr_map_tuple(tuple, tupmap);
					else
					{
						/*
						 * Expanded records should always have valid contents,
						 * so we don't need a version check here.
						 */
					}
					tuplestore_puttuple(estate->tuple_store, tuple);
					MemoryContextSwitchTo(oldcontext);
				}
				break;

			case PLISQL_DTYPE_ROW:
				{
					PLiSQL_row *row = (PLiSQL_row *) retvar;

					/* We get here if there are multiple OUT parameters */

					/* Use eval_mcontext for tuple conversion work */
					oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
					tuple = make_tuple_from_row(estate, row, tupdesc);
					if (tuple == NULL)	/* should not happen */
						ereport(ERROR,
								(errcode(ERRCODE_DATATYPE_MISMATCH),
								 errmsg("wrong record type supplied in RETURN NEXT")));
					tuplestore_puttuple(estate->tuple_store, tuple);
					MemoryContextSwitchTo(oldcontext);
				}
				break;

			case PLISQL_DTYPE_PACKAGE_DATUM:
				elog(ERROR, "doesn't support");
				break;

			case PLISQL_DTYPE_EXCEPTION:

				/*
				 * Exception variables - nothing to do
				 */
				break;



			default:
				elog(ERROR, "unrecognized dtype: %d", retvar->dtype);
				break;
		}
	}
	else if (stmt->expr)
	{
		Datum		retval;
		bool		isNull;
		Oid			rettype;
		int32		rettypmod;

		retval = exec_eval_expr(estate,
								stmt->expr,
								&isNull,
								&rettype,
								&rettypmod);

		put_result_row(estate, retval, isNull, rettype, rettypmod);
	}
	else
	{
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("RETURN NEXT must have a parameter")));
	}

	exec_eval_cleanup(estate);

	return PLISQL_RC_OK;
}

/* ----------
 * exec_stmt_return_query		Evaluate a query and add it to the
 *								list of tuples returned by the current
 *								SRF.
 * ----------
 */
static int
exec_stmt_return_query(PLiSQL_execstate * estate,
					   PLiSQL_stmt_return_query * stmt)
{
	int64		tcount;
	DestReceiver *treceiver;
	int			rc;
	uint64		processed;
	MemoryContext stmt_mcontext = get_stmt_mcontext(estate);
	MemoryContext oldcontext;

	if (!estate->retisset)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("cannot use RETURN QUERY in a non-SETOF function")));

	if (estate->tuple_store == NULL)
		exec_init_tuple_store(estate);
	/* There might be some tuples in the tuplestore already */
	tcount = tuplestore_tuple_count(estate->tuple_store);

	/*
	 * Set up DestReceiver to transfer results directly to tuplestore,
	 * converting rowtype if necessary.  DestReceiver lives in mcontext.
	 */
	oldcontext = MemoryContextSwitchTo(stmt_mcontext);
	treceiver = CreateDestReceiver(DestTuplestore);
	SetTuplestoreDestReceiverParams(treceiver,
									estate->tuple_store,
									estate->tuple_store_cxt,
									false,
									estate->tuple_store_desc,
									gettext_noop("structure of query does not match function result type"));
	MemoryContextSwitchTo(oldcontext);

	if (stmt->query != NULL)
	{
		/* static query */
		PLiSQL_expr *expr = stmt->query;
		ParamListInfo paramLI;
		SPIExecuteOptions options;

		/*
		 * On the first call for this expression generate the plan.
		 */
		if (expr->plan == NULL)
			exec_prepare_plan(estate, expr, CURSOR_OPT_PARALLEL_OK);

		/*
		 * Set up ParamListInfo to pass to executor
		 */
		paramLI = setup_param_list(estate, expr);

		/*
		 * Execute the query
		 */
		memset(&options, 0, sizeof(options));
		options.params = paramLI;
		options.read_only = estate->readonly_func;
		options.must_return_tuples = true;
		options.dest = treceiver;

		plisql_routine_state.in_query = true;
		rc = SPI_execute_plan_extended(expr->plan, &options);
		plisql_routine_state.in_query = false;
		if (rc < 0)
			elog(ERROR, "SPI_execute_plan_extended failed executing query \"%s\": %s",
				 expr->query, SPI_result_code_string(rc));
	}
	else
	{
		/* RETURN QUERY EXECUTE */
		Datum		query;
		bool		isnull;
		Oid			restype;
		int32		restypmod;
		char	   *querystr;
		SPIExecuteOptions options;
		OraParamScope scope;

		/*
		 * Evaluate the string expression after the EXECUTE keyword. Its
		 * result is the querystring we have to execute.
		 */
		Assert(stmt->dynquery != NULL);
		query = exec_eval_expr(estate, stmt->dynquery,
							   &isnull, &restype, &restypmod);
		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("query string argument of EXECUTE is null")));

		/* Get the C-String representation */
		querystr = convert_value_to_string(estate, query, restype);

		/* copy it into the stmt_mcontext before we clean up */
		querystr = MemoryContextStrdup(stmt_mcontext, querystr);

		exec_eval_cleanup(estate);

		/* Execute query, passing params if necessary */
		memset(&options, 0, sizeof(options));
		options.params = exec_eval_using_params(estate,
												stmt->params);
		options.read_only = estate->readonly_func;
		options.must_return_tuples = true;
		options.dest = treceiver;

		EnterOraParamScope(&scope, stmt_mcontext);
		plisql_routine_state.in_query = true;
		rc = SPI_execute_extended(querystr, &options);
		plisql_routine_state.in_query = false;
		CurrentOraParamScope = scope.prev;
		if (rc < 0)
			elog(ERROR, "SPI_execute_extended failed executing query \"%s\": %s",
				 querystr, SPI_result_code_string(rc));
	}

	/* Clean up */
	treceiver->rDestroy(treceiver);
	exec_eval_cleanup(estate);
	MemoryContextReset(stmt_mcontext);

	/* Count how many tuples we got */
	processed = tuplestore_tuple_count(estate->tuple_store) - tcount;

	estate->eval_processed = processed;
	exec_set_found(estate, processed != 0);

	return PLISQL_RC_OK;
}

static void
exec_init_tuple_store(PLiSQL_execstate * estate)
{
	ReturnSetInfo *rsi = estate->rsi;
	MemoryContext oldcxt;
	ResourceOwner oldowner;

	/*
	 * Check caller can handle a set result in the way we want
	 */
	if (!rsi || !IsA(rsi, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));

	if (!(rsi->allowedModes & SFRM_Materialize) ||
		rsi->expectedDesc == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not allowed in this context")));

	/*
	 * Switch to the right memory context and resource owner for storing the
	 * tuplestore for return set. If we're within a subtransaction opened for
	 * an exception-block, for example, we must still create the tuplestore in
	 * the resource owner that was active when this function was entered, and
	 * not in the subtransaction resource owner.
	 */
	oldcxt = MemoryContextSwitchTo(estate->tuple_store_cxt);
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = estate->tuple_store_owner;

	estate->tuple_store =
		tuplestore_begin_heap(rsi->allowedModes & SFRM_Materialize_Random,
							  false, work_mem);

	CurrentResourceOwner = oldowner;
	MemoryContextSwitchTo(oldcxt);

	estate->tuple_store_desc = rsi->expectedDesc;
}

#define SET_RAISE_OPTION_TEXT(opt, name) \
do { \
	if (opt) \
		ereport(ERROR, \
				(errcode(ERRCODE_SYNTAX_ERROR), \
				 errmsg("RAISE option already specified: %s", \
						name))); \
	opt = MemoryContextStrdup(stmt_mcontext, extval); \
} while (0)

/* ----------
 * exec_stmt_raise			Build a message and throw it with elog()
 * ----------
 */
static int
exec_stmt_raise(PLiSQL_execstate * estate, PLiSQL_stmt_raise * stmt)
{
	int			err_code = 0;
	char	   *condname = NULL;
	char	   *err_message = NULL;
	char	   *err_detail = NULL;
	char	   *err_hint = NULL;
	char	   *err_column = NULL;
	char	   *err_constraint = NULL;
	char	   *err_datatype = NULL;
	char	   *err_table = NULL;
	char	   *err_schema = NULL;
	MemoryContext stmt_mcontext;
	ListCell   *lc;

	/* RAISE with no parameters: re-throw current exception */
	if (stmt->condname == NULL && stmt->message == NULL &&
		stmt->options == NIL && stmt->exception_var == NULL)
	{
		/* see no_data_needed() */
		if (estate->cur_error != NULL &&
			is_no_data_needed(estate, estate->cur_error))
			return no_data_needed(estate);
		if (estate->cur_error != NULL)
		{
			set_escaping_error(estate, estate->cur_error,
							   copy_former_errors(NULL, false, estate->cur_former));
			ReThrowError(estate->cur_error);
		}
		/* oops, we're not inside a handler */
		ereport(ERROR,
				(errcode(ERRCODE_STACKED_DIAGNOSTICS_ACCESSED_WITHOUT_ACTIVE_HANDLER),
				 errmsg("RAISE without parameters cannot be used outside an exception handler")));
	}

	/* We'll need to accumulate the various strings in stmt_mcontext */
	stmt_mcontext = get_stmt_mcontext(estate);

	/* Check for user-defined exception variable */
	if (stmt->exception_var)
	{
		PLiSQL_exception_var *exc = stmt->exception_var;

		err_code = exc->sqlerrstate;
		condname = MemoryContextStrdup(stmt_mcontext, exc->refname);

		/* If no custom message, use Oracle default */
		if (!stmt->message && stmt->options == NIL)
			err_message = MemoryContextStrdup(stmt_mcontext,
											  "User-Defined Exception");
	}
	else if (stmt->condname)
	{
		err_code = plisql_recognize_err_condition(stmt->condname, true);
		condname = MemoryContextStrdup(stmt_mcontext, stmt->condname);
	}

	if (stmt->message)
	{
		StringInfoData ds;
		ListCell   *current_param;
		char	   *cp;
		MemoryContext oldcontext;

		/* build string in stmt_mcontext */
		oldcontext = MemoryContextSwitchTo(stmt_mcontext);
		initStringInfo(&ds);
		MemoryContextSwitchTo(oldcontext);

		current_param = list_head(stmt->params);

		for (cp = stmt->message; *cp; cp++)
		{
			/*
			 * Occurrences of a single % are replaced by the next parameter's
			 * external representation. Double %'s are converted to one %.
			 */
			if (cp[0] == '%')
			{
				Oid			paramtypeid;
				int32		paramtypmod;
				Datum		paramvalue;
				bool		paramisnull;
				char	   *extval;

				if (cp[1] == '%')
				{
					appendStringInfoChar(&ds, '%');
					cp++;
					continue;
				}

				/* should have been checked at compile time */
				if (current_param == NULL)
					elog(ERROR, "unexpected RAISE parameter list length");

				paramvalue = exec_eval_expr(estate,
											(PLiSQL_expr *) lfirst(current_param),
											&paramisnull,
											&paramtypeid,
											&paramtypmod);

				if (paramisnull)
					extval = "<NULL>";
				else
					extval = convert_value_to_string(estate,
													 paramvalue,
													 paramtypeid);
				appendStringInfoString(&ds, extval);
				current_param = lnext(stmt->params, current_param);
				exec_eval_cleanup(estate);
			}
			else
				appendStringInfoChar(&ds, cp[0]);
		}

		/* should have been checked at compile time */
		if (current_param != NULL)
			elog(ERROR, "unexpected RAISE parameter list length");

		err_message = ds.data;
	}

	foreach(lc, stmt->options)
	{
		PLiSQL_raise_option *opt = (PLiSQL_raise_option *) lfirst(lc);
		Datum		optionvalue;
		bool		optionisnull;
		Oid			optiontypeid;
		int32		optiontypmod;
		char	   *extval;

		optionvalue = exec_eval_expr(estate, opt->expr,
									 &optionisnull,
									 &optiontypeid,
									 &optiontypmod);
		if (optionisnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("RAISE statement option cannot be null")));

		extval = convert_value_to_string(estate, optionvalue, optiontypeid);

		switch (opt->opt_type)
		{
			case PLISQL_RAISEOPTION_ERRCODE:
				if (err_code)
					ereport(ERROR,
							(errcode(ERRCODE_SYNTAX_ERROR),
							 errmsg("RAISE option already specified: %s",
									"ERRCODE")));
				err_code = plisql_recognize_err_condition(extval, true);
				condname = MemoryContextStrdup(stmt_mcontext, extval);
				break;
			case PLISQL_RAISEOPTION_MESSAGE:
				SET_RAISE_OPTION_TEXT(err_message, "MESSAGE");
				break;
			case PLISQL_RAISEOPTION_DETAIL:
				SET_RAISE_OPTION_TEXT(err_detail, "DETAIL");
				break;
			case PLISQL_RAISEOPTION_HINT:
				SET_RAISE_OPTION_TEXT(err_hint, "HINT");
				break;
			case PLISQL_RAISEOPTION_COLUMN:
				SET_RAISE_OPTION_TEXT(err_column, "COLUMN");
				break;
			case PLISQL_RAISEOPTION_CONSTRAINT:
				SET_RAISE_OPTION_TEXT(err_constraint, "CONSTRAINT");
				break;
			case PLISQL_RAISEOPTION_DATATYPE:
				SET_RAISE_OPTION_TEXT(err_datatype, "DATATYPE");
				break;
			case PLISQL_RAISEOPTION_TABLE:
				SET_RAISE_OPTION_TEXT(err_table, "TABLE");
				break;
			case PLISQL_RAISEOPTION_SCHEMA:
				SET_RAISE_OPTION_TEXT(err_schema, "SCHEMA");
				break;
			default:
				elog(ERROR, "unrecognized raise option: %d", opt->opt_type);
		}

		exec_eval_cleanup(estate);
	}

	/* Default code if nothing specified */
	if (err_code == 0 && stmt->elog_level >= ERROR)
		err_code = ERRCODE_RAISE_EXCEPTION;

	/* RAISE NO_DATA_NEEDED in the handler is the same as RAISE */
	if (stmt->elog_level >= ERROR && estate->rows_done &&
		err_code == errnum_to_oracle_class_sqlstate(ERRNUM_NO_DATA_NEEDED))
	{
		MemoryContextReset(stmt_mcontext);
		return no_data_needed(estate);
	}

	/* Default error message if nothing specified */
	if (err_message == NULL)
	{
		if (condname)
		{
			/* an exception of the package STANDARD has Oracle's message */
			int			errnum = plisql_sqlstate_to_errnum(err_code);

			if (stmt->condname != NULL && errnum < 0)
				err_message = (char *) ora_errnum_message(-errnum);
			else if (stmt->condname != NULL && errnum == 100)
				err_message = (char *) ora_errnum_message(1403);
			if (err_message == NULL)
				err_message = condname;
			condname = NULL;
		}
		else
			err_message = MemoryContextStrdup(stmt_mcontext,
											  unpack_sql_state(err_code));
	}

	/*
	 * Throw the error (may or may not come back)
	 */
	ereport(stmt->elog_level,
			(err_code ? errcode(err_code) : 0,
			 stmt->exception_var ? err_ora_exception_id(stmt->exception_var->id) : 0,
			 errmsg_internal("%s", err_message),
			 (err_detail != NULL) ? errdetail_internal("%s", err_detail) : 0,
			 (err_hint != NULL) ? errhint("%s", err_hint) : 0,
			 (err_column != NULL) ?
			 err_generic_string(PG_DIAG_COLUMN_NAME, err_column) : 0,
			 (err_constraint != NULL) ?
			 err_generic_string(PG_DIAG_CONSTRAINT_NAME, err_constraint) : 0,
			 (err_datatype != NULL) ?
			 err_generic_string(PG_DIAG_DATATYPE_NAME, err_datatype) : 0,
			 (err_table != NULL) ?
			 err_generic_string(PG_DIAG_TABLE_NAME, err_table) : 0,
			 (err_schema != NULL) ?
			 err_generic_string(PG_DIAG_SCHEMA_NAME, err_schema) : 0));

	/* Clean up transient strings */
	MemoryContextReset(stmt_mcontext);

	return PLISQL_RC_OK;
}

/* ----------
 * exec_stmt_assert			Assert statement
 * ----------
 */
static int
exec_stmt_assert(PLiSQL_execstate * estate, PLiSQL_stmt_assert * stmt)
{
	bool		value;
	bool		isnull;

	/* do nothing when asserts are not enabled */
	if (!plisql_check_asserts)
		return PLISQL_RC_OK;

	value = exec_eval_boolean(estate, stmt->cond, &isnull);
	exec_eval_cleanup(estate);

	if (isnull || !value)
	{
		char	   *message = NULL;

		if (stmt->message != NULL)
		{
			Datum		val;
			Oid			typeid;
			int32		typmod;

			val = exec_eval_expr(estate, stmt->message,
								 &isnull, &typeid, &typmod);
			if (!isnull)
				message = convert_value_to_string(estate, val, typeid);
			/* we mustn't do exec_eval_cleanup here */
		}

		ereport(ERROR,
				(errcode(ERRCODE_ASSERT_FAILURE),
				 message ? errmsg_internal("%s", message) :
				 errmsg("assertion failed")));
	}

	return PLISQL_RC_OK;
}

/* ----------
 * Initialize a mostly empty execution state
 * ----------
 */
static void
plisql_estate_setup(PLiSQL_execstate * estate,
					PLiSQL_function * func,
					ReturnSetInfo *rsi,
					EState *simple_eval_estate,
					ResourceOwner simple_eval_resowner)
{
	HASHCTL		ctl;

	/* this link will be restored at exit from plisql_call_handler */
	func->cur_estate = estate;
	estate->caller = NULL;
	estate->fcinfo = NULL;
	estate->chain_level = GetCurrentTransactionNestLevel();
	estate->start_lxid = MyLocalTransactionId;
	estate->running_expr = NULL;
	estate->kept_evaluations = NULL;
	estate->loop_rows = NULL;
	estate->statement_rollback = plisql_rolls_back_statements(func);
	estate->lob_rollback.from = 0;
	estate->written_lob = NULL;
	estate->lob_argument = NULL;
	estate->lob_params = NULL;
	estate->block_params = NULL;
	estate->element_lobs_read = 0;
	estate->routine_lobs_returned = 0;
	estate->table_lobs_returned = 0;
	estate->lob_in_place = false;
	estate->called_by_sql = false;
	estate->called_by_query = plisql_called_by_sql() &&
		!plisql_routine_state.autonomous_call;

	estate->func = func;
	estate->compile_only = false;
	estate->oracle_mode = (compatible_db == ORA_PARSER);
	estate->outer_estate = NULL;
	estate->trigdata = NULL;
	estate->evtrigdata = NULL;

	estate->retval = (Datum) 0;
	estate->retisnull = true;
	estate->ret_lobs = NULL;
	estate->rettype = InvalidOid;

	estate->retpkgvar = false;

	estate->fn_rettype = func->fn_rettype;
	estate->retistuple = func->fn_retistuple;
	estate->retisset = func->fn_retset;

	/*
	 * A DETERMINISTIC function can do everything if PL/iSQL calls it, or in a
	 * transaction of its own.  In an SQL statement, it sees the same data as
	 * that, and can't change any.
	 */
	estate->readonly_func = func->fn_readonly &&
		!(func->fn_deterministic &&
		  (func->fn_is_autonomous || !estate->called_by_query));
	estate->atomic = true;

	estate->goto_target = NULL;
	estate->exitlabel = NULL;
	forget_escaping_error();
	estate->cur_error = NULL;
	estate->cur_former = NULL;
	estate->cur_from_handler = false;
	estate->savepoint_names = NIL;

	estate->tuple_store = NULL;
	estate->tuple_store_desc = NULL;
	if (rsi)
	{
		estate->tuple_store_cxt = rsi->econtext->ecxt_per_query_memory;
		estate->tuple_store_owner = CurrentResourceOwner;
	}
	else
	{
		estate->tuple_store_cxt = NULL;
		estate->tuple_store_owner = NULL;
	}
	estate->rsi = rsi;

	estate->found_varno = func->found_varno;
	estate->ndatums = func->ndatums;
	estate->datums = NULL;
	/* the datums array will be filled by copy_plisql_datums() */
	estate->datum_context = CurrentMemoryContext;

	/* initialize our ParamListInfo with appropriate hook functions */
	estate->paramLI = makeParamList(0);
	estate->paramLI->paramFetch = plisql_param_fetch;
	estate->paramLI->paramFetchArg = estate;
	estate->paramLI->paramCompile = plisql_param_compile;
	estate->paramLI->paramCompileArg = NULL;	/* not needed */
	estate->paramLI->parserSetup = (ParserSetupHook) plisql_parser_setup;
	estate->paramLI->parserSetupArg = NULL; /* filled during use */
	estate->paramLI->numParams = estate->ndatums * 2;	/* see PLISQL_PARAM_COLLECTION_VALUE */
	estate->paramLI->outparamSetup = (OutParamSetupHook) plisql_out_param_setup;
	estate->paramLI->paramnames = NULL;
	estate->paramLI->plCaller = estate;

	/* Create the session-wide cast-expression hash if we didn't already */
	if (cast_expr_hash == NULL)
	{
		ctl.keysize = sizeof(plisql_CastHashKey);
		ctl.entrysize = sizeof(plisql_CastExprHashEntry);
		cast_expr_hash = hash_create("PLiSQL cast expressions",
									 16,	/* start small and extend */
									 &ctl,
									 HASH_ELEM | HASH_BLOBS);
	}

	/* set up for use of appropriate simple-expression EState and cast hash */
	if (simple_eval_estate)
	{
		estate->simple_eval_estate = simple_eval_estate;
		/* Private cast hash just lives in function's main context */
		ctl.keysize = sizeof(plisql_CastHashKey);
		ctl.entrysize = sizeof(plisql_CastHashEntry);
		ctl.hcxt = CurrentMemoryContext;
		estate->cast_hash = hash_create("PLiSQL private cast cache",
										16, /* start small and extend */
										&ctl,
										HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}
	else
	{
		estate->simple_eval_estate = shared_simple_eval_estate;
		/* Create the session-wide cast-info hash table if we didn't already */
		if (shared_cast_hash == NULL)
		{
			ctl.keysize = sizeof(plisql_CastHashKey);
			ctl.entrysize = sizeof(plisql_CastHashEntry);
			shared_cast_hash = hash_create("PLiSQL cast cache",
										   16,	/* start small and extend */
										   &ctl,
										   HASH_ELEM | HASH_BLOBS);
		}
		estate->cast_hash = shared_cast_hash;
	}
	/* likewise for the simple-expression resource owner */
	if (simple_eval_resowner)
		estate->simple_eval_resowner = simple_eval_resowner;
	else
		estate->simple_eval_resowner = shared_simple_eval_resowner;

	/* if there's a procedure resowner, it'll be filled in later */
	estate->procedure_resowner = NULL;

	/*
	 * We start with no stmt_mcontext; one will be created only if needed.
	 * That context will be a direct child of the function's main execution
	 * context.  Additional stmt_mcontexts might be created as children of it.
	 */
	estate->stmt_mcontext = NULL;
	estate->stmt_mcontext_parent = CurrentMemoryContext;

	estate->forall_bulk = NULL;
	estate->bulk_error = NULL;
	estate->rows_piped = 0;
	estate->rows_done = false;
	estate->piped_elements = NULL;
	if (func->fn_pipelined && rsi == NULL)
		estate->piped_elements = initArrayResult(func->fn_rowcoll->elemtypoid,
												 CurrentMemoryContext, false);
	estate->eval_tuptable = NULL;
	estate->eval_processed = 0;
	estate->eval_econtext = NULL;

	estate->err_stmt = NULL;
	estate->err_var = NULL;
	estate->err_text = NULL;
	estate->in_cast = false;

	estate->plugin_info = NULL;

	/*
	 * Create an EState and ExprContext for evaluation of simple expressions.
	 */
	plisql_create_econtext(estate);

	/*
	 * Let the plugin, if any, see this function before we initialize local
	 * PL/iSQL variables.  Note that we also give the plugin a few function
	 * pointers, so it can call back into PL/iSQL for doing things like
	 * variable assignments and stack traces.
	 */
	if (*plisql_plugin_ptr)
	{
		(*plisql_plugin_ptr)->error_callback = plisql_exec_error_callback;
		(*plisql_plugin_ptr)->assign_expr = exec_assign_expr;
		(*plisql_plugin_ptr)->assign_value = exec_assign_value;
		(*plisql_plugin_ptr)->eval_datum = exec_eval_datum;
		(*plisql_plugin_ptr)->cast_value = exec_cast_value;

		if ((*plisql_plugin_ptr)->func_setup)
			((*plisql_plugin_ptr)->func_setup) (estate, func);
	}
}

/* ----------
 * Release temporary memory used by expression/subselect evaluation
 *
 * NB: the result of the evaluation is no longer valid after this is done,
 * unless it is a pass-by-value datatype.
 * ----------
 */
static void
exec_eval_cleanup(PLiSQL_execstate * estate)
{
	/* Clear result of a full SPI_execute */
	if (estate->eval_tuptable != NULL)
		SPI_freetuptable(estate->eval_tuptable);
	estate->eval_tuptable = NULL;

	/*
	 * Clear result of exec_eval_simple_expr (but keep the econtext).  This
	 * also clears any short-lived allocations done via get_eval_mcontext.
	 */
	if (estate->eval_econtext != NULL)
		ResetExprContext(estate->eval_econtext);

	if (unlikely(estate->kept_evaluations != NULL) && estate->running_expr == NULL)
		free_kept_evaluations(estate);
}


/* ----------
 * Generate a prepared plan
 *
 * CAUTION: it is possible for this function to throw an error after it has
 * built a SPIPlan and saved it in expr->plan.  Therefore, be wary of doing
 * additional things contingent on expr->plan being NULL.  That is, given
 * code like
 *
 *	if (query->plan == NULL)
 *	{
 *		// okay to put setup code here
 *		exec_prepare_plan(estate, query, ...);
 *		// NOT okay to put more logic here
 *	}
 *
 * extra steps at the end are unsafe because they will not be executed when
 * re-executing the calling statement, if exec_prepare_plan failed the first
 * time.  This is annoyingly error-prone, but the alternatives are worse.
 * ----------
 */
static void
exec_prepare_plan(PLiSQL_execstate * estate,
				  PLiSQL_expr * expr, int cursorOptions)
{
	prepare_plan(estate, expr, cursorOptions, false);
}

/*
 * Is this a routine or package of the system?  What these compare doesn't depend
 * on NLS_COMP, as their own statements aren't those of the user.
 */
static bool
in_system_schema(PLiSQL_function * func)
{
	Oid			namespace = InvalidOid;

	if (func->item != NULL)
	{
		HeapTuple	tup = SearchSysCache1(PKGOID, ObjectIdGetDatum(func->item->pkey));

		if (HeapTupleIsValid(tup))
		{
			namespace = ((Form_pg_package) GETSTRUCT(tup))->pkgnamespace;
			ReleaseSysCache(tup);
		}
	}
	else if (OidIsValid(func->fn_oid))
		namespace = get_func_namespace(func->fn_oid);
	return OidIsValid(namespace) && ora_is_system_schema(namespace);
}

/*
 * The same, with "lob_references" for a query whose rows are assigned to
 * variables.  The caller has to expect columns with references to LOBs of
 * tables, see fetched_lobs().
 */
static void
prepare_plan(PLiSQL_execstate * estate, PLiSQL_expr * expr, int cursorOptions,
			 bool lob_references)
{
	SPIPlanPtr	plan;
	SPIPrepareOptions options;
	PLiSQL_package_uses uses;

	/*
	 * Generate and save the plan
	 */
	memset(&options, 0, sizeof(options));
	options.parserSetup = (ParserSetupHook) plisql_parser_setup;
	options.parserSetupArg = expr;
	options.parseMode = expr->parseMode;
	options.cursorOptions = cursorOptions |
		(in_system_schema(estate->func) ? CURSOR_OPT_ORA_BINARY : 0);
	if (lob_references)
		options.lob_references = ORA_LOB_REFERENCES_PLISQL;
	expr->constructors = NIL;
	expr->constructor_cxt = CurrentMemoryContext;
	plisql_push_package_uses(&uses, estate->func);
	PG_TRY();
	{
		plan = SPI_prepare_extended(expr->query, &options);
	}
	PG_FINALLY();
	{
		plisql_pop_package_uses(&uses);
	}
	PG_END_TRY();
	if (plan == NULL)
		elog(ERROR, "SPI_prepare_extended failed for \"%s\": %s",
			 expr->query, SPI_result_code_string(SPI_result));

	/* This can fail, so do it before the plan is saved. */
	plisql_check_collection_types(estate, expr, plan);
	list_free_deep(expr->constructors);
	expr->constructors = NIL;

	SPI_keepplan(plan);
	expr->plan = plan;

	/* Check to see if it's a simple expression */
	exec_simple_check_plan(estate, expr);
}


/*
 * BULK COLLECT INTO: rows go into new collections, which replace the values of
 * the targets when the statement is done.  Until then the query can still read
 * the old ones.
 */
typedef struct PLiSQL_bulk
{
	int			ntargets;
	PLiSQL_var **vars;
	PLiSQL_expanded_collection **colls;
	TupleDesc	rowdesc;		/* element type if a single target takes whole
								 * rows, else NULL */
	Oid			rowdomain;		/* element type if it is a domain over that */
}			PLiSQL_bulk;

/*
 * Start a BULK COLLECT.  Everything lives in mcontext until bulk_finish().
 */
static PLiSQL_bulk *
bulk_start(PLiSQL_execstate * estate, List *targets, MemoryContext mcontext)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(mcontext);
	PLiSQL_bulk *bulk = palloc0_object(PLiSQL_bulk);
	ListCell   *lc;

	bulk->vars = palloc_array(PLiSQL_var *, list_length(targets));
	bulk->colls = palloc_array(PLiSQL_expanded_collection *,
							   list_length(targets));
	foreach(lc, targets)
	{
		PLiSQL_datum *datum = estate->datums[lfirst_int(lc)];
		PLiSQL_var *var = (PLiSQL_var *) plisql_get_datum(estate, datum);
		PLiSQL_coll_meta meta;

		plisql_coll_meta_from_tbltype(var->datatype->tbltype, &meta);
		if (list_length(targets) == 1 && type_is_rowtype(meta.elemtypoid))
		{
			TupleDesc	desc = lookup_rowtype_tupdesc_domain(meta.elemtypoid,
															 meta.elemtypmod,
															 false);

			bulk->rowdesc = CreateTupleDescCopy(desc);
			ReleaseTupleDesc(desc);
			if (get_typtype(meta.elemtypoid) == TYPTYPE_DOMAIN)
				bulk->rowdomain = meta.elemtypoid;
		}
		bulk->vars[bulk->ntargets] = var;
		bulk->colls[bulk->ntargets++] = plisql_collection_new(&meta, mcontext);
	}
	MemoryContextSwitchTo(oldcxt);

	return bulk;
}

/*
 * Convert a row to the row type of the elements.
 */
static Datum
bulk_convert_row(PLiSQL_execstate * estate, PLiSQL_bulk * bulk,
				 HeapTuple tuple, TupleDesc tupdesc, Datum *values, bool *nulls)
{
	TupleDesc	rowdesc = bulk->rowdesc;
	Datum	   *newvalues;
	bool	   *newnulls;
	MemoryContext oldcxt;
	Datum		result;
	int			j = 0;

	oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
	newvalues = palloc0_array(Datum, rowdesc->natts);
	newnulls = palloc_array(bool, rowdesc->natts);
	for (int i = 0; i < rowdesc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(rowdesc, i);

		newnulls[i] = true;
		if (attr->attisdropped)
			continue;
		while (TupleDescAttr(tupdesc, j)->attisdropped)
			j++;
		newnulls[i] = nulls[j];
		newvalues[i] = exec_cast_value(estate, values[j], &newnulls[i],
									   TupleDescAttr(tupdesc, j)->atttypid,
									   TupleDescAttr(tupdesc, j)->atttypmod,
									   attr->atttypid, attr->atttypmod);
		j++;
	}
	result = HeapTupleGetDatum(heap_form_tuple(rowdesc, newvalues, newnulls));
	if (OidIsValid(bulk->rowdomain))
		domain_check(result, false, bulk->rowdomain, NULL, NULL);
	MemoryContextSwitchTo(oldcxt);

	return result;
}

/* The element that was appended last has these LOBs of tables. */
static void
set_last_lobs(PLiSQL_expanded_collection *coll, PLiSQL_type * type,
			  const PLiSQL_lobs *lobs)
{
	set_entry_lobs(coll, &coll->entries[coll->nentries - 1], type, lobs);
}

/*
 * Add the rows of a tuple table to the collections.
 */
static void
bulk_add_rows(PLiSQL_execstate * estate, PLiSQL_bulk * bulk,
			  SPITupleTable *tuptab, uint64 nrows, PLiSQL_lobs **lobs)
{
	TupleDesc	tupdesc;
	MemoryContext mcontext;
	Datum	   *values;
	bool	   *nulls;
	int			ncolumns = 0;
	bool		whole_row;

	if (tuptab == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("BULK COLLECT INTO used with a command that cannot return data")));

	tupdesc = tuptab->tupdesc;
	for (int i = 0; i < tupdesc->natts; i++)
	{
		if (!TupleDescAttr(tupdesc, i)->attisdropped)
			ncolumns++;
	}

	/* a single composite column is the element, not its first field */
	whole_row = bulk->rowdesc != NULL &&
		!(ncolumns == 1 &&
		  type_is_rowtype(TupleDescAttr(tupdesc, 0)->atttypid));

	if (whole_row)
	{
		int			nfields = 0;

		for (int i = 0; i < bulk->rowdesc->natts; i++)
		{
			if (!TupleDescAttr(bulk->rowdesc, i)->attisdropped)
				nfields++;
		}
		if (ncolumns != nfields)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("query returns %d columns, but the elements of collection \"%s\" have %d fields",
							ncolumns, bulk->vars[0]->refname, nfields)));
	}
	else if (ncolumns != bulk->ntargets)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("query returns %d columns for %d BULK COLLECT INTO collections",
						ncolumns, bulk->ntargets)));

	mcontext = AllocSetContextCreate(get_stmt_mcontext(estate),
									 "PL/iSQL bulk collect",
									 ALLOCSET_SMALL_SIZES);
	values = MemoryContextAlloc(mcontext, tupdesc->natts * sizeof(Datum));
	nulls = MemoryContextAlloc(mcontext, tupdesc->natts * sizeof(bool));

	for (uint64 row = 0; row < nrows; row++)
	{
		if (row % 1024 == 0)
			CHECK_FOR_INTERRUPTS();

		heap_deform_tuple(tuptab->vals[row], tupdesc, values, nulls);
		if (whole_row)
		{
			Datum		elem = bulk_convert_row(estate, bulk, tuptab->vals[row],
												tupdesc, values, nulls);

			check_collection_element(bulk->vars[0]->datatype->tbltype, elem,
									 false);
			plisql_collection_append(bulk->colls[0], elem, false);
			if (lobs != NULL && lobs[row] != NULL)
				set_last_lobs(bulk->colls[0], plisql_element_type(bulk->vars[0]->datatype->tbltype),
							  lobs[row]);
		}
		else
		{
			int			col = 0;

			for (int i = 0; i < bulk->ntargets; i++, col++)
			{
				PLiSQL_tbl_type *tbltype = bulk->vars[i]->datatype->tbltype;
				Form_pg_attribute attr;
				Datum		value;
				bool		isnull;

				while (TupleDescAttr(tupdesc, col)->attisdropped)
					col++;
				attr = TupleDescAttr(tupdesc, col);
				isnull = nulls[col];
				value = coerce_to_element(estate, tbltype, values[col], &isnull,
										  attr->atttypid, attr->atttypmod);
				check_collection_element(tbltype, value, isnull);
				plisql_collection_append(bulk->colls[i], value, isnull);
				if (!isnull && lobs != NULL && lobs[row] != NULL)
					set_last_lobs(bulk->colls[i], plisql_element_type(tbltype),
								  plisql_lobs_of_field(lobs[row], col + 1,
													   attr->atttypid));
			}
		}
		exec_eval_cleanup(estate);
	}

	MemoryContextDelete(mcontext);
}

/*
 * Assign the collections to the targets.
 */
static void
bulk_finish(PLiSQL_execstate * estate, PLiSQL_bulk * bulk)
{
	for (int i = 0; i < bulk->ntargets; i++)
	{
		PLiSQL_var *var = bulk->vars[i];

		MemoryContextSetParent(bulk->colls[i]->ec_context,
							   plisql_datum_context(estate,
													(PLiSQL_datum *) var));
		plisql_var_collection_assign(estate, var, bulk->colls[i]);
	}
}

/*
 * Store the result of the statement that was just run in the targets.
 */
static void
exec_bulk_collect(PLiSQL_execstate * estate, List *targets, bool is_static,
				  uint64 returned)
{
	SPITupleTable *tuptab = SPI_tuptable;
	PLiSQL_lobs **lobs = take_lob_columns(estate, tuptab, is_static, NULL, returned);
	uint64		n = returned_rows(tuptab);
	PLiSQL_bulk *bulk;

	/* FORALL collects the rows of all iterations */
	if (estate->forall_bulk != NULL)
	{
		bulk_add_rows(estate, estate->forall_bulk, tuptab, n, lobs);
		return;
	}

	bulk = bulk_start(estate, targets, get_stmt_mcontext(estate));
	bulk_add_rows(estate, bulk, tuptab, n, lobs);
	bulk_finish(estate, bulk);
}

/*
 * Get the variable of SQL%BULK_ROWCOUNT or SQL%BULK_EXCEPTIONS and make it
 * empty.  Returns NULL if the function does not use it.
 */
static PLiSQL_var *
reset_bulk_attribute(PLiSQL_execstate * estate, PLiSQL_var * attr)
{
	PLiSQL_var *var;

	if (attr == NULL)
		return NULL;

	var = (PLiSQL_var *) estate->datums[attr->dno];
	plisql_var_collection_ensure(estate, var);
	plisql_collection_delete_all(var->collection);
	var->collection_flat_valid = false;

	return var;
}

/*
 * Compute the values of the index of a FORALL.  Returns NULL if they are
 * *first and the following numbers.
 */
static int32 *
forall_indexes(PLiSQL_execstate * estate, PLiSQL_stmt_forall * stmt,
			   int32 *first, int64 *count)
{
	int32		lower = PG_INT32_MIN;
	int32		upper = PG_INT32_MAX;
	PathChange	path;
	Datum		value;
	bool		isnull;
	PLiSQL_expanded_collection *coll;
	int32	   *indexes;
	int64		n = 0;

	if (stmt->lower != NULL)
	{
		lower = exec_eval_integer(estate, stmt->lower, &isnull);
		exec_eval_cleanup(estate);
		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("lower bound of FORALL cannot be null")));
		upper = exec_eval_integer(estate, stmt->upper, &isnull);
		exec_eval_cleanup(estate);
		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("upper bound of FORALL cannot be null")));
	}
	if (stmt->kind == PLISQL_FORALL_RANGE)
	{
		*first = lower;
		*count = Max((int64) upper - lower + 1, 0);
		return NULL;
	}

	start_path(estate, stmt->coll, &path);
	value = read_path_value(estate, &path, &isnull);
	coll = expand_collection(estate, stmt->coll->type, value, isnull, false);
	plisql_collection_check_initialized(coll, "FORALL");
	if (stmt->kind == PLISQL_FORALL_VALUES && coll->nentries == 0)
		ereport(ERROR,
				(errcode(errnum_to_oracle_class_sqlstate(-22166)),
				 errmsg("collection \"%s\" is empty", stmt->coll->refname),
				 errdetail("FORALL cannot use VALUES OF an empty collection.")));

	/* The statement may change the collection, so this is a copy */
	indexes = MemoryContextAllocExtended(get_stmt_mcontext(estate),
										 sizeof(int32) * Max(coll->nentries, 1),
										 MCXT_ALLOC_HUGE);
	for (int i = 0; i < coll->nentries; i++)
	{
		PLiSQL_collection_entry *entry = &coll->entries[i];

		if (stmt->kind == PLISQL_FORALL_INDICES)
		{
			if (entry->index >= lower && entry->index <= upper)
				indexes[n++] = entry->index;
			continue;
		}
		if (entry->isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 errmsg("element %d of VALUES OF collection \"%s\" is null",
							entry->index, stmt->coll->refname)));
		indexes[n++] = coll->meta.elmlen == sizeof(int16) ?
			DatumGetInt16(entry->value) : DatumGetInt32(entry->value);
	}
	*count = n;
	exec_eval_cleanup(estate);

	return indexes;
}

/*
 * Run the statement of a FORALL in a subtransaction.  Returns NULL, or the
 * error, which is in the current stmt_mcontext.
 */
static ErrorData *
exec_forall_save_exceptions(PLiSQL_execstate * estate, PLiSQL_stmt_forall * stmt)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	ExprContext *old_eval_econtext = estate->eval_econtext;
	MemoryContext stmt_mcontext = get_stmt_mcontext(estate);
	MemoryContext stmt_mcontext_parent = estate->stmt_mcontext_parent;
	PLiSQL_bulk *bulk = estate->forall_bulk;
	int			ncollected = bulk ? bulk->colls[0]->nentries : 0;
	OraParamScope *save_oraparam_scope = CurrentOraParamScope;
	ErrorData  *volatile result = NULL;

	/* See exec_stmt_block() for the reasons of the steps */
	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcontext);

	PG_TRY();
	{
		plisql_create_econtext(estate);
		(void) exec_stmts(estate, stmt->body);
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;
		estate->eval_econtext = old_eval_econtext;
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		CurrentOraParamScope = save_oraparam_scope;
		plisql_routine_state.call = NULL;
		plisql_routine_state.estate = estate;
		plisql_routine_state.sql_running = false;
		plisql_routine_state.in_query = false;

		MemoryContextSwitchTo(stmt_mcontext);
		edata = CopyErrorData();
		FlushErrorState();

		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;

		estate->stmt_mcontext_parent = stmt_mcontext_parent;
		estate->stmt_mcontext = stmt_mcontext;
		MemoryContextDeleteChildren(stmt_mcontext);
		estate->eval_econtext = old_eval_econtext;
		estate->eval_tuptable = NULL;
		exec_eval_cleanup(estate);
		estate->err_stmt = (PLiSQL_stmt *) stmt;
		estate->in_cast = false;

		/* These two are not for programs to catch, see WHEN OTHERS */
		if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED ||
			edata->sqlerrcode == ERRCODE_ASSERT_FAILURE)
			ReThrowError(edata);

		/* The rows it returned are gone, too */
		for (int i = 0; bulk != NULL && i < bulk->ntargets; i++)
			plisql_collection_truncate(bulk->colls[i], ncollected);
		result = edata;
	}
	PG_END_TRY();

	return result;
}

/*
 * Add an element to SQL%BULK_EXCEPTIONS.
 */
static void
add_bulk_exception(PLiSQL_execstate * estate, PLiSQL_var * var,
				   int32 iteration, const ErrorData *edata)
{
	PLiSQL_expanded_collection *coll = var->collection;
	TupleDesc	desc = lookup_rowtype_tupdesc(RECORDOID, coll->meta.elemtypmod);
	int			errnum = plisql_error_to_errnum(edata);
	Datum		values[2];
	bool		nulls[2] = {false, false};
	HeapTuple	tuple;

	/* SQLCODE of NO_DATA_FOUND is 100, but its number is 1403 */
	if (edata->sqlerrcode == ERRCODE_NO_DATA_FOUND)
		errnum = 1403;
	values[0] = Int32GetDatum(iteration);
	values[1] = Int32GetDatum(abs(errnum));
	tuple = heap_form_tuple(desc, values, nulls);
	ReleaseTupleDesc(desc);
	plisql_collection_append(coll, HeapTupleGetDatum(tuple), false);
	var->collection_flat_valid = false;
	heap_freetuple(tuple);
}

/*
 * Make the error of a FORALL ... SAVE EXCEPTIONS that had failures, or the one
 * that ends a pipelined function.  It is not thrown, because that would undo
 * the work that was done successfully as well.
 */
static void
set_bulk_error(PLiSQL_execstate * estate, int sqlerrcode, const char *message,
			   const char *detail)
{
	MemoryContext oldcontext = CurrentMemoryContext;

	PG_TRY();
	{
		ereport(ERROR,
				(errcode(sqlerrcode),
				 errmsg_internal("%s", message),
				 detail != NULL ? errdetail_internal("%s", detail) : 0));
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(estate->datum_context);
		estate->bulk_error = CopyErrorData();
		FlushErrorState();
		MemoryContextSwitchTo(oldcontext);
	}
	PG_END_TRY();
}

/* ----------
 * exec_stmt_forall			Run a DML statement for each value of an index
 *
 * The statement is planned once.  RETURNING BULK COLLECT collects the rows of
 * all iterations.
 *
 * With SAVE EXCEPTIONS an iteration that fails is undone, and the others go
 * on.  If there was any, the result is PLISQL_RC_BULK_ERROR.
 * ----------
 */
static int
exec_stmt_forall(PLiSQL_execstate * estate, PLiSQL_stmt_forall * stmt)
{
	PLiSQL_var *var = (PLiSQL_var *) estate->datums[stmt->var->dno];
	PLiSQL_stmt *body = (PLiSQL_stmt *) linitial(stmt->body);
	List	   *bulk_targets;
	PLiSQL_var *rowcounts;
	PLiSQL_var *exceptions;
	MemoryContext stmt_mcontext;
	int32	   *indexes;
	int32		first = 0;
	int64		count;
	int64		total = 0;
	int64		nfailed = 0;
	int64		first_failed = 0;
	char	   *message = NULL;

	/* What has to live until the end is in here; the body gets another one */
	stmt_mcontext = get_stmt_mcontext(estate);

	indexes = forall_indexes(estate, stmt, &first, &count);
	rowcounts = reset_bulk_attribute(estate, estate->func->bulk_rowcount);
	exceptions = reset_bulk_attribute(estate, estate->func->bulk_exceptions);

	if (body->cmd_type == PLISQL_STMT_EXECSQL)
		bulk_targets = ((PLiSQL_stmt_execsql *) body)->bulk_targets;
	else
		bulk_targets = ((PLiSQL_stmt_dynexecute *) body)->bulk_targets;
	if (bulk_targets != NIL)
		estate->forall_bulk = bulk_start(estate, bulk_targets, stmt_mcontext);
	push_stmt_mcontext(estate);

	/*
	 * If an iteration fails, a handler sees the rows of those before it, and
	 * can find out here which ones these are.  The others have changed 0 rows.
	 */
	if (rowcounts != NULL && estate->statement_rollback)
	{
		for (int64 i = 0; i < count; i++)
			plisql_collection_set(rowcounts->collection,
								  indexes ? indexes[i] : (int32) (first + i),
								  Int64GetDatum(0), false);
		rowcounts->collection_flat_valid = false;
	}

	for (int64 i = 0; i < count; i++)
	{
		int32		index = indexes ? indexes[i] : (int32) (first + i);
		ErrorData  *edata = NULL;

		CHECK_FOR_INTERRUPTS();

		assign_simple_var(estate, var, Int32GetDatum(index), false, false);
		if (stmt->save_exceptions)
			edata = exec_forall_save_exceptions(estate, stmt);
		else
			(void) exec_stmts(estate, stmt->body);

		if (edata == NULL)
			total += estate->eval_processed;
		plisql_sql_rowcount = total;
		plisql_routine_state.forall_rows = total;
		if (rowcounts != NULL)
		{
			plisql_collection_set(rowcounts->collection, index,
								  Int64GetDatum(edata ? 0 : estate->eval_processed),
								  false);
			rowcounts->collection_flat_valid = false;
		}

		if (edata != NULL)
		{
			if (nfailed++ == 0)
			{
				first_failed = i + 1;
				message = MemoryContextStrdup(stmt_mcontext, edata->message);
			}
			if (exceptions != NULL)
				add_bulk_exception(estate, exceptions, i + 1, edata);
			MemoryContextReset(estate->stmt_mcontext);
		}
	}

	plisql_sql_rowcount = total;
	plisql_routine_state.forall_rows = 0;
	estate->eval_processed = total;
	exec_set_found(estate, total != 0);
	if (estate->forall_bulk != NULL)
	{
		bulk_finish(estate, estate->forall_bulk);
		estate->forall_bulk = NULL;
	}
	if (nfailed > 0)
		set_bulk_error(estate, errnum_to_oracle_class_sqlstate(-24381),
					   _("error(s) in array DML"),
					   psprintf(_("%lld of %lld iterations failed, the first one was iteration %lld: %s"),
								(long long) nfailed, (long long) count,
								(long long) first_failed, message));

	pop_stmt_mcontext(estate);
	MemoryContextReset(stmt_mcontext);

	return nfailed > 0 ? PLISQL_RC_BULK_ERROR : PLISQL_RC_OK;
}

/* ----------
 * exec_stmt_execsql			Execute an SQL statement (possibly with INTO).
 *
 * Note: some callers rely on this not touching stmt_mcontext.  If it ever
 * needs to use that, fix those callers to push/pop stmt_mcontext.
 * ----------
 */
static int
exec_stmt_execsql(PLiSQL_execstate * estate,
				  PLiSQL_stmt_execsql * stmt)
{
	uint64		returned;
	ParamListInfo paramLI;
	long		tcount;
	int			rc;
	PLiSQL_expr *expr = stmt->sqlstmt;
	int			too_many_rows_level = 0;
	bool		ora_mode = (compatible_db == ORA_PARSER);
	bool		ora_select = false;
	bool		ddl_commits;

	/*
	 * Oracle's implicit-cursor SELECT ... INTO raises NO_DATA_FOUND or
	 * TOO_MANY_ROWS instead of silently assigning NULL or the first row.
	 * Keep PostgreSQL's lax behavior when the session is in PG mode, and
	 * keep DML ... RETURNING INTO setting the target to NULL when no row is
	 * affected.
	 */

	if (plisql_extra_errors & PLISQL_XCHECK_TOOMANYROWS)
		too_many_rows_level = ERROR;
	else if (plisql_extra_warnings & PLISQL_XCHECK_TOOMANYROWS)
		too_many_rows_level = WARNING;

	/*
	 * On the first call for this statement generate the plan, and detect
	 * whether the statement is INSERT/UPDATE/DELETE/MERGE
	 */
	if (expr->plan == NULL)
		prepare_plan(estate, expr, CURSOR_OPT_PARALLEL_OK,
					 stmt->into || stmt->bulk_targets != NIL);

	if (!stmt->mod_stmt_set)
	{
		ListCell   *l;

		stmt->mod_stmt = false;
		foreach(l, SPI_plan_get_plan_sources(expr->plan))
		{
			CachedPlanSource *plansource = (CachedPlanSource *) lfirst(l);

			/*
			 * We could look at the raw_parse_tree, but it seems simpler to
			 * check the command tag.  Note we should *not* look at the Query
			 * tree(s), since those are the result of rewriting and could be
			 * stale, or could have been transmogrified into something else
			 * entirely.
			 */

			if (plansource->commandTag == CMDTAG_INSERT ||
				plansource->commandTag == CMDTAG_UPDATE ||
				plansource->commandTag == CMDTAG_DELETE ||
				plansource->commandTag == CMDTAG_MERGE)
			{
				stmt->mod_stmt = true;
				break;
			}
		}
		stmt->mod_stmt_set = true;
	}

	/*
	 * Some users write "SELECT expr INTO var" instead of "var := expr".  If
	 * the expression is simple and the INTO target is a single variable, we
	 * can bypass SPI and call ExecEvalExpr() directly.  (exec_eval_expr would
	 * actually work for non-simple expressions too, but such an expression
	 * might return more or less than one row, complicating matters greatly.
	 * The potential performance win is small if it's non-simple, and any
	 * errors we might issue would likely look different, so avoid using this
	 * code path for non-simple cases.)  A package cursor's argument row
	 * uses the package's datum indexes, so it also needs the general path.
	 */
	if (expr->expr_simple_expr && stmt->into && !stmt->target_resolved)
	{
		PLiSQL_datum *target = estate->datums[stmt->target->dno];

		if (target->dtype == PLISQL_DTYPE_ROW)
		{
			PLiSQL_row *row = (PLiSQL_row *) target;

			if (row->nfields == 1)
			{
				/* OK, there is a single target variable */
				ErrorContextCallback plerrcontext;
				Datum		value;
				bool		isnull;
				Oid			valtype;
				int32		valtypmod;
				bool		simple;

				/*
				 * Setup error traceback support for ereport().  This is so
				 * that error reports for the expression will look similar
				 * whether or not we take this code path.
				 */
				plerrcontext.callback = plisql_execsql_error_callback;
				plerrcontext.arg = expr;
				plerrcontext.previous = error_context_stack;
				error_context_stack = &plerrcontext;

				/*
				 * Evaluate the already-planned expression.  This fails if the
				 * expression is busy, or if replanning occurs and we find it
				 * is no longer simple.  In such cases, fall through to the
				 * SPI code below.
				 */
				plisql_routine_state.sql_running = true;
				simple = exec_eval_simple_expr(estate, expr,
											   &value, &isnull,
											   &valtype, &valtypmod);
				plisql_routine_state.sql_running = false;

				/*
				 * Pop the error context stack: the code below would not use
				 * SPI's error handling during the assignment step.
				 */
				error_context_stack = plerrcontext.previous;

				if (simple)
				{
					/* Success; assign the result to the INTO target */
					exec_assign_value(estate, estate->datums[row->varnos[0]],
									  value, isnull, valtype, valtypmod);
					exec_eval_cleanup(estate);

					/*
					 * We must duplicate the other effects of the code below,
					 * as well.  We know that exactly one row was returned, so
					 * it doesn't matter whether the INTO was STRICT or not.
					 */
					exec_set_found(estate, true);
					estate->eval_processed = 1;
					plisql_sql_rowcount = 1;

					return PLISQL_RC_OK;
				}
			}
		}
	}

	ddl_commits = static_ddl_commits(stmt);
	if (ddl_commits)
		commit_for_ddl(estate);

	/*
	 * Set up ParamListInfo to pass to executor
	 */
	paramLI = setup_param_list(estate, expr);

	/*
	 * If we have INTO, then we only need one row back ... but if we have INTO
	 * STRICT or extra check too_many_rows, ask for two rows, so that we can
	 * verify the statement returns only one.  INSERT/UPDATE/DELETE/MERGE are
	 * always treated strictly. Without INTO, just run the statement to
	 * completion (tcount = 0).
	 *
	 * We could just ask for two rows always when using INTO, but there are
	 * some cases where demanding the extra row costs significant time, eg by
	 * forcing completion of a sequential scan.  So don't do it unless we need
	 * to enforce strictness.
	 */
	if (stmt->into)
	{
		if (stmt->strict || stmt->mod_stmt || too_many_rows_level || ora_mode)
			tcount = 2;
		else
			tcount = 1;
	}
	else
		tcount = 0;

	/*
	 * Execute the plan
	 */
	returned = table_lobs_returned;
	plisql_routine_state.sql_running = true;
	rc = SPI_execute_plan_with_paramlist(expr->plan, paramLI,
										 estate->readonly_func, tcount);
	plisql_routine_state.sql_running = false;

	/*
	 * Check for error, and set FOUND if appropriate (for historical reasons
	 * we set FOUND only for certain query types).  Also Assert that we
	 * identified the statement type the same as SPI did.
	 */
	switch (rc)
	{
		case SPI_OK_SELECT:
			Assert(!stmt->mod_stmt);
			exec_set_found(estate, (SPI_processed != 0));
			break;

		case SPI_OK_INSERT:
		case SPI_OK_UPDATE:
		case SPI_OK_DELETE:
		case SPI_OK_MERGE:
		case SPI_OK_INSERT_RETURNING:
		case SPI_OK_UPDATE_RETURNING:
		case SPI_OK_DELETE_RETURNING:
		case SPI_OK_MERGE_RETURNING:
			Assert(stmt->mod_stmt);
			exec_set_found(estate, (SPI_processed != 0));
			break;

		case SPI_OK_SELINTO:
		case SPI_OK_UTILITY:
			Assert(!stmt->mod_stmt);
			break;

		case SPI_OK_REWRITTEN:

			/*
			 * The command was rewritten into another kind of command. It's
			 * not clear what FOUND would mean in that case (and SPI doesn't
			 * return the row count either), so just set it to false.  Note
			 * that we can't assert anything about mod_stmt here.
			 */
			exec_set_found(estate, false);
			break;

			/* Some SPI errors deserve specific error messages */
		case SPI_ERROR_COPY:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot COPY to/from client in PL/iSQL")));
			break;

		case SPI_ERROR_TRANSACTION:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported transaction command in PL/iSQL")));
			break;

		default:
			elog(ERROR, "SPI_execute_plan_with_paramlist failed executing query \"%s\": %s",
				 expr->query, SPI_result_code_string(rc));
			break;
	}

	/*
	 * Oracle's implicit-cursor strictness applies only to plain SELECT
	 * statements.  Utility commands with an INTO clause, such as EXPLAIN,
	 * keep the lax behavior even when their output has multiple rows.
	 */
	ora_select = ora_mode && (rc == SPI_OK_SELECT);

	/* All variants should save result info for GET DIAGNOSTICS */
	estate->eval_processed = SPI_processed;
	plisql_sql_rowcount = SPI_processed;

	/* Process INTO if present */
	if (stmt->bulk_targets != NIL)
	{
		SPITupleTable *tuptab = SPI_tuptable;

		exec_bulk_collect(estate, stmt->bulk_targets, true, returned);
		SPI_freetuptable(tuptab);
		MemoryContextReset(estate->stmt_mcontext);
	}
	else if (stmt->into)
	{
		SPITupleTable *tuptab = SPI_tuptable;
		PLiSQL_lobs **lobs = take_lob_columns(estate, tuptab, true, NULL, returned);
		uint64		n = returned_rows(tuptab);
		PLiSQL_variable *target;

		/* If the statement did not return a tuple table, complain */
		if (tuptab == NULL)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("INTO used with a command that cannot return data")));

		if (stmt->target_resolved)
			target = stmt->target;
		else
			target = (PLiSQL_variable *) plisql_get_datum(estate, estate->datums[stmt->target->dno]);

		/*
		 * If SELECT ... INTO specified STRICT, and the query didn't find
		 * exactly one row, throw an error.  If STRICT was not specified, then
		 * allow the query to find any number of rows.
		 */
		if (n == 0)
		{
			if (stmt->strict || ora_select)
			{
				char	   *errdetail;

				if (estate->func->print_strict_params)
					errdetail = format_expr_params(estate, expr);
				else
					errdetail = NULL;

				ereport(ERROR,
						(errcode(ERRCODE_NO_DATA_FOUND),
						 errmsg("query returned no rows"),
						 errdetail ? errdetail_internal("parameters: %s", errdetail) : 0));
			}
			keep_target(estate, target, tuptab->tupdesc, stmt->mod_stmt);
		}
		else
		{
			if (n > 1 && (stmt->strict || stmt->mod_stmt || too_many_rows_level || ora_select))
			{
				char	   *errdetail;
				int			errlevel;

				if (estate->func->print_strict_params)
					errdetail = format_expr_params(estate, expr);
				else
					errdetail = NULL;

				errlevel = (stmt->strict || stmt->mod_stmt || ora_select) ? ERROR : too_many_rows_level;
				if (errlevel >= ERROR)
					plisql_sql_rowcount = 1;

				ereport(errlevel,
						(errcode(ERRCODE_TOO_MANY_ROWS),
						 errmsg("query returned more than one row"),
						 errdetail ? errdetail_internal("parameters: %s", errdetail) : 0,
						 errhint("Make sure the query returns a single row, or use LIMIT 1.")));
			}
			/* Put the first result row into the target */
			exec_move_row(estate, target, tuptab->vals[0], tuptab->tupdesc);
			if (lobs != NULL)
				set_row_lobs(estate, target, tuptab->tupdesc, lobs[0]);
		}

		/* Clean up */
		exec_eval_cleanup(estate);
		SPI_freetuptable(SPI_tuptable);
	}
	else
	{
		/* If the statement returned a tuple table, complain */
		if (SPI_tuptable != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("query has no destination for result data"),
					 (rc == SPI_OK_SELECT) ? errhint("If you want to discard the results of a SELECT, use PERFORM instead.") : 0));
	}

	if (ddl_commits)
		commit_for_ddl(estate);

	return PLISQL_RC_OK;
}


/*
 * There is no row for the INTO of a statement.
 *
 * Oracle leaves the target as it is, which is what keep asks for; otherwise it
 * is set to NULL.  A variable of type RECORD that has no value yet needs one
 * in any case, as it would not have any fields.
 */
static void
keep_target(PLiSQL_execstate * estate, PLiSQL_variable * target,
			TupleDesc tupdesc, bool keep)
{
	if (!keep || (target->dtype == PLISQL_DTYPE_REC &&
				  ((PLiSQL_rec *) target)->rectypeid == RECORDOID &&
				  ((PLiSQL_rec *) target)->erh == NULL))
		exec_move_row(estate, target, NULL, tupdesc);
	estate->no_row_for_target = true;
}

/*
 * Execute a dynamic statement if it is a transaction command that has a static
 * counterpart.  SPI can't do that for us, as the subtransactions of savepoints
 * belong to the routine.  Returns false if it is something else.
 */
static bool
exec_dynamic_transaction(PLiSQL_execstate * estate, const char *querystr)
{
	List	   *parsetrees = raw_parser(querystr, RAW_PARSE_DEFAULT);
	TransactionStmt *command;
	PLiSQL_stmt_savepoint savepoint = {0};
	PLiSQL_stmt_commit commit = {0};
	PLiSQL_stmt_rollback rollback = {0};

	if (list_length(parsetrees) != 1)
		return false;
	command = (TransactionStmt *) linitial_node(RawStmt, parsetrees)->stmt;
	if (!IsA(command, TransactionStmt))
		return false;

	switch (command->kind)
	{
		case TRANS_STMT_SAVEPOINT:
			/* the name has to last as long as that of a static statement */
			savepoint.name = MemoryContextStrdup(estate->datum_context,
												 command->savepoint_name);
			(void) plisql_exec_savepoint(estate, &savepoint);
			return true;
		case TRANS_STMT_ROLLBACK_TO:
			savepoint.name = command->savepoint_name;
			(void) plisql_exec_rollback_to(estate, &savepoint);
			return true;
		case TRANS_STMT_COMMIT:
			commit.chain = command->chain;
			(void) exec_stmt_commit(estate, &commit);
			return true;
		case TRANS_STMT_ROLLBACK:
			rollback.chain = command->chain;
			(void) exec_stmt_rollback(estate, &rollback);
			return true;
		default:
			return false;
	}
}

/*
 * Is this the source of a block, or CALL?  Only a look at the first word.
 */
static bool
is_block_or_call(const char *source)
{
	static const char *const words[] = {"begin", "declare", "call", "do"};

	for (;;)
	{
		if (isspace((unsigned char) *source))
			source++;
		else if (source[0] == '-' && source[1] == '-')
			source += strcspn(source, "\r\n");
		else if (source[0] == '/' && source[1] == '*')
		{
			/* not nested, as in Oracle */
			source = strstr(source + 2, "*/");
			if (source == NULL)
				return false;
			source += 2;
		}
		else
			break;
	}

	/* the label of a block */
	if (source[0] == '<' && source[1] == '<')
		return true;
	for (int i = 0; i < lengthof(words); i++)
	{
		size_t		len = strlen(words[i]);

		if (pg_strncasecmp(source, words[i], len) == 0 &&
			!isalnum((unsigned char) source[len]) && source[len] != '_')
			return true;
	}
	return false;
}

/*
 * A syntax error in the statement of EXECUTE IMMEDIATE: report it as SPI does,
 * with the position in that statement.
 */
static void
dynamic_syntax_error(void *arg)
{
	const char *querystr = (const char *) arg;
	int			position = geterrposition();

	if (position > 0)
	{
		errposition(0);
		internalerrposition(position);
		internalerrquery(querystr);
	}
	else
		errcontext("SQL statement \"%s\"", querystr);
}

/*
 * Is this a DDL statement that commits, with ivorysql.ddl_commit?  Syntax errors
 * are found here, and then nothing is committed.
 */
static bool
dynamic_ddl_commits(const char *querystr)
{
	ErrorContextCallback errcallback;
	List	   *parsetrees;

	if (!DDLCommitIsOn() || is_block_or_call(querystr))
		return false;

	errcallback.callback = dynamic_syntax_error;
	errcallback.arg = unconstify(char *, querystr);
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;
	parsetrees = raw_parser(querystr, RAW_PARSE_DEFAULT);
	error_context_stack = errcallback.previous;

	foreach_node(RawStmt, parsetree, parsetrees)
	{
		if (OraStatementCommits(parsetree->stmt))
			return true;
	}
	return false;
}

/*
 * The same for a statement that is written in the routine itself.
 */
static bool
static_ddl_commits(PLiSQL_stmt_execsql * stmt)
{
	if (!DDLCommitIsOn() || stmt->mod_stmt)
		return false;

	foreach_ptr(CachedPlanSource, source,
				SPI_plan_get_plan_sources(stmt->sqlstmt->plan))
	{
		if (source->raw_parse_tree != NULL &&
			OraStatementCommits(source->raw_parse_tree->stmt))
			return true;
	}
	return false;
}

/*
 * COMMIT before and after a DDL statement.  It is allowed where COMMIT is.
 */
static void
commit_for_ddl(PLiSQL_execstate * estate)
{
	PLiSQL_stmt_commit commit = {0};

	(void) exec_stmt_commit(estate, &commit);
}

/* ----------
 * exec_stmt_dynexecute			Execute a dynamic SQL query
 *					(possibly with INTO).
 * ----------
 */
static int
exec_stmt_dynexecute(PLiSQL_execstate * estate,
					 PLiSQL_stmt_dynexecute * stmt)
{
	uint64		blocks_run;
	uint64		returned;
	Datum		query;
	bool		isnull;
	Oid			restype;
	int32		restypmod;
	char	   *querystr;
	int			exec_res;
	ParamListInfo paramLI;
	SPIExecuteOptions options;
	MemoryContext stmt_mcontext = get_stmt_mcontext(estate);
	OraParamScope scope;
	PLiSQL_subxact *dynamic = NULL;
	bool		ddl_commits;

	/*
	 * First we evaluate the string expression after the EXECUTE keyword. Its
	 * result is the querystring we have to execute.
	 */
	query = exec_eval_expr(estate, stmt->query, &isnull, &restype, &restypmod);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("query string argument of EXECUTE is null")));

	/* Get the C-String representation */
	querystr = convert_value_to_string(estate, query, restype);

	/* copy it into the stmt_mcontext before we clean up */
	querystr = MemoryContextStrdup(stmt_mcontext, querystr);

	exec_eval_cleanup(estate);

	if (stmt->returning)
	{
		MemoryContext oldcxt = MemoryContextSwitchTo(stmt_mcontext);

		querystr = plisql_strip_returning_into(querystr);
		MemoryContextSwitchTo(oldcxt);
	}

	ddl_commits = dynamic_ddl_commits(querystr);
	if (ddl_commits)
		commit_for_ddl(estate);

	/*
	 * Execute the query without preparing a saved plan.
	 */
	paramLI = exec_eval_using_params(estate, stmt->params);

	/*
	 * A PL/iSQL block run through the DO path copies its OUT and IN OUT
	 * parameters back into paramLI, in outctext; OUT ones start as NULL.
	 */
	if (stmt->haveout)
	{
		int			i;

		paramLI->haveout = true;
		paramLI->outctext = stmt_mcontext;
		for (i = 0; i < paramLI->numParams; i++)
		{
			ParamExternData *prm = &paramLI->params[i];
			char		mode = (char) list_nth_int(stmt->parammodes, i);

			if (mode == PROARGMODE_IN)
				continue;
			prm->pmode = mode;
			prm->pflags = PARAM_FLAG_OUT;
			if (mode == PROARGMODE_OUT)
			{
				prm->value = (Datum) 0;
				prm->isnull = true;
				paramLI->paramlobs[i] = NULL;
			}
		}
	}

	memset(&options, 0, sizeof(options));
	options.params = paramLI;
	options.read_only = estate->readonly_func;

	if (stmt->into || stmt->bulk_targets != NIL)
		options.lob_references = ORA_LOB_REFERENCES_PLISQL;

	/*
	 * A block or procedure can do the same as if we had called it, COMMIT for
	 * example.  But if it fails, that undoes all of it.
	 */
	if (is_block_or_call(querystr))
	{
		if (paramLI == NULL)
		{
			MemoryContext oldcxt = MemoryContextSwitchTo(stmt_mcontext);

			options.params = makeParamList(0);
			MemoryContextSwitchTo(oldcxt);
		}
		options.params->plCaller = estate;
		options.allow_nonatomic = true;
		dynamic = plisql_begin_dynamic(estate);
	}

	EnterOraParamScope(&scope, stmt_mcontext);
	returned = table_lobs_returned;
	blocks_run = plisql_blocks_run;
	returned_lobs.valid = false;
	estate->lob_params = paramLI;
	plisql_routine_state.sql_running = true;
	exec_res = SPI_execute_extended(querystr, &options);
	plisql_routine_state.sql_running = false;
	estate->lob_params = NULL;
	CurrentOraParamScope = scope.prev;

	if (dynamic != NULL)
		plisql_release_block(estate, dynamic);
	renew_econtext(estate);

	switch (exec_res)
	{
		case SPI_OK_SELECT:
		case SPI_OK_INSERT:
		case SPI_OK_UPDATE:
		case SPI_OK_DELETE:
		case SPI_OK_MERGE:
		case SPI_OK_INSERT_RETURNING:
		case SPI_OK_UPDATE_RETURNING:
		case SPI_OK_DELETE_RETURNING:
		case SPI_OK_MERGE_RETURNING:
		case SPI_OK_UTILITY:
		case SPI_OK_REWRITTEN:
			break;

		case 0:

			/*
			 * Also allow a zero return, which implies the querystring
			 * contained no commands.
			 */
			break;

		case SPI_OK_SELINTO:

			/*
			 * We want to disallow SELECT INTO for now, because its behavior
			 * is not consistent with SELECT INTO in a normal plisql context.
			 * (We need to reimplement EXECUTE to parse the string as a plisql
			 * command, not just feed it to SPI_execute.)  This is not a
			 * functional limitation because CREATE TABLE AS is allowed.
			 */
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("EXECUTE of SELECT ... INTO is not implemented"),
					 errhint("You might want to use EXECUTE ... INTO or EXECUTE CREATE TABLE ... AS instead.")));
			break;

			/* Some SPI errors deserve specific error messages */
		case SPI_ERROR_COPY:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot COPY to/from client in PL/iSQL")));
			break;

		case SPI_ERROR_TRANSACTION:
			if (!stmt->into && stmt->bulk_targets == NIL && !stmt->haveout &&
				stmt->params == NIL &&
				exec_dynamic_transaction(estate, querystr))
			{
				MemoryContextReset(stmt_mcontext);
				return PLISQL_RC_OK;
			}
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("EXECUTE of transaction commands is not implemented")));
			break;

		default:
			elog(ERROR, "SPI_execute_extended failed executing query \"%s\": %s",
				 querystr, SPI_result_code_string(exec_res));
			break;
	}

	/* Save result info for GET DIAGNOSTICS */
	estate->eval_processed = SPI_processed;
	plisql_sql_rowcount = SPI_processed;

	/* A block counts as 1, whatever it does */
	if (exec_res == SPI_OK_UTILITY && plisql_blocks_run != blocks_run)
		plisql_sql_rowcount = 1;

	/* Process INTO if present */
	if (stmt->bulk_targets != NIL)
		exec_bulk_collect(estate, stmt->bulk_targets, false, returned);
	else if (stmt->into)
	{
		SPITupleTable *tuptab = SPI_tuptable;
		PLiSQL_lobs **lobs = take_lob_columns(estate, tuptab, false, paramLI, returned);
		uint64		n = returned_rows(tuptab);
		PLiSQL_variable *target;

		/* If the statement did not return a tuple table, complain */
		if (tuptab == NULL)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("INTO used with a command that cannot return data")));

		/* The one row CALL returns belongs to the OUT bind arguments */
		if (stmt->haveout && exec_res == SPI_OK_UTILITY)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("CALL cannot use both INTO and OUT or IN OUT bind arguments")));

		/* Fetch target's datum entry */
		target = (PLiSQL_variable *) plisql_get_datum(estate,
													  estate->datums[stmt->target->dno]);

		/*
		 * If SELECT ... INTO specified STRICT, and the query didn't find
		 * exactly one row, throw an error.  If STRICT was not specified, then
		 * allow the query to find any number of rows.
		 */
		if (n == 0)
		{
			if (stmt->strict)
			{
				char	   *errdetail;

				if (estate->func->print_strict_params)
					errdetail = format_preparedparamsdata(estate, paramLI);
				else
					errdetail = NULL;

				ereport(ERROR,
						(errcode(ERRCODE_NO_DATA_FOUND),
						 errmsg("query returned no rows"),
						 errdetail ? errdetail_internal("parameters: %s", errdetail) : 0));
			}
			keep_target(estate, target, tuptab->tupdesc, stmt->returning);
		}
		else
		{
			if (n > 1 && (stmt->strict || stmt->returning))
			{
				char	   *errdetail;

				if (estate->func->print_strict_params)
					errdetail = format_preparedparamsdata(estate, paramLI);
				else
					errdetail = NULL;
				plisql_sql_rowcount = 1;

				ereport(ERROR,
						(errcode(ERRCODE_TOO_MANY_ROWS),
						 errmsg("query returned more than one row"),
						 errdetail ? errdetail_internal("parameters: %s", errdetail) : 0));
			}

			/* Put the first result row into the target */
			exec_move_row(estate, target, tuptab->vals[0], tuptab->tupdesc);
			if (lobs != NULL)
				set_row_lobs(estate, target, tuptab->tupdesc, lobs[0]);
		}
		/* clean up after exec_move_row() */
		exec_eval_cleanup(estate);
	}
	else
	{
		/*
		 * It might be a good idea to raise an error if the query returned
		 * tuples that are being ignored, but historically we have not done
		 * that.
		 */
	}

	if (stmt->haveout)
	{
		SPITupleTable *tuptab = SPI_tuptable;

		/*
		 * CALL returns the procedure's OUT arguments as one row, or no tuple
		 * table at all if it has none.  Only a block stores them in paramLI;
		 * the row still wins if a block ran earlier in the same string.
		 */
		if (exec_res == SPI_OK_UTILITY &&
			(tuptab != NULL || !paramLI->outassigned))
		{
			int			nvalues = 0;

			if (tuptab != NULL && SPI_processed == 1)
				nvalues = tuptab->tupdesc->natts;
			if (nvalues != stmt->out->nfields)
				ereport(ERROR,
						(errcode(ERRCODE_DATATYPE_MISMATCH),
						 errmsg("statement returned %d values for %d OUT and IN OUT bind arguments",
								nvalues, stmt->out->nfields)));
			exec_move_row(estate, (PLiSQL_variable *) stmt->out,
						  tuptab->vals[0], tuptab->tupdesc);
			if (returned_lobs.valid && returned_lobs.params == paramLI)
			{
				for (int i = 0; i < Min(nvalues, returned_lobs.nargs); i++)
					set_lobs(estate, estate->datums[stmt->out->varnos[i]],
							 returned_lobs.args[i]);
			}
		}
		else
		{
			int			i;
			int			j = 0;

			for (i = 0; i < paramLI->numParams; i++)
			{
				ParamExternData *prm = &paramLI->params[i];

				if (list_nth_int(stmt->parammodes, i) == PROARGMODE_IN)
					continue;
				exec_assign_value(estate, estate->datums[stmt->out->varnos[j]],
								  prm->value, prm->isnull, prm->ptype, -1);
				set_lobs(estate, estate->datums[stmt->out->varnos[j++]],
						 paramLI->paramlobs[i]);
			}
		}
		exec_eval_cleanup(estate);
	}

	/* Release any result from SPI_execute, as well as transient data */
	SPI_freetuptable(SPI_tuptable);
	MemoryContextReset(stmt_mcontext);

	if (ddl_commits)
		commit_for_ddl(estate);

	return PLISQL_RC_OK;
}


/* ----------
 * exec_stmt_dynfors			Execute a dynamic query, assign each
 *					tuple to a record or row and
 *					execute a group of statements
 *					for it.
 * ----------
 */
static int
exec_stmt_dynfors(PLiSQL_execstate * estate, PLiSQL_stmt_dynfors * stmt)
{
	Portal		portal;
	int			rc;

	portal = exec_dynquery_with_params(estate, stmt->query, stmt->params,
									   NULL, CURSOR_OPT_NO_SCROLL);

	/*
	 * Execute the loop
	 */
	rc = exec_for_query(estate, (PLiSQL_stmt_forq *) stmt, portal, true);

	/*
	 * Close the implicit cursor
	 */
	SPI_cursor_close(portal);

	return rc;
}


/* ----------
 * exec_stmt_open			Execute an OPEN cursor statement
 * ----------
 */
static int
exec_stmt_open(PLiSQL_execstate * estate, PLiSQL_stmt_open * stmt)
{
	PLiSQL_var *curvar;
	MemoryContext stmt_mcontext = NULL;
	char	   *curname = NULL;
	Portal		open_portal;
	PLiSQL_expr *query;
	Oid			query_pkgoid = InvalidOid;
	Portal		portal;
	int			cursor_options;

	/* ----------
	 * Get the cursor variable and if it has an assigned name, check
	 * that it's not in use currently.
	 * ----------
	 */
	curvar = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->curvar]);
	if (!curvar->isnull)
	{
		MemoryContext oldcontext;

		/* We only need stmt_mcontext to hold the cursor name string */
		stmt_mcontext = get_stmt_mcontext(estate);
		oldcontext = MemoryContextSwitchTo(stmt_mcontext);
		curname = TextDatumGetCString(curvar->value);
		MemoryContextSwitchTo(oldcontext);

		/*
		 * As in Oracle, a cursor variable can be opened again for another
		 * query.  The variables that are copies of it see the new one as well.
		 */
		open_portal = SPI_cursor_find(curname);
		if (open_portal != NULL && curvar->cursor_explicit_expr == NULL &&
			open_portal->plCursor && !open_portal->portalPinned)
			SPI_cursor_close(open_portal);
		else if (open_portal != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_CURSOR),
					 errmsg("cursor \"%s\" already in use", curname)));
	}

	/* ----------
	 * Process the OPEN according to it's type.
	 * ----------
	 */
	if (stmt->query != NULL)
	{
		/* ----------
		 * This is an OPEN refcursor FOR SELECT ...
		 *
		 * We just make sure the query is planned. The real work is
		 * done downstairs.
		 * ----------
		 */
		query = stmt->query;
		cursor_options = stmt->cursor_options;
	}
	else if (stmt->dynquery != NULL)
	{
		/* ----------
		 * This is an OPEN refcursor FOR EXECUTE ...
		 * ----------
		 */
		portal = exec_dynquery_with_params(estate,
										   stmt->dynquery,
										   stmt->params,
										   curname,
										   stmt->cursor_options);
		plisql_remember_cursor(portal);

		/*
		 * If cursor variable was NULL, store the generated portal name in it.
		 * Note: exec_dynquery_with_params already reset the stmt_mcontext, so
		 * curname is a dangling pointer here; but testing it for nullness is
		 * OK.
		 */
		if (curname == NULL)
		{
			exec_check_assignable(estate, stmt->curvar);
			assign_text_var(estate, curvar, portal->name);
		}

		return PLISQL_RC_OK;
	}
	else
	{
		exec_set_cursor_args(estate, curvar, stmt->argquery, stmt->argdefaults,
							 stmt->lineno);

		query = curvar->cursor_explicit_expr;
		query_pkgoid = curvar->pkgoid;
		cursor_options = curvar->cursor_options;
	}

	portal = exec_open_cursor_query(estate, query, query_pkgoid, curname,
									cursor_options);
	plisql_remember_cursor(portal);
	check_cursor_rowtype(curvar, portal);
	plisql_check_cursor_rowdesc(curvar, PortalVisibleTupleDesc(portal));

	/*
	 * If cursor variable was NULL, store the generated portal name in it,
	 * after verifying it's okay to assign to.
	 */
	if (curname == NULL)
	{
		exec_check_assignable(estate, stmt->curvar);
		assign_text_var(estate, curvar, portal->name);
	}

	/*
	 * package global cursor var should be holdable
	 */
	if (is_package_global_var(curvar))
	{
		portal->cursorOptions = portal->cursorOptions | CURSOR_OPT_HOLD;
		portal->sessionCursor = true;
	}

	/* If we had any transient data, clean it up */
	exec_eval_cleanup(estate);
	if (stmt_mcontext)
		MemoryContextReset(stmt_mcontext);

	return PLISQL_RC_OK;
}


/*
 * If the type of a cursor variable has a RETURN clause, check whether the rows
 * of the query fit.  There must be as many columns, and their values must be
 * assignable to the fields of the declared record type.
 */
static void
check_cursor_rowtype(PLiSQL_var *curvar, Portal portal)
{
	PLiSQL_type *rowtype = curvar->datatype->cursor_rowtype;
	TupleDesc	want;
	TupleDesc	have = PortalVisibleTupleDesc(portal);
	int			w = 0;
	int			h = 0;
	int			ncolumns = 0;

	if (rowtype == NULL)
		return;

	/* the table can have been changed or replaced since the compilation */
	if (rowtype->typoid != RECORDOID)
	{
		PLiSQL_rec	rec = {.datatype = rowtype, .rectypeid = rowtype->typoid};

		revalidate_rectypeid(&rec);
	}
	want = lookup_rowtype_tupdesc_domain(rowtype->typoid, rowtype->atttypmod, false);

	for (;;)
	{
		Oid			wanttype;
		Oid			havetype;

		while (w < want->natts && TupleDescAttr(want, w)->attisdropped)
			w++;
		while (h < have->natts && TupleDescAttr(have, h)->attisdropped)
			h++;
		if (w >= want->natts || h >= have->natts)
			break;
		ncolumns++;

		wanttype = TupleDescAttr(want, w++)->atttypid;
		havetype = TupleDescAttr(have, h++)->atttypid;
		if (havetype != wanttype &&
			!can_coerce_type(1, &havetype, &wanttype, COERCION_ASSIGNMENT))
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("query does not match the return type of cursor variable \"%s\"",
							curvar->refname),
					 errdetail("Column %d has type %s, but type %s is expected.",
							   ncolumns, format_type_be(havetype),
							   format_type_be(wanttype))));
	}

	if (w < want->natts || h < have->natts)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("query does not match the return type of cursor variable \"%s\"",
						curvar->refname),
				 h < have->natts ?
				 errdetail("The query returns too many columns.") :
				 errdetail("The query returns too few columns.")));

	ReleaseTupleDesc(want);
}

/*
 * Get an estate for running an expression of another routine or package: one
 * that encloses this routine, or a package whose cursors or types are used.
 * That determines what the names of variables in the expression mean.
 *
 * leave_expr_scope() must be called in any case, also after an error.
 */
static PLiSQL_execstate *
enter_expr_scope(PLiSQL_execstate * estate, PLiSQL_function * func,
				 PLiSQL_expr_scope * scope)
{
	PLiSQL_execstate *owner = estate->outer_estate;

	scope->func = NULL;
	if (func == estate->func)
		return estate;

	while (owner != NULL && owner->func != func)
		owner = owner->outer_estate;

	scope->estate = *estate;
	scope->estate.func = func;
	if (owner != NULL)
	{
		/* an enclosing routine */
		scope->estate.outer_estate = owner->outer_estate;
		scope->estate.datums = owner->datums;
		scope->estate.ndatums = owner->ndatums;
		scope->estate.datum_context = owner->datum_context;
		scope->estate.trigdata = owner->trigdata;
		scope->estate.evtrigdata = owner->evtrigdata;
	}
	else
	{
		/* a package */
		if (!plisql_is_package_body(func))
			elog(ERROR, "could not find the scope of an expression");
		scope->estate.outer_estate = NULL;
		scope->estate.datums = func->datums;
		scope->estate.ndatums = func->ndatums;
	}
	scope->params = *estate->paramLI;
	scope->params.paramFetchArg = &scope->estate;
	scope->params.numParams = scope->estate.ndatums * 2;
	scope->estate.paramLI = &scope->params;

	scope->func = func;
	scope->save_estate = func->cur_estate;
	func->cur_estate = &scope->estate;

	return &scope->estate;
}

static void
leave_expr_scope(PLiSQL_expr_scope * scope)
{
	if (scope->func != NULL)
		scope->func->cur_estate = scope->save_estate;
}

/*
 * Evaluate the default value of a record's field or a cursor's parameter, with
 * the names and rights of the routine or package that declares it.
 *
 * The result is allocated in mcontext, and so is *lobs, which LOBs of tables it
 * has.  This resets the eval_mcontext, so the caller must not have anything
 * there.
 */
static Datum
eval_default_value(PLiSQL_execstate * estate, PLiSQL_expr * expr,
				   MemoryContext mcontext, bool *isnull, Oid *typeid,
				   int32 *typmod, const PLiSQL_lobs **lobs)
{
	PLiSQL_package_frame frame;
	PLiSQL_expr_scope scope;
	PLiSQL_function *func = expr->func;
	Datum		result = (Datum) 0;

	memset(&frame, 0, sizeof(frame));
	estate = enter_expr_scope(estate, func, &scope);

	PG_TRY();
	{
		Datum		value;

		if (plisql_is_package_body(func))
		{
			CheckPackageExecute(func->item->pkey);
			plisql_prepare_package(func->item, false);
			plisql_enter_package(&frame, func->item->pkey);
		}

		value = exec_eval_expr(estate, expr, isnull, typeid, typmod);
		*lobs = plisql_copy_lobs(mcontext, value_lobs(estate, expr, value,
													  *typeid, *isnull));
		if (!*isnull)
		{
			MemoryContext oldcxt = MemoryContextSwitchTo(mcontext);
			int16		typlen;
			bool		typbyval;

			get_typlenbyval(*typeid, &typlen, &typbyval);
			result = datumCopy(value, typbyval, typlen);
			MemoryContextSwitchTo(oldcxt);
		}
		exec_eval_cleanup(estate);
	}
	PG_FINALLY();
	{
		plisql_leave_package(&frame);
		leave_expr_scope(&scope);
	}
	PG_END_TRY();

	return result;
}

/*
 * Set the parameters of a cursor that is about to be opened.
 */
static void
exec_set_cursor_args(PLiSQL_execstate * estate, PLiSQL_var * curvar,
					 PLiSQL_expr * argquery, List *argdefaults, int lineno)
{
	PLiSQL_row *row;
	MemoryContext mcontext;
	ListCell   *lc;

	/*
	 * Note: parser should already have checked that statement supplies args
	 * iff cursor needs them, but we check again to be safe.
	 */
	if (curvar->cursor_explicit_argrow < 0)
	{
		if (argquery != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("arguments given for cursor without arguments")));
		return;
	}
	if (argquery == NULL && argdefaults == NIL)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("arguments required for cursor")));

	if (OidIsValid(curvar->pkgoid))
		row = (PLiSQL_row *) get_package_datum_bydno(estate, curvar->pkgoid,
													 curvar->cursor_explicit_argrow);
	else
		row = (PLiSQL_row *) estate->datums[curvar->cursor_explicit_argrow];

	if (argquery != NULL)
	{
		/* ----------
		 * OPEN CURSOR with args.  We fake a SELECT ... INTO ...
		 * statement to evaluate the args and put 'em into the
		 * internal row.
		 * ----------
		 */
		PLiSQL_stmt_execsql set_args;
		PLiSQL_row	given = *row;

		if (argdefaults != NIL)
		{
			/* only those that the query has values for */
			given.nfields = 0;
			given.varnos = palloc_array(int, row->nfields);
			for (int i = 0; i < row->nfields; i++)
			{
				if (!list_member_int(argdefaults, i))
					given.varnos[given.nfields++] = row->varnos[i];
			}
		}

		memset(&set_args, 0, sizeof(set_args));
		set_args.cmd_type = PLISQL_STMT_EXECSQL;
		set_args.lineno = lineno;
		set_args.sqlstmt = argquery;
		set_args.into = true;
		/* XXX historically this has not been STRICT */
		set_args.target = (PLiSQL_variable *) (argdefaults != NIL ? &given : row);
		set_args.target_resolved = (argdefaults != NIL || OidIsValid(row->pkgoid));

		if (exec_stmt_execsql(estate, &set_args) != PLISQL_RC_OK)
			elog(ERROR, "open cursor failed during argument processing");
		if (argdefaults != NIL)
			pfree(given.varnos);
	}

	if (argdefaults == NIL)
		return;

	mcontext = AllocSetContextCreate(get_stmt_mcontext(estate),
									 "PL/iSQL cursor parameters",
									 ALLOCSET_SMALL_SIZES);
	foreach(lc, argdefaults)
	{
		int			argno = lfirst_int(lc);
		PLiSQL_datum *param;
		const PLiSQL_lobs *lobs;
		Datum		value;
		bool		isnull;
		Oid			typeid;
		int32		typmod;

		value = eval_default_value(estate, row->defaults[argno], mcontext,
								   &isnull, &typeid, &typmod, &lobs);
		if (OidIsValid(row->pkgoid))
			param = get_package_datum_bydno(estate, row->pkgoid,
											row->varnos[argno]);
		else
			param = estate->datums[row->varnos[argno]];
		exec_assign_value(estate, param, value, isnull, typeid, typmod);
		set_lobs(estate, param, lobs);
		exec_eval_cleanup(estate);
	}
	MemoryContextDelete(mcontext);
}

/*
 * If a call leaves out an argument, assign the default value to the parameter.
 * Returns false if the argument has been given.
 */
static bool
assign_default_argument(PLiSQL_execstate * estate, FunctionCallInfo fcinfo,
						int argno)
{
	FuncExpr   *call = (FuncExpr *) fcinfo->flinfo->fn_expr;
	PLiSQL_function *parent;
	PLiSQL_subproc_function *subprocfunc;
	PLiSQL_function_argitem *argitem;
	MemoryContext mcontext;
	const PLiSQL_lobs *lobs;
	Datum		value;
	bool		isnull;
	Oid			typeid;
	int32		typmod;

	if (call == NULL || !IsA(call, FuncExpr) ||
		FUNC_EXPR_FROM_PG_PROC(call->function_from) ||
		argno >= list_length(call->args) ||
		!is_default_argument(list_nth(call->args, argno)))
		return false;

	parent = (PLiSQL_function *) call->parent_func;
	subprocfunc = parent->subprocfuncs[call->funcid];
	argitem = list_nth(subprocfunc->arg, argno);
	if (argitem->defexpr == NULL)
		elog(ERROR, "parameter \"%s\" has no default value", argitem->argname);

	mcontext = AllocSetContextCreate(get_stmt_mcontext(estate),
									 "PL/iSQL default argument",
									 ALLOCSET_SMALL_SIZES);
	value = eval_default_value(estate, argitem->defexpr, mcontext,
							   &isnull, &typeid, &typmod, &lobs);
	exec_assign_value(estate, estate->datums[estate->func->fn_argvarnos[argno]],
					  value, isnull, typeid, typmod);
	set_lobs(estate, estate->datums[estate->func->fn_argvarnos[argno]], lobs);
	exec_eval_cleanup(estate);
	MemoryContextDelete(mcontext);

	return true;
}

/*
 * Build a record with the default values that its declaration gives to the
 * fields.  As eval_default_value(), this resets the eval_mcontext.
 */
static Datum
make_default_record(PLiSQL_execstate * estate, PLiSQL_row * rectype,
					MemoryContext mcontext, const PLiSQL_lobs **lobs)
{
	Datum	   *values;
	bool	   *nulls;
	MemoryContext oldcxt;
	Datum		result;

	/* there can be records in records */
	check_stack_depth();

	*lobs = NULL;
	values = MemoryContextAllocZero(mcontext, rectype->nfields * sizeof(Datum));
	nulls = MemoryContextAlloc(mcontext, rectype->nfields * sizeof(bool));
	for (int i = 0; i < rectype->nfields; i++)
	{
		PLiSQL_type *type = rectype->fieldtypes[i];
		const PLiSQL_lobs *field_lobs = NULL;

		nulls[i] = true;
		if (rectype->defaults[i] != NULL)
		{
			Oid			typeid;
			int32		typmod;
			Datum		value;

			value = eval_default_value(estate, rectype->defaults[i], mcontext,
									   &nulls[i], &typeid, &typmod, &field_lobs);
			if (type->typoid == RECORDOID && !nulls[i] &&
				type_is_rowtype(typeid))
				value = coerce_to_coll_record_elem(estate, value,
												   type->atttypmod);
			else
				value = exec_cast_value(estate, value, &nulls[i], typeid,
										typmod, type->typoid, type->atttypmod);
			if (!nulls[i])
			{
				oldcxt = MemoryContextSwitchTo(mcontext);
				values[i] = datumCopy(value, type->typbyval, type->typlen);
				MemoryContextSwitchTo(oldcxt);
			}
			exec_eval_cleanup(estate);
		}
		else if (plisql_type_has_defaults(type))
		{
			values[i] = make_default_record(estate, type->rectype, mcontext,
											&field_lobs);
			nulls[i] = false;
		}
		if (field_lobs != NULL && plisql_can_have_lob(type->typoid))
		{
			if (field_lobs->refs[0].field != 0)
				field_lobs = plisql_unknown_lobs();
			*lobs = plisql_replace_lobs_of_field(mcontext, *lobs, i + 1, field_lobs);
		}
	}
	plisql_check_record_fields(rectype, values, nulls);

	oldcxt = MemoryContextSwitchTo(mcontext);
	result = HeapTupleGetDatum(heap_form_tuple(rectype->rowtupdesc, values,
											   nulls));
	MemoryContextSwitchTo(oldcxt);

	return result;
}

/*
 * Give a record variable the default values of its type.  Returns false, and
 * does nothing, if there are none.
 */
static bool
init_record_var(PLiSQL_execstate * estate, PLiSQL_rec * rec)
{
	MemoryContext mcontext;
	const PLiSQL_lobs *lobs;
	Datum		value;

	if (rec->datatype == NULL || !plisql_type_has_defaults(rec->datatype))
		return false;

	mcontext = AllocSetContextCreate(get_stmt_mcontext(estate),
									 "PL/iSQL default record",
									 ALLOCSET_SMALL_SIZES);
	value = make_default_record(estate, rec->datatype->rectype, mcontext, &lobs);
	exec_move_row_from_datum(estate, (PLiSQL_variable *) rec, value);
	set_lobs(estate, (PLiSQL_datum *) rec, lobs);
	exec_eval_cleanup(estate);
	MemoryContextDelete(mcontext);

	return true;
}

/*
 * Plan and bind a cursor query in the scope where it was declared.
 *
 * pkgoid is the package that declares the cursor, if any.  Everybody who may
 * use the package can open such a cursor, and it reads the tables with the
 * rights that the package has.
 */
static Portal
exec_open_cursor_query(PLiSQL_execstate *estate, PLiSQL_expr *query,
					   Oid pkgoid, const char *name, int options)
{
	PLiSQL_package_frame frame;
	PLiSQL_expr_scope scope;
	Portal		portal;

	estate = enter_expr_scope(estate, query->func, &scope);
	memset(&frame, 0, sizeof(frame));

	PG_TRY();
	{
		ParamListInfo paramLI;

		if (OidIsValid(pkgoid))
		{
			CheckPackageExecute(pkgoid);
			plisql_enter_package(&frame, pkgoid);
		}

		if (query->plan == NULL)
			prepare_plan(estate, query, options, true);
		paramLI = setup_param_list(estate, query);
		/* SPI copies the argument values into the new portal. */
		portal = SPI_cursor_open_with_paramlist(name, query->plan, paramLI,
											   estate->readonly_func);
		if (portal != NULL)
			remember_cursor_lobs(estate, portal, query, NULL);
	}
	PG_FINALLY();
	{
		plisql_leave_package(&frame);
		leave_expr_scope(&scope);
	}
	PG_END_TRY();

	if (portal == NULL)
		elog(ERROR, "could not open cursor: %s",
			 SPI_result_code_string(SPI_result));
	return portal;
}


/* ----------
 * exec_stmt_fetch			Fetch from a cursor into a target, or just
 *							move the current position of the cursor
 * ----------
 */
static int
exec_stmt_fetch(PLiSQL_execstate * estate, PLiSQL_stmt_fetch * stmt)
{
	PLiSQL_var *curvar;
	long		how_many = stmt->how_many;
	SPITupleTable *tuptab;
	PLiSQL_lobs **lobs;
	Portal		portal;
	char	   *curname;
	uint64		n;
	MemoryContext oldcontext;

	/* ----------
	 * Get the portal of the cursor by name
	 * ----------
	 */
	curvar = (PLiSQL_var *) plisql_get_datum(estate, estate->datums[stmt->curvar]);

	if (curvar->isnull)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_CURSOR_STATE),
				 curvar->cursor_explicit_expr ?
				 errmsg("cursor \"%s\" is not open", curvar->refname) :
				 errmsg("cursor variable \"%s\" is null", curvar->refname)));

	/* Use eval_mcontext for short-lived string */
	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	curname = TextDatumGetCString(curvar->value);
	MemoryContextSwitchTo(oldcontext);

	portal = SPI_cursor_find(curname);
	if (portal == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_CURSOR),
				 errmsg("cursor \"%s\" does not exist", curname)));

	/* It can have been opened with a variable of another type. */
	if (!stmt->is_move)
		check_cursor_rowtype(curvar, portal);

	/* Calculate position for FETCH_RELATIVE or FETCH_ABSOLUTE */
	if (stmt->expr)
	{
		bool		isnull;

		/* XXX should be doing this in LONG not INT width */
		how_many = exec_eval_integer(estate, stmt->expr, &isnull);

		if (isnull)
			ereport(ERROR,
					(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
					 stmt->bulk_targets != NIL ?
					 errmsg("LIMIT of FETCH must not be null") :
					 errmsg("relative or absolute cursor position is null")));

		exec_eval_cleanup(estate);
	}

	if (stmt->bulk_targets != NIL)
	{
		MemoryContext stmt_mcontext = get_stmt_mcontext(estate);
		PLiSQL_bulk *bulk;

		if (stmt->expr == NULL)
			how_many = FETCH_ALL;
		else if (how_many < 1)
			ereport(ERROR,
					(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
					 errmsg("LIMIT of FETCH must be greater than zero")));

		lobs = fetch_rows(estate, portal, FETCH_FORWARD, how_many);
		tuptab = SPI_tuptable;
		n = SPI_processed;

		bulk = bulk_start(estate, stmt->bulk_targets, stmt_mcontext);
		bulk_add_rows(estate, bulk, tuptab, n, lobs);
		bulk_finish(estate, bulk);
		SPI_freetuptable(tuptab);
		MemoryContextReset(stmt_mcontext);

		/* %NOTFOUND tells whether fewer rows than asked for were there */
		portal->lastFetchFound = (how_many != FETCH_ALL && n == how_many);
	}
	else if (!stmt->is_move)
	{
		PLiSQL_variable *target;

		/* ----------
		 * Fetch 1 tuple from the cursor
		 * ----------
		 */
		lobs = fetch_rows(estate, portal, stmt->direction, how_many);
		tuptab = SPI_tuptable;
		n = SPI_processed;

		/* ----------
		 * Set the target appropriately.
		 * ----------
		 */
		target = (PLiSQL_variable *) plisql_get_datum(estate,
													  estate->datums[stmt->target->dno]);

		if (n == 0)
			keep_target(estate, target, tuptab->tupdesc, true);
		else
		{
			exec_move_row(estate, target, tuptab->vals[0], tuptab->tupdesc);
			if (lobs != NULL)
				set_row_lobs(estate, target, tuptab->tupdesc, lobs[0]);
		}

		exec_eval_cleanup(estate);
		SPI_freetuptable(tuptab);
	}
	else
	{
		/* Move the cursor */
		plisql_routine_state.in_query = true;
		SPI_scroll_cursor_move(portal, stmt->direction, how_many);
		plisql_routine_state.in_query = false;
		n = SPI_processed;
	}

	/* Set the ROW_COUNT and the global FOUND variable appropriately. */
	estate->eval_processed = n;
	exec_set_found(estate, n != 0);

	return PLISQL_RC_OK;
}

/* ----------
 * exec_stmt_close			Close a cursor
 * ----------
 */
static int
exec_stmt_close(PLiSQL_execstate * estate, PLiSQL_stmt_close * stmt)
{
	PLiSQL_var *curvar;
	Portal		portal;
	char	   *curname;
	MemoryContext oldcontext;

	/* ----------
	 * Get the portal of the cursor by name
	 * ----------
	 */
	curvar = (PLiSQL_var *) plisql_get_datum(estate,
											 estate->datums[stmt->curvar]);

	if (curvar->isnull)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_CURSOR_STATE),
				 curvar->cursor_explicit_expr ?
				 errmsg("cursor \"%s\" is not open", curvar->refname) :
				 errmsg("cursor variable \"%s\" is null", curvar->refname)));

	/* Use eval_mcontext for short-lived string */
	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	curname = TextDatumGetCString(curvar->value);
	MemoryContextSwitchTo(oldcontext);

	portal = SPI_cursor_find(curname);
	if (portal == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_CURSOR),
				 errmsg("cursor \"%s\" does not exist", curname)));

	/* ----------
	 * And close it.
	 * ----------
	 */
	SPI_cursor_close(portal);

	return PLISQL_RC_OK;
}

/*
 * exec_stmt_commit
 *
 * Commit the transaction.
 */
static int
exec_stmt_commit(PLiSQL_execstate * estate, PLiSQL_stmt_commit * stmt)
{
	plisql_release_savepoints(estate);
	plisql_sql_rowcount = 0;
	exec_transaction(true, stmt->chain);

	renew_econtext(estate);

	return PLISQL_RC_OK;
}

/*
 * exec_stmt_rollback
 *
 * Abort the transaction.
 */
static int
exec_stmt_rollback(PLiSQL_execstate * estate, PLiSQL_stmt_rollback * stmt)
{
	plisql_release_savepoints(estate);
	plisql_sql_rowcount = 0;
	exec_transaction(false, stmt->chain);

	renew_econtext(estate);

	return PLISQL_RC_OK;
}

/*
 * A cursor with this name, if there is one, must survive the end of the
 * transaction.
 */
void
plisql_keep_cursor(Datum value)
{
	char	   *name = TextDatumGetCString(value);
	Portal		portal = SPI_cursor_find(name);

	if (PortalIsValid(portal))
		portal->keepAtXactEnd = true;
	pfree(name);
}

static void
keep_returned_cursor(PLiSQL_execstate * estate, int dno)
{
	PLiSQL_var *var = (PLiSQL_var *) estate->datums[dno];
	char	   *name;
	Portal		portal;

	/* the row of several OUT parameters */
	if (var->dtype == PLISQL_DTYPE_ROW)
	{
		PLiSQL_row *row = (PLiSQL_row *) var;

		for (int i = 0; i < row->nfields; i++)
			keep_returned_cursor(estate, row->varnos[i]);
		return;
	}

	if (var->dtype != PLISQL_DTYPE_VAR || var->isnull ||
		var->datatype->typoid != REFCURSOROID ||
		(var->info != PROARGMODE_OUT && var->info != PROARGMODE_INOUT))
		return;
	name = TextDatumGetCString(var->value);
	portal = SPI_cursor_find(name);
	if (PortalIsValid(portal) && portal->plCursor)
	{
		portal->cursorOptions |= CURSOR_OPT_HOLD;
		portal->sessionCursor = true;
	}
	pfree(name);
}

/*
 * In Oracle, the cursors that a routine returns to the client stay open when a
 * transaction ends.  Without a transaction block, they would be closed before the
 * client can send FETCH.  It can begin one before the call, but that doesn't help
 * if the routine ends the transaction, because the client doesn't know which of
 * them the cursors belong to.  So keep them open then, until the client closes
 * them.
 */
static void
keep_returned_cursors(PLiSQL_execstate * estate, PLiSQL_function * func)
{
	if (likely(estate->start_lxid == MyLocalTransactionId) ||
		func->fn_is_autonomous || plisql_direct_caller(estate) != NULL ||
		!plisql_called_by_client(estate))
		return;

	if (func->fn_prokind == PROKIND_ANONYMOUS_BLOCK)
	{
		for (int i = 0; i < func->fn_nargs; i++)
			keep_returned_cursor(estate, func->fn_argvarnos[i]);
	}
	else if (func->out_param_varno >= 0)
		keep_returned_cursor(estate, func->out_param_varno);
}

/*
 * In Oracle, cursors stay open when a transaction ends.  Mark those that the
 * running routines have in their variables, the others can't be used any more.
 * Cursors of packages belong to the session, see exec_stmt_open().
 */
static void
keep_open_cursors(void)
{
	for (PLiSQL_execstate *estate = plisql_routine_state.estate;
		 estate != NULL; estate = estate->caller)
	{
		for (int i = 0; i < estate->ndatums; i++)
		{
			PLiSQL_datum *datum = estate->datums[i];

			if (datum->dtype == PLISQL_DTYPE_PACKAGE_DATUM)
				datum = ((PLiSQL_pkg_datum *) datum)->pkgvar;

			if (datum->dtype == PLISQL_DTYPE_VAR)
			{
				PLiSQL_var *var = (PLiSQL_var *) datum;

				if (!var->isnull && var->datatype->typoid == REFCURSOROID)
					plisql_keep_cursor(var->value);
			}
			else if (datum->dtype == PLISQL_DTYPE_REC)
			{
				ExpandedRecordHeader *erh = ((PLiSQL_rec *) datum)->erh;
				TupleDesc	tupdesc;

				if (erh == NULL || ExpandedRecordIsEmpty(erh))
					continue;
				tupdesc = expanded_record_get_tupdesc(erh);
				for (int j = 0; j < tupdesc->natts; j++)
				{
					Datum		value;
					bool		isnull;

					if (TupleDescAttr(tupdesc, j)->atttypid != REFCURSOROID)
						continue;
					value = expanded_record_get_field(erh, j + 1, &isnull);
					if (!isnull)
						plisql_keep_cursor(value);
				}
			}
		}
	}
}

/*
 * What a function leaves behind that has ended the transaction, while an
 * expression in which it was called is being evaluated.  See keep_evaluations().
 */
typedef struct PLiSQL_kept_evaluation
{
	struct PLiSQL_kept_evaluation *next;
	EState	   *simple_eval_estate;
	ResourceOwner simple_eval_resowner;
	MemoryContext context;
	MemoryContextCallback callback;
} PLiSQL_kept_evaluation;

static void
release_kept_plans(void *arg)
{
	PLiSQL_kept_evaluation *kept = (PLiSQL_kept_evaluation *) arg;

	ReleaseAllPlanCacheRefsInOwner(kept->simple_eval_resowner);
	ResourceOwnerDelete(kept->simple_eval_resowner);
}

static void
free_kept_evaluations(PLiSQL_execstate * estate)
{
	while (estate->kept_evaluations != NULL)
	{
		PLiSQL_kept_evaluation *kept = estate->kept_evaluations;

		estate->kept_evaluations = kept->next;
		FreeExecutorState(kept->simple_eval_estate);
		MemoryContextDelete(kept->context);
	}
}

/*
 * The transaction is about to end, and there can be expressions that go on
 * after that, because a function that they call does it.  The execution trees,
 * plans and values of these belong to the transaction.  Give them to the
 * outermost routine that needs them, which frees them after the evaluation, or
 * if an error prevents that, with its memory.
 *
 * Nothing is done if the transaction can't end here.
 */
static void
keep_evaluations(void)
{
	PLiSQL_execstate *outermost = NULL;
	bool		evaluating = false;
	PLiSQL_kept_evaluation *kept;
	MemoryContext context;

	if (!SPI_inside_nonatomic_context())
		return;

	DropExpressionSnapshots();

	for (PLiSQL_execstate *estate = plisql_routine_state.estate;
		 estate != NULL; estate = estate->caller)
	{
		if (estate->running_expr == NULL)
			continue;
		evaluating = true;
		if (shared_simple_eval_estate != NULL &&
			estate->simple_eval_estate == shared_simple_eval_estate)
			outermost = estate;
	}

	/* The end of subtransactions must not clean them up */
	if (evaluating)
		simple_econtext_stack = NULL;

	if (outermost == NULL)
		return;

	context = AllocSetContextCreate(outermost->datum_context,
									"PL/iSQL kept evaluation",
									ALLOCSET_SMALL_SIZES);
	kept = MemoryContextAlloc(context, sizeof(PLiSQL_kept_evaluation));
	kept->context = context;
	kept->simple_eval_estate = shared_simple_eval_estate;
	kept->simple_eval_resowner = shared_simple_eval_resowner;
	kept->next = outermost->kept_evaluations;

	MemoryContextSetParent(kept->simple_eval_estate->es_query_cxt, context);
	ResourceOwnerNewParent(kept->simple_eval_resowner, NULL);
	kept->callback.func = release_kept_plans;
	kept->callback.arg = kept;
	MemoryContextRegisterResetCallback(context, &kept->callback);
	outermost->kept_evaluations = kept;

	shared_simple_eval_estate = NULL;
	shared_simple_eval_resowner = NULL;
}

/*
 * The rows that a loop has fetched, from the next one on.  The tuple table
 * belongs to the routine, but values in TOAST tables could be gone after the
 * end of the transaction.
 */
typedef struct PLiSQL_loop_rows
{
	struct PLiSQL_loop_rows *outer;
	SPITupleTable *tuptab;
	uint64		next;
	uint64		nrows;
} PLiSQL_loop_rows;

static void
detoast_fetched_rows(void)
{
	for (PLiSQL_execstate *estate = plisql_routine_state.estate;
		 estate != NULL; estate = estate->caller)
	{
		for (PLiSQL_loop_rows *rows = estate->loop_rows; rows != NULL;
			 rows = rows->outer)
		{
			for (uint64 i = rows->next; i < rows->nrows; i++)
			{
				HeapTuple	tuple = rows->tuptab->vals[i];
				MemoryContext oldcontext;

				if (!HeapTupleHasExternal(tuple))
					continue;
				EnsurePortalSnapshotExists();
				oldcontext = MemoryContextSwitchTo(rows->tuptab->tuptabcxt);
				rows->tuptab->vals[i] =
					toast_flatten_tuple(tuple, rows->tuptab->tupdesc);
				MemoryContextSwitchTo(oldcontext);
			}
		}
	}
}

/*
 * If the transaction can't end here, SPI raises an error.  For the two cases
 * that Oracle has as well, use its error numbers.
 */
static void
check_transaction_end(const char *command)
{
	PLiSQL_execstate *estate = plisql_routine_state.estate;

	if (compatible_db != ORA_PARSER || SPI_inside_nonatomic_context())
		return;

	for (;;)
	{
		PLiSQL_execstate *caller;

		if (estate->trigdata != NULL || estate->evtrigdata != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TRANSACTION_TERMINATION),
			/* translator: %s is an SQL statement name */
					 errmsg("ORA-04092: %s is not allowed in a trigger", command)));
		caller = plisql_direct_caller(estate);
		if (caller == NULL)
			break;
		estate = caller;
	}
	if (estate->fcinfo != NULL && estate->fcinfo->context == NULL &&
		!plisql_is_package_body(estate->func))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TRANSACTION_TERMINATION),
		/* translator: %s is an SQL statement name */
				 errmsg("ORA-14552: %s is not allowed in a function that is called by an SQL statement",
						command)));
}

/*
 * End the current transaction while preserving an Oracle security-definer
 * procedure's effective user.  A transaction must start with an empty
 * security context, so temporarily restore the outer user and then reinstate
 * the procedure owner after SPI has started the next transaction.
 *
 * We decide whether to save/restore the user from the security context flag
 * alone.  Checking compatible_db here would be unsafe: it is a GUC that can
 * be changed inside the procedure (for example by EXECUTE 'SET
 * ivorysql.compatible_mode = ...'), so a transaction control statement that
 * runs after such a change would skip the restore and commit with a non-empty
 * security context, crashing the backend.  SECURITY_LOCAL_USERID_CHANGE is
 * stable for the whole call, exactly matching how definer procedures are
 * entered (see SetUserIdAndSecContext in pl_package.c and friends).
 */
static void
exec_transaction(bool is_commit, bool chain)
{
	Oid			save_userid;
	int			save_sec_context;
	bool		restore_user;
	uint64		search_path_id = GetSearchPathId();

	GetUserIdAndSecContext(&save_userid, &save_sec_context);
	restore_user = (save_sec_context & SECURITY_LOCAL_USERID_CHANGE) != 0;

	check_transaction_end(is_commit ? "COMMIT" : "ROLLBACK");
	keep_open_cursors();
	detoast_fetched_rows();
	keep_evaluations();
	KeepClientPortals();

	if (restore_user)
		SetUserIdAndSecContext(GetOuterUserId(), 0);

	/* deferred triggers */
	plisql_routine_state.in_query = true;

	PG_TRY();
	{
		if (is_commit)
		{
			if (chain)
				SPI_commit_and_chain();
			else
				SPI_commit();
		}
		else
		{
			if (chain)
				SPI_rollback_and_chain();
			else
				SPI_rollback();
		}
	}
	PG_CATCH();
	{
		if (restore_user)
			SetUserIdAndSecContext(save_userid, save_sec_context);
		AdoptKeptPortals();
		PG_RE_THROW();
	}
	PG_END_TRY();
	AdoptKeptPortals();
	plisql_routine_state.in_query = false;

	if (restore_user)
		SetUserIdAndSecContext(save_userid, save_sec_context);

	/*
	 * The end of the transaction may have undone a SET LOCAL search_path from
	 * before the call of this procedure.  Go on looking up names in the
	 * schema of the procedure first.
	 */
	ReplaceSearchPathId(search_path_id);
}

/* ----------
 * exec_assign_expr			Put an expression's result into a variable.
 * ----------
 */
static void
exec_assign_expr(PLiSQL_execstate * estate, PLiSQL_datum * target,
				 PLiSQL_expr * expr)
{
	Datum		value;
	bool		isnull;
	Oid			valtype;
	int32		valtypmod;
	const PLiSQL_lobs *lobs;

	/*
	 * If first time through, create a plan for this expression.
	 */
	if (expr->plan == NULL)
		exec_prepare_plan(estate, expr, 0);

	value = exec_eval_expr(estate, expr, &isnull, &valtype, &valtypmod);
	lobs = value_lobs(estate, expr, value, valtype, isnull);
	exec_assign_value(estate, target, value, isnull, valtype, valtypmod);
	set_lobs(estate, target, lobs);
	exec_eval_cleanup(estate);
}


/* ----------
 * exec_assign_c_string		Put a C string into a text variable.
 *
 * We take a NULL pointer as signifying empty string, not SQL null.
 *
 * As with the underlying exec_assign_value, caller is expected to do
 * exec_eval_cleanup later.
 * ----------
 */
static void
exec_assign_c_string(PLiSQL_execstate * estate, PLiSQL_datum * target,
					 const char *str)
{
	text	   *value;
	MemoryContext oldcontext;

	/* Use eval_mcontext for short-lived text value */
	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	if (str != NULL)
		value = cstring_to_text(str);
	else
		value = cstring_to_text("");
	MemoryContextSwitchTo(oldcontext);

	exec_assign_value(estate, target, PointerGetDatum(value), false,
					  TEXTOID, -1);
}


/* ----------
 * exec_assign_value			Put a value into a target datum
 *
 * Note: in some code paths, this will leak memory in the eval_mcontext;
 * we assume that will be cleaned up later by exec_eval_cleanup.  We cannot
 * call exec_eval_cleanup here for fear of destroying the input Datum value.
 * ----------
 */
static void
exec_assign_value(PLiSQL_execstate * estate,
				  PLiSQL_datum * target,
				  Datum value, bool isNull,
				  Oid valtype, int32 valtypmod)
{
	switch (target->dtype)
	{
		case PLISQL_DTYPE_VAR:
		case PLISQL_DTYPE_PROMISE:
			{
				/*
				 * Target is a variable
				 */
				PLiSQL_var *var = (PLiSQL_var *) target;
				Datum		newvalue;
				PLiSQL_expanded_collection *coll;

				/* a schema type for a type that is declared in PL/iSQL */
				if (var->datatype->tbltype != NULL &&
					valtype != var->datatype->typoid &&
					!OidIsValid(var->datatype->tbltype->schematypoid))
					plisql_check_collection_type(plisql_schema_collection_type(valtype),
												 var->datatype->tbltype);

				newvalue = exec_cast_value(estate,
										   value,
										   &isNull,
										   valtype,
										   valtypmod,
										   var->datatype->typoid,
										   var->datatype->atttypmod);
				if (var->datatype->tbltype != NULL && !isNull &&
					type_is_array_domain(valtype))
					newvalue = plisql_collection_array_keep_subscripts(newvalue,
																	   value);

				if (isNull && var->notnull)
					ereport(ERROR,
							(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
							 errmsg("null value cannot be assigned to variable \"%s\" declared NOT NULL",
									var->refname)));
				/* the elements of a collection are checked below */
				if ((var->datatype->tbltype == NULL || isNull) &&
					plisql_type_has_constraints(var->datatype))
					plisql_check_type_constraints(var->datatype, newvalue,
												  isNull,
												  PLISQL_TARGET_VARIABLE,
												  var->refname);

				/*
				 * If type is by-reference, copy the new value (which is
				 * probably in the eval_mcontext) into the procedure's main
				 * memory context.  But if it's a read/write reference to an
				 * expanded object, no physical copy needs to happen; at most
				 * we need to reparent the object's memory context.
				 *
				 * If it's an array, we force the value to be stored in R/W
				 * expanded form.  This wins if the function later does, say,
				 * a lot of array subscripting operations on the variable, and
				 * otherwise might lose.  We might need to use a different
				 * heuristic, but it's too soon to tell.  Also, are there
				 * cases where it'd be useful to force non-array values into
				 * expanded form?
				 */
				if (var->datatype->tbltype != NULL)
				{
					/*
					 * SITE 2 OF THE STORAGE MIGRATION.  The authoritative
					 * value of a collection variable is its expanded
					 * collection, so import here instead of falling through
					 * to the array/datumTransfer logic below, which would
					 * install the incoming elem[] as the value itself.
					 *
					 * The earlier attempt at this site stored the expanded
					 * collection in var->value and broke the OUT-parameter
					 * path, which packs var->value into a tuple and got the
					 * internal flat form ("subscript -1 is outside the valid
					 * range"), not an ea_magic assertion.  What is different
					 * now is that var->value keeps holding a valid elem[] --
					 * the collection's densified form -- so that path, and
					 * every other direct reader, is untouched.  See the
					 * contract on PLiSQL_var.collection.
					 *
					 * Import before assigning: newvalue may be derived from
					 * this same variable, and from_datum() copies rather
					 * than adopts, so the source has to still be alive.
					 *
					 * COST.  Every assignment now imports the incoming
					 * elem[] and densifies the result, which measured at
					 * roughly 2x on a loop of "t.extend(); t(i) := i"
					 * (8000 iterations: 3.0s before, 6.2s after).  The
					 * quadratic shape of that loop is unchanged and
					 * pre-existing -- both numbers scale 4x per doubling --
					 * because indexed assignment still rebuilds the whole
					 * array each time.  Both costs go away together when
					 * indexed assignment mutates the collection in place
					 * instead of round-tripping through elem[]; until then
					 * this is a constant factor on a path that is already
					 * the wrong complexity.
					 */
					coll = plisql_var_collection_import(estate, var,
														newvalue, isNull);
					plisql_var_collection_assign(estate, var, coll);
					break;
				}

				/* DBMS_LOB has changed it in place */
				if (var == estate->lob_argument && ora_lob_buffer != NULL && !isNull &&
					DatumGetPointer(newvalue) == (Pointer) ora_lob_buffer->value)
				{
					var->value = newvalue;
					break;
				}

				if (!var->datatype->typbyval && !isNull)

				{
					if (var->datatype->typisarray &&
						!VARATT_IS_EXTERNAL_EXPANDED_RW(DatumGetPointer(newvalue)))
					{
						MemoryContext mc;

						mc = plisql_datum_context(estate, target);

						/* array and not already R/W, so apply expand_array */
						newvalue = expand_array(newvalue,
												mc,
												NULL);
					}
					else
					{
						/* else transfer value if R/W, else just datumCopy */
						MemoryContext oldcxt;

						oldcxt = MemoryContextSwitchTo(plisql_datum_context(estate,
																			target));
						newvalue = datumTransfer(newvalue,
												 false,
												 var->datatype->typlen);
						MemoryContextSwitchTo(oldcxt);
					}
				}

				/*
				 * Now free the old value, if any, and assign the new one. But
				 * skip the assignment if old and new values are the same.
				 * Note that for expanded objects, this test is necessary and
				 * cannot reliably be made any earlier; we have to be looking
				 * at the object's standard R/W pointer to be sure pointer
				 * equality is meaningful.
				 *
				 * Also, if it's a promise variable, we should disarm the
				 * promise in any case --- otherwise, assigning null to an
				 * armed promise variable would fail to disarm the promise.
				 */
				if (var->value != newvalue || var->isnull || isNull)
					assign_simple_var(estate, var, newvalue, isNull,
									  (!var->datatype->typbyval && !isNull));
				else
					var->promise = PLISQL_PROMISE_NONE;
				break;
			}

		case PLISQL_DTYPE_ROW:
			{
				/*
				 * Target is a row variable
				 */
				PLiSQL_row *row = (PLiSQL_row *) target;

				if (isNull)
				{
					/* If source is null, just assign nulls to the row */
					exec_move_row(estate, (PLiSQL_variable *) row,
								  NULL, NULL);
				}
				else
				{
					/* Source must be of RECORD or composite type */
					if (!type_is_rowtype(valtype))
						ereport(ERROR,
								(errcode(ERRCODE_DATATYPE_MISMATCH),
								 errmsg("cannot assign non-composite value to a row variable")));
					exec_move_row_from_datum(estate, (PLiSQL_variable *) row,
											 value);
				}
				break;
			}

		case PLISQL_DTYPE_REC:
			{
				/*
				 * Target is a record variable
				 */
				PLiSQL_rec *rec = (PLiSQL_rec *) target;

				if (isNull)
				{
					if (rec->notnull)
						ereport(ERROR,
								(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
								 errmsg("null value cannot be assigned to variable \"%s\" declared NOT NULL",
										rec->refname)));

					/* Set variable to a simple NULL */
					exec_move_row(estate, (PLiSQL_variable *) rec,
								  NULL, NULL);
				}
				else
				{
					/* Source must be of RECORD or composite type */
					if (!type_is_rowtype(valtype))
						ereport(ERROR,
								(errcode(ERRCODE_DATATYPE_MISMATCH),
								 errmsg("cannot assign non-composite value to a record variable")));
					exec_move_row_from_datum(estate, (PLiSQL_variable *) rec,
											 value);
				}
				break;
			}

		case PLISQL_DTYPE_RECFIELD:
			{
				/*
				 * Target is a field of a record
				 */
				PLiSQL_recfield *recfield = (PLiSQL_recfield *) target;
				PLiSQL_rec *rec = recfield_target(estate, recfield);
				ExpandedRecordHeader *erh = rec->erh;
				uint64		oldversion;
				Oid			ftypeid = recfield->finfo.ftypeid;
				int32		ftypmod = recfield->finfo.ftypmod;

				/* Cast the new value to the right type, if needed. */
				value = exec_cast_value(estate,
										value,
										&isNull,
										valtype,
										valtypmod,
										ftypeid, ftypmod);

				/*
				 * The cast step can run user-defined code, which could call
				 * the current function recursively, or assign to the record if
				 * that is in a package or an outer block.  So look it up
				 * again, and allow a change so long as the field datatype is
				 * still the same.
				 */
				rec = recfield_target(estate, recfield);
				erh = rec->erh;
				if (ftypeid != recfield->finfo.ftypeid ||
					ftypmod != recfield->finfo.ftypmod)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("record \"%s\" field \"%s\" changed type during assignment",
									rec->refname, recfield->fieldname)));

				if (rec->datatype != NULL && rec->datatype->rectype != NULL &&
					rec->datatype->rectype->constrained)
					plisql_check_type_constraints(rec->datatype->rectype->fieldtypes[recfield->finfo.fnumber - 1],
												  value, isNull,
												  PLISQL_TARGET_FIELD,
												  recfield->fieldname);

				/* All OK, assign it. */
				oldversion = erh->er_version;
				expanded_record_set_field(erh, recfield->finfo.fnumber,
										  value, isNull, !estate->atomic);
				if (rec->field_colls != NIL)
					keep_field_collections(rec, recfield->dno, oldversion);
				replace_field_lobs(rec, recfield->finfo.fnumber, NULL);
				break;
			}

		case PLISQL_DTYPE_PACKAGE_DATUM:
			{
				target = plisql_get_datum(estate, target);

				exec_assign_value(estate,
								  target,
								  value, isNull,
								  valtype, valtypmod);
				break;
			}

		case PLISQL_DTYPE_EXCEPTION:

			/*
			 * Exception variables - nothing to do
			 */
			break;



		default:
			elog(ERROR, "unrecognized dtype: %d", target->dtype);
	}
}

/* 每次求值时读取游标的当前状态，游标别名共享同一份记录。 */
static Datum
exec_eval_cursor_attribute(PLiSQL_execstate * estate, const PLiSQL_var * attr,
						   bool *isnull)
{
	PLiSQL_var *cursor;
	Portal		portal = NULL;

	if (attr->cursor_attribute == PLISQL_SQLCODE ||
		attr->cursor_attribute == PLISQL_SQLERRM)
	{
		const ErrorData *error = plisql_routine_state.error;
		MemoryContext oldcontext;
		Datum		result;

		*isnull = false;
		if (attr->cursor_attribute == PLISQL_SQLCODE)
			return Int32GetDatum(error ? plisql_error_to_errnum(error) : 0);

		oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
		result = CStringGetTextDatum(!error ? "ORA-0000: normal, successful completion" :
									 plisql_sqlerrm(error));
		MemoryContextSwitchTo(oldcontext);
		return result;
	}

	/* the implicit cursor: it is closed whenever anyone can look at it */
	if (attr->cursor_attr_dno < 0)
	{
		*isnull = (plisql_sql_rowcount < 0 &&
				   attr->cursor_attribute != PLISQL_CURSOR_ISOPEN);
		if (attr->cursor_attribute == PLISQL_CURSOR_ISOPEN)
			return BoolGetDatum(false);
		if (attr->cursor_attribute == PLISQL_CURSOR_ROWCOUNT)
			return Int64GetDatum(plisql_sql_rowcount);
		return BoolGetDatum((plisql_sql_rowcount > 0) ==
							(attr->cursor_attribute == PLISQL_CURSOR_FOUND));
	}

	cursor = (PLiSQL_var *) plisql_get_datum(estate,
											 estate->datums[attr->cursor_attr_dno]);
	Assert(cursor->dtype == PLISQL_DTYPE_VAR);
	Assert(cursor->datatype->typoid == REFCURSOROID);
	if (!cursor->isnull)
	{
		char	   *name = TextDatumGetCString(cursor->value);

		portal = SPI_cursor_find(name);
		pfree(name);
	}

	*isnull = false;
	if (attr->cursor_attribute == PLISQL_CURSOR_ISOPEN)
		return BoolGetDatum(PortalIsValid(portal));
	if (!PortalIsValid(portal))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_CURSOR_STATE),
				 errmsg("cursor \"%s\" is not open", cursor->refname)));

	if (attr->cursor_attribute == PLISQL_CURSOR_ROWCOUNT)
		return UInt64GetDatum(portal->rowsFetched);
	if (!portal->fetchAttempted)
	{
		*isnull = true;
		return (Datum) 0;
	}

	Assert(attr->cursor_attribute == PLISQL_CURSOR_FOUND ||
		   attr->cursor_attribute == PLISQL_CURSOR_NOTFOUND);
	return BoolGetDatum(attr->cursor_attribute == PLISQL_CURSOR_FOUND ?
						portal->lastFetchFound : !portal->lastFetchFound);
}

/*
 * exec_eval_datum				Get current value of a PLiSQL_datum
 *
 * The type oid, typmod, value in Datum format, and null flag are returned.
 *
 * At present this doesn't handle PLiSQL_expr datums; that's not needed
 * because we never pass references to such datums to SPI.
 *
 * NOTE: the returned Datum points right at the stored value in the case of
 * pass-by-reference datatypes.  Generally callers should take care not to
 * modify the stored value.  Some callers intentionally manipulate variables
 * referenced by R/W expanded pointers, though; it is those callers'
 * responsibility that the results are semantically OK.
 *
 * In some cases we have to palloc a return value, and in such cases we put
 * it into the estate's eval_mcontext.
 */
static void
exec_eval_datum(PLiSQL_execstate * estate,
				PLiSQL_datum * datum,
				Oid *typeid,
				int32 *typetypmod,
				Datum *value,
				bool *isnull)
{
	MemoryContext oldcontext;

	switch (datum->dtype)
	{
		case PLISQL_DTYPE_PROMISE:
			/* fulfill promise if needed, then handle like regular var */
			plisql_fulfill_promise(estate, (PLiSQL_var *) datum);

			pg_fallthrough;

		case PLISQL_DTYPE_VAR:
			{
				PLiSQL_var *var = (PLiSQL_var *) datum;

				/*
				 * This is the widest of the value-flow boundaries: cursors,
				 * RAISE arguments, dynamic SQL, CALL and OUT-parameter
				 * copy-back all reach a variable's value through here, and
				 * every one of them expects the declared type.  So a
				 * collection variable's elem[] cache has to be current
				 * before it goes out.  The consumer set is open-ended, which
				 * is exactly why the collection is kept beside var->value
				 * rather than in it.
				 */
				plisql_var_collection_flatten_sql(estate, var);

				/*
				 * With argument binding migrated, every path that gives a
				 * collection variable a non-NULL value installs a collection
				 * for it, so the "plain array pending import" state should
				 * no longer be reachable.  This is what catches a new
				 * arrival path added without going through collection
				 * storage -- and it is an assertion rather than a lazy
				 * import because such a path would also have bypassed the
				 * declaration metadata that says what kind of collection
				 * this is.  An Assert alone would compile out in a release
				 * build and silently hand out var->value as an unimported
				 * plain array instead of the collection's current elem[]
				 * cache, so check explicitly rather than only in cassert
				 * builds.
				 */
				if (var->datatype->tbltype != NULL && !var->isnull &&
					var->collection == NULL)
					elog(ERROR, "collection variable \"%s\" has no collection representation",
						 var->refname);

				*typeid = var->datatype->typoid;
				*typetypmod = var->datatype->atttypmod;
				if (var->cursor_attribute != PLISQL_CURSOR_ATTRIBUTE_NONE)
					*value = exec_eval_cursor_attribute(estate, var, isnull);
				else
				{
					*value = var->value;
					*isnull = var->isnull;
				}
				break;
			}

		case PLISQL_DTYPE_ROW:
			{
				PLiSQL_row *row = (PLiSQL_row *) datum;
				HeapTuple	tup;

				/* We get here if there are multiple OUT parameters */
				if (!row->rowtupdesc)	/* should not happen */
					elog(ERROR, "row variable has no tupdesc");
				/* Make sure we have a valid type/typmod setting */
				BlessTupleDesc(row->rowtupdesc);
				oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
				tup = make_tuple_from_row(estate, row, row->rowtupdesc);
				if (tup == NULL)	/* should not happen */
					elog(ERROR, "row not compatible with its own tupdesc");
				*typeid = row->rowtupdesc->tdtypeid;
				*typetypmod = row->rowtupdesc->tdtypmod;
				*value = HeapTupleGetDatum(tup);
				*isnull = false;
				MemoryContextSwitchTo(oldcontext);
				break;
			}

		case PLISQL_DTYPE_REC:
			{
				PLiSQL_rec *rec = (PLiSQL_rec *) datum;

				if (rec->erh == NULL)
				{
					/* Treat uninstantiated record as a simple NULL */
					*value = (Datum) 0;
					*isnull = true;
					/* Report variable's declared type */
					*typeid = rec->rectypeid;
					*typetypmod = -1;
				}
				else
				{
					if (ExpandedRecordIsEmpty(rec->erh))
					{
						/* Empty record is also a NULL */
						*value = (Datum) 0;
						*isnull = true;
					}
					else
					{
						/*
						 * The value can live longer than the variable, so it
						 * must not depend on its collections.
						 */
						if (rec->erh->er_pending != NULL)
							deconstruct_expanded_record(rec->erh);
						*value = ExpandedRecordGetDatum(rec->erh);
						*isnull = false;
					}
					if (rec->rectypeid != RECORDOID)
					{
						/* Report variable's declared type, if not RECORD */
						*typeid = rec->rectypeid;
						*typetypmod = -1;
					}
					else
					{
						/* Report record's actual type if declared RECORD */
						*typeid = rec->erh->er_typeid;
						*typetypmod = rec->erh->er_typmod;
					}
				}
				break;
			}

		case PLISQL_DTYPE_RECFIELD:
			{
				PLiSQL_recfield *recfield = (PLiSQL_recfield *) datum;
				PLiSQL_rec *rec;
				ExpandedRecordHeader *erh;

				if (OidIsValid(recfield->pkgoid))
					rec = (PLiSQL_rec *) get_package_datum_bydno(estate,
																 recfield->pkgoid,
																 recfield->recparentno);
				else
					rec = (PLiSQL_rec *) (estate->datums[recfield->recparentno]);
				erh = rec->erh;

				/*
				 * If record variable is NULL, instantiate it if it has a
				 * named composite type, else complain.  (This won't change
				 * the logical state of the record: it's still NULL.)
				 */
				if (erh == NULL)
				{
					instantiate_empty_record_variable(estate, rec);
					erh = rec->erh;
				}

				/*
				 * Look up the field's properties if we have not already, or
				 * if the tuple descriptor ID changed since last time.
				 */
				if (unlikely(recfield->rectupledescid != erh->er_tupdesc_id))
				{
					if (!expanded_record_lookup_field(erh,
													  recfield->fieldname,
													  &recfield->finfo))
						ereport(ERROR,
								(errcode(ERRCODE_UNDEFINED_COLUMN),
								 errmsg("record \"%s\" has no field \"%s\"",
										rec->refname, recfield->fieldname)));
					recfield->rectupledescid = erh->er_tupdesc_id;
				}

				/* Report type data. */
				*typeid = recfield->finfo.ftypeid;
				*typetypmod = recfield->finfo.ftypmod;

				/* And fetch the field value. */
				*value = expanded_record_get_field(erh,
												   recfield->finfo.fnumber,
												   isnull);
				break;
			}

		case PLISQL_DTYPE_PACKAGE_DATUM:
			{
				datum = plisql_get_datum(estate, datum);
				exec_eval_datum(estate,
								datum,
								typeid,
								typetypmod,
								value,
								isnull);
				break;
			}

		case PLISQL_DTYPE_EXCEPTION:

			/*
			 * Exception variables - nothing to do
			 */
			break;



		default:
			elog(ERROR, "unrecognized dtype: %d", datum->dtype);
	}
}

/*
 * plisql_exec_get_datum_type				Get datatype of a PLiSQL_datum
 *
 * This is the same logic as in exec_eval_datum, but we skip acquiring
 * the actual value of the variable.  Also, needn't support DTYPE_ROW.
 */
Oid
plisql_exec_get_datum_type(PLiSQL_execstate * estate,
						   PLiSQL_datum * datum)
{
	Oid			typeid = InvalidOid;;

	switch (datum->dtype)
	{
		case PLISQL_DTYPE_VAR:
		case PLISQL_DTYPE_PROMISE:
			{
				PLiSQL_var *var = (PLiSQL_var *) datum;

				typeid = var->datatype->typoid;
				break;
			}

		case PLISQL_DTYPE_REC:
			{
				PLiSQL_rec *rec = (PLiSQL_rec *) datum;

				if (rec->erh == NULL || rec->rectypeid != RECORDOID)
				{
					/* Report variable's declared type */
					typeid = rec->rectypeid;
				}
				else
				{
					/* Report record's actual type if declared RECORD */
					typeid = rec->erh->er_typeid;
				}
				break;
			}

		case PLISQL_DTYPE_RECFIELD:
			{
				PLiSQL_recfield *recfield = (PLiSQL_recfield *) datum;
				PLiSQL_rec *rec;

				if (OidIsValid(recfield->pkgoid))
					rec = (PLiSQL_rec *) get_package_datum_bydno(estate,
																 recfield->pkgoid,
																 recfield->recparentno);
				else
					rec = (PLiSQL_rec *) (estate->datums[recfield->recparentno]);

				/*
				 * If record variable is NULL, instantiate it if it has a
				 * named composite type, else complain.  (This won't change
				 * the logical state of the record: it's still NULL.)
				 */
				if (rec->erh == NULL)
					instantiate_empty_record_variable(estate, rec);

				/*
				 * Look up the field's properties if we have not already, or
				 * if the tuple descriptor ID changed since last time.
				 */
				if (unlikely(recfield->rectupledescid != rec->erh->er_tupdesc_id))
				{
					if (!expanded_record_lookup_field(rec->erh,
													  recfield->fieldname,
													  &recfield->finfo))
						ereport(ERROR,
								(errcode(ERRCODE_UNDEFINED_COLUMN),
								 errmsg("record \"%s\" has no field \"%s\"",
										rec->refname, recfield->fieldname)));
					recfield->rectupledescid = rec->erh->er_tupdesc_id;
				}

				typeid = recfield->finfo.ftypeid;
				break;
			}

		case PLISQL_DTYPE_PACKAGE_DATUM:
			{
				datum = plisql_get_datum(estate, datum);
				plisql_exec_get_datum_type(estate, datum);
				break;
			}

		case PLISQL_DTYPE_EXCEPTION:

			/*
			 * Exception variables - nothing to do
			 */
			break;



		default:
			elog(ERROR, "unrecognized dtype: %d", datum->dtype);
			typeid = InvalidOid;	/* keep compiler quiet */
			break;
	}

	return typeid;
}

/*
 * Get the type of a record's field from the declaration of the record, which
 * need not have a value.
 */
static void
get_declared_field_type(PLiSQL_execstate * estate, PLiSQL_recfield * recfield,
						Oid *typeId, int32 *typMod, Oid *collation)
{
	PLiSQL_function *func = estate->func;
	PLiSQL_rec *rec;
	PLiSQL_type *type;
	TupleDesc	tupdesc;
	bool		found = false;

	/* estate->datums is complete, even if the package is being compiled */
	if (OidIsValid(recfield->pkgoid) &&
		(func->item == NULL || func->item->pkey != recfield->pkgoid))
		rec = (PLiSQL_rec *) get_package_datum_bydno(estate, recfield->pkgoid,
													 recfield->recparentno);
	else
		rec = (PLiSQL_rec *) estate->datums[recfield->recparentno];

	type = rec->datatype;
	if (type == NULL || (type->typoid == RECORDOID && type->atttypmod < 0))
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("record \"%s\" is not assigned yet", rec->refname),
				 errdetail("The types of its fields must be known when the code is compiled.")));

	tupdesc = lookup_rowtype_tupdesc_domain(type->typoid, type->atttypmod,
											false);
	for (int i = 0; i < tupdesc->natts && !found; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(tupdesc, i);

		if (!attr->attisdropped &&
			strcmp(NameStr(attr->attname), recfield->fieldname) == 0)
		{
			*typeId = attr->atttypid;
			*typMod = attr->atttypmod;
			*collation = attr->attcollation;
			found = true;
		}
	}
	ReleaseTupleDesc(tupdesc);

	if (!found)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_COLUMN),
				 errmsg("record \"%s\" has no field \"%s\"",
						rec->refname, recfield->fieldname)));
}

/*
 * plisql_exec_get_datum_type_info			Get datatype etc of a PLiSQL_datum
 *
 * An extended version of plisql_exec_get_datum_type, which also retrieves the
 * typmod and collation of the datum.  Note however that we don't report the
 * possibly-mutable typmod of RECORD values, but say -1 always.
 */
void
plisql_exec_get_datum_type_info(PLiSQL_execstate * estate,
								PLiSQL_datum * datum,
								Oid *typeId, int32 *typMod, Oid *collation)
{
	if (estate->compile_only)
	{
		if (datum->dtype == PLISQL_DTYPE_PACKAGE_DATUM)
			datum = ((PLiSQL_pkg_datum *) datum)->pkgvar;
		if (datum->dtype == PLISQL_DTYPE_RECFIELD)
		{
			get_declared_field_type(estate, (PLiSQL_recfield *) datum,
									typeId, typMod, collation);
			return;
		}
	}

	switch (datum->dtype)
	{
		case PLISQL_DTYPE_VAR:
		case PLISQL_DTYPE_PROMISE:
			{
				PLiSQL_var *var = (PLiSQL_var *) datum;

				*typeId = var->datatype->typoid;
				*typMod = var->datatype->atttypmod;
				*collation = var->datatype->collation;
				break;
			}

		case PLISQL_DTYPE_REC:
			{
				PLiSQL_rec *rec = (PLiSQL_rec *) datum;

				if (record_has_declared_fields(rec))
				{
					/* This typmod is not mutable, so it can be reported */
					*typeId = RECORDOID;
					*typMod = rec->datatype->atttypmod;
				}
				else if (rec->erh == NULL || rec->rectypeid != RECORDOID)
				{
					/* Report variable's declared type */
					*typeId = rec->rectypeid;
					*typMod = -1;
				}
				else
				{
					/* Report record's actual type if declared RECORD */
					*typeId = rec->erh->er_typeid;
					/* do NOT return the mutable typmod of a RECORD variable */
					*typMod = -1;
				}
				/* composite types are never collatable */
				*collation = InvalidOid;
				break;
			}

		case PLISQL_DTYPE_RECFIELD:
			{
				PLiSQL_recfield *recfield = (PLiSQL_recfield *) datum;
				PLiSQL_rec *rec;

				if (OidIsValid(recfield->pkgoid))
					rec = (PLiSQL_rec *) get_package_datum_bydno(estate,
																 recfield->pkgoid,
																 recfield->recparentno);
				else
					rec = (PLiSQL_rec *) (estate->datums[recfield->recparentno]);

				/*
				 * If record variable is NULL, instantiate it if it has a
				 * named composite type, else complain.  (This won't change
				 * the logical state of the record: it's still NULL.)
				 */
				if (rec->erh == NULL)
					instantiate_empty_record_variable(estate, rec);

				/*
				 * Look up the field's properties if we have not already, or
				 * if the tuple descriptor ID changed since last time.
				 */
				if (unlikely(recfield->rectupledescid != rec->erh->er_tupdesc_id))
				{
					if (!expanded_record_lookup_field(rec->erh,
													  recfield->fieldname,
													  &recfield->finfo))
						ereport(ERROR,
								(errcode(ERRCODE_UNDEFINED_COLUMN),
								 errmsg("record \"%s\" has no field \"%s\"",
										rec->refname, recfield->fieldname)));
					recfield->rectupledescid = rec->erh->er_tupdesc_id;
				}

				*typeId = recfield->finfo.ftypeid;
				*typMod = recfield->finfo.ftypmod;
				*collation = recfield->finfo.fcollation;
				break;
			}

		case PLISQL_DTYPE_PACKAGE_DATUM:
			{
				datum = plisql_get_datum(estate, datum);
				plisql_exec_get_datum_type_info(estate,
												datum,
												typeId, typMod, collation);
				break;
			}

		case PLISQL_DTYPE_EXCEPTION:

			/*
			 * Exception variables - nothing to do
			 */
			break;



		default:
			elog(ERROR, "unrecognized dtype: %d", datum->dtype);
			*typeId = InvalidOid;	/* keep compiler quiet */
			*typMod = -1;
			*collation = InvalidOid;
			break;
	}
}

/* ----------
 * exec_eval_integer		Evaluate an expression, coerce result to int4
 *
 * Note we do not do exec_eval_cleanup here; the caller must do it at
 * some later point.  (We do this because the caller may be holding the
 * results of other, pass-by-reference, expression evaluations, such as
 * an array value to be subscripted.)
 * ----------
 */
static int
exec_eval_integer(PLiSQL_execstate * estate,
				  PLiSQL_expr * expr,
				  bool *isNull)
{
	Datum		exprdatum;
	Oid			exprtypeid;
	int32		exprtypmod;

	exprdatum = exec_eval_expr(estate, expr, isNull, &exprtypeid, &exprtypmod);
	exprdatum = exec_cast_value(estate, exprdatum, isNull,
								exprtypeid, exprtypmod,
								INT4OID, -1);
	return DatumGetInt32(exprdatum);
}

/* ----------
 * exec_eval_boolean		Evaluate an expression, coerce result to bool
 *
 * Note we do not do exec_eval_cleanup here; the caller must do it at
 * some later point.
 * ----------
 */
static bool
exec_eval_boolean(PLiSQL_execstate * estate,
				  PLiSQL_expr * expr,
				  bool *isNull)
{
	Datum		exprdatum;
	Oid			exprtypeid;
	int32		exprtypmod;

	exprdatum = exec_eval_expr(estate, expr, isNull, &exprtypeid, &exprtypmod);
	exprdatum = exec_cast_value(estate, exprdatum, isNull,
								exprtypeid, exprtypmod,
								BOOLOID, -1);
	return DatumGetBool(exprdatum);
}

/* ----------
 * exec_eval_expr			Evaluate an expression and return
 *					the result Datum, along with data type/typmod.
 *
 * NOTE: caller must do exec_eval_cleanup when done with the Datum.
 * ----------
 */
static Datum
exec_eval_expr(PLiSQL_execstate * estate,
			   PLiSQL_expr * expr,
			   bool *isNull,
			   Oid *rettype,
			   int32 *rettypmod)
{
	Node	   *node;

	/*
	 * If first time through, create a plan for this expression.
	 */
	if (expr->plan == NULL)
		exec_prepare_plan(estate, expr, CURSOR_OPT_PARALLEL_OK);

	estate->element_lobs_read = plisql_element_lobs_read;
	estate->table_lobs_returned = table_lobs_returned;

	/* A function gets the references of its arguments, and can return some */
	if (unlikely(lobs_used) && expr->expr_simple_expr != NULL)
	{
		estate->routine_lobs_returned = routine_lobs_returned;
		node = strip_implicit_coercions((Node *) expr->expr_simple_expr);
		if (IsA(node, FuncExpr) && !is_collection_element(node))
		{
			LobCall		call;
			Datum		result;

			start_lob_call(estate, (FuncExpr *) node, false, &call);
			result = eval_expr(estate, expr, isNull, rettype, rettypmod);
			plisql_routine_state.call = NULL;
			return result;
		}
	}
	return eval_expr(estate, expr, isNull, rettype, rettypmod);
}

static Datum
eval_expr(PLiSQL_execstate * estate, PLiSQL_expr * expr, bool *isNull,
		  Oid *rettype, int32 *rettypmod)
{
	Datum		result = 0;
	int			rc;
	Form_pg_attribute attr;

	/*
	 * If this is a simple expression, bypass SPI and use the executor
	 * directly
	 */
	if (exec_eval_simple_expr(estate, expr,
							  &result, isNull, rettype, rettypmod))
		return result;

	/*
	 * Else do it the hard way via exec_run_select
	 */
	rc = exec_run_select(estate, expr, 0, NULL);
	if (rc != SPI_OK_SELECT)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("query did not return data"),
				 errcontext("query: %s", expr->query)));

	/*
	 * Check that the expression returns exactly one column...
	 */
	if (estate->eval_tuptable->tupdesc->natts != 1)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg_plural("query returned %d column",
							   "query returned %d columns",
							   estate->eval_tuptable->tupdesc->natts,
							   estate->eval_tuptable->tupdesc->natts),
				 errcontext("query: %s", expr->query)));

	/*
	 * ... and get the column's datatype.
	 */
	attr = TupleDescAttr(estate->eval_tuptable->tupdesc, 0);
	*rettype = attr->atttypid;
	*rettypmod = attr->atttypmod;

	/*
	 * If there are no rows selected, the result is a NULL of that type.
	 */
	if (estate->eval_processed == 0)
	{
		*isNull = true;
		return (Datum) 0;
	}

	/*
	 * Check that the expression returned no more than one row.
	 */
	if (estate->eval_processed != 1)
		ereport(ERROR,
				(errcode(ERRCODE_CARDINALITY_VIOLATION),
				 errmsg("query returned more than one row"),
				 errcontext("query: %s", expr->query)));

	/*
	 * Return the single result Datum.
	 */
	return SPI_getbinval(estate->eval_tuptable->vals[0],
						 estate->eval_tuptable->tupdesc, 1, isNull);
}


/* ----------
 * exec_run_select			Execute a select query
 * ----------
 */
static int
exec_run_select(PLiSQL_execstate * estate,
				PLiSQL_expr * expr, long maxtuples, Portal *portalP)
{
	ParamListInfo paramLI;
	int			rc;

	/*
	 * On the first call for this expression generate the plan.
	 *
	 * If we don't need to return a portal, then we're just going to execute
	 * the query immediately, which means it's OK to use a parallel plan, even
	 * if the number of rows being fetched is limited.  If we do need to
	 * return a portal (i.e., this is for a FOR loop), the user's code might
	 * invoke additional operations inside the FOR loop, making parallel query
	 * unsafe.  In any case, we don't expect any cursor operations to be done,
	 * so specify NO_SCROLL for efficiency and semantic safety.
	 */
	if (expr->plan == NULL)
	{
		int			cursorOptions = CURSOR_OPT_NO_SCROLL;

		if (portalP == NULL)
			cursorOptions |= CURSOR_OPT_PARALLEL_OK;
		prepare_plan(estate, expr, cursorOptions, portalP != NULL);
	}

	/*
	 * Set up ParamListInfo to pass to executor
	 */
	paramLI = setup_param_list(estate, expr);

	/*
	 * If a portal was requested, put the query and paramlist into the portal
	 */
	if (portalP != NULL)
	{
		*portalP = SPI_cursor_open_with_paramlist(NULL, expr->plan,
												  paramLI,
												  estate->readonly_func);
		if (*portalP == NULL)
			elog(ERROR, "could not open implicit cursor for query \"%s\": %s",
				 expr->query, SPI_result_code_string(SPI_result));
		remember_cursor_lobs(estate, *portalP, expr, NULL);
		exec_eval_cleanup(estate);
		return SPI_OK_CURSOR;
	}

	/*
	 * Execute the query
	 */
	rc = SPI_execute_plan_with_paramlist(expr->plan, paramLI,
										 estate->readonly_func, maxtuples);
	if (rc != SPI_OK_SELECT)
	{
		/*
		 * SELECT INTO deserves a special error message, because "query is not
		 * a SELECT" is not very helpful in that case.
		 */
		if (rc == SPI_OK_SELINTO)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("query is SELECT INTO, but it should be plain SELECT"),
					 errcontext("query: %s", expr->query)));
		else
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("query is not a SELECT"),
					 errcontext("query: %s", expr->query)));
	}

	/* Save query results for eventual cleanup */
	Assert(estate->eval_tuptable == NULL);
	estate->eval_tuptable = SPI_tuptable;
	estate->eval_processed = SPI_processed;

	return rc;
}


/*
 * exec_for_query --- execute body of FOR loop for each row from a portal
 *
 * Used by exec_stmt_fors, exec_stmt_forc and exec_stmt_dynfors
 */
static int
exec_for_query(PLiSQL_execstate * estate, PLiSQL_stmt_forq * stmt,
			   Portal portal, bool prefetch_ok)
{
	PLiSQL_variable *var;
	SPITupleTable *tuptab;
	PLiSQL_lobs **lobs;
	bool		found = false;
	int			rc = PLISQL_RC_OK;
	uint64		previous_id = INVALID_TUPLEDESC_IDENTIFIER;
	bool		tupdescs_match = true;
	uint64		n;
	PLiSQL_loop_rows rows;

	/* Fetch loop variable's datum entry */
	var = (PLiSQL_variable *) plisql_get_datum(estate,
											   estate->datums[stmt->var->dno]);

	/*
	 * Make sure the portal doesn't get closed by the user statements we
	 * execute.
	 */
	PinPortal(portal);
	portal->plCursor = true;
	portal->loopLevel = ++plisql_routine_state.loop_level;

	/*
	 * In a non-atomic context, the user can commit the transaction.  Then the
	 * next row of a cursor FOR UPDATE must raise an error, so don't prefetch.
	 * Other rows that we have prefetched can be used after that, see
	 * detoast_fetched_rows().  (Those that we haven't yet fetched from the
	 * cursor are safe, because of the PersistHoldablePortal mechanism.)
	 *
	 * But if the query fails for a later row, procedures and blocks should have
	 * done and committed their work for the rows before it, as in Oracle.  So
	 * only functions prefetch, which are called much more often.
	 */
	if (!estate->atomic &&
		(PortalLocksRows(portal) || estate->fcinfo == NULL ||
		 estate->fcinfo->context != NULL))
		prefetch_ok = false;

	/*
	 * Fetch the initial tuple(s).  If prefetching is allowed then we grab a
	 * few more rows to avoid multiple trips through executor startup
	 * overhead.
	 */
	lobs = fetch_rows(estate, portal, FETCH_FORWARD, prefetch_ok ? 10 : 1);
	tuptab = SPI_tuptable;
	n = SPI_processed;

	/*
	 * If the query didn't return any rows, set the target to NULL and fall
	 * through with found = false.
	 */
	if (n == 0)
	{
		exec_move_row(estate, var, NULL, tuptab->tupdesc);
		exec_eval_cleanup(estate);
	}
	else
		found = true;			/* processed at least one tuple */

	rows.outer = estate->loop_rows;
	rows.nrows = 0;
	estate->loop_rows = &rows;

	/*
	 * Now do the loop
	 */
	while (n > 0)
	{
		uint64		i;

		rows.tuptab = tuptab;
		rows.nrows = n;

		for (i = 0; i < n; i++)
		{
			rows.next = i + 1;

			/*
			 * Assign the tuple to the target.  Here, because we know that all
			 * loop iterations should be assigning the same tupdesc, we can
			 * optimize away repeated creations of expanded records with
			 * identical tupdescs.  Testing for changes of er_tupdesc_id is
			 * reliable even if the loop body contains assignments that
			 * replace the target's value entirely, because it's assigned from
			 * a process-global counter.  The case where the tupdescs don't
			 * match could possibly be handled more efficiently than this
			 * coding does, but it's not clear extra effort is worthwhile.
			 */
			if (var->dtype == PLISQL_DTYPE_REC)
			{
				PLiSQL_rec *rec = (PLiSQL_rec *) var;

				if (rec->erh &&
					rec->erh->er_tupdesc_id == previous_id &&
					tupdescs_match)
				{
					/* Only need to assign a new tuple value */
					expanded_record_set_tuple(rec->erh, tuptab->vals[i],
											  true, !estate->atomic);
				}
				else
				{
					/*
					 * First time through, or var's tupdesc changed in loop,
					 * or we have to do it the hard way because type coercion
					 * is needed.
					 */
					exec_move_row(estate, var,
								  tuptab->vals[i], tuptab->tupdesc);

					/*
					 * Check to see if physical assignment is OK next time.
					 * Once the tupdesc comparison has failed once, we don't
					 * bother rechecking in subsequent loop iterations.
					 */
					if (tupdescs_match)
					{
						tupdescs_match =
							(record_accepts_type(rec,
												 tuptab->tupdesc->tdtypeid,
												 tuptab->tupdesc->tdtypmod) ||
							 compatible_tupdescs(tuptab->tupdesc,
												 expanded_record_get_tupdesc(rec->erh)));
					}
					previous_id = rec->erh->er_tupdesc_id;
				}
			}
			else
				exec_move_row(estate, var, tuptab->vals[i], tuptab->tupdesc);
			set_row_lobs(estate, var, tuptab->tupdesc, lobs ? lobs[i] : NULL);

			exec_eval_cleanup(estate);

			/*
			 * Execute the statements
			 */
			rc = exec_stmts(estate, stmt->body);

			LOOP_RC_PROCESSING(stmt->label, goto loop_exit);
		}

		rows.nrows = 0;
		SPI_freetuptable(tuptab);

		/*
		 * Fetch more tuples.  If prefetching is allowed, grab 50 at a time.
		 */
		lobs = fetch_rows(estate, portal, FETCH_FORWARD, prefetch_ok ? 50 : 1);
		tuptab = SPI_tuptable;
		n = SPI_processed;
	}

loop_exit:

	estate->loop_rows = rows.outer;

	/*
	 * Release last group of tuples (if any)
	 */
	SPI_freetuptable(tuptab);

	UnpinPortal(portal);
	plisql_routine_state.loop_level--;

	/*
	 * Set the FOUND variable to indicate the result of executing the loop
	 * (namely, whether we looped one or more times). This must be set last so
	 * that it does not interfere with the value of the FOUND variable inside
	 * the loop processing itself.
	 */
	exec_set_found(estate, found);

	return rc;
}


/*
 * Does a query return one column with the object that the variable is for, as
 * in SELECT object_column INTO object_variable?  An object can't contain one of
 * its own type, so this can't be the first field.
 */
static bool
is_whole_object(PLiSQL_variable * target, TupleDesc tupdesc)
{
	PLiSQL_rec *rec = (PLiSQL_rec *) target;

	return target->dtype == PLISQL_DTYPE_REC && tupdesc != NULL &&
		tupdesc->natts == 1 && rec->rectypeid != RECORDOID &&
		getBaseType(TupleDescAttr(tupdesc, 0)->atttypid) == getBaseType(rec->rectypeid);
}

/* ----------
 * exec_eval_simple_expr -		Evaluate a simple expression returning
 *								a Datum by directly calling ExecEvalExpr().
 *
 * If successful, store results into *result, *isNull, *rettype, *rettypmod
 * and return true.  If the expression cannot be handled by simple evaluation,
 * return false.
 *
 * Because we only store one execution tree for a simple expression, we
 * can't handle recursion cases.  So, if we see the tree is already busy
 * with an evaluation in the current xact, we just return false and let the
 * caller run the expression the hard way.  (Other alternatives such as
 * creating a new tree for a recursive call either introduce memory leaks,
 * or add enough bookkeeping to be doubtful wins anyway.)  Another case that
 * is covered by the expr_simple_in_use test is where a previous execution
 * of the tree was aborted by an error: the tree may contain bogus state
 * so we dare not re-use it.
 *
 * It is possible that we'd need to replan a simple expression; for example,
 * someone might redefine a SQL function that had been inlined into the simple
 * expression.  That cannot cause a simple expression to become non-simple (or
 * vice versa), but we do have to handle replacing the expression tree.
 *
 * Note: if pass-by-reference, the result is in the eval_mcontext.
 * It will be freed when exec_eval_cleanup is done.
 * ----------
 */
static bool
exec_eval_simple_expr(PLiSQL_execstate * estate,
					  PLiSQL_expr * expr,
					  Datum *result,
					  bool *isNull,
					  Oid *rettype,
					  int32 *rettypmod)
{
	ExprContext *econtext = estate->eval_econtext;
	LocalTransactionId curlxid = MyLocalTransactionId;
	ParamListInfo paramLI;
	void	   *save_setup_arg;
	bool		need_snapshot;
	bool		in_use;
	ExprState  *exprstate;
	Expr	   *save_running_expr;
	MemoryContext oldcontext;
	uint64		snapshot = 0;

	/*
	 * Forget it if expression wasn't simple before.
	 */
	if (expr->expr_simple_expr == NULL)
		return false;

	/*
	 * If the expression is in use in the current xact, because this is a
	 * recursive call, don't touch it.  We can use the same plan with our own
	 * ExprState, if we don't have to replan.
	 */
	in_use = expr->expr_simple_in_use && expr->expr_simple_lxid == curlxid;

	/*
	 * Neither use the eval tree of another user, because that user can have
	 * had other privileges on the functions.  The caller can run the plan in
	 * the normal way.  That is rare enough, only code with the rights of the
	 * invoker can be run by several users in one transaction.
	 */
	if (unlikely(expr->expr_simple_has_func) &&
		expr->expr_simple_lxid == curlxid &&
		expr->expr_simple_userid != GetUserId())
		return false;

	/*
	 * Ensure that there's a portal-level snapshot, in case this simple
	 * expression is the first thing evaluated after a COMMIT or ROLLBACK.
	 * We'd have to do this anyway before executing the expression, so we
	 * might as well do it now to ensure that any possible replanning doesn't
	 * need to take a new snapshot.
	 */
	EnsurePortalSnapshotExists();

	/*
	 * Check to see if the cached plan has been invalidated.  If not, and this
	 * is the first use in the current transaction, save a plan refcount in
	 * the simple-expression resowner.
	 */
	if (likely(CachedPlanIsSimplyValid(expr->expr_simple_plansource,
									   expr->expr_simple_plan,
									   (expr->expr_simple_plan_lxid != curlxid ?
										estate->simple_eval_resowner : NULL))))
	{
		/*
		 * It's still good, so just remember that we have a refcount on the
		 * plan in the current transaction.  (If we already had one, this
		 * assignment is a no-op.)
		 */
		expr->expr_simple_plan_lxid = curlxid;
	}
	else if (in_use)
		return false;
	else
	{
		/* Need to replan */
		CachedPlan *cplan;

		/*
		 * If we have a valid refcount on some previous version of the plan,
		 * release it, so we don't leak plans intra-transaction.
		 */
		if (expr->expr_simple_plan_lxid == curlxid)
			ReleaseCachedPlan(expr->expr_simple_plan,
							  estate->simple_eval_resowner);

		/*
		 * Reset to "not simple" to leave sane state (with no dangling
		 * pointers) in case we fail while replanning.  We'll need to
		 * re-determine simplicity and R/W optimizability anyway, since those
		 * could change with the new plan.  expr_simple_plansource can be left
		 * alone however, as that cannot move.
		 */
		expr->expr_simple_expr = NULL;
		expr->expr_rwopt = PLISQL_RWOPT_UNKNOWN;
		expr->expr_rw_param = NULL;
		expr->expr_simple_plan = NULL;
		expr->expr_simple_plan_lxid = InvalidLocalTransactionId;

		/* Do the replanning work in the eval_mcontext */
		oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
		cplan = SPI_plan_get_cached_plan(expr->plan);
		MemoryContextSwitchTo(oldcontext);

		/*
		 * We can't get a failure here, because the number of
		 * CachedPlanSources in the SPI plan can't change from what
		 * exec_simple_check_plan saw; it's a property of the raw parsetree
		 * generated from the query text.
		 */
		Assert(cplan != NULL);

		/*
		 * Recheck exec_is_simple_query, which could now report false in
		 * edge-case scenarios such as a non-SRF having been replaced with a
		 * SRF.  Also recheck CachedPlanAllowsSimpleValidityCheck, just to be
		 * sure.  If either test fails, cope by declaring the plan to be
		 * non-simple.  On success, we'll acquire a refcount on the new plan,
		 * stored in simple_eval_resowner.
		 */
		if (exec_is_simple_query(expr) &&
			CachedPlanAllowsSimpleValidityCheck(expr->expr_simple_plansource,
												cplan,
												estate->simple_eval_resowner))
		{
			/* Remember that we have the refcount */
			expr->expr_simple_plan = cplan;
			expr->expr_simple_plan_lxid = curlxid;
		}
		else
		{
			/* Release SPI_plan_get_cached_plan's refcount */
			ReleaseCachedPlan(cplan, CurrentResourceOwner);
			/* Mark expression as non-simple, and fail */
			expr->expr_simple_expr = NULL;
			expr->expr_rw_param = NULL;
			return false;
		}

		/*
		 * SPI_plan_get_cached_plan acquired a plan refcount stored in the
		 * active resowner.  We don't need that anymore, so release it.
		 */
		ReleaseCachedPlan(cplan, CurrentResourceOwner);

		/* Extract desired scalar expression from cached plan */
		exec_save_simple_expr(expr, cplan);
	}

	/*
	 * Pass back previously-determined result type.
	 */
	*rettype = expr->expr_simple_type;
	*rettypmod = expr->expr_simple_typmod;

	/*
	 * Set up ParamListInfo to pass to executor.  For safety, save and restore
	 * estate->paramLI->parserSetupArg around our use of the param list.
	 */
	paramLI = estate->paramLI;
	save_setup_arg = paramLI->parserSetupArg;

	/*
	 * We can skip using setup_param_list() in favor of just doing this
	 * unconditionally, because there's no need for the optimization of
	 * possibly setting ecxt_param_list_info to NULL; we've already forced use
	 * of a generic plan.
	 */
	paramLI->parserSetupArg = expr;
	econtext->ecxt_param_list_info = paramLI;

	/*
	 * Prepare the expression for execution, if it's not been done already in
	 * the current transaction.  (This will be forced to happen if we called
	 * exec_save_simple_expr above.)
	 */
	if (unlikely(expr->expr_simple_lxid != curlxid))
	{
		oldcontext = MemoryContextSwitchTo(estate->simple_eval_estate->es_query_cxt);
		expr->expr_simple_state =
			ExecInitExprWithParams(expr->expr_simple_expr,
								   econtext->ecxt_param_list_info);
		expr->expr_simple_in_use = false;
		expr->expr_simple_lxid = curlxid;
		expr->expr_simple_userid = GetUserId();
		MemoryContextSwitchTo(oldcontext);
	}

	/*
	 * We have to do some of the things SPI_execute_plan would do, in
	 * particular push a new snapshot so that stable functions within the
	 * expression can see updates made so far by our own function.  However,
	 * we can skip doing that (and just invoke the expression with the same
	 * snapshot passed to our function) in some cases, which is useful because
	 * it's quite expensive relative to the cost of a simple expression.  We
	 * can skip it if the expression contains no stable or volatile functions;
	 * immutable functions shouldn't need to see our updates.  Also, if this
	 * is a read-only function, we haven't made any updates so again it's okay
	 * to skip.
	 */
	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	need_snapshot = (expr->expr_simple_mutable && !estate->readonly_func);
	if (need_snapshot)
	{
		OraLobFlushForExpr((Node *) expr->expr_simple_expr);
		CommandCounterIncrement();
		snapshot = PushExpressionSnapshot(GetTransactionSnapshot());
	}

	if (unlikely(in_use))
		exprstate = ExecInitExprWithParams(expr->expr_simple_expr,
										   econtext->ecxt_param_list_info);
	else
		exprstate = expr->expr_simple_state;

	/*
	 * Mark expression as busy for the duration of the ExecEvalExpr call.
	 */
	expr->expr_simple_in_use = true;

	/*
	 * Finally we can call the executor to evaluate the expression
	 */
	save_running_expr = estate->running_expr;
	estate->running_expr = expr->expr_simple_expr;
	estate->eval_guc_level = GetGUCNestLevel();
	*result = ExecEvalExpr(exprstate,
						   econtext,
						   isNull);
	estate->running_expr = save_running_expr;

	/* Assorted cleanup */
	expr->expr_simple_in_use = in_use;

	econtext->ecxt_param_list_info = NULL;

	paramLI->parserSetupArg = save_setup_arg;

	if (need_snapshot)
		PopExpressionSnapshot(snapshot);

	MemoryContextSwitchTo(oldcontext);

	/* A function in the expression can have ended the transaction */
	renew_econtext(estate);

	/*
	 * That's it.
	 */
	return true;
}


/*
 * Create a ParamListInfo to pass to SPI
 *
 * We use a single ParamListInfo struct for all SPI calls made to evaluate
 * PLISQL_exprs in this estate.  It contains no per-param data, just hook
 * functions, so it's effectively read-only for SPI.
 *
 * An exception from pure read-only-ness is that the parserSetupArg points
 * to the specific PLiSQL_expr being evaluated.  This is not an issue for
 * statement-level callers, but lower-level callers must save and restore
 * estate->paramLI->parserSetupArg just in case there's an active evaluation
 * at an outer call level.  (A plausible alternative design would be to
 * create a ParamListInfo struct for each PLiSQL_expr, but for the moment
 * that seems like a waste of memory.)
 */
static ParamListInfo
setup_param_list(PLiSQL_execstate * estate, PLiSQL_expr * expr)
{
	ParamListInfo paramLI;

	/*
	 * We must have created the SPIPlan already (hence, query text has been
	 * parsed/analyzed at least once); else we cannot rely on expr->paramnos.
	 */
	Assert(expr->plan != NULL);

	/*
	 * We only need a ParamListInfo if the expression has parameters.
	 */
	if (!bms_is_empty(expr->paramnos))
	{
		/* Use the common ParamListInfo */
		paramLI = estate->paramLI;

		/*
		 * Set up link to active expr where the hook functions can find it.
		 * Callers must save and restore parserSetupArg if there is any chance
		 * that they are interrupting an active use of parameters.
		 */
		paramLI->parserSetupArg = expr;

		/*
		 * Also make sure this is set before parser hooks need it.  There is
		 * no need to save and restore, since the value is always correct once
		 * set.  (Should be set already, but let's make sure.)
		 */
		expr->func = estate->func;
	}
	else
	{
		/*
		 * Expression requires no parameters.  Be sure we represent this case
		 * as a NULL ParamListInfo, so that plancache.c knows there is no
		 * point in a custom plan.
		 */
		paramLI = NULL;
	}
	return paramLI;
}

/*
 * plisql_param_fetch		paramFetch callback for dynamic parameter fetch
 *
 * We always use the caller's workspace to construct the returned struct.
 *
 * Note: this is no longer used during query execution.  It is used during
 * planning (with speculative == true) and when the ParamListInfo we supply
 * to the executor is copied into a cursor portal or transferred to a
 * parallel child process.
 */
static ParamExternData *
plisql_param_fetch(ParamListInfo params,
				   int paramid, bool speculative,
				   ParamExternData *prm)
{
	int			dno;
	PLiSQL_execstate *estate;
	PLiSQL_expr *expr;
	PLiSQL_datum *datum;
	bool		ok = true;
	bool		cursor_attribute;
	bool		collection;
	int32		prmtypmod;
	PLiSQL_package *package = NULL;

	/* fetch back the hook data */
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	expr = (PLiSQL_expr *) params->parserSetupArg;
	Assert(params->numParams == estate->ndatums * 2);

	/* paramid's are 1-based, but dnos are 0-based */
	dno = paramid - 1;
	collection = (dno >= expr->coll_param_base);
	if (collection)
		dno -= expr->coll_param_base;

	/* now we can access the target datum */
	if (dno >= estate->ndatums)
		datum = NULL;
	else
		datum = estate->datums[dno];

	if (collection)
	{
		/*
		 * The planner cannot do anything with a collection, and must not: it
		 * would evaluate "coll(i)" even if coll.EXISTS(i) is false.
		 */
		prm->value = (Datum) 0;
		prm->isnull = true;
		prm->pflags = 0;
		prm->ptype = InvalidOid;
		if (datum != NULL && !speculative &&
			bms_is_member(dno, expr->collparamnos))
		{
			prm->value = plisql_collection_get_expanded_ro(datum_collection(estate, datum),
														   &prm->isnull);
			prm->ptype = PLISQL_COLLECTIONOID;
		}
		return prm;
	}

	cursor_attribute = (datum->dtype == PLISQL_DTYPE_VAR &&
						((PLiSQL_var *) datum)->cursor_attribute != PLISQL_CURSOR_ATTRIBUTE_NONE);

	/*
	 * Since copyParamList() or SerializeParamList() will try to materialize
	 * every single parameter slot, it's important to return a dummy param
	 * when asked for a datum that's not supposed to be used by this SQL
	 * expression.  Otherwise we risk failures in exec_eval_datum(), or
	 * copying a lot more data than necessary.
	 */
	if (!bms_is_member(dno, expr->paramnos) || (speculative && cursor_attribute))
		ok = false;

	/* maybe come from a package var */
	if (datum->dtype == PLISQL_DTYPE_PACKAGE_DATUM)
	{
		PLiSQL_pkg_datum *pkgdatum = (PLiSQL_pkg_datum *) datum;

		datum = plisql_get_datum(estate, datum);
		package = (PLiSQL_package *) pkgdatum->item->source;
	}

	/*
	 * If the access is speculative, we prefer to return no data rather than
	 * to fail in exec_eval_datum().  Check the likely failure cases.
	 */
	else if (speculative)
	{
		switch (datum->dtype)
		{
			case PLISQL_DTYPE_VAR:
			case PLISQL_DTYPE_PROMISE:
				/* always safe */
				break;

			case PLISQL_DTYPE_ROW:
				/* should be safe in all interesting cases */
				break;

			case PLISQL_DTYPE_REC:
				/* always safe (might return NULL, that's fine) */
				break;

			case PLISQL_DTYPE_RECFIELD:
				{
					PLiSQL_recfield *recfield = (PLiSQL_recfield *) datum;
					PLiSQL_rec *rec;

					/* maybe come from a package */
					if (package != NULL)
						rec = (PLiSQL_rec *) (package->source.datums[recfield->recparentno]);
					else
						rec = (PLiSQL_rec *) (estate->datums[recfield->recparentno]);

					/*
					 * If record variable is NULL, don't risk anything.
					 */
					if (rec->erh == NULL)
						ok = false;

					/*
					 * Look up the field's properties if we have not already,
					 * or if the tuple descriptor ID changed since last time.
					 */
					else if (unlikely(recfield->rectupledescid != rec->erh->er_tupdesc_id))
					{
						if (expanded_record_lookup_field(rec->erh,
														 recfield->fieldname,
														 &recfield->finfo))
							recfield->rectupledescid = rec->erh->er_tupdesc_id;
						else
							ok = false;
					}
					break;
				}

			default:
				ok = false;
				break;
		}
	}

	/* Return "no such parameter" if not ok */
	if (!ok)
	{
		prm->value = (Datum) 0;
		prm->isnull = true;
		prm->pflags = 0;
		prm->ptype = InvalidOid;
		return prm;
	}

	/* OK, evaluate the value and store into the return struct */
	exec_eval_datum(estate, datum,
					&prm->ptype, &prmtypmod,
					&prm->value, &prm->isnull);

	if (params->outparamSetup || cursor_attribute)
	{
		prm->pflags = 0;
	}
	else
	{
		/* always mark params as "const" for executor's purposes */
		prm->pflags = PARAM_FLAG_CONST;
	}

	/*
	 * If it's a read/write expanded datum, convert reference to read-only.
	 * (There's little point in trying to optimize read/write parameters,
	 * given the cases in which this function is used.)
	 */
	if (datum->dtype == PLISQL_DTYPE_VAR)
		prm->value = MakeExpandedObjectReadOnly(prm->value,
												prm->isnull,
												((PLiSQL_var *) datum)->datatype->typlen);
	else if (datum->dtype == PLISQL_DTYPE_REC)
		prm->value = MakeExpandedObjectReadOnly(prm->value,
												prm->isnull,
												-1);

	/*
	 * The arguments of a CALL are used until it is done, and what it calls
	 * can change the variable.
	 */
	if (!speculative && !prm->isnull && !get_typbyval(prm->ptype) &&
		plisql_datum_is_shared(estate, datum))
		prm->value = datumCopy(prm->value, false, get_typlen(prm->ptype));

	return prm;
}

/*
 * plisql_param_compile		paramCompile callback for plisql parameters
 */
static void
plisql_param_compile(ParamListInfo params, Param *param,
					 ExprState *state,
					 Datum *resv, bool *resnull)
{
	PLiSQL_execstate *estate;
	PLiSQL_expr *expr;
	int			dno;
	PLiSQL_datum *datum;
	ExprEvalStep scratch;

	/* fetch back the hook data */
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	expr = (PLiSQL_expr *) params->parserSetupArg;

	/* paramid's are 1-based, but dnos are 0-based */
	dno = param->paramid - 1;
	if (param->paramtype == PLISQL_COLLECTIONOID)
		dno -= expr->coll_param_base;
	Assert(dno >= 0 && dno < estate->ndatums);

	/* now we can access the target datum */
	datum = plisql_get_datum(estate, estate->datums[dno]);
	dno = datum->dno;

	scratch.opcode = EEOP_PARAM_CALLBACK;
	scratch.resvalue = resv;
	scratch.resnull = resnull;

	/*
	 * Select appropriate eval function.
	 *
	 * First, if this Param references the same varlena-type DTYPE_VAR datum
	 * that is the target of the assignment containing this simple expression,
	 * then it's possible we will be able to optimize handling of R/W expanded
	 * datums.  We don't want to do the work needed to determine that unless
	 * we actually see a R/W expanded datum at runtime, so install a checking
	 * function that will figure that out when needed.
	 *
	 * Otherwise, it seems worth special-casing DTYPE_VAR and DTYPE_RECFIELD
	 * for performance.  Also, we can determine in advance whether
	 * MakeExpandedObjectReadOnly() will be required.  Currently, only
	 * VAR/PROMISE and REC datums could contain read/write expanded objects.
	 */
	if (param->paramtype == PLISQL_COLLECTIONOID)
	{
		/*
		 * A collection-context Param (PLISQL_PARAM_COLLECTION_VALUE),
		 * delivering the variable's own collection to a collection-aware
		 * expression.
		 *
		 * THIS TEST MUST COME BEFORE THE DTYPE_VAR BRANCH BELOW, AND THAT
		 * ORDERING IS MANDATORY, NOT STYLISTIC.  The branch below selects
		 * plisql_param_eval_var_check/_ro/_transfer, all of which hand over
		 * the STORED value -- the variable's elem[] cache.  Delivering
		 * that to an expression whose Param is typed plisql_collection would
		 * let an adapter read an ExpandedArrayHeader as a collection: the
		 * same class of mis-cast that stopped the first cutover attempt,
		 * only in the opposite direction.  The ordering stops being
		 * load-bearing once storage holds expanded collections.
		 */
		scratch.d.cparam.paramfunc = plisql_param_eval_collection;
	}
	else if (datum->dtype == PLISQL_DTYPE_VAR &&
			 ((PLiSQL_var *) datum)->datatype->tbltype != NULL)
	{
		/*
		 * An ordinary elem[]-typed reference to a collection variable.  Its
		 * storage may hold an expanded collection, which array machinery
		 * must never receive, so it is flattened on the way into the
		 * expression.
		 *
		 * The flattened value belongs to the collection, and does not survive
		 * a change of the variable.
		 */
		if (plisql_param_may_change(estate, expr, state, datum))
			scratch.d.cparam.paramfunc = plisql_param_eval_collection_flat_copy;
		else
			scratch.d.cparam.paramfunc = plisql_param_eval_collection_flat;
	}
	else if (!get_typbyval(param->paramtype) &&
			 plisql_param_may_change(estate, expr, state, datum))
		scratch.d.cparam.paramfunc = plisql_param_eval_copy;
	else if (datum->dtype == PLISQL_DTYPE_VAR &&
		((PLiSQL_var *) datum)->cursor_attribute == PLISQL_CURSOR_ATTRIBUTE_NONE)
	{
		bool		isvarlena = (((PLiSQL_var *) datum)->datatype->typlen == -1);

		/*
		 * dno has just been rebound to the resolved datum's own dno, which
		 * for a package-qualified reference lives in the package's datum
		 * namespace, not the calling function's.  plisql_param_eval_var_check
		 * (below) indexes estate->datums[dno] directly without regard to
		 * pkgoid, so comparing this dno against expr->target_param (a dno in
		 * the calling function's namespace) is only meaningful when the datum
		 * isn't package-qualified; otherwise a coincidental numeric match
		 * causes it to read an unrelated local variable at runtime.
		 */
		if (isvarlena && dno == expr->target_param && expr->expr_simple_expr &&
			!OidIsValid(((PLiSQL_var *) datum)->pkgoid))
			scratch.d.cparam.paramfunc = plisql_param_eval_var_check;
		else if (isvarlena)
			scratch.d.cparam.paramfunc = plisql_param_eval_var_ro;
		else
			scratch.d.cparam.paramfunc = plisql_param_eval_var;
	}
	else if (datum->dtype == PLISQL_DTYPE_RECFIELD)
		scratch.d.cparam.paramfunc = plisql_param_eval_recfield;
	else if (datum->dtype == PLISQL_DTYPE_PROMISE)
	{
		if (((PLiSQL_var *) datum)->datatype->typlen == -1)
			scratch.d.cparam.paramfunc = plisql_param_eval_generic_ro;
		else
			scratch.d.cparam.paramfunc = plisql_param_eval_generic;
	}
	else if (datum->dtype == PLISQL_DTYPE_REC)
		scratch.d.cparam.paramfunc = plisql_param_eval_generic_ro;
	else
		scratch.d.cparam.paramfunc = plisql_param_eval_generic;

	/*
	 * Note: it's tempting to use paramarg to store the estate pointer and
	 * thereby save an indirection or two in the eval functions.  But that
	 * doesn't work because the compiled expression might be used with
	 * different estates for the same PL/pgSQL function.  Instead, store
	 * pointers to the PLiSQL_expr as well as this specific Param, to support
	 * plisql_param_eval_var_check().
	 */
	scratch.d.cparam.paramarg = expr;
	scratch.d.cparam.paramarg2 = param;
	scratch.d.cparam.paramid = param->paramid;
	scratch.d.cparam.paramtype = param->paramtype;
	scratch.d.cparam.pkgoid = datum->pkgoid;
	scratch.d.cparam.paramid = dno + 1;
	ExprEvalPushStep(state, &scratch);
}

/*
 * Safety checks shared by every "ordinary" (non-collection) DTYPE_VAR Param
 * evaluation variant below.  The second is the invariant the Param-type
 * check alone cannot express: an ordinary evaluation variant must never be
 * looking at collection-backed storage, because it passes the stored value
 * straight through to array machinery.  Both sides of the type check are
 * elem[] in that case, so only this catches it.
 */
static inline void
assert_ordinary_param_datum(PLiSQL_var * var, ExprEvalStep *op)
{
	Assert(var->datatype->typoid == op->d.cparam.paramtype);
	Assert(var->isnull || var->datatype->typlen != -1 ||
		   !DatumIsExpandedCollection(var->value));
}

/*
 * plisql_param_eval_var_check		evaluation of EEOP_PARAM_CALLBACK step
 *
 * This is specialized to the case of DTYPE_VAR variables for which
 * we may need to determine the applicability of a read/write optimization,
 * but we've not done that yet.  The work to determine applicability will
 * be done at most once (per construction of the PL/pgSQL function's cache
 * entry) when we first see that the target variable's old value is a R/W
 * expanded object.  If we never do see that, nothing is lost: the amount
 * of work done by this function in that case is just about the same as
 * what would be done by plisql_param_eval_var_ro, which is what we'd
 * have used otherwise.
 */
static void
plisql_param_eval_var_check(ExprState *state, ExprEvalStep *op,
							ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_var *var;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	Assert(dno >= 0 && dno < estate->ndatums);

	/* now we can access the target datum */
	var = (PLiSQL_var *) estate->datums[dno];
	Assert(var->dtype == PLISQL_DTYPE_VAR);

	/*
	 * If the variable's current value is a R/W expanded object, it's time to
	 * decide whether/how to optimize the assignment.
	 */
	if (!var->isnull &&
		VARATT_IS_EXTERNAL_EXPANDED_RW(DatumGetPointer(var->value)))
	{
		PLiSQL_expr *expr = (PLiSQL_expr *) op->d.cparam.paramarg;
		Param	   *param = (Param *) op->d.cparam.paramarg2;

		/*
		 * We might have already figured this out while evaluating some other
		 * Param referencing the same variable, so check expr_rwopt first.
		 */
		if (expr->expr_rwopt == PLISQL_RWOPT_UNKNOWN)
			exec_check_rw_parameter(expr, op->d.cparam.paramid);

		/*
		 * Update the callback pointer to match what we decided to do, so that
		 * this function will not be called again.  Then pass off this
		 * execution to the newly-selected function.
		 */
		switch (expr->expr_rwopt)
		{
			case PLISQL_RWOPT_UNKNOWN:
				Assert(false);
				break;
			case PLISQL_RWOPT_NOPE:
				/* Force the value to read-only in all future executions */
				op->d.cparam.paramfunc = plisql_param_eval_var_ro;
				plisql_param_eval_var_ro(state, op, econtext);
				break;
			case PLISQL_RWOPT_TRANSFER:
				/* There can be only one matching Param in this case */
				Assert(param == expr->expr_rw_param);
				/* When the value is read/write, transfer to exec context */
				op->d.cparam.paramfunc = plisql_param_eval_var_transfer;
				plisql_param_eval_var_transfer(state, op, econtext);
				break;
			case PLISQL_RWOPT_INPLACE:
				if (param == expr->expr_rw_param)
				{
					/* When the value is read/write, deliver it as-is */
					op->d.cparam.paramfunc = plisql_param_eval_var;
					plisql_param_eval_var(state, op, econtext);
				}
				else
				{
					/* Not the optimizable reference, so force to read-only */
					op->d.cparam.paramfunc = plisql_param_eval_var_ro;
					plisql_param_eval_var_ro(state, op, econtext);
				}
				break;
		}
		return;
	}

	/*
	 * Otherwise, continue to postpone that decision, and execute an inlined
	 * version of exec_eval_datum().  Although this value could potentially
	 * need MakeExpandedObjectReadOnly, we know it doesn't right now.
	 */
	*op->resvalue = var->value;
	*op->resnull = var->isnull;

	assert_ordinary_param_datum(var, op);
}

/*
 * plisql_param_eval_var_transfer		evaluation of EEOP_PARAM_CALLBACK step
 *
 * This is specialized to the case of DTYPE_VAR variables for which
 * we have determined that a read/write expanded value can be handed off
 * into execution of the expression (and then possibly returned to our
 * function's ownership afterwards).  We have to test though, because the
 * variable might not contain a read/write expanded value during this
 * execution.
 */
/*
 * plisql_param_eval_collection_flat
 *
 * An ORDINARY (elem[]-typed) Param referencing a collection variable whose
 * storage now holds an expanded collection.  The stored object must never be
 * handed to array machinery, so it is flattened to a dense elem[] here.  This
 * is the "explicit flatten conversion" half of the two-path contract; without
 * it, migrating storage would make v[1], RAISE '%' and SQL function arguments
 * read an expanded collection as an ExpandedArrayHeader.
 *
 * Read-only by construction: nothing here mutates the collection.  It does
 * populate the object's cached flat value, which lives in the collection's
 * own context and is invalidated by any mutation -- that cache is the point,
 * so repeated ordinary reads do not re-densify.
 */
static void
plisql_param_eval_collection_flat(ExprState *state, ExprEvalStep *op,
								  ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	Oid			pkgoid = op->d.cparam.pkgoid;
	PLiSQL_var *var;

	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;

	/* a package variable referenced from outside its package */
	if (OidIsValid(pkgoid))
		var = (PLiSQL_var *) get_package_datum_bydno(estate, pkgoid, dno);
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);
		var = (PLiSQL_var *) estate->datums[dno];
	}
	Assert(var->dtype == PLISQL_DTYPE_VAR);

	plisql_var_collection_ensure(estate, var);
	if (var->isnull)
	{
		*op->resvalue = (Datum) 0;
		*op->resnull = true;
		return;
	}

	/*
	 * An ordinary elem[] reference to a collection variable reads the
	 * densified cache, so make it current first -- indexed assignment leaves
	 * it stale deliberately, to keep a fill loop from re-densifying on every
	 * element.
	 */
	plisql_var_collection_flatten_sql(estate, var);

	*op->resvalue = MakeExpandedObjectReadOnly(var->value, var->isnull,
											   var->datatype->typlen);
	*op->resnull = var->isnull;

	Assert(var->datatype->typoid == op->d.cparam.paramtype);
}

/*
 * plisql_param_eval_collection_flat, then copy the result.
 *
 * The densified cache belongs to the collection, and any mutation frees it.
 * plisql_param_compile() selects this variant when the rest of the
 * expression can run code that mutates the variable while the expression
 * still holds the value.  The copy goes into CurrentMemoryContext, which the
 * caller of the expression evaluation has set to the context owning its
 * results.
 */
static void
plisql_param_eval_collection_flat_copy(ExprState *state, ExprEvalStep *op,
									   ExprContext *econtext)
{
	plisql_param_eval_collection_flat(state, op, econtext);

	if (!*op->resnull)
		*op->resvalue = datumCopy(*op->resvalue, false, -1);
}

/*
 * plisql_param_eval_generic, then copy the result.
 *
 * plisql_param_compile() selects this if plisql_param_may_change(): the change
 * of a variable frees its old value.  See above about the memory context.
 */
static void
plisql_param_eval_copy(ExprState *state, ExprEvalStep *op,
					   ExprContext *econtext)
{
	plisql_param_eval_generic(state, op, econtext);

	if (!*op->resnull)
		*op->resvalue = datumCopy(*op->resvalue, false,
								  get_typlen(op->d.cparam.paramtype));
}

/*
 * Can other routines change this variable?  Those of its package can, and those
 * nested in the routine that declares it.
 */
static bool
plisql_datum_is_shared(PLiSQL_execstate * estate, PLiSQL_datum * datum)
{
	int			dno = datum->dtype == PLISQL_DTYPE_RECFIELD ?
		((PLiSQL_recfield *) datum)->recparentno : datum->dno;

	return OidIsValid(datum->pkgoid) ||
		dno < estate->func->outer_ndatums ||
		estate->func->has_subprograms;
}

/*
 * Can the variable that a Param refers to change while the expression still
 * uses the value?
 *
 * For a shared variable that takes an expression that can run user-written
 * code; only a simple expression is checked, any other is assumed to be able
 * to.  A simple expression is treated as able to if it calls user-written code
 * or any function that is not immutable: some built-in functions
 * (query_to_xml(), cursor_to_xml(), table_to_xml()) run arbitrary SQL.  The
 * user-code check comes first, because it stops at package and
 * nested-subprogram calls, whose function OIDs are not pg_proc entries.
 */
static bool
plisql_param_may_change(PLiSQL_execstate * estate, PLiSQL_expr * expr,
						ExprState *state, PLiSQL_datum * datum)
{
	if (!plisql_datum_is_shared(estate, datum))
		return false;

	if (expr == NULL || expr->expr_simple_expr == NULL ||
		state->expr != expr->expr_simple_expr)
		return true;

	return plisql_expr_may_run_user_code((Node *) expr->expr_simple_expr,
										 NULL) ||
		contain_mutable_functions((Node *) expr->expr_simple_expr);
}

/*
 * Can evaluating an expression run user-written code: a PL/iSQL package
 * routine or nested subprogram, a user-defined function or operator, or a
 * subquery?  Any of these can assign a variable of a package or of an
 * enclosing routine.
 *
 * Objects created by initdb in Oracle mode have OIDs at or above
 * FirstNormalObjectId and count as user-defined here; that errs on the side
 * of copying.
 */
static bool
plisql_func_is_user_defined(Oid funcid, void *context)
{
	return funcid >= FirstNormalObjectId;
}

static bool
plisql_expr_may_run_user_code(Node *node, void *context)
{
	if (node == NULL)
		return false;

	if (IsA(node, FuncExpr) &&
		!FUNC_EXPR_FROM_PG_PROC(((FuncExpr *) node)->function_from))
		return true;

	if (check_functions_in_node(node, plisql_func_is_user_defined, NULL))
		return true;

	if (IsA(node, SubLink) || IsA(node, SubPlan) ||
		IsA(node, AlternativeSubPlan) || IsA(node, CoerceToDomain))
		return true;

	return expression_tree_walker(node, plisql_expr_may_run_user_code,
								  context);
}

static void
plisql_param_eval_collection(ExprState *state, ExprEvalStep *op,
							 ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	Oid			pkgoid = op->d.cparam.pkgoid;
	PLiSQL_datum *datum;

	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;

	/* a package variable referenced from outside its package */
	if (OidIsValid(pkgoid))
		datum = get_package_datum_bydno(estate, pkgoid, dno);
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);
		datum = estate->datums[dno];
	}

	/*
	 * Hand out the authoritative collection itself, read-only.
	 *
	 * Not the elem[] cache in var->value: that is densified, so a collection
	 * holding a hole would report the wrong subscripts through it -- after a
	 * DELETE(2) on three elements, LAST is 3, but the cache would say 2.
	 *
	 * And not a copy of it either, which is what this did while mutation
	 * still reached the collection through a Param.  Copying made every
	 * "t(i)" O(n) and so every loop over a collection quadratic.  Mutation
	 * is now a statement that calls the runtime directly
	 * (exec_stmt_coll_method, exec_stmt_coll_assign), so the only things
	 * left reading a collection Param are COUNT, EXISTS, FIRST, LAST and
	 * coll(i) -- all read-only.  Nothing can mutate through this pointer,
	 * which is also why the read/write gate that used to be here is gone:
	 * the authoritative collection is never handed out writable at all, so
	 * there is no way for a failed expression to leave it half-updated.
	 *
	 * The borrowed pointer outlives the expression -- the object belongs to
	 * the variable, not to the eval context -- so no lifetime question
	 * arises from not copying.
	 *
	 * An atomically NULL collection stays NULL: it is a different value from
	 * an initialized empty one, and manufacturing an object here would erase
	 * the distinction every collection method depends on.
	 */
	*op->resvalue = plisql_collection_get_expanded_ro(datum_collection(estate, datum),
													  op->resnull);
}

static void
plisql_param_eval_var_transfer(ExprState *state, ExprEvalStep *op,
							   ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_var *var;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	Assert(dno >= 0 && dno < estate->ndatums);

	/* now we can access the target datum */
	var = (PLiSQL_var *) estate->datums[dno];
	Assert(var->dtype == PLISQL_DTYPE_VAR);

	/*
	 * If the variable's current value is a R/W expanded object, transfer its
	 * ownership into the expression execution context, then drop our own
	 * reference to the value by setting the variable to NULL.  That'll be
	 * overwritten (perhaps with this same object) when control comes back
	 * from the expression.
	 */
	if (!var->isnull &&
		VARATT_IS_EXTERNAL_EXPANDED_RW(DatumGetPointer(var->value)))
	{
		*op->resvalue = TransferExpandedObject(var->value,
											   get_eval_mcontext(estate));
		*op->resnull = false;

		var->value = (Datum) 0;
		var->isnull = true;
		var->freeval = false;

		/*
		 * The storage has been handed away wholesale, so no representation
		 * of it may survive here.  Unreachable for a migrated collection
		 * variable -- its value is a flat elem[], not an expanded R/W object
		 * -- but the invariant should hold by construction, not by argument.
		 */
		if (var->collection != NULL)
			plisql_var_collection_clear(var);
	}
	else
	{
		/*
		 * Otherwise we can pass the variable's value directly; we now know
		 * that MakeExpandedObjectReadOnly isn't needed.
		 */
		*op->resvalue = var->value;
		*op->resnull = var->isnull;
	}

	assert_ordinary_param_datum(var, op);
}

/*
 * plisql_param_eval_var		evaluation of EEOP_PARAM_CALLBACK step
 *
 * This is specialized to the case of DTYPE_VAR variables for which
 * we do not need to invoke MakeExpandedObjectReadOnly.
 */
static void
plisql_param_eval_var(ExprState *state, ExprEvalStep *op,
					  ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_var *var;
	Oid			pkgoid = op->d.cparam.pkgoid;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	if (OidIsValid(pkgoid))
	{
		var = (PLiSQL_var *) get_package_datum_bydno(estate, pkgoid, dno);
	}
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);

		/* now we can access the target datum */
		var = (PLiSQL_var *) estate->datums[dno];
	}
	Assert(var->dtype == PLISQL_DTYPE_VAR);

	/* inlined version of exec_eval_datum() */
	*op->resvalue = var->value;
	*op->resnull = var->isnull;

	assert_ordinary_param_datum(var, op);
}

/*
 * plisql_param_eval_var_ro		evaluation of EEOP_PARAM_CALLBACK step
 *
 * This is specialized to the case of DTYPE_VAR variables for which
 * we need to invoke MakeExpandedObjectReadOnly.
 */
static void
plisql_param_eval_var_ro(ExprState *state, ExprEvalStep *op,
						 ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_var *var;
	Oid			pkgoid = op->d.cparam.pkgoid;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	if (OidIsValid(pkgoid))
	{
		var = (PLiSQL_var *) get_package_datum_bydno(estate, pkgoid, dno);
	}
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);

		/* now we can access the target datum */
		var = (PLiSQL_var *) estate->datums[dno];
	}

	Assert(var->dtype == PLISQL_DTYPE_VAR);

	/*
	 * Inlined version of exec_eval_datum() ... and while we're at it, force
	 * expanded datums to read-only.  If the expression can call something
	 * that changes the variable, plisql_param_eval_copy is used instead.
	 */
	*op->resvalue = MakeExpandedObjectReadOnly(var->value,
											   var->isnull,
											   -1);
	*op->resnull = var->isnull;

	assert_ordinary_param_datum(var, op);
}

/*
 * plisql_param_eval_recfield		evaluation of EEOP_PARAM_CALLBACK step
 *
 * This is specialized to the case of DTYPE_RECFIELD variables, for which
 * we never need to invoke MakeExpandedObjectReadOnly.
 */
static void
plisql_param_eval_recfield(ExprState *state, ExprEvalStep *op,
						   ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_recfield *recfield;
	PLiSQL_rec *rec;
	ExpandedRecordHeader *erh;
	Oid			pkgoid = op->d.cparam.pkgoid;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	if (OidIsValid(pkgoid))
	{
		recfield = (PLiSQL_recfield *) get_package_datum_bydno(estate,
															   pkgoid, dno);
	}
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);

		/* now we can access the target datum */
		recfield = (PLiSQL_recfield *) estate->datums[dno];
	}

	Assert(recfield->dtype == PLISQL_DTYPE_RECFIELD);

	/* inline the relevant part of exec_eval_datum */
	if (OidIsValid(recfield->pkgoid))
		rec = (PLiSQL_rec *) get_package_datum_bydno(estate, pkgoid,
													 recfield->recparentno);
	else
		rec = (PLiSQL_rec *) (estate->datums[recfield->recparentno]);
	erh = rec->erh;

	/*
	 * If record variable is NULL, instantiate it if it has a named composite
	 * type, else complain.  (This won't change the logical state of the
	 * record: it's still NULL.)
	 */
	if (erh == NULL)
	{
		instantiate_empty_record_variable(estate, rec);
		erh = rec->erh;
	}

	/*
	 * Look up the field's properties if we have not already, or if the tuple
	 * descriptor ID changed since last time.
	 */
	if (unlikely(recfield->rectupledescid != erh->er_tupdesc_id))
	{
		if (!expanded_record_lookup_field(erh,
										  recfield->fieldname,
										  &recfield->finfo))
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_COLUMN),
					 errmsg("record \"%s\" has no field \"%s\"",
							rec->refname, recfield->fieldname)));
		recfield->rectupledescid = erh->er_tupdesc_id;
	}

	/* OK to fetch the field value. */
	*op->resvalue = expanded_record_get_field(erh,
											  recfield->finfo.fnumber,
											  op->resnull);

	/* safety check -- needed for, eg, record fields */
	if (unlikely(recfield->finfo.ftypeid != op->d.cparam.paramtype))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("type of parameter %d (%s) does not match that when preparing the plan (%s)",
						op->d.cparam.paramid,
						format_type_be(recfield->finfo.ftypeid),
						format_type_be(op->d.cparam.paramtype))));
}

/*
 * plisql_param_eval_generic		evaluation of EEOP_PARAM_CALLBACK step
 *
 * This handles all variable types, but assumes we do not need to invoke
 * MakeExpandedObjectReadOnly.
 */
static void
plisql_param_eval_generic(ExprState *state, ExprEvalStep *op,
						  ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_datum *datum;
	Oid			datumtype;
	int32		datumtypmod;
	Oid			pkgoid = op->d.cparam.pkgoid;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	if (OidIsValid(pkgoid))
	{
		datum = get_package_datum_bydno(estate, pkgoid, dno);
	}
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);
		/* now we can access the target datum */
		datum = estate->datums[dno];
	}

	/* fetch datum's value */
	exec_eval_datum(estate, datum,
					&datumtype, &datumtypmod,
					op->resvalue, op->resnull);

	/* safety check -- needed for, eg, record fields */
	if (unlikely(datumtype != op->d.cparam.paramtype))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("type of parameter %d (%s) does not match that when preparing the plan (%s)",
						op->d.cparam.paramid,
						format_type_be(datumtype),
						format_type_be(op->d.cparam.paramtype))));
}

/*
 * plisql_param_eval_generic_ro	evaluation of EEOP_PARAM_CALLBACK step
 *
 * This handles all variable types, but assumes we need to invoke
 * MakeExpandedObjectReadOnly (hence, variable must be of a varlena type).
 */
static void
plisql_param_eval_generic_ro(ExprState *state, ExprEvalStep *op,
							 ExprContext *econtext)
{
	ParamListInfo params;
	PLiSQL_execstate *estate;
	int			dno = op->d.cparam.paramid - 1;
	PLiSQL_datum *datum;
	Oid			datumtype;
	int32		datumtypmod;
	Oid			pkgoid = op->d.cparam.pkgoid;

	/* fetch back the hook data */
	params = econtext->ecxt_param_list_info;
	estate = (PLiSQL_execstate *) params->paramFetchArg;
	if (OidIsValid(pkgoid))
	{
		datum = get_package_datum_bydno(estate, pkgoid, dno);
	}
	else
	{
		Assert(dno >= 0 && dno < estate->ndatums);
		/* now we can access the target datum */
		datum = estate->datums[dno];
	}

	/* fetch datum's value */
	exec_eval_datum(estate, datum,
					&datumtype, &datumtypmod,
					op->resvalue, op->resnull);

	/* safety check -- needed for, eg, record fields */
	if (unlikely(datumtype != op->d.cparam.paramtype))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("type of parameter %d (%s) does not match that when preparing the plan (%s)",
						op->d.cparam.paramid,
						format_type_be(datumtype),
						format_type_be(op->d.cparam.paramtype))));

	/* force the value to read-only */
	*op->resvalue = MakeExpandedObjectReadOnly(*op->resvalue,
											   *op->resnull,
											   -1);
}


/*
 * exec_move_row			Move one tuple's values into a record or row
 *
 * tup and tupdesc may both be NULL if we're just assigning an indeterminate
 * composite NULL to the target.  Alternatively, can have tup be NULL and
 * tupdesc not NULL, in which case we assign a row of NULLs to the target.
 *
 * Since this uses the mcontext for workspace, caller should eventually call
 * exec_eval_cleanup to prevent long-term memory leaks.
 */
static void
exec_move_row(PLiSQL_execstate * estate,
			  PLiSQL_variable * target,
			  HeapTuple tup, TupleDesc tupdesc)
{
	ExpandedRecordHeader *newerh = NULL;

	/* One column with the whole object goes into the variable as it is */
	if (HeapTupleIsValid(tup) && is_whole_object(target, tupdesc))
	{
		Datum		value;
		bool		isnull;

		value = heap_getattr(tup, 1, tupdesc, &isnull);
		exec_assign_value(estate, (PLiSQL_datum *) target, value, isnull,
						  TupleDescAttr(tupdesc, 0)->atttypid,
						  TupleDescAttr(tupdesc, 0)->atttypmod);
		return;
	}

	/*
	 * If target is RECORD, we may be able to avoid field-by-field processing.
	 */
	if (target->dtype == PLISQL_DTYPE_REC)
	{
		PLiSQL_rec *rec = (PLiSQL_rec *) target;

		/*
		 * If we have no source tupdesc, just set the record variable to NULL.
		 * (If we have a source tupdesc but not a tuple, we'll set the
		 * variable to a row of nulls, instead.  This is odd perhaps, but
		 * backwards compatible.)
		 */
		if (tupdesc == NULL)
		{
			if (rec->datatype &&
				rec->datatype->typtype == TYPTYPE_DOMAIN)
			{
				/*
				 * If it's a composite domain, NULL might not be a legal
				 * value, so we instead need to make an empty expanded record
				 * and ensure that domain type checking gets done.  If there
				 * is already an expanded record, piggyback on its lookups.
				 */
				newerh = make_expanded_record_for_rec(estate, rec,
													  NULL, rec->erh);
				expanded_record_set_tuple(newerh, NULL, false, false);
				assign_record_var(estate, rec, newerh);
			}
			else
			{
				if (rec->datatype && plisql_type_has_constraints(rec->datatype))
					plisql_check_type_constraints(rec->datatype, (Datum) 0,
												  true, PLISQL_TARGET_VARIABLE,
												  rec->refname);

				/* Just clear it to NULL */
				if (rec->erh)
					DeleteExpandedObject(ExpandedRecordGetDatum(rec->erh));
				rec->erh = NULL;
				rec->lobs = NULL;
			}
			return;
		}

		/*
		 * Build a new expanded record with appropriate tupdesc.
		 */
		newerh = make_expanded_record_for_rec(estate, rec, tupdesc, NULL);

		/*
		 * If the rowtypes match, or if we have no tuple anyway, we can
		 * complete the assignment without field-by-field processing.
		 *
		 * The tests here are ordered more or less in order of cheapness.  We
		 * can easily detect it will work if the target is declared RECORD or
		 * has the same typeid as the source.  But when assigning from a query
		 * result, it's common to have a source tupdesc that's labeled RECORD
		 * but is actually physically compatible with a named-composite-type
		 * target, so it's worth spending extra cycles to check for that.
		 */
		if (record_accepts_type(rec, tupdesc->tdtypeid, tupdesc->tdtypmod) ||
			!HeapTupleIsValid(tup) ||
			compatible_tupdescs(tupdesc, expanded_record_get_tupdesc(newerh)))
		{
			if (!HeapTupleIsValid(tup))
			{
				/* No data, so force the record into all-nulls state */
				deconstruct_expanded_record(newerh);
			}
			else
			{
				/* No coercion is needed, so just assign the row value */
				expanded_record_set_tuple(newerh, tup, true, !estate->atomic);
			}

			/* Complete the assignment */
			assign_record_var(estate, rec, newerh);

			return;
		}
	}

	/*
	 * Otherwise, deconstruct the tuple and do field-by-field assignment,
	 * using exec_move_row_from_fields.
	 */
	if (tupdesc && HeapTupleIsValid(tup))
	{
		int			td_natts = tupdesc->natts;
		Datum	   *values;
		bool	   *nulls;
		Datum		values_local[64];
		bool		nulls_local[64];

		/*
		 * Need workspace arrays.  If td_natts is small enough, use local
		 * arrays to save doing a palloc.  Even if it's not small, we can
		 * allocate both the Datum and isnull arrays in one palloc chunk.
		 */
		if (td_natts <= lengthof(values_local))
		{
			values = values_local;
			nulls = nulls_local;
		}
		else
		{
			char	   *chunk;

			chunk = eval_mcontext_alloc(estate,
										td_natts * (sizeof(Datum) + sizeof(bool)));
			values = (Datum *) chunk;
			nulls = (bool *) (chunk + td_natts * sizeof(Datum));
		}

		heap_deform_tuple(tup, tupdesc, values, nulls);

		exec_move_row_from_fields(estate, target, newerh,
								  values, nulls, tupdesc);
	}
	else
	{
		/*
		 * Assign all-nulls.
		 */
		exec_move_row_from_fields(estate, target, newerh,
								  NULL, NULL, NULL);
	}
}

/*
 * Verify that a PLiSQL_rec's rectypeid is up-to-date.
 */
static void
revalidate_rectypeid(PLiSQL_rec * rec)
{
	PLiSQL_type *typ = rec->datatype;
	TypeCacheEntry *typentry;

	if (rec->rectypeid == RECORDOID)
		return;					/* it's RECORD, so nothing to do */
	Assert(typ != NULL);
	if (typ->tcache &&
		typ->tcache->tupDesc_identifier == typ->tupdesc_id)
	{
		/*
		 * Although *typ is known up-to-date, it's possible that rectypeid
		 * isn't, because *rec is cloned during each function startup from a
		 * copy that we don't have a good way to update.  Hence, forcibly fix
		 * rectypeid before returning.
		 */
		rec->rectypeid = typ->typoid;
		return;
	}

	/*
	 * typcache entry has suffered invalidation, so re-look-up the type name
	 * if possible, and then recheck the type OID.  If we don't have a
	 * TypeName, then we just have to soldier on with the OID we've got.
	 */
	if (typ->origtypname != NULL)
	{
		/* this bit should match parse_datatype() in pl_gram.y */
		typenameTypeIdAndMod(NULL, typ->origtypname,
							 &typ->typoid,
							 &typ->atttypmod);
	}

	/* this bit should match build_datatype() in pl_comp.c */
	typentry = lookup_type_cache(typ->typoid,
								 TYPECACHE_TUPDESC |
								 TYPECACHE_DOMAIN_BASE_INFO);
	if (typentry->typtype == TYPTYPE_DOMAIN)
		typentry = lookup_type_cache(typentry->domainBaseType,
									 TYPECACHE_TUPDESC);
	if (typentry->tupDesc == NULL)
	{
		/*
		 * If we get here, user tried to replace a composite type with a
		 * non-composite one.  We're not gonna support that.
		 */
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("type %s is not composite",
						format_type_be(typ->typoid))));
	}

	/*
	 * Update tcache and tupdesc_id.  Since we don't support changing to a
	 * non-composite type, none of the rest of *typ needs to change.
	 */
	typ->tcache = typentry;
	typ->tupdesc_id = typentry->tupDesc_identifier;

	/*
	 * Update *rec, too.  (We'll deal with subsidiary RECFIELDs as needed.)
	 */
	rec->rectypeid = typ->typoid;
}

/*
 * Does a variable of type RECORD have a known list of fields nevertheless?
 * That is so if its type is from a "TYPE ... IS RECORD" declaration, or
 * cursor%ROWTYPE.
 */
static bool
record_has_declared_fields(PLiSQL_rec * rec)
{
	return rec->rectypeid == RECORDOID && rec->datatype != NULL &&
		rec->datatype->atttypmod >= 0;
}

/*
 * Can a record variable take a tuple of the given type as it is?
 *
 * rec->rectypeid must be up-to-date, see revalidate_rectypeid().
 */
static bool
record_accepts_type(PLiSQL_rec * rec, Oid typeid, int32 typmod)
{
	if (rec->rectypeid != RECORDOID)
		return rec->rectypeid == typeid;
	if (record_has_declared_fields(rec))
		return typeid == RECORDOID && typmod == rec->datatype->atttypmod;
	return true;
}

/*
 * An assignment to a record with declared fields has another number of values.
 * They are matched by position, so there is no way to make sense of that.
 */
static void
check_field_count(PLiSQL_rec * rec, TupleDesc fields, TupleDesc source)
{
	int			nsource = 0;

	for (int i = 0; i < source->natts; i++)
		if (!TupleDescAttr(source, i)->attisdropped)
			nsource++;

	if (nsource != fields->natts)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("number of source and target fields in assignment does not match"),
				 errdetail("Record \"%s\" has %d fields, but the source has %d.",
						   rec->refname, fields->natts, nsource)));
}

/*
 * A ROWID or UROWID variable takes the value of one column, which has to be a
 * ROWID or a string.
 */
static void
check_rowid_source(PLiSQL_execstate * estate, PLiSQL_row * row,
				   TupleDesc tupdesc)
{
	PLiSQL_var *var;
	int			ncolumns = 0;
	Oid			coltype = InvalidOid;
	Oid			vartype;

	if (OidIsValid(row->pkgoid))
		var = (PLiSQL_var *) get_package_datum_bydno(estate, row->pkgoid,
													 row->varnos[0]);
	else
		var = (PLiSQL_var *) estate->datums[row->varnos[0]];
	if (var->dtype != PLISQL_DTYPE_VAR)
		return;
	vartype = getBaseType(var->datatype->typoid);
	if (vartype != ROWIDOID && vartype != UROWIDOID)
		return;

	for (int i = 0; i < tupdesc->natts; i++)
	{
		if (TupleDescAttr(tupdesc, i)->attisdropped)
			continue;
		ncolumns++;
		coltype = getBaseType(TupleDescAttr(tupdesc, i)->atttypid);
	}
	if (ncolumns != 1)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("number of source and target fields in assignment does not match"),
				 errdetail("Variable \"%s\" takes one value, but the source has %d.",
						   var->refname, ncolumns)));
	if (coltype != ROWIDOID && coltype != UROWIDOID && coltype != UNKNOWNOID &&
		TypeCategory(coltype) != TYPCATEGORY_STRING)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("cannot assign a value of type %s to variable \"%s\" of type %s",
						format_type_be(coltype), var->refname,
						format_type_be(vartype))));
}

/*
 * Build an expanded record object suitable for assignment to "rec".
 *
 * Caller must supply either a source tuple descriptor or a source expanded
 * record (not both).  If the record variable has declared type RECORD, without
 * declared fields, it'll adopt the source's rowtype.  Even if it doesn't, we
 * may be able to piggyback on a source expanded record to save a typcache
 * lookup.
 *
 * Caller must fill the object with data, then do assign_record_var().
 *
 * The new record is initially put into the mcontext, so it will be cleaned up
 * if we fail before reaching assign_record_var().
 */
static ExpandedRecordHeader *
make_expanded_record_for_rec(PLiSQL_execstate * estate,
							 PLiSQL_rec * rec,
							 TupleDesc srctupdesc,
							 ExpandedRecordHeader *srcerh)
{
	ExpandedRecordHeader *newerh;
	MemoryContext mcontext = get_eval_mcontext(estate);

	mcontext = plisql_get_relevantContext(rec->pkgoid, mcontext);

	if (rec->rectypeid != RECORDOID)
	{
		/*
		 * Make sure rec->rectypeid is up-to-date before using it.
		 */
		revalidate_rectypeid(rec);

		/*
		 * New record must be of desired type, but maybe srcerh has already
		 * done all the same lookups.
		 */
		if (srcerh && rec->rectypeid == srcerh->er_decltypeid)
			newerh = make_expanded_record_from_exprecord(srcerh,
														 mcontext);
		else
			newerh = make_expanded_record_from_typeid(rec->rectypeid, -1,
													  mcontext);
	}
	else if (record_has_declared_fields(rec))
	{
		if (srcerh && !ExpandedRecordIsDomain(srcerh) &&
			record_accepts_type(rec, srcerh->er_typeid, srcerh->er_typmod))
			newerh = make_expanded_record_from_exprecord(srcerh,
														 mcontext);
		else
			newerh = make_expanded_record_from_typeid(RECORDOID,
													  rec->datatype->atttypmod,
													  mcontext);
	}
	else
	{
		/*
		 * We'll adopt the input tupdesc.  We can still use
		 * make_expanded_record_from_exprecord, if srcerh isn't a composite
		 * domain.  (If it is, we effectively adopt its base type.)
		 */
		if (srcerh && !ExpandedRecordIsDomain(srcerh))
			newerh = make_expanded_record_from_exprecord(srcerh,
														 mcontext);
		else
		{
			if (!srctupdesc)
				srctupdesc = expanded_record_get_tupdesc(srcerh);
			newerh = make_expanded_record_from_tupdesc(srctupdesc,
													   mcontext);
		}
	}

	return newerh;
}

/*
 * exec_move_row_from_fields	Move arrays of field values into a record or row
 *
 * When assigning to a record, the caller must have already created a suitable
 * new expanded record object, newerh.  Pass NULL when assigning to a row.
 *
 * tupdesc describes the input row, which might have different column
 * types and/or different dropped-column positions than the target.
 * values/nulls/tupdesc can all be NULL if we just want to assign nulls to
 * all fields of the record or row.
 *
 * Since this uses the mcontext for workspace, caller should eventually call
 * exec_eval_cleanup to prevent long-term memory leaks.
 */
static void
exec_move_row_from_fields(PLiSQL_execstate * estate,
						  PLiSQL_variable * target,
						  ExpandedRecordHeader *newerh,
						  Datum *values, bool *nulls,
						  TupleDesc tupdesc)
{
	int			td_natts = tupdesc ? tupdesc->natts : 0;
	int			fnum;
	int			anum;
	int			strict_multiassignment_level = 0;

	/*
	 * The extra check strict strict_multi_assignment can be active, only when
	 * input tupdesc is specified.
	 */
	if (tupdesc != NULL)
	{
		if (plisql_extra_errors & PLISQL_XCHECK_STRICTMULTIASSIGNMENT)
			strict_multiassignment_level = ERROR;
		else if (plisql_extra_warnings & PLISQL_XCHECK_STRICTMULTIASSIGNMENT)
			strict_multiassignment_level = WARNING;
	}

	/* Handle RECORD-target case */
	if (target->dtype == PLISQL_DTYPE_REC)
	{
		PLiSQL_rec *rec = (PLiSQL_rec *) target;
		TupleDesc	var_tupdesc;
		Datum		newvalues_local[64];
		bool		newnulls_local[64];

		Assert(newerh != NULL); /* caller must have built new object */

		var_tupdesc = expanded_record_get_tupdesc(newerh);
		if (tupdesc != NULL && record_has_declared_fields(rec))
			check_field_count(rec, var_tupdesc, tupdesc);

		/*
		 * Coerce field values if needed.  This might involve dealing with
		 * different sets of dropped columns and/or coercing individual column
		 * types.  That's sort of a pain, but historically plisql has allowed
		 * it, so we preserve the behavior.  However, it's worth a quick check
		 * to see if the tupdescs are identical.  (Since expandedrecord.c
		 * prefers to use refcounted tupdescs from the typcache, expanded
		 * records with the same rowtype will have pointer-equal tupdescs.)
		 */
		if (var_tupdesc != tupdesc)
		{
			int			vtd_natts = var_tupdesc->natts;
			Datum	   *newvalues;
			bool	   *newnulls;

			/*
			 * Need workspace arrays.  If vtd_natts is small enough, use local
			 * arrays to save doing a palloc.  Even if it's not small, we can
			 * allocate both the Datum and isnull arrays in one palloc chunk.
			 */
			if (vtd_natts <= lengthof(newvalues_local))
			{
				newvalues = newvalues_local;
				newnulls = newnulls_local;
			}
			else
			{
				char	   *chunk;

				chunk = eval_mcontext_alloc(estate,
											vtd_natts * (sizeof(Datum) + sizeof(bool)));
				newvalues = (Datum *) chunk;
				newnulls = (bool *) (chunk + vtd_natts * sizeof(Datum));
			}

			/* Walk over destination columns */
			anum = 0;
			for (fnum = 0; fnum < vtd_natts; fnum++)
			{
				Form_pg_attribute attr = TupleDescAttr(var_tupdesc, fnum);
				Datum		value;
				bool		isnull;
				Oid			valtype;
				int32		valtypmod;

				if (attr->attisdropped)
				{
					/* expanded_record_set_fields should ignore this column */
					continue;	/* skip dropped column in record */
				}

				while (anum < td_natts &&
					   TupleDescAttr(tupdesc, anum)->attisdropped)
					anum++;		/* skip dropped column in tuple */

				if (anum < td_natts)
				{
					value = values[anum];
					isnull = nulls[anum];

					valtype = TupleDescAttr(tupdesc, anum)->atttypid;
					valtypmod = TupleDescAttr(tupdesc, anum)->atttypmod;

					anum++;
				}
				else
				{
					/* no source for destination column */
					value = (Datum) 0;
					isnull = true;
					valtype = UNKNOWNOID;
					valtypmod = -1;

					/* When source value is missing */
					if (strict_multiassignment_level)
						ereport(strict_multiassignment_level,
								(errcode(ERRCODE_DATATYPE_MISMATCH),
								 errmsg("number of source and target fields in assignment does not match"),
						/* translator: %s represents a name of an extra check */
								 errdetail("%s check of %s is active.",
										   "strict_multi_assignment",
										   strict_multiassignment_level == ERROR ? "extra_errors" :
										   "extra_warnings"),
								 errhint("Make sure the query returns the exact list of columns.")));
				}

				/* Cast the new value to the right type, if needed. */
				newvalues[fnum] = exec_cast_value(estate,
												  value,
												  &isnull,
												  valtype,
												  valtypmod,
												  attr->atttypid,
												  attr->atttypmod);
				newnulls[fnum] = isnull;
			}

			/*
			 * When strict_multiassignment extra check is active, then ensure
			 * there are no unassigned source attributes.
			 */
			if (strict_multiassignment_level && anum < td_natts)
			{
				/* skip dropped columns in the source descriptor */
				while (anum < td_natts &&
					   TupleDescAttr(tupdesc, anum)->attisdropped)
					anum++;

				if (anum < td_natts)
					ereport(strict_multiassignment_level,
							(errcode(ERRCODE_DATATYPE_MISMATCH),
							 errmsg("number of source and target fields in assignment does not match"),
					/* translator: %s represents a name of an extra check */
							 errdetail("%s check of %s is active.",
									   "strict_multi_assignment",
									   strict_multiassignment_level == ERROR ? "extra_errors" :
									   "extra_warnings"),
							 errhint("Make sure the query returns the exact list of columns.")));
			}

			values = newvalues;
			nulls = newnulls;
		}

		/* Insert the coerced field values into the new expanded record */
		expanded_record_set_fields(newerh, values, nulls, !estate->atomic);

		/* Complete the assignment */
		assign_record_var(estate, rec, newerh);

		return;
	}

	/* newerh should not have been passed in non-RECORD cases */
	Assert(newerh == NULL);

	/*
	 * For a row, we assign the individual field values to the variables the
	 * row points to.
	 *
	 * NOTE: both this code and the record code above silently ignore extra
	 * columns in the source and assume NULL for missing columns.  This is
	 * pretty dubious but it's the historical behavior.
	 *
	 * If we have no input data at all, we'll assign NULL to all columns of
	 * the row variable.
	 */
	if (target->dtype == PLISQL_DTYPE_ROW)
	{
		PLiSQL_row *row = (PLiSQL_row *) target;

		if (row->nfields == 1 && tupdesc != NULL)
			check_rowid_source(estate, row, tupdesc);

		anum = 0;
		for (fnum = 0; fnum < row->nfields; fnum++)
		{
			PLiSQL_var *var;
			Datum		value;
			bool		isnull;
			Oid			valtype;
			int32		valtypmod;

			if (OidIsValid(row->pkgoid))
				var = (PLiSQL_var *) get_package_datum_bydno(estate, row->pkgoid,
																   row->varnos[fnum]);
			else
				var = (PLiSQL_var *) estate->datums[row->varnos[fnum]];

			while (anum < td_natts &&
				   TupleDescAttr(tupdesc, anum)->attisdropped)
				anum++;			/* skip dropped column in tuple */

			if (fnum == 0 && row->first_is_done)
			{
				anum++;
				continue;
			}

			if (anum < td_natts)
			{
				value = values[anum];
				isnull = nulls[anum];
				valtype = TupleDescAttr(tupdesc, anum)->atttypid;
				valtypmod = TupleDescAttr(tupdesc, anum)->atttypmod;
				anum++;
			}
			else
			{
				/* no source for destination column */
				value = (Datum) 0;
				isnull = true;
				valtype = UNKNOWNOID;
				valtypmod = -1;

				if (strict_multiassignment_level)
					ereport(strict_multiassignment_level,
							(errcode(ERRCODE_DATATYPE_MISMATCH),
							 errmsg("number of source and target fields in assignment does not match"),
					/* translator: %s represents a name of an extra check */
							 errdetail("%s check of %s is active.",
									   "strict_multi_assignment",
									   strict_multiassignment_level == ERROR ? "extra_errors" :
									   "extra_warnings"),
							 errhint("Make sure the query returns the exact list of columns.")));
			}

			/* only a call hands over the holes of a sparse collection */
			if (!isnull && !row->is_call_args && type_is_array_domain(valtype) &&
				plisql_datum_collection((PLiSQL_datum *) var) != NULL)
				value = plisql_collection_array_densify(value);

			exec_assign_value(estate, (PLiSQL_datum *) var,
							  value, isnull, valtype, valtypmod);
		}

		/*
		 * When strict_multiassignment extra check is active, ensure there are
		 * no unassigned source attributes.
		 */
		if (strict_multiassignment_level && anum < td_natts)
		{
			while (anum < td_natts &&
				   TupleDescAttr(tupdesc, anum)->attisdropped)
				anum++;			/* skip dropped column in tuple */

			if (anum < td_natts)
				ereport(strict_multiassignment_level,
						(errcode(ERRCODE_DATATYPE_MISMATCH),
						 errmsg("number of source and target fields in assignment does not match"),
				/* translator: %s represents a name of an extra check */
						 errdetail("%s check of %s is active.",
								   "strict_multi_assignment",
								   strict_multiassignment_level == ERROR ? "extra_errors" :
								   "extra_warnings"),
						 errhint("Make sure the query returns the exact list of columns.")));
		}

		return;
	}

	elog(ERROR, "unsupported target type: %d", target->dtype);
}

/*
 * compatible_tupdescs: detect whether two tupdescs are physically compatible
 *
 * TRUE indicates that a tuple satisfying src_tupdesc can be used directly as
 * a value for a composite variable using dst_tupdesc.
 */
static bool
compatible_tupdescs(TupleDesc src_tupdesc, TupleDesc dst_tupdesc)
{
	int			i;

	/* Possibly we could allow src_tupdesc to have extra columns? */
	if (dst_tupdesc->natts != src_tupdesc->natts)
		return false;

	for (i = 0; i < dst_tupdesc->natts; i++)
	{
		Form_pg_attribute dattr = TupleDescAttr(dst_tupdesc, i);
		Form_pg_attribute sattr = TupleDescAttr(src_tupdesc, i);

		if (dattr->attisdropped != sattr->attisdropped)
			return false;
		if (!dattr->attisdropped)
		{
			/* Normal columns must match by type and typmod */
			if (dattr->atttypid != sattr->atttypid ||
				(dattr->atttypmod >= 0 &&
				 dattr->atttypmod != sattr->atttypmod))
				return false;
		}
		else
		{
			/* Dropped columns are OK as long as length/alignment match */
			if (dattr->attlen != sattr->attlen ||
				dattr->attalign != sattr->attalign)
				return false;
		}
	}
	return true;
}

/* ----------
 * make_tuple_from_row		Make a tuple from the values of a row object
 *
 * A NULL return indicates rowtype mismatch; caller must raise suitable error
 *
 * The result tuple is freshly palloc'd in caller's context.  Some junk
 * may be left behind in eval_mcontext, too.
 * ----------
 */
static HeapTuple
make_tuple_from_row(PLiSQL_execstate * estate,
					PLiSQL_row * row,
					TupleDesc tupdesc)
{
	int			natts = tupdesc->natts;
	HeapTuple	tuple;
	Datum	   *dvalues;
	bool	   *nulls;
	int			i;

	if (natts != row->nfields)
		return NULL;

	dvalues = (Datum *) eval_mcontext_alloc0(estate, natts * sizeof(Datum));
	nulls = (bool *) eval_mcontext_alloc(estate, natts * sizeof(bool));

	for (i = 0; i < natts; i++)
	{
		Oid			fieldtypeid;
		int32		fieldtypmod;

		if (TupleDescAttr(tupdesc, i)->attisdropped)
		{
			nulls[i] = true;	/* leave the column as null */
			continue;
		}

		exec_eval_datum(estate, estate->datums[row->varnos[i]],
						&fieldtypeid, &fieldtypmod,
						&dvalues[i], &nulls[i]);
		if (fieldtypeid != TupleDescAttr(tupdesc, i)->atttypid)
			return NULL;
		/* XXX should we insist on typmod match, too? */
	}

	tuple = heap_form_tuple(tupdesc, dvalues, nulls);

	return tuple;
}

/*
 * deconstruct_composite_datum		extract tuple+tupdesc from composite Datum
 *
 * The caller must supply a HeapTupleData variable, in which we set up a
 * tuple header pointing to the composite datum's body.  To make the tuple
 * value outlive that variable, caller would need to apply heap_copytuple...
 * but current callers only need a short-lived tuple value anyway.
 *
 * Returns a pointer to the TupleDesc of the datum's rowtype.
 * Caller is responsible for calling ReleaseTupleDesc when done with it.
 *
 * Note: it's caller's responsibility to be sure value is of composite type.
 * Also, best to call this in a short-lived context, as it might leak memory.
 */
static TupleDesc
deconstruct_composite_datum(Datum value, HeapTupleData *tmptup)
{
	HeapTupleHeader td;
	TupleDesc	tupdesc;
	Oid			tupType;
	int32		tupTypmod;

	/* Get tuple body (note this could involve detoasting) */
	td = DatumGetHeapTupleHeader(value);

	/* Build a temporary HeapTuple control structure */
	tmptup->t_len = HeapTupleHeaderGetDatumLength(td);
	ItemPointerSetInvalid(&(tmptup->t_self));
	tmptup->t_tableOid = InvalidOid;
	tmptup->t_data = td;

	/* Extract rowtype info and find a tupdesc */
	tupType = HeapTupleHeaderGetTypeId(td);
	tupTypmod = HeapTupleHeaderGetTypMod(td);
	tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);

	/*
	 * The tuple might have a different version than the tupledesc. We could
	 * check this in all callers instead, but duplicating the check doesn't
	 * make a whole lot of sense.
	 *
	 * XXX: It'd be much better if we had a core API that wrapped all this,
	 * there are many copies of this around our tree and extensions.
	 */
	if (HeapTupleHeaderIsVersionedDatum(td))
		heap_datum_check(td, tupdesc);

	return tupdesc;
}

/*
 * Verify that the tuple held by srcerh may be copied directly into dsterh.
 *
 * It's possible that the tupledescs for the source and target have been built
 * at different times. If so, check if they're incompatible - in that case we
 * have no choice but to error out.
 *
 * XXX: It'd be nicer to do this in the ERH layer, but that'd require a few
 * more changes and would make it harder to emit a somewhat understandable
 * error message.
 */
static void
check_record_tupdescs_match(ExpandedRecordHeader *srcerh, ExpandedRecordHeader *dsterh)
{
	Assert(srcerh->er_typeid == dsterh->er_typeid);

	/* very common fastpath */
	if (srcerh->er_tupdesc_id == dsterh->er_tupdesc_id)
		return;

	/*
	 * Note that we intentionally don't use equalTupleDescs() here, since that
	 * flags even harmless differences between the descriptors.
	 */
	if (!compatible_tupdescs(expanded_record_get_tupdesc(srcerh),
							 expanded_record_get_tupdesc(dsterh)))
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("assigned value is incompatible with the variable's type"),
				errdetail("A variable can retain the type definition established when it was first used."));
}

/*
 * exec_move_row_from_datum		Move a composite Datum into a record or row
 *
 * This is equivalent to deconstruct_composite_datum() followed by
 * exec_move_row(), but we can optimize things if the Datum is an
 * expanded-record reference.
 *
 * Note: it's caller's responsibility to be sure value is of composite type.
 */
static void
exec_move_row_from_datum(PLiSQL_execstate * estate,
						 PLiSQL_variable * target,
						 Datum value)
{
	/* Check to see if source is an expanded record */
	if (VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(value)))
	{
		ExpandedRecordHeader *erh = (ExpandedRecordHeader *) DatumGetEOHP(value);
		ExpandedRecordHeader *newerh = NULL;

		Assert(erh->er_magic == ER_MAGIC);

		/* These cases apply if the target is record not row... */
		if (target->dtype == PLISQL_DTYPE_REC)
		{
			PLiSQL_rec *rec = (PLiSQL_rec *) target;

			/*
			 * If it's the same record already stored in the variable, do
			 * nothing.  This would happen only in silly cases like "r := r",
			 * but we need some check to avoid possibly freeing the variable's
			 * live value below.  Note that this applies even if what we have
			 * is a R/O pointer.
			 */
			if (erh == rec->erh)
				return;

			/*
			 * Make sure rec->rectypeid is up-to-date before using it.
			 */
			revalidate_rectypeid(rec);

			/*
			 * If we have a R/W pointer, we're allowed to just commandeer
			 * ownership of the expanded record.  If it's of the right type to
			 * put into the record variable, do that.  (Note we don't accept
			 * an expanded record of a composite-domain type as a RECORD
			 * value.  We'll treat it as the base composite type instead;
			 * compare logic in make_expanded_record_for_rec.)
			 */
			if (VARATT_IS_EXTERNAL_EXPANDED_RW(DatumGetPointer(value)) &&
				(rec->rectypeid == RECORDOID ?
				 (!ExpandedRecordIsDomain(erh) &&
				  record_accepts_type(rec, erh->er_typeid, erh->er_typmod)) :
				 rec->rectypeid == erh->er_decltypeid))
			{
				assign_record_var(estate, rec, erh);
				return;
			}

			/*
			 * If we already have an expanded record object in the target
			 * variable, and the source record contains a valid tuple
			 * representation with the right rowtype, then we can skip making
			 * a new expanded record and just assign the tuple with
			 * expanded_record_set_tuple.  (We can't do the equivalent if we
			 * have to do field-by-field assignment, since that wouldn't be
			 * atomic if there's an error.)  We consider that there's a
			 * rowtype match only if it's the same named composite type or
			 * same registered rowtype; checking for matches of anonymous
			 * rowtypes would be more expensive than this is worth.
			 */
			if (rec->erh &&
				(erh->flags & ER_FLAG_FVALUE_VALID) &&
				erh->er_typeid == rec->erh->er_typeid &&
				(erh->er_typeid != RECORDOID ||
				 (erh->er_typmod == rec->erh->er_typmod &&
				  erh->er_typmod >= 0)))
			{
				/*
				 * Check if the tuple descriptors are compatible. It may seem
				 * tempting to just not enter the surrounding "if" if the
				 * er_tupdesc_id doesn't match, but the fieldwise-assignment
				 * path differs behaviorally, due to not copying the ctid
				 * along. As the er_tupdesc_id can increment due to
				 * invalidation processing, that would lead to unpredictable
				 * behavior.
				 */
				check_record_tupdescs_match(erh, rec->erh);
				expanded_record_set_tuple(rec->erh, erh->fvalue,
										  true, !estate->atomic);
				return;
			}

			/*
			 * Otherwise we're gonna need a new expanded record object.  Make
			 * it here in hopes of piggybacking on the source object's
			 * previous typcache lookup.
			 */
			newerh = make_expanded_record_for_rec(estate, rec, NULL, erh);

			/*
			 * If the expanded record contains a valid tuple representation,
			 * and we don't need rowtype conversion, then just copying the
			 * tuple is probably faster than field-by-field processing.  (This
			 * isn't duplicative of the previous check, since here we will
			 * catch the case where the record variable was previously empty.)
			 */
			if ((erh->flags & ER_FLAG_FVALUE_VALID) &&
				record_accepts_type(rec, erh->er_typeid, erh->er_typmod))
			{
				/* check comment above previous call */
				check_record_tupdescs_match(erh, newerh);
				expanded_record_set_tuple(newerh, erh->fvalue,
										  true, !estate->atomic);
				assign_record_var(estate, rec, newerh);
				return;
			}

			/*
			 * Need to special-case empty source record, else code below would
			 * leak newerh.
			 */
			if (ExpandedRecordIsEmpty(erh))
			{
				/* Set newerh to a row of NULLs */
				deconstruct_expanded_record(newerh);
				assign_record_var(estate, rec, newerh);
				return;
			}
		}						/* end of record-target-only cases */

		/*
		 * If the source expanded record is empty, we should treat that like a
		 * NULL tuple value.  (We're unlikely to see such a case, but we must
		 * check this; deconstruct_expanded_record would cause a change of
		 * logical state, which is not OK.)
		 */
		if (ExpandedRecordIsEmpty(erh))
		{
			exec_move_row(estate, target, NULL,
						  expanded_record_get_tupdesc(erh));
			return;
		}

		/*
		 * Otherwise, ensure that the source record is deconstructed, and
		 * assign from its field values.
		 */
		deconstruct_expanded_record(erh);
		exec_move_row_from_fields(estate, target, newerh,
								  erh->dvalues, erh->dnulls,
								  expanded_record_get_tupdesc(erh));
	}
	else
	{
		/*
		 * Nope, we've got a plain composite Datum.  Deconstruct it; but we
		 * don't use deconstruct_composite_datum(), because we may be able to
		 * skip calling lookup_rowtype_tupdesc().
		 */
		HeapTupleHeader td;
		HeapTupleData tmptup;
		Oid			tupType;
		int32		tupTypmod;
		TupleDesc	tupdesc;
		MemoryContext oldcontext;

		/* Ensure that any detoasted data winds up in the eval_mcontext */
		oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
		/* Get tuple body (note this could involve detoasting) */
		td = DatumGetHeapTupleHeader(value);
		MemoryContextSwitchTo(oldcontext);

		/* Build a temporary HeapTuple control structure */
		tmptup.t_len = HeapTupleHeaderGetDatumLength(td);
		ItemPointerSetInvalid(&(tmptup.t_self));
		tmptup.t_tableOid = InvalidOid;
		tmptup.t_data = td;

		/* Extract rowtype info */
		tupType = HeapTupleHeaderGetTypeId(td);
		tupTypmod = HeapTupleHeaderGetTypMod(td);

		/* Now, if the target is record not row, maybe we can optimize ... */
		if (target->dtype == PLISQL_DTYPE_REC)
		{
			PLiSQL_rec *rec = (PLiSQL_rec *) target;

			/*
			 * If we already have an expanded record object in the target
			 * variable, and the source datum has a matching rowtype, then we
			 * can skip making a new expanded record and just assign the tuple
			 * with expanded_record_set_tuple.  We consider that there's a
			 * rowtype match only if it's the same named composite type or
			 * same registered rowtype.  (Checking to reject an anonymous
			 * rowtype here should be redundant, but let's be safe.)
			 */
			if (rec->erh &&
				tupType == rec->erh->er_typeid &&
				(tupType != RECORDOID ||
				 (tupTypmod == rec->erh->er_typmod &&
				  tupTypmod >= 0)))
			{
				expanded_record_set_tuple(rec->erh, &tmptup,
										  true, !estate->atomic);
				return;
			}

			/*
			 * If the source datum has a rowtype compatible with the target
			 * variable, just build a new expanded record and assign the tuple
			 * into it.  Using make_expanded_record_from_typeid() here saves
			 * one typcache lookup compared to the code below.
			 */
			if (record_accepts_type(rec, tupType, tupTypmod))
			{
				ExpandedRecordHeader *newerh;
				MemoryContext mcontext = plisql_get_relevantContext(rec->pkgoid,
																	get_eval_mcontext(estate));

				newerh = make_expanded_record_from_typeid(tupType, tupTypmod,
														  mcontext);
				expanded_record_set_tuple(newerh, &tmptup,
										  true, !estate->atomic);
				assign_record_var(estate, rec, newerh);
				return;
			}

			/*
			 * Otherwise, we're going to need conversion, so fall through to
			 * do it the hard way.
			 */
		}

		/*
		 * ROW target, or unoptimizable RECORD target, so we have to expend a
		 * lookup to obtain the source datum's tupdesc.
		 */
		tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);

		/* Do the move */
		exec_move_row(estate, target, &tmptup, tupdesc);

		/* Release tupdesc usage count */
		ReleaseTupleDesc(tupdesc);
	}
}

/*
 * If we have not created an expanded record to hold the record variable's
 * value, do so.  The expanded record will be "empty", so this does not
 * change the logical state of the record variable: it's still NULL.
 * However, now we'll have a tupdesc with which we can e.g. look up fields.
 */
static void
instantiate_empty_record_variable(PLiSQL_execstate * estate, PLiSQL_rec * rec)
{
	MemoryContext mc;

	Assert(rec->erh == NULL);	/* else caller error */

	/* If declared type is RECORD, check for a known structure via typmod */
	if (rec->rectypeid == RECORDOID)
	{
		if (rec->datatype != NULL && rec->datatype->atttypmod >= 0)
		{
			/*
			 * This record was declared as a package-defined record type whose
			 * structure was registered via BlessTupleDesc.  Look up the
			 * TupleDesc by typmod and use it to create the expanded record.
			 */
			TupleDesc	tupdesc;

			tupdesc = lookup_rowtype_tupdesc_noerror(RECORDOID,
													 rec->datatype->atttypmod,
													 true);
			if (tupdesc != NULL)
			{
				mc = plisql_datum_context(estate, (PLiSQL_datum *) rec);
				rec->erh = make_expanded_record_from_tupdesc(tupdesc, mc);
				ReleaseTupleDesc(tupdesc);
				return;
			}
		}
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("record \"%s\" is not assigned yet", rec->refname),
				 errdetail("The tuple structure of a not-yet-assigned record is indeterminate.")));
	}

	/* Make sure rec->rectypeid is up-to-date before using it */
	revalidate_rectypeid(rec);

	/* OK, do it */
	mc = plisql_datum_context(estate, (PLiSQL_datum *) rec);
	rec->erh = make_expanded_record_from_typeid(rec->rectypeid, -1,
												mc);
}

/* ----------
 * convert_value_to_string			Convert a non-null Datum to C string
 *
 * Note: the result is in the estate's eval_mcontext, and will be cleared
 * by the next exec_eval_cleanup() call.  The invoked output function might
 * leave additional cruft there as well, so just pfree'ing the result string
 * would not be enough to avoid memory leaks if we did not do it like this.
 * In most usages the Datum being passed in is also in that context (if
 * pass-by-reference) and so an exec_eval_cleanup() call is needed anyway.
 *
 * Note: not caching the conversion function lookup is bad for performance.
 * However, this function isn't currently used in any places where an extra
 * catalog lookup or two seems like a big deal.
 * ----------
 */
static char *
convert_value_to_string(PLiSQL_execstate * estate, Datum value, Oid valtype)
{
	char	   *result;
	MemoryContext oldcontext;
	Oid			typoutput;
	bool		typIsVarlena;

	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	getTypeOutputInfo(valtype, &typoutput, &typIsVarlena);
	result = OidOutputFunctionCall(typoutput, value);
	MemoryContextSwitchTo(oldcontext);

	return result;
}

/* ----------
 * exec_cast_value			Cast a value if required
 *
 * Note that *isnull is an input and also an output parameter.  While it's
 * unlikely that a cast operation would produce null from non-null or vice
 * versa, that could happen in principle.
 *
 * Note: the estate's eval_mcontext is used for temporary storage, and may
 * also contain the result Datum if we have to do a conversion to a pass-
 * by-reference data type.  Be sure to do an exec_eval_cleanup() call when
 * done with the result.
 * ----------
 */
static inline Datum
exec_cast_value(PLiSQL_execstate * estate,
				Datum value, bool *isnull,
				Oid valtype, int32 valtypmod,
				Oid reqtype, int32 reqtypmod)
{
	/*
	 * If the type of the given value isn't what's requested, convert it.
	 */
	if (valtype != reqtype ||
		(valtypmod != reqtypmod && reqtypmod != -1))
	{
		/* We keep the slow path out-of-line. */
		value = do_cast_value(estate, value, isnull, valtype, valtypmod,
							  reqtype, reqtypmod);
	}

	return value;
}

/* ----------
 * do_cast_value			Slow path for exec_cast_value.
 * ----------
 */
static Datum
do_cast_value(PLiSQL_execstate * estate,
			  Datum value, bool *isnull,
			  Oid valtype, int32 valtypmod,
			  Oid reqtype, int32 reqtypmod)
{
	plisql_CastHashEntry *cast_entry;

	cast_entry = get_cast_hashentry(estate,
									valtype, valtypmod,
									reqtype, reqtypmod);
	if (cast_entry)
	{
		ExprContext *econtext = estate->eval_econtext;
		MemoryContext oldcontext;

		oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

		econtext->caseValue_datum = value;
		econtext->caseValue_isNull = *isnull;

		cast_entry->cast_in_use = true;
		estate->in_cast = true;

		value = ExecEvalExpr(cast_entry->cast_exprstate, econtext,
							 isnull);

		estate->in_cast = false;
		cast_entry->cast_in_use = false;

		MemoryContextSwitchTo(oldcontext);
	}

	return value;
}

/* ----------
 * get_cast_hashentry			Look up how to perform a type cast
 *
 * Returns a plisql_CastHashEntry if an expression has to be evaluated,
 * or NULL if the cast is a mere no-op relabeling.  If there's work to be
 * done, the cast_exprstate field contains an expression evaluation tree
 * based on a CaseTestExpr input, and the cast_in_use field should be set
 * true while executing it.
 * ----------
 */
static plisql_CastHashEntry *
get_cast_hashentry(PLiSQL_execstate * estate,
				   Oid srctype, int32 srctypmod,
				   Oid dsttype, int32 dsttypmod)
{
	plisql_CastHashKey cast_key;
	plisql_CastHashEntry *cast_entry;
	plisql_CastExprHashEntry *expr_entry;
	bool		found;
	LocalTransactionId curlxid;
	ParseState *pstate;
	MemoryContext oldcontext;

	/* Look for existing entry */
	cast_key.srctype = srctype;
	cast_key.dsttype = dsttype;
	cast_key.srctypmod = srctypmod;
	cast_key.dsttypmod = dsttypmod;
	cast_entry = (plisql_CastHashEntry *) hash_search(estate->cast_hash,
													  &cast_key,
													  HASH_ENTER, &found);
	if (!found)					/* initialize if new entry */
	{
		/* We need a second lookup to see if a cast_expr_hash entry exists */
		expr_entry = (plisql_CastExprHashEntry *) hash_search(cast_expr_hash,
															  &cast_key,
															  HASH_ENTER,
															  &found);
		if (!found)				/* initialize if new expr entry */
			expr_entry->cast_cexpr = NULL;

		cast_entry->cast_centry = expr_entry;
		cast_entry->cast_exprstate = NULL;
		cast_entry->cast_in_use = false;
		cast_entry->cast_lxid = InvalidLocalTransactionId;
	}
	else
	{
		/* Use always-valid link to avoid a second hash lookup */
		expr_entry = cast_entry->cast_centry;
	}

	if (expr_entry->cast_cexpr == NULL ||
		!expr_entry->cast_cexpr->is_valid)
	{
		/*
		 * We've not looked up this coercion before, or we have but the cached
		 * expression has been invalidated.
		 */
		Node	   *cast_expr;
		CachedExpression *cast_cexpr;
		CaseTestExpr *placeholder;

		/*
		 * Drop old cached expression if there is one.
		 */
		if (expr_entry->cast_cexpr)
		{
			FreeCachedExpression(expr_entry->cast_cexpr);
			expr_entry->cast_cexpr = NULL;
		}

		/*
		 * Since we could easily fail (no such coercion), construct a
		 * temporary coercion expression tree in the short-lived
		 * eval_mcontext, then if successful save it as a CachedExpression.
		 */
		oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

		if (different_collection_types(srctype, dsttype))
			plisql_check_collection_type(plisql_schema_collection_type(srctype),
										 plisql_schema_collection_type(dsttype));

		/*
		 * We use a CaseTestExpr as the base of the coercion tree, since it's
		 * very cheap to insert the source value for that.
		 */
		pstate = make_parsestate(NULL);
		pstate->p_plisql_expr = true;
		placeholder = makeNode(CaseTestExpr);
		placeholder->typeId = srctype;
		placeholder->typeMod = srctypmod;
		placeholder->collation = get_typcollation(srctype);

		/*
		 * Apply coercion.  We use the special coercion context
		 * COERCION_PLPGSQL to match plisql's historical behavior, namely that
		 * any cast not available at ASSIGNMENT level will be implemented as
		 * an I/O coercion.  (It's somewhat dubious that we prefer I/O
		 * coercion over cast pathways that exist at EXPLICIT level.  Changing
		 * that would cause assorted minor behavioral differences though, and
		 * a user who wants the explicit-cast behavior can always write an
		 * explicit cast.)
		 *
		 * If source type is UNKNOWN, coerce_to_target_type will fail (it only
		 * expects to see that for Const input nodes), so don't call it; we'll
		 * apply CoerceViaIO instead.  Likewise, it doesn't currently work for
		 * coercing RECORD to some other type, so skip for that too.
		 */
		if (srctype == UNKNOWNOID || srctype == RECORDOID)
			cast_expr = NULL;
		else
		{
			/*
			 * The SQL CALL statement compatible with Oracle is implicitly
			 * converted to DoStmt on the client side (libpq). According to
			 * the behavior of Oracle 21c, if the parameter type declared by
			 * the subprogram is the same as the datatype of the bind
			 * variable, the behavior of exceeding precision is truncated,
			 * otherwise an error will be reported.
			 */
			if (estate->func &&
				estate->func->do_from_call &&
				strcmp(estate->func->fn_signature, "inline_code_block") == 0 &&
				(((srctype == ORACHARCHAROID || srctype == ORACHARBYTEOID) &&
				  (dsttype == ORACHARCHAROID || dsttype == ORACHARBYTEOID)) ||
				 ((srctype == ORAVARCHARCHAROID || srctype == ORAVARCHARBYTEOID) &&
				  (dsttype == ORAVARCHARCHAROID || dsttype == ORAVARCHARBYTEOID))))
				cast_expr = coerce_to_target_type(pstate,
												  (Node *) placeholder, srctype,
												  dsttype, dsttypmod,
												  COERCION_EXPLICIT,
												  COERCE_IMPLICIT_CAST,
												  -1);
			else
				cast_expr = coerce_to_target_type(pstate,
												  (Node *) placeholder, srctype,
												  dsttype, dsttypmod,
												  COERCION_PLPGSQL,
												  COERCE_IMPLICIT_CAST,
												  -1);
		}

		/*
		 * If there's no cast path according to the parser, fall back to using
		 * an I/O coercion; this is semantically dubious but matches plisql's
		 * historical behavior.  We would need something of the sort for
		 * UNKNOWN literals in any case.  The only case we reject is casting
		 * to/from INTERNAL.  (Other than that case, this is probably now only
		 * reachable in the case where srctype is UNKNOWN/RECORD.)
		 */
		if (cast_expr == NULL)
		{
			CoerceViaIO *iocoerce = makeNode(CoerceViaIO);
			bool		hex = (srctype == UNKNOWNOID &&
							   OidIsValid(OraBinaryType(dsttype)));

			if (srctype == INTERNALOID || dsttype == INTERNALOID)
				ereport(ERROR,
						(errcode(ERRCODE_CANNOT_COERCE),
						 errmsg("cannot cast type %s to %s",
								format_type_be(srctype),
								format_type_be(dsttype))));

			iocoerce->arg = (Expr *) placeholder;
			iocoerce->resulttype = hex ? TEXTOID : dsttype;
			iocoerce->resultcollid = InvalidOid;
			iocoerce->coerceformat = COERCE_IMPLICIT_CAST;
			iocoerce->location = -1;
			cast_expr = (Node *) iocoerce;

			/* a string has the hexadecimal digits of a RAW or BLOB */
			if (hex)
				cast_expr = coerce_to_target_type(pstate,
												  cast_expr, TEXTOID,
												  dsttype, dsttypmod,
												  COERCION_ASSIGNMENT,
												  COERCE_IMPLICIT_CAST,
												  -1);
			else if (dsttypmod != -1)
				cast_expr = coerce_to_target_type(pstate,
												  cast_expr, dsttype,
												  dsttype, dsttypmod,
												  COERCION_ASSIGNMENT,
												  COERCE_IMPLICIT_CAST,
												  -1);
		}

		/* Note: we don't bother labeling the expression tree with collation */

		/* Plan the expression and build a CachedExpression */
		cast_cexpr = GetCachedExpression(cast_expr);
		cast_expr = cast_cexpr->expr;

		/* Detect whether we have a no-op (RelabelType) coercion */
		if (IsA(cast_expr, RelabelType) &&
			((RelabelType *) cast_expr)->arg == (Expr *) placeholder)
			cast_expr = NULL;

		/* Now we can fill in the expression hashtable entry. */
		expr_entry->cast_cexpr = cast_cexpr;
		expr_entry->cast_expr = (Expr *) cast_expr;

		/* Be sure to reset the exprstate hashtable entry, too. */
		cast_entry->cast_exprstate = NULL;
		cast_entry->cast_in_use = false;
		cast_entry->cast_lxid = InvalidLocalTransactionId;

		MemoryContextSwitchTo(oldcontext);
	}

	/* Done if we have determined that this is a no-op cast. */
	if (expr_entry->cast_expr == NULL)
		return NULL;

	/*
	 * Prepare the expression for execution, if it's not been done already in
	 * the current transaction; also, if it's marked busy in the current
	 * transaction, abandon that expression tree and build a new one, so as to
	 * avoid potential problems with recursive cast expressions and failed
	 * executions.  (We will leak some memory intra-transaction if that
	 * happens a lot, but we don't expect it to.)  It's okay to update the
	 * hash table with the new tree because all plisql functions within a
	 * given transaction share the same simple_eval_estate.  (Well, regular
	 * functions do; DO blocks have private simple_eval_estates, and private
	 * cast hash tables to go with them.)
	 */
	curlxid = MyLocalTransactionId;
	if (cast_entry->cast_lxid != curlxid || cast_entry->cast_in_use)
	{
		oldcontext = MemoryContextSwitchTo(estate->simple_eval_estate->es_query_cxt);
		cast_entry->cast_exprstate = ExecInitExpr(expr_entry->cast_expr, NULL);
		cast_entry->cast_in_use = false;
		cast_entry->cast_lxid = curlxid;
		MemoryContextSwitchTo(oldcontext);
	}

	return cast_entry;
}


/* ----------
 * exec_simple_check_plan -		Check if a plan is simple enough to
 *								be evaluated by ExecEvalExpr() instead
 *								of SPI.
 *
 * Note: the refcount manipulations in this function assume that expr->plan
 * is a "saved" SPI plan.  That's a bit annoying from the caller's standpoint,
 * but it's otherwise difficult to avoid leaking the plan on failure.
 * ----------
 */
static void
exec_simple_check_plan(PLiSQL_execstate * estate, PLiSQL_expr * expr)
{
	List	   *plansources;
	CachedPlanSource *plansource;
	CachedPlan *cplan;
	MemoryContext oldcontext;

	/*
	 * Initialize to "not simple", and reset R/W optimizability.
	 */
	expr->expr_simple_expr = NULL;
	expr->expr_rwopt = PLISQL_RWOPT_UNKNOWN;
	expr->expr_rw_param = NULL;

	/*
	 * Check the analyzed-and-rewritten form of the query to see if we will be
	 * able to treat it as a simple expression.  Since this function is only
	 * called immediately after creating the CachedPlanSource, we need not
	 * worry about the query being stale.
	 */
	if (!exec_is_simple_query(expr))
		return;

	/* exec_is_simple_query verified that there's just one CachedPlanSource */
	plansources = SPI_plan_get_plan_sources(expr->plan);
	plansource = (CachedPlanSource *) linitial(plansources);

	/*
	 * Get the generic plan for the query.  If replanning is needed, do that
	 * work in the eval_mcontext.  (Note that replanning could throw an error,
	 * in which case the expr is left marked "not simple", which is fine.)
	 */
	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));
	cplan = SPI_plan_get_cached_plan(expr->plan);
	MemoryContextSwitchTo(oldcontext);

	/* Can't fail, because we checked for a single CachedPlanSource above */
	Assert(cplan != NULL);

	/*
	 * Verify that plancache.c thinks the plan is simple enough to use
	 * CachedPlanIsSimplyValid.  Given the restrictions above, it's unlikely
	 * that this could fail, but if it does, just treat plan as not simple. On
	 * success, save a refcount on the plan in the simple-expression resowner.
	 */
	if (CachedPlanAllowsSimpleValidityCheck(plansource, cplan,
											estate->simple_eval_resowner))
	{
		/* Remember that we have the refcount */
		expr->expr_simple_plansource = plansource;
		expr->expr_simple_plan = cplan;
		expr->expr_simple_plan_lxid = MyLocalTransactionId;

		/* Share the remaining work with the replan code path */
		exec_save_simple_expr(expr, cplan);
	}

	/*
	 * Release the plan refcount obtained by SPI_plan_get_cached_plan.  (This
	 * refcount is held by the wrong resowner, so we can't just repurpose it.)
	 */
	ReleaseCachedPlan(cplan, CurrentResourceOwner);
}

/*
 * exec_is_simple_query - precheck a query tree to see if it might be simple
 *
 * Check the analyzed-and-rewritten form of a query to see if we will be
 * able to treat it as a simple expression.  It is caller's responsibility
 * that the CachedPlanSource be up-to-date.
 */
static bool
exec_is_simple_query(PLiSQL_expr * expr)
{
	List	   *plansources;
	CachedPlanSource *plansource;
	Query	   *query;

	/*
	 * We can only test queries that resulted in exactly one CachedPlanSource
	 */
	plansources = SPI_plan_get_plan_sources(expr->plan);
	if (list_length(plansources) != 1)
		return false;
	plansource = (CachedPlanSource *) linitial(plansources);

	/*
	 * 1. There must be one single querytree.
	 */
	if (list_length(plansource->query_list) != 1)
		return false;
	query = (Query *) linitial(plansource->query_list);

	/*
	 * 2. It must be a plain SELECT query without any input tables
	 */
	if (!IsA(query, Query))
		return false;
	if (query->commandType != CMD_SELECT)
		return false;
	if (query->rtable != NIL)
		return false;

	/*
	 * 3. Can't have any subplans, aggregates, qual clauses either.  (These
	 * tests should generally match what inline_function() checks before
	 * inlining a SQL function; otherwise, inlining could change our
	 * conclusion about whether an expression is simple, which we don't want.)
	 */
	if (query->hasAggs ||
		query->hasWindowFuncs ||
		query->hasTargetSRFs ||
		query->hasSubLinks ||
		query->cteList ||
		query->jointree->fromlist ||
		query->jointree->quals ||
		query->groupClause ||
		query->groupingSets ||
		query->havingQual ||
		query->windowClause ||
		query->distinctClause ||
		query->sortClause ||
		query->limitOffset ||
		query->limitCount ||
		query->setOperations ||
		query->connectBy)
		return false;

	/*
	 * 4. The query must have a single attribute as result
	 */
	if (list_length(query->targetList) != 1)
		return false;

	/*
	 * OK, we can treat it as a simple plan.
	 */
	return true;
}

/*
 * Does an expression contain functions that not everybody may call?
 *
 * The functions of the built-in operators are not worth looking at.
 */
static bool
checked_function_checker(Oid func_id, void *context)
{
	return func_id >= FirstNormalObjectId;
}

/*
 * Does the expression call a function in PL/iSQL?  DETERMINISTIC functions can
 * still depend on data, and even change some.
 */
static bool
is_plisql_function(Oid funcid, void *context)
{
	HeapTuple	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	bool		result;

	if (!HeapTupleIsValid(tup))
		return false;
	result = ((Form_pg_proc) GETSTRUCT(tup))->prolang == LANG_PLISQL_OID;
	ReleaseSysCache(tup);
	return result;
}

static bool
contain_plisql_function(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (check_functions_in_node(node, is_plisql_function, context))
		return true;
	return expression_tree_walker(node, contain_plisql_function, context);
}

static bool
contain_checked_function(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, FuncExpr) || IsA(node, CoerceToDomain))
		return true;
	if (check_functions_in_node(node, checked_function_checker, context))
		return true;
	return expression_tree_walker(node, contain_checked_function, context);
}

/*
 * exec_save_simple_expr --- extract simple expression from CachedPlan
 */
static void
exec_save_simple_expr(PLiSQL_expr * expr, CachedPlan *cplan)
{
	PlannedStmt *stmt;
	Plan	   *plan;
	Expr	   *tle_expr;

	/*
	 * Given the checks that exec_simple_check_plan did, none of the Asserts
	 * here should ever fail.
	 */

	/* Extract the single PlannedStmt */
	Assert(list_length(cplan->stmt_list) == 1);
	stmt = linitial_node(PlannedStmt, cplan->stmt_list);
	Assert(stmt->commandType == CMD_SELECT);

	/*
	 * Ordinarily, the plan node should be a simple Result.  However, if
	 * debug_parallel_query is on, the planner might've stuck a Gather node
	 * atop that; and/or if this plan is for a scrollable cursor, the planner
	 * might've stuck a Material node atop it.  The simplest way to deal with
	 * this is to look through the Gather and/or Material nodes.  The upper
	 * node's tlist would normally contain a Var referencing the child node's
	 * output ... but setrefs.c might also have copied a Const as-is.
	 */
	plan = stmt->planTree;
	for (;;)
	{
		/* Extract the single tlist expression */
		Assert(list_length(plan->targetlist) == 1);
		tle_expr = linitial_node(TargetEntry, plan->targetlist)->expr;

		if (IsA(plan, Result))
		{
			Assert(plan->lefttree == NULL &&
				   plan->righttree == NULL &&
				   plan->initPlan == NULL &&
				   plan->qual == NULL &&
				   ((Result *) plan)->resconstantqual == NULL);
			break;
		}
		else if (IsA(plan, Gather) || IsA(plan, Material))
		{
			Assert(plan->lefttree != NULL &&
				   plan->righttree == NULL &&
				   plan->initPlan == NULL &&
				   plan->qual == NULL);
			/* If setrefs.c copied up a Const, no need to look further */
			if (IsA(tle_expr, Const))
				break;
			/* Otherwise, it better be an outer Var */
			Assert(IsA(tle_expr, Var));
			Assert(((Var *) tle_expr)->varno == OUTER_VAR);
			/* Descend to the child node */
			plan = plan->lefttree;
		}
		else
			elog(ERROR, "unexpected plan node type: %d",
				 (int) nodeTag(plan));
	}

	/*
	 * Save the simple expression, and initialize state to "not valid in
	 * current transaction".
	 */
	expr->expr_simple_expr = tle_expr;
	expr->expr_simple_state = NULL;
	expr->expr_simple_in_use = false;
	expr->expr_simple_lxid = InvalidLocalTransactionId;
	expr->expr_simple_has_func = contain_checked_function((Node *) tle_expr, NULL);
	/* Also stash away the expression result type */
	expr->expr_simple_type = exprType((Node *) tle_expr);
	expr->expr_simple_typmod = exprTypmod((Node *) tle_expr);
	/* We also want to remember if it is immutable or not */
	expr->expr_simple_mutable = contain_mutable_functions((Node *) tle_expr) ||
		contain_plisql_function((Node *) tle_expr, NULL);
}

/*
 * exec_check_rw_parameter --- can we pass expanded object as read/write param?
 *
 * There are two separate cases in which we can optimize an update to a
 * variable that has a read/write expanded value by letting the called
 * expression operate directly on the expanded value.  In both cases we
 * are considering assignments like "var := array_append(var, foo)" where
 * the assignment target is also an input to the RHS expression.
 *
 * Case 1 (RWOPT_TRANSFER rule): if the variable is "local" in the sense that
 * its declaration is not outside any BEGIN...EXCEPTION block surrounding the
 * assignment, then we do not need to worry about preserving its value if the
 * RHS expression throws an error.  If in addition the variable is referenced
 * exactly once in the RHS expression, then we can optimize by converting the
 * read/write expanded value into a transient value within the expression
 * evaluation context, and then setting the variable's recorded value to NULL
 * to prevent double-free attempts.  This works regardless of any other
 * details of the RHS expression.  If the expression eventually returns that
 * same expanded object (possibly modified) then the variable will re-acquire
 * ownership; while if it returns something else or throws an error, the
 * expanded object will be discarded as part of cleanup of the evaluation
 * context.
 *
 * Case 2 (RWOPT_INPLACE rule): if we have a non-local assignment or if
 * it looks like "var := array_append(var, var[1])" with multiple references
 * to the target variable, then we can't use case 1.  Nonetheless, if the
 * top-level function is trusted not to corrupt its argument in case of an
 * error, then when the var has an expanded object as value, it is safe to
 * pass the value as a read/write pointer to the top-level function and let
 * the function modify the value in-place.  (Any other references have to be
 * passed as read-only pointers as usual.)  Only the top-level function has to
 * be trusted, since if anything further down fails, the object hasn't been
 * modified yet.
 *
 * This function checks to see if the assignment is optimizable according
 * to either rule, and updates expr->expr_rwopt accordingly.  In addition,
 * it sets expr->expr_rw_param to the address of the Param within the
 * expression that can be passed as read/write (there can be only one);
 * or to NULL when there is no safe Param.
 *
 * Note that this mechanism intentionally allows just one Param to emit a
 * read/write pointer; in case 2, the expression could contain other Params
 * referencing the target variable, but those must be treated as read-only.
 *
 * Also note that we only apply this optimization within simple expressions.
 * There's no point in it for non-simple expressions, because the
 * exec_run_select code path will flatten any expanded result anyway.
 */
static void
exec_check_rw_parameter(PLiSQL_expr * expr, int paramid)
{
	Expr	   *sexpr = expr->expr_simple_expr;
	Oid			funcid;
	List	   *fargs;
	Oid			prosupport;

	/* Assume unsafe */
	expr->expr_rwopt = PLISQL_RWOPT_NOPE;
	expr->expr_rw_param = NULL;

	/* Shouldn't be here for non-simple expression */
	Assert(sexpr != NULL);

	/* Param should match the expression's assignment target, too */
	Assert(paramid == expr->target_param + 1);

	/*
	 * If the assignment is to a "local" variable (one whose value won't
	 * matter anymore if expression evaluation fails), and this Param is the
	 * only reference to that variable in the expression, then we can
	 * unconditionally optimize using the "transfer" method.
	 */
	if (expr->target_is_local &&
		expr->target_param >= expr->func->outer_ndatums)
	{
		count_param_references_context context;

		/* See how many references there are, and find one of them */
		context.paramid = paramid;
		context.count = 0;
		context.last_param = NULL;
		(void) count_param_references((Node *) sexpr, &context);

		/* If we're here, the expr must contain some reference to the var */
		Assert(context.count > 0);

		/* If exactly one reference, success! */
		if (context.count == 1)
		{
			expr->expr_rwopt = PLISQL_RWOPT_TRANSFER;
			expr->expr_rw_param = context.last_param;
			return;
		}
	}

	/*
	 * Otherwise, see if we can trust the expression's top-level function to
	 * apply the "inplace" method.
	 *
	 * Top level of expression must be a simple FuncExpr, OpExpr, or
	 * SubscriptingRef, else we can't identify which function is relevant. But
	 * it's okay to look through any RelabelType above that, since that can't
	 * fail.
	 */
	if (IsA(sexpr, RelabelType))
		sexpr = ((RelabelType *) sexpr)->arg;
	if (IsA(sexpr, FuncExpr))
	{
		FuncExpr   *fexpr = (FuncExpr *) sexpr;

		funcid = func_expr_proc_oid(fexpr);
		if (!OidIsValid(funcid))
			return;
		fargs = fexpr->args;
	}
	else if (IsA(sexpr, OpExpr))
	{
		OpExpr	   *opexpr = (OpExpr *) sexpr;

		funcid = opexpr->opfuncid;
		fargs = opexpr->args;
	}
	else if (IsA(sexpr, SubscriptingRef))
	{
		SubscriptingRef *sbsref = (SubscriptingRef *) sexpr;

		funcid = get_typsubscript(sbsref->refcontainertype, NULL);

		/*
		 * We assume that only the refexpr and refassgnexpr (if any) are
		 * relevant to the support function's decision.  If that turns out to
		 * be a bad idea, we could incorporate the subscript expressions into
		 * the fargs list somehow.
		 */
		fargs = list_make2(sbsref->refexpr, sbsref->refassgnexpr);
	}
	else
		return;

	/*
	 * The top-level function must be one that can handle in-place update
	 * safely.  We allow functions to declare their ability to do that via a
	 * support function request.
	 */
	prosupport = get_func_support(funcid);
	if (OidIsValid(prosupport))
	{
		SupportRequestModifyInPlace req;
		Param	   *param;

		req.type = T_SupportRequestModifyInPlace;
		req.funcid = funcid;
		req.args = fargs;
		req.paramid = paramid;

		param = (Param *)
			DatumGetPointer(OidFunctionCall1(prosupport,
											 PointerGetDatum(&req)));

		if (param == NULL)
			return;				/* support function fails */

		/* Verify support function followed the API */
		Assert(IsA(param, Param));
		Assert(param->paramkind == PARAM_EXTERN);
		Assert(param->paramid == paramid);

		/* Found the Param we want to pass as read/write */
		expr->expr_rwopt = PLISQL_RWOPT_INPLACE;
		expr->expr_rw_param = param;
		return;
	}
}

/*
 * check package datum can be assigned
 */
static void
exec_check_packagedatum_assignable(PLiSQL_pkg_datum * pkg_datum, PLiSQL_execstate * estate)
{
	PLiSQL_datum *datum = pkg_datum->pkgvar;

	switch (datum->dtype)
	{
		case PLISQL_DTYPE_PACKAGE_DATUM:
			{
				PLiSQL_pkg_datum *pkg1_datum = (PLiSQL_pkg_datum *) datum;

				exec_check_packagedatum_assignable(pkg1_datum, estate);
			}
			break;
		case PLISQL_DTYPE_VAR:
		case PLISQL_DTYPE_PROMISE:
		case PLISQL_DTYPE_REC:
			if (((PLiSQL_variable *) datum)->isconst)
				ereport(ERROR,
						(errcode(ERRCODE_ERROR_IN_ASSIGNMENT),
						 errmsg("variable \"%s\" is declared CONSTANT",
								((PLiSQL_variable *) datum)->refname)));
			break;
		case PLISQL_DTYPE_ROW:
			/* always assignable; member vars were checked at compile time */
			break;
		case PLISQL_DTYPE_RECFIELD:
			/* assignable if parent record is */
			exec_check_assignable(estate, ((PLiSQL_recfield *) datum)->recparentno);
			break;
		case PLISQL_DTYPE_EXCEPTION:

			/* Exception variables cannot be used here */

			elog(ERROR, "exception variables cannot be used in this context");

			break;


		default:
			elog(ERROR, "unrecognized dtype: %d", datum->dtype);
			break;
	}
}

/*
 * Count Params referencing the specified paramid, and return one of them
 * if there are any.
 *
 * We actually only need to distinguish 0, 1, and N references; so we can
 * abort the tree traversal as soon as we've found two.
 */
static bool
count_param_references(Node *node, count_param_references_context *context)
{
	if (node == NULL)
		return false;
	else if (IsA(node, Param))
	{
		Param	   *param = (Param *) node;

		if (param->paramkind == PARAM_EXTERN &&
			param->paramid == context->paramid)
		{
			context->last_param = param;
			if (++(context->count) > 1)
				return true;	/* abort tree traversal */
		}
		return false;
	}
	else
		return expression_tree_walker(node, count_param_references, context);
}

/*
 * exec_check_assignable --- is it OK to assign to the indicated datum?
 *
 * This should match pl_gram.y's check_assignable().
 */
static void
exec_check_assignable(PLiSQL_execstate * estate, int dno)
{
	PLiSQL_datum *datum;

	Assert(dno >= 0 && dno < estate->ndatums);
	datum = estate->datums[dno];
	switch (datum->dtype)
	{
		case PLISQL_DTYPE_VAR:
		case PLISQL_DTYPE_PROMISE:
		case PLISQL_DTYPE_REC:
			if (((PLiSQL_variable *) datum)->isconst)
				ereport(ERROR,
						(errcode(ERRCODE_ERROR_IN_ASSIGNMENT),
						 errmsg("variable \"%s\" is declared CONSTANT",
								((PLiSQL_variable *) datum)->refname)));
			if (datum->dtype == PLISQL_DTYPE_REC &&
				plisql_trigger_rec_is_readonly((PLiSQL_rec *) datum))
				ereport(ERROR,
						plisql_trigger_rec_errmsg((PLiSQL_rec *) datum));
			if (plisql_is_trigger_predicate(datum))
				ereport(ERROR,
						(errcode(ERRCODE_ERROR_IN_ASSIGNMENT),
						 errmsg("expression \"%s\" cannot be used as an assignment target",
								((PLiSQL_variable *) datum)->refname)));
			break;
		case PLISQL_DTYPE_ROW:
			/* always assignable; member vars were checked at compile time */
			break;
		case PLISQL_DTYPE_RECFIELD:
			/* assignable if parent record is */
			exec_check_assignable(estate,
								  ((PLiSQL_recfield *) datum)->recparentno);
			break;
		case PLISQL_DTYPE_PACKAGE_DATUM:
			exec_check_packagedatum_assignable((PLiSQL_pkg_datum *) datum, estate);
			break;
		case PLISQL_DTYPE_EXCEPTION:

			/* Exception variables cannot be used here */

			elog(ERROR, "exception variables cannot be used in this context");

			break;


		default:
			elog(ERROR, "unrecognized dtype: %d", datum->dtype);
			break;
	}
}

/* ----------
 * exec_set_found			Set the global found variable to true/false
 * ----------
 */
static void
exec_set_found(PLiSQL_execstate * estate, bool state)
{
	PLiSQL_var *var;

	var = (PLiSQL_var *) (estate->datums[estate->found_varno]);

	/*
	 * Use pg_assume() to avoid a spurious warning with some compilers, by
	 * telling the compiler that the VARATT_IS_EXTERNAL_NON_EXPANDED() branch
	 * in assign_simple_var() will never be reached when called from here, due
	 * to "found" being a boolean (i.e. a byvalue type), not a varlena.
	 */
	pg_assume(var->datatype->typlen != -1);

	assign_simple_var(estate, var, BoolGetDatum(state), false, false);
}

/*
 * plisql_create_econtext --- create an eval_econtext for the current function
 *
 * We may need to create a new shared_simple_eval_estate too, if there's not
 * one already for the current transaction.  The EState will be cleaned up at
 * transaction end.  Ditto for shared_simple_eval_resowner.
 */
void
plisql_create_econtext(PLiSQL_execstate * estate)
{
	plisql_create_econtext_in(estate, GetCurrentSubTransactionId());
}

/*
 * The same for a subtransaction that we are in, but that isn't the innermost
 * one.  Those that are in it have to come later.
 */
void
plisql_create_econtext_in(PLiSQL_execstate * estate, SubTransactionId subid)
{
	SimpleEcontextStackEntry *entry;

	/*
	 * Create an EState for evaluation of simple expressions, if there's not
	 * one already in the current transaction.  The EState is made a child of
	 * TopTransactionContext so it will have the right lifespan.
	 *
	 * Note that this path is never taken when beginning a DO block; the
	 * required EState was already made by plisql_inline_handler.  However, if
	 * the DO block executes COMMIT or ROLLBACK, then we'll come here and make
	 * a shared EState to use for the rest of the DO block.  That's OK; see
	 * the comments for shared_simple_eval_estate.  (Note also that a DO block
	 * will continue to use its private cast hash table for the rest of the
	 * block.  That's okay for now, but it might cause problems someday.)
	 */
	if (estate->simple_eval_estate == NULL)
	{
		MemoryContext oldcontext;

		if (shared_simple_eval_estate == NULL)
		{
			oldcontext = MemoryContextSwitchTo(TopTransactionContext);
			shared_simple_eval_estate = CreateExecutorState();
			MemoryContextSwitchTo(oldcontext);
		}
		estate->simple_eval_estate = shared_simple_eval_estate;
	}

	/*
	 * Likewise for the simple-expression resource owner.
	 */
	if (estate->simple_eval_resowner == NULL)
	{
		if (shared_simple_eval_resowner == NULL)
			shared_simple_eval_resowner =
				ResourceOwnerCreate(TopTransactionResourceOwner,
									"PL/iSQL simple expressions");
		estate->simple_eval_resowner = shared_simple_eval_resowner;
	}

	/*
	 * Create a child econtext for the current function.
	 */
	estate->eval_econtext = CreateExprContext(estate->simple_eval_estate);

	/*
	 * Make a stack entry so we can clean up the econtext at subxact end.
	 * Stack entries are kept in TopTransactionContext for simplicity.
	 */
	entry = (SimpleEcontextStackEntry *)
		MemoryContextAlloc(TopTransactionContext,
						   sizeof(SimpleEcontextStackEntry));

	estate->eval_lxid = MyLocalTransactionId;
	entry->stack_econtext = estate->eval_econtext;
	entry->xact_subxid = subid;

	entry->next = simple_econtext_stack;
	simple_econtext_stack = entry;
}

/*
 * After the end of a transaction, the infrastructure for simple expressions is
 * gone.  Make a new one if that is the case, and if pl_savepoint.c has not done
 * it already for the blocks of this routine.  It must not belong to a savepoint
 * that a routine has set that was called, because it is needed longer.
 */
static void
renew_econtext(PLiSQL_execstate * estate)
{
	if (likely(estate->eval_lxid == MyLocalTransactionId))
		return;
	estate->simple_eval_estate = NULL;
	estate->simple_eval_resowner = NULL;
	plisql_create_econtext_in(estate, plisql_subxact_of_caller());
}

/*
 * plisql_destroy_econtext --- destroy function's econtext
 *
 * We check that it matches the top stack entry, and destroy the stack
 * entry along with the context.
 */
void
plisql_destroy_econtext(PLiSQL_execstate * estate)
{
	SimpleEcontextStackEntry *next;

	Assert(simple_econtext_stack != NULL);
	Assert(simple_econtext_stack->stack_econtext == estate->eval_econtext);

	next = simple_econtext_stack->next;
	pfree(simple_econtext_stack);
	simple_econtext_stack = next;

	FreeExprContext(estate->eval_econtext, true);
	estate->eval_econtext = NULL;
}

/*
 * plisql_drop_private_econtexts --- an anonymous block has failed, and frees its
 * own EState.  Code in it can have begun subtransactions that are still there, so
 * this is not only about the contexts of the current one.
 */
void
plisql_drop_private_econtexts(EState *simple_eval_estate)
{
	SimpleEcontextStackEntry **link = &simple_econtext_stack;

	while (*link != NULL)
	{
		SimpleEcontextStackEntry *entry = *link;

		if (entry->stack_econtext->ecxt_estate == simple_eval_estate)
		{
			*link = entry->next;
			FreeExprContext(entry->stack_econtext, false);
			pfree(entry);
		}
		else
			link = &entry->next;
	}
}

/*
 * plisql_drop_econtexts --- after an error, free those of routines that were
 * called from here.  The end of the subtransaction does that as well, but there
 * can be some from a subtransaction that goes on.
 */
void
plisql_drop_econtexts(PLiSQL_execstate * estate)
{
	SimpleEcontextStackEntry *entry = simple_econtext_stack;

	while (entry != NULL && entry->stack_econtext != estate->eval_econtext)
		entry = entry->next;
	if (entry == NULL)
		elog(ERROR, "expression context of the routine is missing");

	while (simple_econtext_stack != entry)
	{
		SimpleEcontextStackEntry *next = simple_econtext_stack->next;

		FreeExprContext(simple_econtext_stack->stack_econtext, false);
		pfree(simple_econtext_stack);
		simple_econtext_stack = next;
	}
}

/*
 * plisql_xact_cb --- post-transaction-commit-or-abort cleanup
 *
 * If a simple-expression EState was created in the current transaction,
 * it has to be cleaned up.  The same for the simple-expression resowner.
 */
void
plisql_xact_cb(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_SUSPEND)
	{
		plisql_suspend_subxacts();
		SET_ASIDE(simple_econtext_stack);
		SET_ASIDE(shared_simple_eval_estate);
		SET_ASIDE(shared_simple_eval_resowner);
		SET_ASIDE(package_rollback);
		return;
	}

	/* The savepoints and blocks of routines are gone in any case */
	if (event != XACT_EVENT_PRE_COMMIT &&
		event != XACT_EVENT_PARALLEL_PRE_COMMIT &&
		event != XACT_EVENT_PRE_PREPARE)
		plisql_forget_subxacts();

	/*
	 * If we are doing a clean transaction shutdown, free the EState and tell
	 * the resowner to release whatever plancache references it has, so that
	 * all remaining resources will be released correctly.  (We don't need to
	 * actually delete the resowner here; deletion of the
	 * TopTransactionResourceOwner will take care of that.)
	 *
	 * In an abort, we expect the regular abort recovery procedures to release
	 * everything of interest, so just clear our pointers.
	 */
	if (event == XACT_EVENT_COMMIT ||
		event == XACT_EVENT_PARALLEL_COMMIT ||
		event == XACT_EVENT_PREPARE)
	{
		simple_econtext_stack = NULL;

		if (shared_simple_eval_estate)
			FreeExecutorState(shared_simple_eval_estate);
		shared_simple_eval_estate = NULL;
		if (shared_simple_eval_resowner)
			ReleaseAllPlanCacheRefsInOwner(shared_simple_eval_resowner);
		shared_simple_eval_resowner = NULL;
	}
	else if (event == XACT_EVENT_ABORT ||
			 event == XACT_EVENT_PARALLEL_ABORT)
	{
		simple_econtext_stack = NULL;
		shared_simple_eval_estate = NULL;
		shared_simple_eval_resowner = NULL;
	}

	/* A statement of the transaction that is waiting could still use them */
	if (event != XACT_EVENT_PRE_COMMIT &&
		event != XACT_EVENT_PARALLEL_PRE_COMMIT &&
		event != XACT_EVENT_PRE_PREPARE &&
		!InAutonomousTransaction())
		plisql_free_kept_packages();
}

/*
 * plisql_subxact_cb --- post-subtransaction-commit-or-abort cleanup
 *
 * Make sure any simple-expression econtexts created in the current
 * subtransaction get cleaned up.  We have to do this explicitly because
 * no other code knows which econtexts belong to which level of subxact.
 */
void
plisql_subxact_cb(SubXactEvent event, SubTransactionId mySubid,
				  SubTransactionId parentSubid, void *arg)
{
	/* The routines that are running still need them, see pl_savepoint.c */
	if (SubTransactionGoesOn())
		return;

	if (event == SUBXACT_EVENT_COMMIT_SUB || event == SUBXACT_EVENT_ABORT_SUB)
	{
		while (simple_econtext_stack != NULL &&
			   simple_econtext_stack->xact_subxid == mySubid)
		{
			SimpleEcontextStackEntry *next;

			FreeExprContext(simple_econtext_stack->stack_econtext,
							(event == SUBXACT_EVENT_COMMIT_SUB));
			next = simple_econtext_stack->next;
			pfree(simple_econtext_stack);
			simple_econtext_stack = next;
		}
	}
}

/*
 * Free var->value if it is owned (var->freeval), per its actual
 * representation: a read-write expanded object is deleted through the
 * expanded-object protocol, anything else is pfree()'d directly.
 *
 * Shared by assign_simple_var() and plisql_var_collection_flatten_sql():
 * the latter replaces var->value's cache in place rather than going through
 * assign_simple_var() (which would drop the very collection the cache
 * describes), but still has to release whatever assign_simple_var() would
 * have -- the outgoing value can be an expanded array if it was installed by
 * an arrival path that has not been migrated to the collection
 * representation yet.
 */
static void
free_var_old_value(PLiSQL_var * var)
{
	if (var->lob_buffer != NULL)
	{
		pfree(var->lob_buffer);
		var->lob_buffer = NULL;
	}
	if (var->freeval)
	{
		if (DatumIsReadWriteExpandedObject(var->value,
										   var->isnull,
										   var->datatype->typlen))
			DeleteExpandedObject(var->value);
		else
			pfree(DatumGetPointer(var->value));
	}
}

/*
 * assign_simple_var --- assign a new value to any VAR datum.
 *
 * This should be the only mechanism for assignment to simple variables,
 * lest we do the release of the old value incorrectly (not to mention
 * the detoasting business).
 */
static void
assign_simple_var(PLiSQL_execstate * estate, PLiSQL_var * var,
				  Datum newvalue, bool isnull, bool freeable)
{
	Assert(var->dtype == PLISQL_DTYPE_VAR ||
		   var->dtype == PLISQL_DTYPE_PROMISE);

	/*
	 * In non-atomic contexts, we do not want to store TOAST pointers in
	 * variables, because such pointers might become stale after a commit.
	 * Forcibly detoast in such cases.  We don't want to detoast (flatten)
	 * expanded objects, however; those should be OK across a transaction
	 * boundary since they're just memory-resident objects.  (Elsewhere in
	 * this module, operations on expanded records likewise need to request
	 * detoasting of record fields when !estate->atomic.  Expanded arrays are
	 * not a problem since all array entries are always detoasted.)
	 */
	if (!estate->atomic && !isnull && var->datatype->typlen == -1 &&
		VARATT_IS_EXTERNAL_NON_EXPANDED(DatumGetPointer(newvalue)))
	{
		MemoryContext oldcxt;
		Datum		detoasted;

		/*
		 * Do the detoasting in the eval_mcontext to avoid long-term leakage
		 * of whatever memory toast fetching might leak.  Then we have to copy
		 * the detoasted datum to the variable's own context, which is a pain,
		 * but there's little choice.
		 */
		oldcxt = MemoryContextSwitchTo(get_eval_mcontext(estate));
		detoasted = PointerGetDatum(detoast_external_attr((varlena *) DatumGetPointer(newvalue)));
		/* Now's a good time to not leak the input value if it's freeable */
		if (freeable)
			pfree(DatumGetPointer(newvalue));
		/* Once we copy the value, it's definitely freeable */
		MemoryContextSwitchTo(plisql_datum_context(estate, (PLiSQL_datum *) var));
		newvalue = datumCopy(detoasted, false, -1);
		MemoryContextSwitchTo(oldcxt);
		freeable = true;
		/* Can't clean up eval_mcontext here, but it'll happen before long */
	}

	/* Free the old value if needed */
	free_var_old_value(var);

	/*
	 * An assignment that reaches here with a collection still attached is one
	 * that bypassed the collection representation -- block re-entry, a
	 * FOR-loop store, an argument bind -- and is storing an ordinary datum.
	 * Drop the collection rather than let it survive as a second, now stale,
	 * value.  This is the choke point that makes "collection != NULL implies
	 * collection is authoritative" true by construction rather than by
	 * inspection of every caller.  The collection-aware path detaches the
	 * field before calling here and reinstalls it afterwards, so it never
	 * loses an object this way.
	 */
	if (var->collection != NULL)
		plisql_var_collection_clear(var);

	/* Assign new value to datum */
	var->value = newvalue;
	var->isnull = isnull;
	var->freeval = freeable;
	if (var->lobs != NULL)
	{
		pfree(var->lobs);
		var->lobs = NULL;
	}

	/*
	 * If it's a promise variable, then either we just assigned the promised
	 * value, or the user explicitly assigned an overriding value.  Either
	 * way, cancel the promise.
	 */
	var->promise = PLISQL_PROMISE_NONE;
}

/*
 * Collection-variable storage helpers.
 *
 * These are the only code that may touch PLiSQL_var.collection; see the
 * field's contract in plisql.h for what the two representations mean and
 * which of them is authoritative.
 */

/*
 * Drop a variable's collection representation.
 *
 * var->value is left alone on purpose.  It borrows the collection's flat
 * value, so after this it points into freed memory -- but every caller
 * either overwrites it immediately (assign_simple_var) or has already
 * handed the storage away (the transfer path).  Nothing may read var->value
 * between this call and the overwrite.
 */
void
plisql_var_collection_clear(PLiSQL_var * var)
{
	plisql_collection_free(var->collection);
	var->collection = NULL;
	var->collection_flat_valid = false;
}

/*
 * An associative array is never atomically null: a variable that has not been
 * assigned to is empty.  Create its collection when it is first needed.
 */
static void
plisql_var_collection_ensure(PLiSQL_execstate * estate, PLiSQL_var * var)
{
	PLiSQL_coll_meta meta;

	if (var->collection != NULL || var->datatype->tbltype == NULL ||
		!PLISQL_TBL_IS_ASSOC(var->datatype->tbltype->tbl_kind))
		return;

	plisql_coll_meta_from_tbltype(var->datatype->tbltype, &meta);
	plisql_var_collection_assign(estate, var,
								 plisql_collection_new(&meta,
													   plisql_datum_context(estate,
																			(PLiSQL_datum *) var)));
}

/*
 * Make the SQL-visible elem[] cache in var->value current.
 *
 * Call this before handing var->value to any consumer that expects the
 * declared array type.  It is a no-op for an ordinary variable and for a
 * cache that is already current, so callers need no guard of their own --
 * and every reader calling it unconditionally is what keeps a newly added
 * reader from silently picking up a stale array.
 */
static void
plisql_var_collection_flatten_sql(PLiSQL_execstate * estate, PLiSQL_var * var)
{
	Datum		flat;
	bool		isnull;

	plisql_var_collection_ensure(estate, var);
	if (var->collection == NULL || var->collection_flat_valid)
		return;

	flat = plisql_collection_flatten_sql(var->collection, &isnull);
	Assert(!isnull);

	/*
	 * Replace the cache in place rather than going through
	 * assign_simple_var(), which would drop the very collection this cache
	 * describes.  free_var_old_value() is the same free-the-old-value logic
	 * assign_simple_var() uses: the outgoing value can be an expanded array
	 * if it was installed by an arrival path that has not been migrated yet.
	 */
	free_var_old_value(var);
	var->freeval = false;

	/* The flat value belongs to the collection, so the variable borrows it. */
	var->value = flat;
	var->isnull = false;
	var->collection_flat_valid = true;
}

/*
 * Make coll the variable's value.  A NULL coll means an atomically NULL
 * collection, which is a different value from an initialized empty one.
 *
 * Takes ownership of coll: it must already live under the right parent
 * context, plisql_datum_context(), and the caller must not free it afterwards.
 */
static void
plisql_var_collection_assign(PLiSQL_execstate * estate, PLiSQL_var * var,
							 PLiSQL_expanded_collection * coll)
{
	PLiSQL_expanded_collection *old = var->collection;
	Datum		flat = (Datum) 0;
	bool		isnull = true;

	/*
	 * Make the elem[] cache at once, for those who read var->value directly.
	 * This can fail if the array gets too large, so it has to come before any
	 * change of the variable.
	 */
	if (coll != NULL)
		flat = plisql_collection_flatten_sql(coll, &isnull);

	/*
	 * Detach before storing anything.  assign_simple_var() drops an attached
	 * collection, which here would destroy the object we are installing.
	 * Detaching also keeps the old object alive across the store, which is
	 * what makes "t := t" and "t := u" safe: coll was imported from the old
	 * object while it was still intact, and the old one dies only at the
	 * bottom of this function.
	 */
	var->collection = NULL;
	var->collection_flat_valid = false;

	/* freeable = false: the cache is borrowed from coll, not owned. */
	assign_simple_var(estate, var, flat, isnull, false);
	if (coll != NULL)
	{
		var->collection = coll;
		var->collection_flat_valid = true;
	}

	if (old != NULL && old != coll)
		plisql_collection_free(old);
}

/*
 * Import a plain elem[] Datum into a fresh collection owned by var's
 * storage context.  Returns NULL for a NULL input, meaning an atomically
 * NULL collection.
 *
 * Metadata comes from the compiled DECLARATION, never from the value: a
 * bare array cannot say whether it is a nested table or a VARRAY, nor what
 * limit was declared.  Importing through plisql_collection_from_datum()
 * also applies the one-dimensional check, which is the only thing standing
 * between a multidimensional array and the runtime.
 */
static PLiSQL_expanded_collection *
plisql_var_collection_import(PLiSQL_execstate * estate, PLiSQL_var * var,
							 Datum value, bool isnull)
{
	Assert(var->datatype->tbltype != NULL);

	if (isnull)
		return NULL;

	return import_collection(estate, var->datatype->tbltype, value,
							 plisql_datum_context(estate, (PLiSQL_datum *) var));
}

/*
 * free old value of a text variable and assign new value from C string
 */
static void
assign_text_var(PLiSQL_execstate * estate, PLiSQL_var * var, const char *str)
{
	MemoryContext oldcxt;

	oldcxt = MemoryContextSwitchTo(plisql_datum_context(estate,
														(PLiSQL_datum *) var));

	assign_simple_var(estate, var, CStringGetTextDatum(str), false, true);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * assign_record_var --- assign a new value to any REC datum.
 */
static void
assign_record_var(PLiSQL_execstate * estate, PLiSQL_rec * rec,
				  ExpandedRecordHeader *erh)
{
	MemoryContext ctx = NULL;

	Assert(rec->dtype == PLISQL_DTYPE_REC);

	if (rec->datatype != NULL && rec->datatype->rectype != NULL &&
		rec->datatype->rectype->constrained)
	{
		deconstruct_expanded_record(erh);
		plisql_check_record_fields(rec->datatype->rectype, erh->dvalues,
								   erh->dnulls);
	}

	ctx = plisql_datum_context(estate, (PLiSQL_datum *) rec);

	/* Transfer new record object into the variable's context */
	TransferExpandedRecord(erh, ctx);
	if (rec->field_colls != NIL)
		free_field_collections(rec);

	/* Free the old value ... */
	if (rec->erh)
		DeleteExpandedObject(ExpandedRecordGetDatum(rec->erh));

	/* ... and install the new */
	rec->erh = erh;
	rec->lobs = NULL;
}

/*
 * exec_eval_using_params --- evaluate params of USING clause
 *
 * The result data structure is created in the stmt_mcontext, and should
 * be freed by resetting that context.
 */
static ParamListInfo
exec_eval_using_params(PLiSQL_execstate * estate, List *params)
{
	ParamListInfo paramLI;
	int			nargs;
	MemoryContext stmt_mcontext;
	MemoryContext oldcontext;
	int			i;
	ListCell   *lc;

	/* Fast path for no parameters: we can just return NULL */
	if (params == NIL)
		return NULL;

	nargs = list_length(params);
	stmt_mcontext = get_stmt_mcontext(estate);
	oldcontext = MemoryContextSwitchTo(stmt_mcontext);
	paramLI = makeParamList(nargs);
	paramLI->paramlobs = palloc0_array(void *, nargs);
	MemoryContextSwitchTo(oldcontext);

	i = 0;
	foreach(lc, params)
	{
		PLiSQL_expr *param = (PLiSQL_expr *) lfirst(lc);
		ParamExternData *prm = &paramLI->params[i];
		int32		ppdtypmod;

		/*
		 * Always mark params as const, since we only use the result with
		 * one-shot plans.
		 */
		prm->pflags = PARAM_FLAG_CONST;

		prm->value = exec_eval_expr(estate, param,
									&prm->isnull,
									&prm->ptype,
									&ppdtypmod);
		if (lobs_used)
			paramLI->paramlobs[i] =
				plisql_copy_lobs(stmt_mcontext,
								 value_lobs(estate, param, prm->value, prm->ptype,
											prm->isnull));

		oldcontext = MemoryContextSwitchTo(stmt_mcontext);

		if (prm->ptype == UNKNOWNOID)
		{
			/*
			 * Treat 'unknown' parameters as text, since that's what most
			 * people would expect.  The SPI functions can coerce unknown
			 * constants in a more intelligent way, but not unknown Params.
			 * This code also takes care of copying into the right context.
			 * Note we assume 'unknown' has the representation of C-string.
			 */
			prm->ptype = TEXTOID;
			if (!prm->isnull)
				prm->value = CStringGetTextDatum(DatumGetCString(prm->value));
		}
		/* pass-by-ref non null values must be copied into stmt_mcontext */
		else if (!prm->isnull)
		{
			int16		typLen;
			bool		typByVal;

			get_typlenbyval(prm->ptype, &typLen, &typByVal);
			if (!typByVal)
				prm->value = datumCopy(prm->value, typByVal, typLen);
		}

		MemoryContextSwitchTo(oldcontext);

		exec_eval_cleanup(estate);

		i++;
	}

	return paramLI;
}

/*
 * Open portal for dynamic query
 *
 * Caution: this resets the stmt_mcontext at exit.  We might eventually need
 * to move that responsibility to the callers, but currently no caller needs
 * to have statement-lifetime temp data that survives past this, so it's
 * simpler to do it here.
 */
static Portal
exec_dynquery_with_params(PLiSQL_execstate * estate,
						  PLiSQL_expr * dynquery,
						  List *params,
						  const char *portalname,
						  int cursorOptions)
{
	Portal		portal;
	Datum		query;
	bool		isnull;
	Oid			restype;
	int32		restypmod;
	char	   *querystr;
	SPIParseOpenOptions options;
	MemoryContext stmt_mcontext = get_stmt_mcontext(estate);
	OraParamScope scope;

	/*
	 * Evaluate the string expression after the EXECUTE keyword. Its result is
	 * the querystring we have to execute.
	 */
	query = exec_eval_expr(estate, dynquery, &isnull, &restype, &restypmod);
	if (isnull)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("query string argument of EXECUTE is null")));

	/* Get the C-String representation */
	querystr = convert_value_to_string(estate, query, restype);

	/* copy it into the stmt_mcontext before we clean up */
	querystr = MemoryContextStrdup(stmt_mcontext, querystr);

	exec_eval_cleanup(estate);

	/*
	 * Open an implicit cursor for the query.  We use SPI_cursor_parse_open
	 * even when there are no params, because this avoids making and freeing
	 * one copy of the plan.
	 */
	memset(&options, 0, sizeof(options));
	options.params = exec_eval_using_params(estate, params);
	options.cursorOptions = cursorOptions;
	options.read_only = estate->readonly_func;
	options.lob_references = ORA_LOB_REFERENCES_PLISQL;

	/* The values for USING can refer to bind variables of the scope before. */
	EnterOraParamScope(&scope, stmt_mcontext);
	portal = SPI_cursor_parse_open(portalname, querystr, &options);
	CurrentOraParamScope = scope.prev;

	if (portal == NULL)
		elog(ERROR, "could not open implicit cursor for query \"%s\": %s",
			 querystr, SPI_result_code_string(SPI_result));
	if (options.params != NULL)
		remember_cursor_lobs(estate, portal, NULL, options.params);

	/* Release transient data */
	MemoryContextReset(stmt_mcontext);

	return portal;
}

/*
 * Return a formatted string with information about an expression's parameters,
 * or NULL if the expression does not take any parameters.
 * The result is in the eval_mcontext.
 */
static char *
format_expr_params(PLiSQL_execstate * estate,
				   const PLiSQL_expr * expr)
{
	int			paramno;
	int			dno;
	StringInfoData paramstr;
	MemoryContext oldcontext;

	if (!expr->paramnos)
		return NULL;

	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

	initStringInfo(&paramstr);
	paramno = 0;
	dno = -1;
	while ((dno = bms_next_member(expr->paramnos, dno)) >= 0)
	{
		Datum		paramdatum;
		Oid			paramtypeid;
		bool		paramisnull;
		int32		paramtypmod;
		PLiSQL_var *curvar;

		curvar = (PLiSQL_var *) estate->datums[dno];

		exec_eval_datum(estate, (PLiSQL_datum *) curvar,
						&paramtypeid, &paramtypmod,
						&paramdatum, &paramisnull);

		appendStringInfo(&paramstr, "%s%s = ",
						 paramno > 0 ? ", " : "",
						 curvar->refname);

		if (paramisnull)
			appendStringInfoString(&paramstr, "NULL");
		else
			appendStringInfoStringQuoted(&paramstr,
										 convert_value_to_string(estate,
																 paramdatum,
																 paramtypeid),
										 -1);

		paramno++;
	}

	MemoryContextSwitchTo(oldcontext);

	return paramstr.data;
}

/*
 * Return a formatted string with information about the parameter values,
 * or NULL if there are no parameters.
 * The result is in the eval_mcontext.
 */
static char *
format_preparedparamsdata(PLiSQL_execstate * estate,
						  ParamListInfo paramLI)
{
	int			paramno;
	StringInfoData paramstr;
	MemoryContext oldcontext;

	if (!paramLI)
		return NULL;

	oldcontext = MemoryContextSwitchTo(get_eval_mcontext(estate));

	initStringInfo(&paramstr);
	for (paramno = 0; paramno < paramLI->numParams; paramno++)
	{
		ParamExternData *prm = &paramLI->params[paramno];

		/*
		 * Note: for now, this is only used on ParamListInfos produced by
		 * exec_eval_using_params(), so we don't worry about invoking the
		 * paramFetch hook or skipping unused parameters.
		 */
		appendStringInfo(&paramstr, "%s$%d = ",
						 paramno > 0 ? ", " : "",
						 paramno + 1);

		if (prm->isnull)
			appendStringInfoString(&paramstr, "NULL");
		else
			appendStringInfoStringQuoted(&paramstr,
										 convert_value_to_string(estate,
																 prm->value,
																 prm->ptype),
										 -1);
	}

	MemoryContextSwitchTo(oldcontext);

	return paramstr.data;
}

/*
 * plisql_out_param_setup
 */
static void
plisql_out_param_setup(void *s)
{
	ExprEvalStep *scratch = (ExprEvalStep *) s;

	scratch->d.out_params.outparam_func = plisql_out_param;

	return;
}

/*
 * plisql_out_param
 * separate the return value of function from the tuple
 * which combined out parameter and the return value,
 * and assign values to out parameters.
 */
static void
plisql_out_param(ExprState *state, ExprEvalStep *op)
{
	PLiSQL_execstate *estate = (PLiSQL_execstate *) op->d.out_params.pestate;
	Datum		value = *op->resvalue;
	bool		isNull = *op->resnull;
	int			nout = op->d.out_params.nout;
	int		   *paramids = op->d.out_params.paramids;
	MemoryContext old;
	Datum		func_retval;
	int			i;
	HeapTupleData tmptup;
	TupleDesc	tupdesc = NULL;

	old = MemoryContextSwitchTo(estate->datum_context);

	tupdesc = deconstruct_composite_datum(value, &tmptup);

	/* assign value to out parameters */
	for (i = 0; i < nout; i++)
	{
		bool		isnull;
		Oid			valtype;
		int32		valtypmod = -1;
		PLiSQL_datum *target;

		target = estate->datums[paramids[i]];

		valtype = TupleDescAttr(tupdesc, i)->atttypid;
		valtypmod = TupleDescAttr(tupdesc, i)->atttypmod;
		value = SPI_getbinval(&tmptup, tupdesc, i + 1, &isnull);

		exec_assign_value(estate, target, value, isnull,
						  valtype, valtypmod);
	}

	/* get the function real return value */
	func_retval = SPI_getbinval(&tmptup, tupdesc, tupdesc->natts, &isNull);
	*op->resnull = isNull;
	*op->resvalue = func_retval;

	ReleaseTupleDesc(tupdesc);
	MemoryContextSwitchTo(old);

	return;
}

/*
 * Add references to the LOBs in the result of a block: one column for each
 * parameter that is a LOB, as OraLobAddReferences() does it for a query.
 * "args" are the values that the client sent for the variables.
 */
static HeapTuple
add_lob_references(PLiSQL_execstate * estate, PLiSQL_row * row, HeapTuple tuple,
				   NullableDatum *args)
{
	TupleDesc	tupdesc;
	Datum	   *values;
	bool	   *nulls;
	int			natts = row->nfields;
	int			nlobs = 0;

	for (int i = 0; i < natts; i++)
		nlobs += OraTypeIsLob(TupleDescAttr(row->rowtupdesc, i)->atttypid, NULL);
	if (nlobs == 0)
		return tuple;

	OraLobFlush();

	values = palloc_array(Datum, natts + nlobs);
	nulls = palloc_array(bool, natts + nlobs);
	heap_deform_tuple(tuple, row->rowtupdesc, values, nulls);
	tupdesc = CreateTemplateTupleDesc(natts + nlobs);
	nlobs = 0;
	for (int i = 0; i < natts; i++)
	{
		PLiSQL_var *var = (PLiSQL_var *) estate->datums[row->varnos[i]];
		OraLobRef  *ref;
		char		name[NAMEDATALEN];

		TupleDescCopyEntry(tupdesc, i + 1, row->rowtupdesc, i + 1);
		if (!OraTypeIsLob(TupleDescAttr(row->rowtupdesc, i)->atttypid, NULL))
			continue;

		snprintf(name, sizeof(name), "lob_ref_%d", i + 1);
		TupleDescInitEntry(tupdesc, natts + nlobs + 1, name, ORA_LOB_REFOID, -1, 0);
		ref = palloc0_object(OraLobRef);
		values[natts + nlobs] = PointerGetDatum(ref);
		nulls[natts + nlobs] = false;
		if (var->isnull)
			nulls[natts + nlobs] = true;
		else if (!args[i].isnull && args[i].value == var->value)
		{
			/* still the LOB of the client */
			if (var->lobs != NULL)
				*ref = var->lobs->refs[0].lob.ref;
			else
				memset(ref, 0xFF, sizeof(OraLobRef));
		}
		else if (var->lobs != NULL)
			OraLobForClient(&var->lobs->refs[0].lob, var->value, ref);
		else
			nulls[natts + nlobs] = true;
		nlobs++;
	}
	TupleDescFinalize(tupdesc);
	row->rowtupdesc = BlessTupleDesc(tupdesc);
	return heap_form_tuple(row->rowtupdesc, values, nulls);
}

/*
 * call plisql anonymous using out parameters.
 * this function would be used when jdbc calls plisql anonymous block.
 * should return out parameters.
 */
static void
plisql_anonymous_return_out_parameter(PLiSQL_execstate * estate, PLiSQL_function * func,
									  FunctionCallInfo fcinfo)
{
	int			i = 0;
	int			j = 0;
	HeapTuple	tup;
	PLiSQL_variable **out_variables = NULL;
	PLiSQL_row *row;
	NullableDatum *args = palloc_array(NullableDatum, func->fn_nargs);

	out_variables = (PLiSQL_variable * *) palloc0(func->fn_nargs * sizeof(PLiSQL_variable *));

	for (i = 0; i < func->fn_nargs; i++)
	{
		PLiSQL_variable *argvariable = (PLiSQL_variable *) estate->datums[func->fn_argvarnos[i]];

		args[j] = fcinfo->args[i];
		if (argvariable->dtype == PLISQL_DTYPE_VAR)
		{
			if (((PLiSQL_var *) argvariable)->info == PROARGMODE_OUT ||
				((PLiSQL_var *) argvariable)->info == PROARGMODE_INOUT)
				out_variables[j++] = (PLiSQL_variable *) estate->datums[func->fn_argvarnos[i]];
		}
		else
		{
			Assert(argvariable->dtype == PLISQL_DTYPE_REC);
			if (((PLiSQL_rec *) argvariable)->info == PROARGMODE_OUT ||
				((PLiSQL_rec *) argvariable)->info == PROARGMODE_INOUT)
				out_variables[j++] = (PLiSQL_variable *) estate->datums[func->fn_argvarnos[i]];
		}
	}

	row = build_row_from_vars(out_variables, j);
	BlessTupleDesc(row->rowtupdesc);

	pfree(out_variables);

	if (!row->rowtupdesc)		/* should not happen */
		elog(ERROR, "row variable has no tupdesc");

	tup = make_tuple_from_row(estate, row, row->rowtupdesc);
	if (tup == NULL)			/* should not happen */
		elog(ERROR, "row not compatible with its own tupdesc");

	if (fcinfo->context != NULL && IsA(fcinfo->context, InlineCodeBlock) &&
		((InlineCodeBlock *) fcinfo->context)->lob_references)
		tup = add_lob_references(estate, row, tup, args);

	estate->retval = HeapTupleGetDatum(tup);
	estate->tuple_store_desc = row->rowtupdesc;
	estate->retisnull = false;
	estate->retistuple = true;

	return;
}

/*
 * plisql_get_current_exception_context
 *
 * Returns the context of the error that is being handled, as far as the routine
 * with the handler, or NULL outside of an exception handler.  This is used for
 * DBMS_UTILITY.FORMAT_ERROR_BACKTRACE and FORMAT_ERROR_STACK.
 *
 * The result is palloc'd.
 */
char *
plisql_get_current_exception_context(void)
{
	static const char prefix[] = "PL/iSQL function ";
	char	   *context;
	char	   *line;
	int			nlines = 0;
	int			ncallers = 0;
	bool		found = false;

	if (exception_handling_estate == NULL ||
		exception_handling_estate->cur_error == NULL ||
		exception_handling_estate->cur_error->context == NULL)
		return NULL;

	/*
	 * The context goes on with the callers of that routine, which don't belong
	 * to the way of the error.  Each has a line, and is still on the stack.
	 */
	for (ErrorContextCallback *cb = error_context_stack; cb != NULL; cb = cb->previous)
	{
		if (cb->callback != plisql_exec_error_callback)
			continue;
		if (found)
			ncallers++;
		else
			found = cb->arg == exception_handling_estate;
	}

	context = pstrdup(exception_handling_estate->cur_error->context);
	for (line = context; line != NULL; line = strchr(line, '\n'))
	{
		if (*line == '\n')
			line++;
		if (strncmp(line, prefix, strlen(prefix)) == 0)
			nlines++;
	}

	for (line = context; line != NULL; line = strchr(line, '\n'))
	{
		if (*line == '\n')
			line++;
		if (strncmp(line, prefix, strlen(prefix)) == 0 &&
			nlines-- <= ncallers && line != context)
		{
			line[-1] = '\0';
			break;
		}
	}

	return context;
}

/*
 * plisql_get_current_exception
 *
 * Get an error of the error stack: with level 0 the one that is being handled,
 * and then the former ones that it was raised in a handler for.  Returns false
 * if there is none, as outside of an exception handler.  *backtrace is as in
 * plisql_get_current_exception_context(), and *with_handler tells whether the
 * routine with the handler belongs to it.
 *
 * This is used for DBMS_UTILITY.FORMAT_ERROR_STACK and FORMAT_ERROR_BACKTRACE.
 */
bool
plisql_get_current_exception(int level, const char **text,
							 const char **backtrace, bool *with_handler)
{
	PLiSQL_former_error *former;

	if (exception_handling_estate == NULL ||
		exception_handling_estate->cur_error == NULL)
		return false;

	if (level == 0)
	{
		*text = plisql_error_stack_text(exception_handling_estate->cur_error);
		*backtrace = plisql_get_current_exception_context();
		*with_handler = exception_handling_estate->cur_from_handler;
		return true;
	}

	former = exception_handling_estate->cur_former;
	while (former != NULL && --level > 0)
		former = former->next;
	if (former == NULL)
		return false;
	*text = former->text;
	*backtrace = former->backtrace;
	*with_handler = former->with_handler;
	return true;
}

/*
 * plisql_is_called_by
 *
 * Is a package, or a procedure or function of its own, on the call stack?  This
 * decides who may set the attributes of an application context.
 */
bool
plisql_is_called_by(const char *schema, const char *name)
{
	Oid			nspid = get_namespace_oid(schema, true);

	if (!OidIsValid(nspid))
		return false;

	for (ErrorContextCallback *cb = error_context_stack; cb != NULL; cb = cb->previous)
	{
		PLiSQL_function *func;
		HeapTuple	tup;
		bool		found = false;

		if (cb->callback != plisql_exec_error_callback)
			continue;
		func = ((PLiSQL_execstate *) cb->arg)->func;

		if (func->item != NULL)
		{
			tup = SearchSysCache1(PKGOID, ObjectIdGetDatum(func->item->pkey));
			if (HeapTupleIsValid(tup))
			{
				Form_pg_package pkg = (Form_pg_package) GETSTRUCT(tup);

				found = pkg->pkgnamespace == nspid &&
					strcmp(NameStr(pkg->pkgname), name) == 0;
				ReleaseSysCache(tup);
			}
		}
		else if (OidIsValid(func->fn_oid))
		{
			tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(func->fn_oid));
			if (HeapTupleIsValid(tup))
			{
				Form_pg_proc proc = (Form_pg_proc) GETSTRUCT(tup);

				found = proc->pronamespace == nspid &&
					strcmp(NameStr(proc->proname), name) == 0;
				ReleaseSysCache(tup);
			}
		}
		if (found)
			return true;
	}
	return false;
}

/*
 * plisql_get_call_stack
 *
 * Returns the current PL/iSQL call stack as a formatted string, one frame
 * per line as "handle\tlineno\tsignature". Package members' signature is
 * schema/package-qualified (see plisql_package_qualified_signature()), not
 * just the bare routine name.
 *
 * This walks the error_context_stack looking for PL/iSQL function contexts,
 * silently skipping any interleaved non-PL/iSQL (e.g. PL/pgSQL) frames --
 * callers that need every frame in true call order regardless of language
 * cannot use this function for that purpose.
 * Used by DBMS_UTILITY.FORMAT_CALL_STACK.
 *
 * Returns NULL if not inside any PL/iSQL function.
 * The returned string is palloc'd in the current memory context.
 */
char *
plisql_get_call_stack(void)
{
	ErrorContextCallback *context;
	StringInfoData buf;
	bool		found_any = false;

	initStringInfo(&buf);

	/* Walk the error context stack */
	for (context = error_context_stack; context != NULL; context = context->previous)
	{
		/* Check if this is a PL/iSQL execution context */
		if (context->callback == plisql_exec_error_callback)
		{
			PLiSQL_execstate *estate = (PLiSQL_execstate *) context->arg;
			int			lineno = 0;
			char	   *signature;
			char	   *qualified_signature;

			/* Get current line number */
			if (estate->err_var != NULL)
				lineno = estate->err_var->lineno;
			else if (estate->err_stmt != NULL)
				lineno = estate->err_stmt->lineno;

			/*
			 * Package members' fn_signature is only ever the bare routine
			 * name (see plisql_build_subproc_function_internal()); qualify it
			 * with the owning package's schema/name, same as the
			 * error-context callback above, so callers of this function don't
			 * have to re-derive package identity themselves.
			 *
			 * qualified_signature, when non-NULL, is a fresh palloc'd string
			 * we own and must free below; the fn_signature fallback is
			 * borrowed from the long-lived function cache.
			 */
			qualified_signature = plisql_package_qualified_signature(estate->func);
			signature = qualified_signature != NULL ? qualified_signature : estate->func->fn_signature;

			/* Add to stack output */
			if (found_any)
				appendStringInfoChar(&buf, '\n');

			appendStringInfo(&buf, "%p\t%d\t%s",
							 (void *) estate->func,
							 lineno,
							 signature);
			found_any = true;

			if (qualified_signature != NULL)
				pfree(qualified_signature);
		}
	}

	if (!found_any)
	{
		pfree(buf.data);
		return NULL;
	}

	return buf.data;
}
