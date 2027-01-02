/*-------------------------------------------------------------------------
 *
 * parse_utilcmd.h
 *		parse analysis for utility commands
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/parser/parse_utilcmd.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PARSE_UTILCMD_H
#define PARSE_UTILCMD_H

#include "parser/parse_node.h"

typedef struct AttrMap AttrMap; /* avoid including attmap.h here */


extern List *transformCreateStmt(CreateStmt *stmt, const char *queryString);
extern void checkNestedTables(ParseState *pstate, List *nested, List *columns);
extern AlterTableStmt *transformAlterTableStmt(Oid relid, AlterTableStmt *stmt,
											   const char *queryString,
											   List **beforeStmts,
											   List **afterStmts);
extern IndexStmt *transformIndexStmt(Oid relid, IndexStmt *stmt,
									 const char *queryString);
extern CreateStatsStmt *transformStatsStmt(Oid relid, CreateStatsStmt *stmt,
										   const char *queryString);
extern void transformRuleStmt(RuleStmt *stmt, const char *queryString,
							  List **actions, Node **whereClause);
extern List *transformCreateSchemaStmtElements(ParseState *pstate,
											   List *schemaElts,
											   const char *schemaName);
extern Const *transformPartitionKeyValue(ParseState *pstate, Relation parent,
										 int keyno, Node *val);
extern PartitionBoundSpec *transformPartitionBound(ParseState *pstate, Relation parent,
												   PartitionBoundSpec *spec);
extern List *expandTableLikeClause(RangeVar *heapRel,
								   TableLikeClause *table_like_clause);
extern IndexStmt *generateClonedIndexStmt(RangeVar *heapRel,
										  Relation source_idx,
										  const AttrMap *attmap,
										  Oid *constraintOid);
extern void warn_timestamp_precision(ParseState *pstate, const TypeName *typeName,
									 Oid type, int32 typmod);

extern Node *makeDefaultOnNull(Node *expr, bool update, int location);
extern Node *splitDefaultOnNull(Node *raw_default, bool *update);
extern Node *getDefaultOnNull(Node *expr, bool *update);

#endif							/* PARSE_UTILCMD_H */
