/*-------------------------------------------------------------------------
 *
 * parse_ora_nested_agg.c
 *		Aggregate functions of aggregate functions in Oracle mode
 *
 * In Oracle, an aggregate function can have another one in its arguments:
 *
 *		SELECT MAX(SUM(sal)), COUNT(*) FROM emp GROUP BY deptno;
 *
 * The inner function is calculated for each group, and the outer one for all
 * the groups.  As soon as one function is nested, this applies to the others,
 * too, so that COUNT(*) is the number of the groups here.  The result has one
 * row.  We analyze this as the query that it stands for:
 *
 *		SELECT MAX(g.sum), COUNT(*)
 *		FROM (SELECT SUM(sal) AS sum FROM emp GROUP BY deptno) g;
 *
 * This is done after everything else has been analyzed, so names, levels and
 * errors are those of the original query, and the rest of the system doesn't
 * know about nested aggregates.
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/backend/parser/parse_ora_nested_agg.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "parser/parse_agg.h"
#include "parser/parse_ora_nested_agg.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/ora_compatible.h"

typedef struct
{
	ParseState *pstate;
	Query	   *groups;			/* the query that makes the groups */
	int			num_group_exprs;	/* they come first in its target list */
	int			sublevels_up;
	bool		in_aggregate;	/* within an outer aggregate function? */
	bool		discard;		/* is the result only used for the checks? */
} split_context;

static Node *split_mutator(Node *node, split_context *context);

/* The name of a column of the query that makes the groups */
static char *
group_column_name(split_context *context, Node *expr)
{
	if (IsA(expr, Var) && ((Var *) expr)->varlevelsup == 0)
	{
		RangeTblEntry *rte = rt_fetch(((Var *) expr)->varno,
									  context->pstate->p_rtable);

		return pstrdup(get_rte_attribute_name(rte, ((Var *) expr)->varattno));
	}
	if (IsA(expr, Aggref))
		return get_func_name(((Aggref *) expr)->aggfnoid);
	return pstrdup("expr");
}

/*
 * Replace an expression by a column of the query that makes the groups, and
 * add the column if it isn't there yet.
 */
static Node *
group_column(split_context *context, Node *expr)
{
	TargetEntry *tle;
	Var		   *var;

	/* make it an expression of the query itself */
	expr = copyObject(expr);
	if (context->sublevels_up > 0)
		IncrementVarSublevelsUp(expr, -context->sublevels_up,
								context->sublevels_up);

	tle = tlist_member((Expr *) expr, context->groups->targetList);
	if (tle == NULL)
	{
		tle = makeTargetEntry((Expr *) expr,
							  list_length(context->groups->targetList) + 1,
							  group_column_name(context, expr), false);
		context->groups->targetList = lappend(context->groups->targetList, tle);
	}

	var = makeVar(1, tle->resno, exprType(expr), exprTypmod(expr),
				  exprCollation(expr), context->sublevels_up);
	var->location = exprLocation(expr);
	return (Node *) var;
}

static bool
is_group_expression(Node *node, split_context *context)
{
	int			n = 0;

	foreach_node(TargetEntry, tle, context->groups->targetList)
	{
		if (n++ == context->num_group_exprs)
			break;
		if (equal(node, tle->expr))
			return true;
	}
	return false;
}

/* Does this belong to a row or a group of the query that we split? */
static bool
depends_on_group(Node *node, int sublevels_up)
{
	switch (nodeTag(node))
	{
		case T_Var:
			return ((Var *) node)->varlevelsup == sublevels_up;
		case T_GroupingFunc:
			return ((GroupingFunc *) node)->agglevelsup == sublevels_up;
		case T_RownumExpr:
		case T_ConnectByExpr:
			return sublevels_up == 0;
		default:
			return false;
	}
}

static Node *
split_mutator(Node *node, split_context *context)
{
	if (node == NULL)
		return NULL;

	if (context->in_aggregate || context->discard)
	{
		/* like parseCheckAggregates(), we only find columns in sublinks */
		if (context->sublevels_up == 0 && !IsA(node, Const) &&
			is_group_expression(node, context))
			return group_column(context, node);

		/* the check of the new query complains if it isn't grouped */
		if (depends_on_group(node, context->sublevels_up))
			return group_column(context, node);
	}
	else if (depends_on_group(node, context->sublevels_up))
		ereport(ERROR,
				(errcode(ERRCODE_GROUPING_ERROR),
				 errmsg("ORA-00937: not a single-group group function"),
				 errdetail("With nested aggregate functions, the result has only one row for all the groups."),
				 parser_errposition(context->pstate, exprLocation(node))));

	if (IsA(node, Aggref) &&
		((Aggref *) node)->agglevelsup == context->sublevels_up)
	{
		Node	   *result;

		if (context->in_aggregate)
			return group_column(context, node);

		context->in_aggregate = true;
		result = expression_tree_mutator(node, split_mutator, context);
		context->in_aggregate = false;
		return result;
	}

	if (IsA(node, Query))
	{
		Query	   *result;

		context->sublevels_up++;
		result = query_tree_mutator((Query *) node, split_mutator, context, 0);
		context->sublevels_up--;
		return (Node *) result;
	}
	return expression_tree_mutator(node, split_mutator, context);
}

/*
 * The query that makes the groups is a level deeper than the WITH clause,
 * which stays where it was.
 */
static bool
increment_cte_levels(Node *node, int *sublevels_up)
{
	if (node == NULL)
		return false;
	if (IsA(node, RangeTblEntry))
	{
		RangeTblEntry *rte = (RangeTblEntry *) node;

		if (rte->rtekind == RTE_CTE && rte->ctelevelsup == *sublevels_up)
			rte->ctelevelsup++;
		return false;			/* go on with its contents */
	}
	if (IsA(node, Query))
	{
		bool		result;

		(*sublevels_up)++;
		result = query_tree_walker((Query *) node, increment_cte_levels,
								   sublevels_up, QTW_EXAMINE_RTES_BEFORE);
		(*sublevels_up)--;
		return result;
	}
	return expression_tree_walker(node, increment_cte_levels, sublevels_up);
}

typedef struct
{
	int			sublevels_up;
	Node	   *found;
} find_context;

/* Find the first aggregate function or GROUPING of a query level */
static bool
find_aggregate(Node *node, find_context *context)
{
	if (node == NULL)
		return false;
	if ((IsA(node, Aggref) &&
		 ((Aggref *) node)->agglevelsup == context->sublevels_up) ||
		(IsA(node, GroupingFunc) &&
		 ((GroupingFunc *) node)->agglevelsup == context->sublevels_up))
	{
		context->found = node;
		return true;
	}
	if (IsA(node, Query))
	{
		bool		result;

		context->sublevels_up++;
		result = query_tree_walker((Query *) node, find_aggregate, context, 0);
		context->sublevels_up--;
		return result;
	}
	return expression_tree_walker(node, find_aggregate, context);
}

/* Is there an aggregate function within one of the query level? */
static bool
find_third_level(Node *node, find_context *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Aggref) &&
		((Aggref *) node)->agglevelsup == context->sublevels_up &&
		expression_tree_walker(node, find_aggregate, context))
		return true;
	if (IsA(node, Query))
	{
		bool		result;

		context->sublevels_up++;
		result = query_tree_walker((Query *) node, find_third_level, context, 0);
		context->sublevels_up--;
		return result;
	}
	return expression_tree_walker(node, find_third_level, context);
}

/*
 * OraAllowNestedAggregate
 *		Can an aggregate function have others of its level in its arguments?
 *
 * "level" is the distance to the query that the functions belong to.  Returns
 * false if PostgreSQL's error applies.
 */
bool
OraAllowNestedAggregate(ParseState *pstate, int level, List *args, Expr *filter)
{
	find_context context = {level, NULL};
	List	   *exprs = list_make2(args, filter);

	if (compatible_db != ORA_PARSER)
		return false;

	while (level-- > 0)
		pstate = pstate->parentParseState;
	if (pstate->p_expr_kind != EXPR_KIND_SELECT_TARGET &&
		pstate->p_expr_kind != EXPR_KIND_ORDER_BY &&
		pstate->p_expr_kind != EXPR_KIND_HAVING)
		return false;

	if (find_third_level((Node *) exprs, &context) ||
		(find_aggregate((Node *) exprs, &context) &&
		 pstate->p_expr_kind == EXPR_KIND_HAVING))
		ereport(ERROR,
				(errcode(ERRCODE_GROUPING_ERROR),
				 errmsg("ORA-00935: group function is nested too deeply"),
				 parser_errposition(pstate, exprLocation(context.found))));

	if (pstate->p_nested_aggregate == NULL)
		pstate->p_nested_aggregate = context.found;
	return true;
}

/*
 * OraSplitNestedAggregates
 *		Turn a query with nested aggregates into one over its groups
 *
 * This comes when the query is complete and has its collations, instead of the
 * check for ungrouped columns, which follows for the new query.
 */
void
OraSplitNestedAggregates(ParseState *pstate, Query *query)
{
	split_context context = {0};
	Query	   *groups;
	Node	   *inner = pstate->p_nested_aggregate;
	List	   *targetlist = NIL;
	ParseNamespaceItem *nsitem;
	RangeTblRef *rtr;
	int			sublevels_up = 0;
	AttrNumber	resno = 1;

	pstate->p_nested_aggregate = NULL;
	if (query->groupClause == NIL && query->groupingSets == NIL)
		ereport(ERROR,
				(errcode(ERRCODE_GROUPING_ERROR),
				 errmsg("ORA-00978: nested group function without GROUP BY"),
				 parser_errposition(pstate, exprLocation(inner))));

	/* Everything up to HAVING makes the groups */
	groups = makeNode(Query);
	context.pstate = pstate;
	context.groups = groups;
	groups->commandType = CMD_SELECT;
	groups->canSetTag = true;
	groups->hasAggs = true;
	groups->hasSubLinks = query->hasSubLinks;
	groups->hasTargetSRFs = query->hasTargetSRFs;
	groups->rtable = query->rtable;
	groups->rteperminfos = query->rteperminfos;
	groups->jointree = query->jointree;
	groups->connectBy = query->connectBy;
	groups->groupClause = query->groupClause;
	groups->groupDistinct = query->groupDistinct;
	groups->groupingSets = query->groupingSets;
	groups->havingQual = query->havingQual;
	foreach_node(TargetEntry, tle, query->targetList)
	{
		if (tle->ressortgroupref != 0 &&
			get_sortgroupref_clause_noerr(tle->ressortgroupref,
										  query->groupClause) != NULL)
		{
			TargetEntry *copy = copyObject(tle);

			copy->resno = list_length(groups->targetList) + 1;
			copy->resname = group_column_name(&context, (Node *) tle->expr);
			copy->resjunk = false;
			copy->resorigtbl = InvalidOid;
			copy->resorigcol = 0;
			groups->targetList = lappend(groups->targetList, copy);
		}
	}

	context.num_group_exprs = list_length(groups->targetList);

	/*
	 * The expressions of GROUP BY and ORDER BY that aren't columns of the
	 * result aren't needed any more, because there is only one row.
	 */
	foreach_node(TargetEntry, tle, query->targetList)
	{
		Index		ref = tle->ressortgroupref;
		bool		needed = !tle->resjunk ||
			get_sortgroupref_clause_noerr(ref, query->distinctClause) != NULL;

		foreach_node(WindowClause, window, query->windowClause)
			needed = needed ||
				get_sortgroupref_clause_noerr(ref, window->partitionClause) != NULL ||
				get_sortgroupref_clause_noerr(ref, window->orderClause) != NULL;

		context.discard = !needed;
		tle = (TargetEntry *) split_mutator((Node *) tle, &context);
		if (needed)
		{
			tle->resno = resno++;
			tle->resorigtbl = InvalidOid;
			tle->resorigcol = 0;
			targetlist = lappend(targetlist, tle);
		}
	}
	context.discard = false;
	query->windowClause = (List *) split_mutator((Node *) query->windowClause,
												 &context);

	parseCheckAggregates(pstate, groups);

	/* Now it becomes a subquery */
	IncrementVarSublevelsUp((Node *) groups, 1, 1);
	query_tree_walker(groups, increment_cte_levels, &sublevels_up,
					  QTW_EXAMINE_RTES_BEFORE);

	pstate->p_rtable = NIL;
	pstate->p_rteperminfos = NIL;
	pstate->p_joinexprs = NIL;
	nsitem = addRangeTableEntryForSubquery(pstate, groups,
										   makeAlias("groups", NIL),
										   false, true);
	rtr = makeNode(RangeTblRef);
	rtr->rtindex = nsitem->p_rtindex;

	query->targetList = targetlist;
	query->rtable = pstate->p_rtable;
	query->rteperminfos = pstate->p_rteperminfos;
	query->jointree = makeFromExpr(list_make1(rtr), NULL);
	query->connectBy = NULL;
	query->groupClause = NIL;
	query->groupDistinct = false;
	query->groupingSets = NIL;
	query->havingQual = NULL;
	query->sortClause = NIL;
}
