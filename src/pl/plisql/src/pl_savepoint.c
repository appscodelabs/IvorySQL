/*-------------------------------------------------------------------------
 *
 * pl_savepoint.c
 *	  Savepoints of PL/iSQL, and the subtransactions that a routine runs in
 *
 * A savepoint is a subtransaction that begins at the SAVEPOINT statement.  As in
 * Oracle, it stays until the transaction ends, the transaction is rolled back to
 * an earlier savepoint, or its name is used again.
 *
 * But subtransactions are nested, and the code that calls a routine relies on
 * being in the same one afterwards.  So they can only stay open if it is
 * PL/iSQL that has called the routine, or the client did it with a statement of
 * its own in a transaction block.  PL/iSQL takes them over before its next
 * statement, see plisql_adopt_savepoints().  In the other case, they become
 * savepoints as those of SQL.  If a routine is called by an SQL statement, or
 * has a SET clause, its savepoints end with it.
 *
 * The other way around, a routine can roll back to a savepoint that was set
 * before it was called, although its callers are in the subtransactions after
 * that.  See rollback_to_outer().
 *
 * In a block with exception handlers, an error undoes only the statement that
 * failed, and not what the block has done before.  So after each statement,
 * plisql_keep_statement() hands over its work to the transaction around the
 * block, or to the last savepoint, and the subtransaction has nothing but the
 * statement that is running.  See KeepSubTransactionWork().  This also means
 * that COMMIT and ROLLBACK can end the subtransactions, and begin them again in
 * the next transaction.
 *
 * What is a statement?  A procedure or function that PL/iSQL calls is not one,
 * but each of the statements in it.  Everything that SQL calls is a part of the
 * SQL statement, and is undone with it.  The chain_level of a routine tells
 * where that boundary is.
 *
 * If plisql.statement_rollback is off for a routine, its blocks are undone
 * completely, as in PL/pgSQL.
 *
 * EXECUTE IMMEDIATE of a block or CALL is a statement, too: if it fails, all that
 * it has done since the last COMMIT is undone.  But otherwise it is as if PL/iSQL
 * had called it, so its savepoints stay, and it can use the earlier ones.
 *
 * All the subtransactions that routines are in are kept in one stack.  For
 * example, if a procedure P sets a savepoint, and its caller has a block with
 * handlers: the block of the caller, the savepoint, the statement level of P.
 *
 * Portions Copyright (c) 2026-2027, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/pl/plisql/src/pl_savepoint.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/autonomous.h"
#include "access/htup_details.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/pg_proc.h"
#include "executor/executor.h"
#include "executor/spi.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc_tables.h"
#include "utils/memutils.h"
#include "utils/ora_compatible.h"
#include "utils/portal.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"

#include "plisql.h"

typedef enum PLiSQL_subxact_kind
{
	SUBXACT_BLOCK,				/* body of a block with exception handlers */
	SUBXACT_SAVEPOINT,			/* or what is left of something else, in which
								 * there are savepoints */
	SUBXACT_STATEMENT,			/* for a statement after a savepoint, in a block
								 * with exception handlers */
	SUBXACT_DYNAMIC,			/* a block run by EXECUTE IMMEDIATE, in a block
								 * with exception handlers */
} PLiSQL_subxact_kind;

/* A savepoint from outside of a dynamic block that has moved in it */
typedef struct PLiSQL_moved_savepoint
{
	char	   *name;
	bool		gone;			/* rolled back to an earlier one after that */
} PLiSQL_moved_savepoint;

/*
 * A subtransaction of a routine.
 *
 * Those of blocks, also of dynamic ones, live as long as the block, in the
 * memory of the routine, because COMMIT ends the subtransaction but not the
 * block.  The others are in TopTransactionContext, like the subtransactions
 * themselves.
 */
struct PLiSQL_subxact
{
	PLiSQL_subxact *next;		/* the one that this one is in */
	PLiSQL_execstate *estate;	/* the execution of a routine it belongs to, or
								 * NULL if that has ended */
	PLiSQL_subxact_kind kind;
	char	   *name;			/* name of the savepoint, or NULL if that is
								 * gone */
	bool		moved;			/* was the name used in an SQL statement? */
	bool		parent_worked;	/* had the enclosing subtransaction done
								 * anything when this one began? */
	int			level;			/* nesting level, or 0 if it has ended */
	int			base;			/* level that gets the work of a statement when
								 * it is done, or 0 if that stays here */
	int			work_level;		/* the same, but still set if the block has
								 * ended and only the savepoints in it stay */
	SubTransactionId subid;
	SubTransactionId parent_subid;

	List	   *savepoints_moved;	/* of a dynamic block */

	/* between COMMIT and the new subtransaction: who to be after an error */
	Oid			userid;
	int			sec_context;

	/* what to go back to when it ends */
	ResourceOwner oldowner;
	ExprContext *old_econtext;

	ResourceOwner owner;		/* the one of the subtransaction */
};

/* GUC */
bool		plisql_statement_rollback = true;

static PLiSQL_subxact *subxact_stack = NULL;

/* Are there some in it whose routine has ended?  They are the last ones. */
bool		plisql_savepoints_left = false;

/* The blocks to begin again after COMMIT or ROLLBACK, outermost first */
static PLiSQL_subxact *ended_blocks = NULL;

/* The level that the client's command was in before that */
static int	ended_client_level = 1;

/* Level of the subtransaction in which a cursor was opened last, or 0 */
static int	opened_cursor_level = 0;

static void begin_subxact(PLiSQL_subxact *subxact);
static PLiSQL_subxact *push_subxact(PLiSQL_execstate *estate,
									PLiSQL_subxact_kind kind,
									const char *name, bool parent_worked);
static void abort_to_level(int level);
static void leave_subxact(PLiSQL_subxact *subxact);
static void pop_subxact(void);
static void commit_top_subxact(void);
static PLiSQL_subxact *own_subxact(PLiSQL_execstate *estate);
static void release_subxacts(PLiSQL_execstate *estate);
static bool has_usable_name(PLiSQL_subxact *subxact);
static bool in_statement_block(PLiSQL_execstate *estate);
static void begin_statement_level(PLiSQL_execstate *estate);
static void adopt_subxacts(PLiSQL_execstate *estate, bool failed);
static void forget_name(PLiSQL_subxact *subxact);
static void set_savepoint(PLiSQL_execstate *estate, const char *name);
static bool name_is_known(PLiSQL_execstate *estate, const char *name);
static void clean_up_after_error(PLiSQL_subxact *block);
static void undo_block(PLiSQL_execstate *estate, PLiSQL_subxact *block);
static PLiSQL_subxact *find_savepoint(PLiSQL_execstate *estate,
									  const char *name);
static void rollback_to_outer(PLiSQL_execstate *estate, const char *name);
static void check_not_in_trigger(PLiSQL_execstate *estate,
								 const char *command);

/*
 * Does the routine have its own setting, from ALTER ... SET?
 *
 * The line "#statement_rollback" in the source has precedence.
 */
PLiSQL_statement_rollback
plisql_statement_rollback_of_config(HeapTuple procTup)
{
	PLiSQL_statement_rollback result = PLISQL_STATEMENT_ROLLBACK_DEFAULT;
	bool		isnull;
	Datum		config = SysCacheGetAttr(PROCOID, procTup,
										 Anum_pg_proc_proconfig, &isnull);
	List	   *names;
	List	   *values;
	ListCell   *name;
	ListCell   *value;

	if (isnull)
		return result;

	TransformGUCArray(DatumGetArrayTypeP(config), &names, &values);
	forboth(name, names, value, values)
	{
		bool		on;

		if (pg_strcasecmp(lfirst(name), "plisql.statement_rollback") == 0 &&
			parse_bool(lfirst(value), &on))
			result = on ? PLISQL_STATEMENT_ROLLBACK_ON : PLISQL_STATEMENT_ROLLBACK_OFF;
	}
	return result;
}

/*
 * Does an error with a handler undo only the statement that failed?
 *
 * That depends on the routine that has the handler, and never on its caller.
 * So if it has no own setting, take that of the session, and not what the SET
 * clause of a function has put in its place while that function is running.
 */
bool
plisql_rolls_back_statements(PLiSQL_function *func)
{
	static struct config_generic *parameter = NULL;
	bool		result = plisql_statement_rollback;

	if (func->statement_rollback != PLISQL_STATEMENT_ROLLBACK_DEFAULT)
		return func->statement_rollback == PLISQL_STATEMENT_ROLLBACK_ON;

	if (parameter == NULL)
		parameter = find_option("plisql.statement_rollback", false, false, ERROR);
	for (GucStack *stack = parameter->stack; stack != NULL; stack = stack->prev)
	{
		if (stack->state == GUC_SAVE)
			result = stack->prior.val.boolval;
	}
	return result;
}

/*
 * Begin the subtransaction of an entry, which is not in the stack yet.  The
 * caller has to create an expression context for it.
 */
static void
begin_subxact(PLiSQL_subxact *subxact)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	PLiSQL_subxact *outer = subxact_stack;

	subxact->oldowner = CurrentResourceOwner;
	subxact->old_econtext = subxact->estate->eval_econtext;
	subxact->parent_subid = GetCurrentSubTransactionId();

	BeginInternalSubTransaction(NULL);
	/* Want to run statements inside function's memory context */
	MemoryContextSwitchTo(oldcontext);

	subxact->subid = GetCurrentSubTransactionId();
	subxact->level = GetCurrentTransactionNestLevel();
	subxact->owner = CurrentResourceOwner;
	subxact->base = 0;
	subxact->work_level = 0;
	subxact->savepoints_moved = NIL;
	if (subxact->kind == SUBXACT_SAVEPOINT || subxact->kind == SUBXACT_DYNAMIC ||
		(subxact->kind == SUBXACT_BLOCK && !subxact->estate->statement_rollback))
		return;

	/*
	 * Statements that are done belong to the subtransaction around this one.
	 * But if that is a block or statement as well, we are in one of its
	 * statements, and it is not that statement which is done: go on outwards,
	 * unless there is SQL between them.
	 */
	if (outer != NULL && outer->base > 0 && outer->level == subxact->level - 1 &&
		outer->level > subxact->estate->chain_level)
		subxact->base = outer->base;
	else
		subxact->base = subxact->level - 1;
	subxact->work_level = subxact->base;
	SetSubTransactionWorkLevel(subxact->base);
}

/*
 * A statement is done.  If we are in a block with exception handlers, an error
 * of a later statement must not undo it.
 *
 * The block can be one of a calling routine.  But if it was SQL that called us,
 * this is only a part of that SQL statement.
 */
void
plisql_keep_statement(PLiSQL_execstate *estate)
{
	int			level;

	if (subxact_stack == NULL || subxact_stack->base == 0)
		return;
	level = subxact_stack->level;
	if (level <= estate->chain_level || level != GetCurrentTransactionNestLevel())
		return;

	if ((SubTransactionHasWork() || opened_cursor_level >= level) &&
		!IsInParallelMode())
	{
		KeepSubTransactionWork();
		opened_cursor_level = Min(opened_cursor_level, subxact_stack->base);
	}
}

/*
 * A cursor has been opened that outlives the statement.  Oracle doesn't close
 * it when there is an error later.
 */
void
plisql_remember_cursor(Portal portal)
{
	portal->plCursor = true;
	opened_cursor_level = GetCurrentTransactionNestLevel();
}

/*
 * COMMIT ends the subtransaction, and it begins again in the next transaction.
 */
static bool
outlives_transaction(PLiSQL_subxact_kind kind)
{
	return kind == SUBXACT_BLOCK || kind == SUBXACT_DYNAMIC;
}

static PLiSQL_subxact *
push_subxact(PLiSQL_execstate *estate, PLiSQL_subxact_kind kind,
			 const char *name, bool parent_worked)
{
	PLiSQL_subxact *subxact;

	subxact = (PLiSQL_subxact *)
		MemoryContextAllocZero(outlives_transaction(kind) ?
							   estate->datum_context : TopTransactionContext,
							   sizeof(PLiSQL_subxact));
	subxact->estate = estate;
	subxact->kind = kind;
	if (name != NULL)
		subxact->name = MemoryContextStrdup(TopTransactionContext, name);
	subxact->parent_worked = parent_worked;

	begin_subxact(subxact);

	subxact->next = subxact_stack;
	subxact_stack = subxact;

	return subxact;
}

/*
 * Roll back all subtransactions down to the given level, including those that
 * code called from there has left behind.
 */
static void
abort_to_level(int level)
{
	while (GetCurrentTransactionNestLevel() >= level)
		RollbackAndReleaseCurrentSubTransaction();
}

/*
 * Restore the environment of the time before the subtransaction, which has
 * ended.
 */
static void
leave_subxact(PLiSQL_subxact *subxact)
{
	CurrentResourceOwner = subxact->oldowner;

	/* The inner econtext was cleaned up at the end of the subtransaction */
	subxact->estate->eval_econtext = subxact->old_econtext;
}

/*
 * Remove the top entry of the stack.  The memory of a block's entry belongs to
 * the block, if that is still running.
 */
static void
pop_subxact(void)
{
	PLiSQL_subxact *subxact = subxact_stack;

	subxact_stack = subxact->next;
	subxact->level = 0;
	forget_name(subxact);
	if (subxact->kind == SUBXACT_SAVEPOINT || subxact->kind == SUBXACT_STATEMENT)
		pfree(subxact);
}

static void
commit_top_subxact(void)
{
	MemoryContext oldcontext = CurrentMemoryContext;

	Assert(subxact_stack->level == GetCurrentTransactionNestLevel());

	ReleaseCurrentSubTransaction();
	MemoryContextSwitchTo(oldcontext);
	leave_subxact(subxact_stack);
	pop_subxact();
}

/*
 * The innermost subtransaction if it belongs to this execution, else NULL
 */
static PLiSQL_subxact *
own_subxact(PLiSQL_execstate *estate)
{
	if (subxact_stack != NULL && subxact_stack->estate == estate)
		return subxact_stack;
	return NULL;
}

/*
 * Commit all subtransactions of this execution.
 *
 * This moves the work that was done after savepoints to the level outside, which
 * can be that of a statement.  It's done, so hand it over as well.
 */
static void
release_subxacts(PLiSQL_execstate *estate)
{
	while (own_subxact(estate) != NULL)
		commit_top_subxact();
	plisql_keep_statement(estate);
}

static bool
has_usable_name(PLiSQL_subxact *subxact)
{
	return subxact->name != NULL && !subxact->moved;
}

static void
forget_name(PLiSQL_subxact *subxact)
{
	if (subxact->name != NULL)
		pfree(subxact->name);
	subxact->name = NULL;
}

/*
 * Is there a block around the current statement, here or in a routine that
 * called us, whose handlers see what was done before the statement?
 */
static bool
in_statement_block(PLiSQL_execstate *estate)
{
	int			level = subxact_stack ? subxact_stack->level : 0;

	for (PLiSQL_subxact *s = subxact_stack; s != NULL; s = s->next)
	{
		/* SQL, or a subtransaction of something else, is between them */
		if (s->level != level || level <= estate->chain_level)
			break;
		if (s->kind == SUBXACT_DYNAMIC)
			break;				/* an error undoes all of it */
		if (s->kind == SUBXACT_BLOCK)
			return s->base > 0;
		level--;
	}
	return false;
}

/*
 * After a savepoint: if an error must undo only the statement, that needs a
 * subtransaction inside the one of the savepoint.
 */
static void
begin_statement_level(PLiSQL_execstate *estate)
{
	if (subxact_stack->base == 0 && in_statement_block(estate))
	{
		push_subxact(estate, SUBXACT_STATEMENT, NULL, false);
		plisql_create_econtext(estate);
	}
}

/*
 * Take over the subtransactions that others have left open.
 *
 * They were begun for the user and the expression context of a routine that is
 * not running any more.  From now on, they are like those that a SAVEPOINT
 * statement in this routine has begun.
 *
 * If a routine has failed, its execution state is gone, too, and the entries
 * still point to it.
 */
static void
adopt_subxacts(PLiSQL_execstate *estate, bool failed)
{
	Oid			userid;
	int			sec_context;
	List	   *subxacts = NIL;
	ListCell   *lc;
	PLiSQL_subxact *s;

	for (s = subxact_stack; s != NULL && s->level > estate->chain_level; s = s->next)
	{
		if (failed ? s->estate == estate : s->estate != NULL)
			break;
		subxacts = lcons(s, subxacts);
	}
	if (subxacts == NIL)
		return;

	GetUserIdAndSecContext(&userid, &sec_context);
	SetSubTransactionUser(((PLiSQL_subxact *) linitial(subxacts))->level,
						  userid, sec_context);

	/* outermost first */
	foreach(lc, subxacts)
	{
		s = (PLiSQL_subxact *) lfirst(lc);
		s->estate = estate;
		s->old_econtext = estate->eval_econtext;
		plisql_create_econtext_in(estate, s->subid);
	}
	CurrentResourceOwner = subxact_stack->owner;
	list_free(subxacts);

	/* There can be some of a routine that has called us with SQL */
	plisql_savepoints_left = false;
	for (s = subxact_stack; s != NULL; s = s->next)
	{
		if (s->estate == NULL)
			plisql_savepoints_left = true;
	}
}

/*
 * A routine that was called in the last statement or expression has set
 * savepoints, and they stay.
 */
void
plisql_adopt_savepoints(PLiSQL_execstate *estate)
{
	if (subxact_stack->estate == NULL)
		adopt_subxacts(estate, false);
}

/*
 * A routine that was called can have left savepoints.  Return the
 * subtransaction outside of these, which is that of the caller.
 */
SubTransactionId
plisql_subxact_of_caller(void)
{
	SubTransactionId subid = GetCurrentSubTransactionId();

	for (PLiSQL_subxact *s = subxact_stack; s != NULL && s->estate == NULL; s = s->next)
		subid = s->parent_subid;
	return subid;
}

/*
 * Begin the subtransaction for the body of a block with exception handlers.
 * The caller has to create an expression context for it.
 */
PLiSQL_subxact *
plisql_begin_block(PLiSQL_execstate *estate)
{
	if (plisql_savepoints_left)
		plisql_adopt_savepoints(estate);

	return push_subxact(estate, SUBXACT_BLOCK, NULL,
						TransactionIdIsValid(GetCurrentTransactionIdIfAny()));
}

/*
 * EXECUTE IMMEDIATE is about to run a block or CALL.  If an error can undo that
 * without what was done before, begin a subtransaction for it, which ends with
 * plisql_release_block() or plisql_abort_block().  Else return NULL.
 */
PLiSQL_subxact *
plisql_begin_dynamic(PLiSQL_execstate *estate)
{
	PLiSQL_subxact *subxact;

	if (plisql_savepoints_left)
		plisql_adopt_savepoints(estate);
	if (!in_statement_block(estate))
		return NULL;

	subxact = push_subxact(estate, SUBXACT_DYNAMIC, NULL,
						   TransactionIdIsValid(GetCurrentTransactionIdIfAny()));
	plisql_create_econtext(estate);
	return subxact;
}

/*
 * A savepoint is set, or it is gone because of ROLLBACK TO an earlier one.  Let
 * the dynamic blocks that we are in know that, if the savepoint was there before
 * they began.  "place" is the former place, or NULL if that is unknown or one of
 * the client.
 */
static void
note_savepoint(const char *name, PLiSQL_subxact *place, bool gone)
{
	bool		inside = true;
	MemoryContext oldcontext = MemoryContextSwitchTo(TopTransactionContext);

	for (PLiSQL_subxact *s = subxact_stack; s != NULL; s = s->next)
	{
		PLiSQL_moved_savepoint *savepoint = NULL;

		if (s == place)
			inside = false;
		if (s->kind != SUBXACT_DYNAMIC)
			continue;
		foreach_ptr(PLiSQL_moved_savepoint, old, s->savepoints_moved)
		{
			if (strcmp(old->name, name) == 0)
			{
				savepoint = old;
				s->savepoints_moved =
					foreach_delete_current(s->savepoints_moved, old);
				break;
			}
		}
		if (savepoint == NULL)
		{
			if (!inside)
				continue;
			savepoint = palloc_object(PLiSQL_moved_savepoint);
			savepoint->name = pstrdup(name);
		}
		savepoint->gone = gone;
		/* They are in the order in which they were set last */
		s->savepoints_moved = lappend(s->savepoints_moved, savepoint);
	}
	MemoryContextSwitchTo(oldcontext);
}

/*
 * A block ends, or only its body.  Commit its subtransaction, except if there
 * are savepoints in it, because these stay.  Then it stays as well, but is of
 * no more use.
 */
void
plisql_release_block(PLiSQL_execstate *estate, PLiSQL_subxact *block)
{
	if (plisql_savepoints_left)
		plisql_adopt_savepoints(estate);

	/* COMMIT or ROLLBACK can have ended it */
	if (block->level > 0)
	{
		while (subxact_stack != block && !has_usable_name(subxact_stack))
			commit_top_subxact();

		if (subxact_stack == block)
			commit_top_subxact();
		else
		{
			PLiSQL_subxact *left = (PLiSQL_subxact *)
				MemoryContextAlloc(TopTransactionContext, sizeof(PLiSQL_subxact));
			PLiSQL_subxact *inner = subxact_stack;

			*left = *block;
			left->kind = SUBXACT_SAVEPOINT;
			left->base = 0;
			while (inner->next != block)
				inner = inner->next;
			inner->next = left;
			begin_statement_level(estate);
		}
	}
	pfree(block);
	plisql_keep_statement(estate);
}

/*
 * After an error in a block, its subtransaction and the savepoints in it stay.
 * But the code that was running is gone: routines that were called, and loops.
 * Clean up after them, as the abort of the subtransactions would do.
 */
static void
clean_up_after_error(PLiSQL_subxact *block)
{
	for (PLiSQL_subxact *s = subxact_stack; s != block->next; s = s->next)
	{
		DropAbandonedPortals(s->subid);
		AtEOSubXact_SPI(false, s->subid);
	}
	AtSubAbort_Snapshot(block->level);
}

/*
 * There was an error in the body of a block: roll back the statement that
 * failed, or the whole body if the routine wants that.
 *
 * The statement can have called routines that have set savepoints.  They are
 * taken over as if it had ended without an error.
 */
void
plisql_abort_block(PLiSQL_execstate *estate, PLiSQL_subxact *block)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	PLiSQL_subxact *dynamic = NULL;
	PLiSQL_subxact failed;
	List	   *savepoints = NIL;
	bool		own;

	if (block->base == 0)
	{
		undo_block(estate, block);
		return;
	}

	/*
	 * What has been done is not in the innermost one any more.  But if it is a
	 * part of a dynamic block, that failed as a whole.
	 */
	for (PLiSQL_subxact *s = subxact_stack; s != block; s = s->next)
	{
		if (s->kind == SUBXACT_DYNAMIC)
			dynamic = s;
	}
	failed = dynamic ? *dynamic : *subxact_stack;
	own = (failed.estate == estate);
	foreach_ptr(PLiSQL_moved_savepoint, savepoint, failed.savepoints_moved)
	{
		if (!savepoint->gone)
			savepoints = lappend(savepoints, pstrdup(savepoint->name));
	}

	/* This can free the entries of routines that were called */
	while (subxact_stack != NULL && subxact_stack->level >= failed.level)
		pop_subxact();
	abort_to_level(failed.level);
	MemoryContextSwitchTo(oldcontext);
	if (own)
	{
		leave_subxact(&failed);
		if (dynamic != NULL)
			pfree(dynamic);
	}
	if (block->level > 0)
		clean_up_after_error(block);
	if (!own)
	{
		PLiSQL_subxact *s = subxact_stack;
		Oid			userid;
		int			sec_context;

		/*
		 * The routine that failed can have been running as another user.  Our
		 * own innermost subtransaction knows who we are.
		 */
		while (s->estate != estate)
			s = s->next;
		GetSubTransactionUser(s->level, &userid, &sec_context);
		SetUserIdAndSecContext(userid, sec_context);

		plisql_drop_econtexts(estate);
		CurrentResourceOwner = subxact_stack->owner;
		adopt_subxacts(estate, true);
	}

	/* See undo_block() */
	estate->eval_tuptable = NULL;
	plisql_release_block(estate, block);
	ResetExprContext(estate->eval_econtext);

	/*
	 * In Oracle, a savepoint that was set again in a statement that failed is
	 * where the statement began.
	 */
	foreach_ptr(char, name, savepoints)
		set_savepoint(estate, name);
}

/*
 * Roll back the body of a block.
 *
 * In Oracle, the handler sees what the body did, and can roll back to a
 * savepoint to get rid of it.  If nothing was changed in the block before the
 * savepoint, the savepoint is the state that we are in now, so set it again for
 * the handler.  Else that state is lost, and so is the savepoint.
 */
static void
undo_block(PLiSQL_execstate *estate, PLiSQL_subxact *block)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	bool		parent_worked = block->parent_worked;
	PLiSQL_subxact *subxact;
	List	   *inner = NIL;
	List	   *names = NIL;
	ListCell   *lc;

	/* outermost first */
	for (subxact = subxact_stack; subxact != block; subxact = subxact->next)
		inner = lcons(subxact, inner);

	foreach(lc, inner)
	{
		subxact = (PLiSQL_subxact *) lfirst(lc);
		if (subxact->parent_worked)
			break;
		if (has_usable_name(subxact))
			names = lappend(names, pstrdup(subxact->name));
	}
	list_free(inner);

	abort_to_level(block->level);
	MemoryContextSwitchTo(oldcontext);
	leave_subxact(block);

	while (subxact_stack != block)
		pop_subxact();
	pop_subxact();
	pfree(block);
	plisql_savepoints_left = false;

	/*
	 * Must clean up the econtext too.  However, any tuple table made in the
	 * subxact will have been thrown away by SPI during subxact abort, so we
	 * don't need to (and mustn't try to) free the eval_tuptable.
	 */
	estate->eval_tuptable = NULL;
	ResetExprContext(estate->eval_econtext);

	foreach(lc, names)
	{
		push_subxact(estate, SUBXACT_SAVEPOINT, (char *) lfirst(lc),
					 parent_worked);
		plisql_create_econtext(estate);
		parent_worked = false;
	}
	list_free_deep(names);
}

/*
 * A routine has failed.  If it was called by PL/iSQL, the block that catches the
 * error will take care of its savepoints.  Any other code that could catch it
 * knows nothing of them, so they have to end.
 *
 * chain_level is that of the routine, whose execution state is gone.
 */
void
plisql_abort_savepoints(PLiSQL_execstate *caller, int chain_level)
{
	MemoryContext context;
	MemoryContext oldcontext;
	ErrorData  *edata;
	PLiSQL_subxact *s;
	ResourceOwner oldowner = NULL;
	int			level = 0;

	if (subxact_stack == NULL || subxact_stack->level <= chain_level ||
		(caller != NULL && caller->chain_level == chain_level))
		return;

	/*
	 * The abort could need the error stack.  FreeErrorData() doesn't free all
	 * of the copy, so that gets its own context.
	 */
	context = AllocSetContextCreate(TopTransactionContext, "PL/iSQL error",
									ALLOCSET_SMALL_SIZES);
	oldcontext = MemoryContextSwitchTo(context);
	edata = CopyErrorData();
	FlushErrorState();

	for (s = subxact_stack; s != NULL && s->level > chain_level; s = s->next)
	{
		level = s->level;
		oldowner = s->oldowner;
	}
	abort_to_level(level);
	CurrentResourceOwner = oldowner;
	while (subxact_stack != NULL && subxact_stack->level > chain_level)
		pop_subxact();

	plisql_savepoints_left = false;
	for (s = subxact_stack; s != NULL; s = s->next)
	{
		if (s->estate == NULL)
			plisql_savepoints_left = true;
	}

	/* Our caller goes on with the error */
	PG_TRY();
	{
		ReThrowError(edata);
	}
	PG_CATCH();
	{
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(context);
}

/*
 * Are there savepoints to take care of at the end of this routine?
 */
bool
plisql_has_savepoints(PLiSQL_execstate *estate)
{
	return own_subxact(estate) != NULL || plisql_savepoints_left ||
		estate->savepoint_names != NIL;
}

static void
remember_name(PLiSQL_execstate *estate, const char *name)
{
	MemoryContext oldcontext;
	ListCell   *lc;

	foreach(lc, estate->savepoint_names)
	{
		if (strcmp((char *) lfirst(lc), name) == 0)
			return;
	}
	oldcontext = MemoryContextSwitchTo(estate->datum_context);
	estate->savepoint_names = lappend(estate->savepoint_names, pstrdup(name));
	MemoryContextSwitchTo(oldcontext);
}

/*
 * Leave the subtransactions of this routine open.  This only undoes what
 * belongs to the routine.
 */
static void
leave_subxacts(PLiSQL_execstate *estate)
{
	for (PLiSQL_subxact *s = subxact_stack; s != NULL; s = s->next)
	{
		if (s->estate == NULL && s->level > estate->chain_level)
			continue;			/* left by a routine that we have called */
		if (s->estate != estate)
			break;
		plisql_destroy_econtext(estate);
		leave_subxact(s);
		s->estate = NULL;
	}
	plisql_savepoints_left = true;
}

/*
 * A routine has reached its regular end.  Its savepoints stay if that is
 * possible, see the top of this file.
 */
void
plisql_end_savepoints(PLiSQL_execstate *estate)
{
	PLiSQL_execstate *caller = plisql_direct_caller(estate);
	bool		can_stay = !estate->func->fn_has_config &&
		!estate->func->fn_is_autonomous;
	bool		used = false;
	ListCell   *lc;
	PLiSQL_subxact *s;

	plisql_keep_statement(estate);

	for (s = subxact_stack; s != NULL && s->level > estate->chain_level; s = s->next)
	{
		if (s->estate != NULL && s->estate != estate)
			break;
		used = used || has_usable_name(s);
	}

	if (caller != NULL && used && can_stay)
		leave_subxacts(estate);
	else
	{
		if (plisql_savepoints_left)
			plisql_adopt_savepoints(estate);
		if (!used || !can_stay || caller != NULL ||
			!plisql_called_by_client(estate) || !InClientTransactionBlock())
			release_subxacts(estate);
	}

	/* The names are not valid for earlier savepoints any more */
	foreach(lc, estate->savepoint_names)
	{
		char	   *name = (char *) lfirst(lc);

		if (caller != NULL)
		{
			remember_name(caller, name);
			continue;
		}
		for (s = subxact_stack; s != NULL; s = s->next)
		{
			if (s->estate != estate && s->name != NULL && strcmp(s->name, name) == 0)
				s->moved = true;
		}
		ForgetSavepoint(name);
	}

	if (caller != NULL || own_subxact(estate) == NULL)
		return;

	/* From now on they belong to the client */
	while (!has_usable_name(subxact_stack))
		commit_top_subxact();
	leave_subxacts(estate);
	while (subxact_stack != NULL && subxact_stack->estate == NULL)
	{
		NameSubTransaction(subxact_stack->level, subxact_stack->name);
		pop_subxact();
	}
	plisql_savepoints_left = false;
}

/*
 * COMMIT and ROLLBACK end all savepoints.
 *
 * If blocks are to be undone by errors, this ends only those of the routine,
 * and it will fail if the routine is in a block with exception handlers, or its
 * caller is in a subtransaction.  Else SPI does it with the functions below.
 */
void
plisql_release_savepoints(PLiSQL_execstate *estate)
{
	if (estate->statement_rollback)
		return;
	while (own_subxact(estate) != NULL && subxact_stack->kind != SUBXACT_BLOCK)
		commit_top_subxact();
}

/*
 * At the end of a transaction the subtransactions are gone.
 */
void
plisql_forget_subxacts(void)
{
	subxact_stack = NULL;
	plisql_savepoints_left = false;
	opened_cursor_level = 0;
}

/*
 * COMMIT and ROLLBACK in a block with exception handlers.  The subtransactions
 * have nothing but the statement that is running, which is the COMMIT.  So they
 * can end before it, and those of blocks begin again in the next transaction.
 *
 * It's different for blocks that are to be undone by errors, and for
 * subtransactions of others.
 */
static bool
can_renew_subxacts(void)
{
	int			level = GetCurrentTransactionNestLevel();

	for (PLiSQL_subxact *s = subxact_stack; s != NULL; s = s->next)
	{
		if (s->level != level)
			return false;
		if (s->estate != NULL && s->kind != SUBXACT_DYNAMIC &&
			!s->estate->statement_rollback)
			return false;
		level--;
	}
	return level == GetClientLevel();
}

static void
end_subxacts(void)
{
	PLiSQL_subxact *next;

	ended_blocks = NULL;
	for (PLiSQL_subxact *s = subxact_stack; s != NULL; s = next)
	{
		next = s->next;
		if (outlives_transaction(s->kind))
		{
			GetSubTransactionUser(s->level, &s->userid, &s->sec_context);
			s->next = ended_blocks;
			ended_blocks = s;
		}
	}
	subxact_stack = NULL;

	while (GetCurrentTransactionNestLevel() > GetClientLevel())
		ReleaseCurrentSubTransaction();
	ended_client_level = GetClientLevel();
}

static void
renew_subxacts(void)
{
	PLiSQL_execstate *estate = NULL;
	SubTransactionId *oldids;
	SubTransactionId *newids;
	Oid			save_userid;
	int			save_sec_context;
	int			n = 0;

	for (PLiSQL_subxact *s = ended_blocks; s != NULL; s = s->next)
		n++;
	oldids = palloc_array(SubTransactionId, n);
	newids = palloc_array(SubTransactionId, n);
	GetUserIdAndSecContext(&save_userid, &save_sec_context);

	/* The savepoints of the client are gone */
	for (PLiSQL_execstate *e = plisql_routine_state.estate; e != NULL; e = e->caller)
	{
		if (e->chain_level == ended_client_level)
			e->chain_level = GetClientLevel();
	}
	if (plisql_routine_state.chain_level == ended_client_level)
		plisql_routine_state.chain_level = GetClientLevel();

	n = 0;
	while (ended_blocks != NULL)
	{
		PLiSQL_subxact *subxact = ended_blocks;

		ended_blocks = subxact->next;
		if (subxact->estate != estate)
		{
			/* The simple-expression infrastructure of the routine is gone */
			estate = subxact->estate;
			estate->simple_eval_estate = NULL;
			estate->simple_eval_resowner = NULL;
			plisql_create_econtext(estate);
		}

		/*
		 * An error makes us the user that began the subtransaction.  The
		 * transaction was started as the outer user, see exec_transaction().
		 */
		SetUserIdAndSecContext(subxact->userid, subxact->sec_context);

		oldids[n] = subxact->subid;
		begin_subxact(subxact);
		newids[n++] = subxact->subid;
		subxact->parent_worked = false;
		subxact->next = subxact_stack;
		subxact_stack = subxact;
		plisql_create_econtext(estate);
	}

	SetUserIdAndSecContext(save_userid, save_sec_context);
	SPI_renew_subids(n, oldids, newids);
	pfree(oldids);
	pfree(newids);
}

const SPIRenewSubXacts plisql_renew_subxacts = {
	.allowed = can_renew_subxacts,
	.end = end_subxacts,
	.begin = renew_subxacts,
};

static PLiSQL_subxact *
find_savepoint(PLiSQL_execstate *estate, const char *name)
{
	for (PLiSQL_subxact *s = own_subxact(estate);
		 s != NULL && s->estate == estate;
		 s = s->next)
	{
		if (s->name != NULL && strcmp(s->name, name) == 0)
			return s;
	}
	return NULL;
}

static void
check_not_in_trigger(PLiSQL_execstate *estate, const char *command)
{
	if ((estate->trigdata != NULL || estate->evtrigdata != NULL) &&
		!estate->func->fn_is_autonomous)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TRANSACTION_TERMINATION),
				 compatible_db == ORA_PARSER ?
		/* translator: %s is an SQL statement name */
				 errmsg("ORA-04092: %s is not allowed in a trigger", command) :
				 errmsg("%s is not allowed in a trigger", command)));
}

/*
 * A savepoint moves if its name is used again.  If nobody can roll back to what
 * is between the old and the new place, one of the subtransactions there can be
 * used again, and the number of them doesn't grow.
 *
 * This matters if a procedure sets a savepoint and is called in a loop.  The
 * caller could be in blocks that it has begun since, and these can't end here.
 *
 * Nested blocks that have ended are in the stack as well, if there are savepoints
 * in them.  Work in the inner one goes past the outer one, so that one can't be
 * the savepoint.
 */
static PLiSQL_subxact *
find_reusable(PLiSQL_execstate *estate, const char *name)
{
	PLiSQL_subxact *result = NULL;
	int			level = GetCurrentTransactionNestLevel();
	int			lowest = level; /* level that gets work of those inside */

	for (PLiSQL_subxact *s = subxact_stack; s != NULL; s = s->next)
	{
		if (s->level != level-- || s->level <= estate->chain_level)
			break;
		if (outlives_transaction(s->kind) && s->base == 0)
			break;				/* an error undoes more than the savepoint */
		if (has_usable_name(s) && strcmp(s->name, name) != 0)
			break;
		if (s->kind == SUBXACT_SAVEPOINT && lowest >= s->level &&
			(s->work_level == 0 || s->work_level == s->level - 1))
			result = s;
		if (s->work_level > 0)
			lowest = Min(lowest, s->work_level);
	}
	return result;
}

/*
 * Set a savepoint, or move it if there is one with this name.
 */
static void
set_savepoint(PLiSQL_execstate *estate, const char *name)
{
	PLiSQL_subxact *subxact;
	PLiSQL_subxact *reusable;
	PLiSQL_subxact *place;
	SubTransactionId subid;
	SubTransactionId parent_subid;

	place = subxact_stack;
	while (place != NULL && place->level > estate->chain_level &&
		   (place->name == NULL || strcmp(place->name, name) != 0))
		place = place->next;
	if (place != NULL && place->level <= estate->chain_level)
		place = NULL;
	if (place == NULL &&
		(name_is_known(estate, name) || !plisql_called_by_client(estate) ||
		 FindSavepoint(name, &subid, &parent_subid) == 0))
		place = subxact_stack;	/* there is none */
	note_savepoint(name, place, false);

	remember_name(estate, name);
	reusable = find_reusable(estate, name);

	for (subxact = subxact_stack;
		 subxact != NULL && subxact->level > estate->chain_level;
		 subxact = subxact->next)
	{
		if (subxact->name != NULL && strcmp(subxact->name, name) == 0)
			forget_name(subxact);
	}

	/* These are of no use any more */
	while ((subxact = own_subxact(estate)) != NULL &&
		   subxact->kind != SUBXACT_BLOCK && !has_usable_name(subxact))
	{
		if (subxact == reusable)
			reusable = NULL;
		commit_top_subxact();
	}

	StatementSetsSavepoint(name, !plisql_called_by_client(estate));

	if (reusable != NULL)
	{
		PLiSQL_subxact *outer = reusable->next;
		int			base = reusable->level - 1;

		/* See begin_subxact() */
		if (outer != NULL && outer->base > 0 && outer->level == base &&
			base > estate->chain_level)
			base = outer->base;
		ReuseSubTransactions(base);
		opened_cursor_level = Min(opened_cursor_level, base);
		reusable->name = MemoryContextStrdup(TopTransactionContext, name);
		reusable->moved = false;
		reusable->parent_worked = true;
	}
	else
	{
		push_subxact(estate, SUBXACT_SAVEPOINT, name,
					 TransactionIdIsValid(GetCurrentTransactionIdIfAny()));
		plisql_create_econtext(estate);
	}
	begin_statement_level(estate);
	plisql_sql_rowcount = 0;
	if (InAutonomousTransaction())
		AutonomousTransactionNeedsEnd();
}

/*
 * exec_stmt_savepoint
 */
int
plisql_exec_savepoint(PLiSQL_execstate *estate, PLiSQL_stmt_savepoint *stmt)
{
	check_not_in_trigger(estate, "SAVEPOINT");
	set_savepoint(estate, stmt->name);
	return PLISQL_RC_OK;
}

/*
 * Has this routine, or one of those that called it, set a savepoint with this
 * name?  Then an earlier one of the client is not valid any more.
 */
static bool
name_is_known(PLiSQL_execstate *estate, const char *name)
{
	for (; estate != NULL; estate = plisql_direct_caller(estate))
	{
		ListCell   *lc;

		foreach(lc, estate->savepoint_names)
		{
			if (strcmp((char *) lfirst(lc), name) == 0)
				return true;
		}
	}
	return false;
}

/*
 * Roll back to a savepoint that was set before the routine was called, by one of
 * its callers, or by the client.
 *
 * The callers are still running in the subtransactions after the savepoint, so
 * these can't end.  See UndoSubTransactionWork().
 */
static void
rollback_to_outer(PLiSQL_execstate *estate, const char *name)
{
	int			level = 0;
	SubTransactionId subid;
	SubTransactionId parent_subid;
	PLiSQL_subxact *s;

	for (s = subxact_stack; s != NULL; s = s->next)
	{
		/* What is outside of an SQL statement can't be undone in it */
		if (s->level <= estate->chain_level)
			break;
		if (s->name != NULL && !s->moved && strcmp(s->name, name) == 0)
		{
			level = s->level;
			subid = s->subid;
			parent_subid = s->parent_subid;
			break;
		}
	}
	if (level == 0 && !name_is_known(estate, name) &&
		plisql_called_by_client(estate))
	{
		level = FindSavepoint(name, &subid, &parent_subid);
		if (level > 0)
		{
			/* Later ones of the client are gone.  Ours are handled below. */
			foreach_ptr(char, later, SavepointsAfter(level))
			{
				if (!name_is_known(estate, later))
					note_savepoint(later, NULL, true);
			}
		}
	}
	if (level == 0)
		ereport(ERROR,
				(errcode(ERRCODE_S_E_INVALID_SPECIFICATION),
				 errmsg("savepoint \"%s\" does not exist", name)));

	/* See plisql_exec_rollback_to() */
	HoldSubXactPortals(subid, parent_subid, level - 1);
	DropSubXactPortals(subid);

	UndoSubTransactionWork(level);

	for (s = subxact_stack; s != NULL && s->level >= level; s = s->next)
	{
		if (s->level > level && s->name != NULL)
		{
			note_savepoint(s->name, s, true);
			forget_name(s);
		}
		s->parent_worked = false;
	}
}

/*
 * exec_stmt_rollback_to
 *
 * Roll back to a savepoint, which stays.
 */
int
plisql_exec_rollback_to(PLiSQL_execstate *estate, PLiSQL_stmt_savepoint *stmt)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	PLiSQL_subxact *target;
	PLiSQL_subxact *subxact;
	List	   *blocks = NIL;
	ListCell   *lc;

	check_not_in_trigger(estate, "ROLLBACK TO SAVEPOINT");

	target = find_savepoint(estate, stmt->name);
	if (target == NULL)
	{
		rollback_to_outer(estate, stmt->name);
		StatementRollsBackTo(stmt->name);
		plisql_sql_rowcount = 0;
		return PLISQL_RC_OK;
	}
	if (target->moved)
		ereport(ERROR,
				(errcode(ERRCODE_S_E_INVALID_SPECIFICATION),
				 errmsg("savepoint \"%s\" is no longer valid", stmt->name),
				 errdetail("A routine that was called since has set a savepoint with the same name.")));

	/*
	 * Cursors do not close when Oracle rolls back to a savepoint.  Loops that
	 * are running need their portals and the rows they have fetched.
	 */
	HoldSubXactPortals(target->subid, target->parent_subid, target->level - 1);
	SPI_reassign_tuptables(target->subid, target->parent_subid);

	/* The savepoints after this one are gone, but we are still in the blocks */
	while (subxact_stack != target)
	{
		subxact = subxact_stack;
		if (subxact->kind == SUBXACT_BLOCK)
			blocks = lcons(subxact, blocks);
		if (subxact->name != NULL)
			note_savepoint(subxact->name, subxact, true);
		pop_subxact();
	}

	abort_to_level(target->level);
	MemoryContextSwitchTo(oldcontext);
	leave_subxact(target);
	ResetExprContext(estate->eval_econtext);

	begin_subxact(target);
	plisql_create_econtext(estate);

	/*
	 * This one comes before the blocks, as it was when they began: when they
	 * have ended, an error must not undo the savepoint.
	 */
	begin_statement_level(estate);

	foreach(lc, blocks)
	{
		subxact = (PLiSQL_subxact *) lfirst(lc);
		begin_subxact(subxact);
		subxact->parent_worked = false;
		subxact->next = subxact_stack;
		subxact_stack = subxact;
		plisql_create_econtext(estate);
	}
	list_free(blocks);
	StatementRollsBackTo(stmt->name);
	plisql_sql_rowcount = 0;

	return PLISQL_RC_OK;
}

/*
 * An autonomous transaction starts
 */
void
plisql_suspend_subxacts(void)
{
	SET_ASIDE(subxact_stack);
	SET_ASIDE(plisql_savepoints_left);
	SET_ASIDE(ended_blocks);
	SET_ASIDE(opened_cursor_level);
}
