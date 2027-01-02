/*-------------------------------------------------------------------------
 *
 * ora_commit_wait.h
 *	  When a COMMIT in PL/iSQL waits for the disk
 *
 * Portions Copyright (c) 2027, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/include/access/ora_commit_wait.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef ORA_COMMIT_WAIT_H
#define ORA_COMMIT_WAIT_H

#include "access/xlogdefs.h"
#include "nodes/pg_list.h"

/* ivorysql.commit_wait */
typedef enum
{
	ORA_COMMIT_WAIT_CALL,
	ORA_COMMIT_WAIT_EACH,
} OraCommitWaitSetting;

/* How the next commit of this session waits */
typedef enum
{
	COMMIT_WAITS,				/* as synchronous_commit says */
	COMMIT_WAITS_ALWAYS,		/* even if synchronous_commit is off */
	COMMIT_WAITS_LATER,			/* before the session sends something */
	COMMIT_WAITS_NEVER,			/* as with synchronous_commit = off */
} CommitWaitMode;

extern PGDLLIMPORT int ora_commit_wait;
extern PGDLLIMPORT CommitWaitMode NextCommitWait;
extern PGDLLIMPORT bool DeferredCommitPending;

extern bool OraCommitWords(List *words, List **options);
extern CommitWaitMode CommitWaitOfOptions(List *options, CommitWaitMode otherwise);
extern CommitWaitMode CommitWaitOfRoutine(List *options);
extern void DeferCommitWait(XLogRecPtr lsn);
extern void CommitHasWaited(void);
extern bool WaitForDeferredCommit(void);
extern void FlushDeferredCommit(void);

#endif							/* ORA_COMMIT_WAIT_H */
