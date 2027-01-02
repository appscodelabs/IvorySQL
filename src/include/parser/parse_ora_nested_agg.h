/*-------------------------------------------------------------------------
 *
 * parse_ora_nested_agg.h
 *		Aggregate functions of aggregate functions in Oracle mode
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/include/parser/parse_ora_nested_agg.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PARSE_ORA_NESTED_AGG_H
#define PARSE_ORA_NESTED_AGG_H

#include "parser/parse_node.h"

extern bool OraAllowNestedAggregate(ParseState *pstate, int level, List *args,
									Expr *filter);
extern void OraSplitNestedAggregates(ParseState *pstate, Query *query);

#endif							/* PARSE_ORA_NESTED_AGG_H */
