/*-------------------------------------------------------------------------
 *
 * ora_ddl_commit.c
 *	  The implicit COMMIT of DDL statements in Oracle mode
 *
 * In Oracle, a DDL statement commits the open transaction, and then commits
 * itself.  So ROLLBACK undoes neither the DDL nor what was done before it.  If
 * the DDL fails, its own work is undone, but the first COMMIT stays.
 *
 * With ivorysql.ddl_commit, this holds here as well.  It's only for statements
 * of clients, which are handled here, and of PL/iSQL, see pl_exec.c.  Statements
 * that other commands or functions run for themselves never end a transaction.
 *
 * Portions Copyright (c) 2027, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/backend/commands/ora_ddl_commit.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/relation.h"
#include "access/xact.h"
#include "catalog/namespace.h"
#include "commands/ora_ddl_commit.h"
#include "commands/tablecmds.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/optimizer.h"
#include "storage/lmgr.h"
#include "tcop/pquery.h"
#include "utils/ora_compatible.h"
#include "utils/portal.h"
#include "utils/rel.h"

bool		ora_ddl_commit = false;

/*
 * pg_upgrade relies on transactions with DDL statements, whatever the settings of
 * the databases are.
 */
bool
DDLCommitIsOn(void)
{
	return ora_ddl_commit && compatible_db == ORA_PARSER && !IsBinaryUpgrade;
}

/*
 * Is this a temporary table that is dropped at the end of the transaction?  In
 * Oracle, a statement for a private temporary table of that kind doesn't commit,
 * which would be the end of the table.  Those that last longer are like others.
 */
static bool
is_transaction_table(RangeVar *relation)
{
	Oid			relid = RangeVarGetRelid(relation, NoLock, true);

	return OidIsValid(relid) && IsDroppedOnCommit(relid);
}

static bool
drops_only_transaction_tables(DropStmt *stmt)
{
	/* PURGE RECYCLEBIN has no names */
	if (stmt->removeType != OBJECT_TABLE || stmt->objects == NIL)
		return false;
	foreach_ptr(List, name, stmt->objects)
	{
		if (!is_transaction_table(makeRangeVarFromNameList(name)))
			return false;
	}
	return true;
}

/*
 * Does this statement commit in Oracle?
 *
 * Statements that Oracle doesn't have are none of these, and neither are those
 * that can't run in a transaction block: that is still an error.
 */
bool
OraStatementCommits(Node *stmt)
{
	switch (nodeTag(stmt))
	{
		case T_CreateStmt:
			return ((CreateStmt *) stmt)->oncommit != ONCOMMIT_DROP;

		case T_CreateTableAsStmt:
			return ((CreateTableAsStmt *) stmt)->into->onCommit != ONCOMMIT_DROP;

		case T_IndexStmt:
			return !((IndexStmt *) stmt)->concurrent &&
				!is_transaction_table(((IndexStmt *) stmt)->relation);

		case T_AlterTableStmt:
			return !is_transaction_table(((AlterTableStmt *) stmt)->relation);

		case T_RenameStmt:
			return ((RenameStmt *) stmt)->renameType != OBJECT_DATABASE &&
				((RenameStmt *) stmt)->renameType != OBJECT_TABLESPACE &&
				(((RenameStmt *) stmt)->relation == NULL ||
				 !is_transaction_table(((RenameStmt *) stmt)->relation));

		case T_DropStmt:
			return !((DropStmt *) stmt)->concurrent &&
				((DropStmt *) stmt)->removeType != OBJECT_EXTENSION &&
				!drops_only_transaction_tables((DropStmt *) stmt);

		case T_TruncateStmt:
			foreach_node(RangeVar, relation, ((TruncateStmt *) stmt)->relations)
			{
				if (!is_transaction_table(relation))
					return true;
			}
			return false;

			/* ANALYZE, but not VACUUM */
		case T_VacuumStmt:
			return !((VacuumStmt *) stmt)->is_vacuumcmd;

		case T_AlterCollationStmt:
		case T_AlterDomainStmt:
		case T_AlterEnumStmt:
		case T_AlterFunctionStmt:
		case T_AlterObjectSchemaStmt:
		case T_AlterOwnerStmt:
		case T_AlterPackageStmt:
		case T_AlterPolicyStmt:
		case T_AlterRoleSetStmt:
		case T_AlterRoleStmt:
		case T_AlterSeqStmt:
		case T_AlterTypeStmt:
		case T_CommentStmt:
		case T_CompileFunctionStmt:
		case T_CompositeTypeStmt:
		case T_CreateCollectionTypeStmt:
		case T_CreateContextStmt:
		case T_CreateDomainStmt:
		case T_CreateEnumStmt:
		case T_CreateFunctionStmt:
		case T_CreatePackageBodyStmt:
		case T_CreatePackageStmt:
		case T_CreatePolicyStmt:
		case T_CreateRangeStmt:
		case T_CreateRoleStmt:
		case T_CreateSchemaStmt:
		case T_CreateSeqStmt:
		case T_CreateSynonymStmt:
		case T_CreateSystemTrigStmt:
		case T_CreateTrigStmt:
		case T_CreateTypeBodyStmt:
		case T_DropRoleStmt:
		case T_GrantRoleStmt:
		case T_GrantStmt:
		case T_OraAlterIndexRebuildStmt:
		case T_OraAlterIndexUnusableStmt:
		case T_OraAlterPartitionStmt:
		case T_OraTrigStmt:
		case T_ViewStmt:
			return true;

		default:
			return false;
	}
}

/*
 * End the transaction of the client and begin the next one, as COMMIT in a
 * routine does, see _SPI_commit().  Here, no routine is running.
 */
static void
commit_client_transaction(void)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ClientBlock block;

	SetClientLevel();
	block = GetClientBlock();
	KeepClientPortals();

	PG_TRY();
	{
		while (IsSubTransaction())
			ReleaseCurrentSubTransaction();
		HoldPinnedPortals();
		ForgetPortalSnapshots();
		EndClientBlock(block, true);
		StartTransactionCommand();
		RestartClientBlock(block);
		MemoryContextSwitchTo(oldcontext);
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();

		AbortOutOfAnyTransaction();
		StartTransactionCommand();
		RestartClientBlock(block);
		AdoptKeptPortals();
		MemoryContextSwitchTo(oldcontext);
		ReThrowError(edata);
	}
	PG_END_TRY();
	AdoptKeptPortals();
}

/*
 * The tables of a query that is analyzed already, for CREATE TABLE AS.  Their
 * definitions must not change until it runs.
 */
static List *
query_relations(Node *stmt)
{
	List	   *relations;
	List	   *items;
	bool		rowsecurity;

	if (!IsA(stmt, CreateTableAsStmt) ||
		!IsA(((CreateTableAsStmt *) stmt)->query, Query))
		return NIL;
	extract_query_dependencies(((CreateTableAsStmt *) stmt)->query,
							   &relations, &items, &rowsecurity);
	return relations;
}

/*
 * CommitBeforeDDL
 *
 * If this statement of the client commits, commit what was done before it.
 * Returns whether CommitAfterDDL() has to be called when it is done.
 *
 * The statement goes on in the next transaction, where its locks are gone.
 */
bool
CommitBeforeDDL(PlannedStmt *pstmt, ProcessUtilityContext context)
{
	List	   *relations;
	LockRelId  *locks;
	int			nlocks = 0;

	if (!DDLCommitIsOn() || context != PROCESS_UTILITY_TOPLEVEL ||
		!OraStatementCommits(pstmt->utilityStmt))
		return false;

	/* Nothing was done before the first statement */
	SetClientLevel();
	if (GetClientBlock() == CLIENT_BLOCK_NONE)
		return true;

	/* Locks of the session last until we have locked the tables again */
	relations = query_relations(pstmt->utilityStmt);
	locks = palloc_array(LockRelId, list_length(relations));
	foreach_oid(relid, relations)
	{
		Relation	rel = relation_open(relid, AccessShareLock);

		locks[nlocks] = rel->rd_lockInfo.lockRelId;
		relation_close(rel, NoLock);
		LockRelationIdForSession(&locks[nlocks], AccessShareLock);
		nlocks++;
	}

	PG_TRY();
	{
		commit_client_transaction();
		foreach_oid(relid, relations)
			LockRelationOid(relid, AccessShareLock);
	}
	PG_FINALLY();
	{
		for (int i = 0; i < nlocks; i++)
			UnlockRelationIdForSession(&locks[i], AccessShareLock);
	}
	PG_END_TRY();

	if (PlannedStmtRequiresSnapshot(pstmt))
		EnsurePortalSnapshotExists();
	return true;
}

/*
 * CommitBeforeAnalysis
 *
 * The query of CREATE TABLE AS is analyzed before the statement is executed.  In
 * Oracle, the work before it is committed even if that fails, for example because
 * there is no such table.  Other DDL statements do all that in CommitBeforeDDL()'s
 * next transaction.
 *
 * With the extended protocol, it is the Parse message that commits.  That is where
 * clients of Oracle execute DDL.  If the statement is executed again, Bind does.
 */
void
CommitBeforeAnalysis(RawStmt *parsetree)
{
	if (!DDLCommitIsOn() || !IsA(parsetree->stmt, CreateTableAsStmt) ||
		!OraStatementCommits(parsetree->stmt))
		return;
	SetClientLevel();
	if (GetClientBlock() != CLIENT_BLOCK_NONE)
		commit_client_transaction();
}

/*
 * CommitAfterDDL
 *
 * The statement is done.  Without a transaction block, it would be committed
 * anyway, but in a pipeline only after the other statements.
 */
void
CommitAfterDDL(void)
{
	commit_client_transaction();
}
