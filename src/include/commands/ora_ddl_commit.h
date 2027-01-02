/*-------------------------------------------------------------------------
 *
 * ora_ddl_commit.h
 *	  The implicit COMMIT of DDL statements in Oracle mode
 *
 * Portions Copyright (c) 2027, IvorySQL Global Development Team
 *
 * src/include/commands/ora_ddl_commit.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef ORA_DDL_COMMIT_H
#define ORA_DDL_COMMIT_H

#include "nodes/plannodes.h"
#include "tcop/utility.h"

extern PGDLLIMPORT bool ora_ddl_commit;

extern bool DDLCommitIsOn(void);
extern bool OraStatementCommits(Node *stmt);
extern void CommitBeforeAnalysis(RawStmt *parsetree);
extern bool CommitBeforeDDL(PlannedStmt *pstmt, ProcessUtilityContext context);
extern void CommitAfterDDL(void);

#endif							/* ORA_DDL_COMMIT_H */
