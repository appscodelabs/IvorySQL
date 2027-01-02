/*-------------------------------------------------------------------------
 *
 * parse_ora_columns.h
 *		The types of the columns that a query defines in Oracle mode
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/include/parser/parse_ora_columns.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PARSE_ORA_COLUMNS_H
#define PARSE_ORA_COLUMNS_H

#include "parser/parse_node.h"

extern bool OraDefinesNumberColumns(void);
extern void OraRememberCasts(ParseState *pstate, Query *query, List *targetlist);
extern void OraChangeColumnTypes(ParseState *pstate, Query *query);
extern Oid	OraSetOperationColumnType(ParseState *pstate, SetOperationStmt *op,
									  int column, Oid type);
extern void OraWriteColumnTypes(Query *query, bool to_compile);

#endif							/* PARSE_ORA_COLUMNS_H */
