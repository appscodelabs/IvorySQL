/*-------------------------------------------------------------------------
 *
 * ora_commit_wait.c
 *	  When a COMMIT in PL/iSQL waits for the disk
 *
 * In Oracle, a COMMIT in PL/SQL doesn't wait until its log is on the disk.  The
 * session only waits once, before it answers the client.  Nobody can tell the
 * difference: until then, the client doesn't know that anything was committed.
 * For a routine that commits often, this saves nearly all of the time.
 *
 * So such a commit is like one with synchronous_commit = off, but the session
 * remembers where its log ends.  WaitForDeferredCommit() does the rest of the
 * work of these commits, the wait for the disk and for synchronous standbys.  It
 * must be called before the session tells anybody outside of the server what it
 * has done.  That is when pqcomm.c sends messages to the client, and where files
 * are written and other servers called.  Other sessions of this server see the
 * rows before.  If they commit on the grounds of these, their wait includes ours,
 * because its place in the log is earlier.
 *
 * A background worker sends nothing to a client, so it only waits with its next
 * commit that isn't one of PL/iSQL.  Until then, the WAL writer brings the commits
 * to the disk, as with synchronous_commit = off, and nobody asks the standbys.
 *
 * After a crash in between, the last commits of the running call can be lost, but
 * never one with a later one still there.
 *
 * Portions Copyright (c) 2027, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/backend/access/transam/ora_commit_wait.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/ora_commit_wait.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/parsenodes.h"
#include "nodes/value.h"
#include "replication/syncrep.h"
#include "storage/ipc.h"
#include "utils/guc_hooks.h"
#include "utils/ora_compatible.h"

int			ora_commit_wait = ORA_COMMIT_WAIT_CALL;

CommitWaitMode NextCommitWait = COMMIT_WAITS;

/* Is there a commit that hasn't waited yet? */
bool		DeferredCommitPending = false;

static XLogRecPtr deferred_lsn = InvalidXLogRecPtr;

/* The highest level of synchronous_commit that these commits had */
static int	deferred_level = SYNCHRONOUS_COMMIT_OFF;

static bool waiting = false;

/*
 * The words after COMMIT: [WORK] [WRITE [WAIT | NOWAIT] [IMMEDIATE | BATCH]], where
 * the last two parts can have any order.  The result has an option for WRITE, which
 * means WAIT if it says nothing else.  IMMEDIATE and BATCH only say when the log
 * writer of Oracle starts, and have no effect here.  Returns false if that isn't
 * the syntax.
 */
bool
OraCommitWords(List *words, List **options)
{
	bool		write = false;
	bool		wait = true;
	bool		has_wait = false;
	bool		has_batch = false;

	*options = NIL;
	foreach_ptr(char, word, words)
	{
		if (foreach_current_index(word) == 0 && strcmp(word, "work") == 0)
			continue;
		if (!write && strcmp(word, "write") == 0)
			write = true;
		else if (write && !has_wait &&
				 (strcmp(word, "wait") == 0 || strcmp(word, "nowait") == 0))
		{
			has_wait = true;
			wait = strcmp(word, "wait") == 0;
		}
		else if (write && !has_batch &&
				 (strcmp(word, "immediate") == 0 || strcmp(word, "batch") == 0))
			has_batch = true;
		else
			return false;
	}
	if (write)
		*options = list_make1(makeDefElem("write_wait",
										  (Node *) makeBoolean(wait), -1));
	return true;
}

CommitWaitMode
CommitWaitOfOptions(List *options, CommitWaitMode otherwise)
{
	foreach_node(DefElem, option, options)
	{
		if (strcmp(option->defname, "write_wait") == 0)
			return defGetBoolean(option) ? COMMIT_WAITS_ALWAYS : COMMIT_WAITS_NEVER;
	}
	return otherwise;
}

/* The same for a COMMIT in PL/iSQL */
CommitWaitMode
CommitWaitOfRoutine(List *options)
{
	return CommitWaitOfOptions(options,
							   compatible_db == ORA_PARSER &&
							   ora_commit_wait == ORA_COMMIT_WAIT_CALL ?
							   COMMIT_WAITS_LATER : COMMIT_WAITS);
}

/*
 * A transaction is committed up to this place in the log, and hasn't waited.
 */
void
DeferCommitWait(XLogRecPtr lsn)
{
	if (synchronous_commit == SYNCHRONOUS_COMMIT_OFF)
		return;
	deferred_lsn = lsn;
	deferred_level = DeferredCommitPending ?
		Max(deferred_level, synchronous_commit) : synchronous_commit;
	DeferredCommitPending = true;
}

/*
 * A transaction has waited by itself, and so for all commits before it, unless
 * one of them wanted more.
 */
void
CommitHasWaited(void)
{
	if (synchronous_commit >= deferred_level)
		DeferredCommitPending = false;
}

/*
 * WaitForDeferredCommit
 *
 * Returns false if it isn't possible to wait here, because the session holds
 * locks that others need for the same.  Then what the session wants to send must
 * wait, too.
 */
bool
WaitForDeferredCommit(void)
{
	int			level = synchronous_commit;

	if (!DeferredCommitPending)
		return true;
	if (waiting || CritSectionCount > 0 || InterruptHoldoffCount > 0)
		return false;

	waiting = true;
	PG_TRY();
	{
		XLogFlush(deferred_lsn);

		/* like a commit, with the level that they had */
		HOLD_INTERRUPTS();
		synchronous_commit = deferred_level;
		assign_synchronous_commit(synchronous_commit, NULL);
		SyncRepWaitForLSN(deferred_lsn, true);
		synchronous_commit = level;
		assign_synchronous_commit(synchronous_commit, NULL);
		RESUME_INTERRUPTS();
	}
	PG_FINALLY();
	{
		waiting = false;
		DeferredCommitPending = false;
	}
	PG_END_TRY();
	return true;
}

/*
 * FlushDeferredCommit
 *
 * The same when the session ends: all is on the disk, as after every other
 * commit, but don't wait for standbys.  The server couldn't be stopped while they
 * are away.
 */
void
FlushDeferredCommit(void)
{
	if (!DeferredCommitPending || waiting)
		return;

	/* When the process exits, it has released its locks */
	if ((CritSectionCount > 0 || InterruptHoldoffCount > 0) &&
		!proc_exit_inprogress)
		return;
	waiting = true;
	XLogFlush(deferred_lsn);
	waiting = false;
	DeferredCommitPending = false;
}
