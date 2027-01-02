/*-------------------------------------------------------------------------
 *
 * parse_ora_columns.c
 *		The types of the columns that a query defines in Oracle mode
 *
 * In Oracle, the result of every expression with numbers is a NUMBER.  Here,
 * 0, COUNT(*) or LENGTH(x) are integers, which are faster, and for most
 * purposes it makes no difference.  It does when the type of the column
 * outlives the query, and something else is stored in it later:
 *
 *		CREATE TABLE t AS SELECT 0 AS total FROM dual;
 *		UPDATE t SET total = 2.5;
 *
 * So the columns of CREATE TABLE AS, CREATE VIEW and the cursors and loops of
 * PL/iSQL become NUMBER.  Only the select list of the query itself matters, and
 * nothing within it changes: subqueries, arguments and LIMIT still have their
 * integers.
 *
 * Whatever has a declared type keeps it: the columns of tables, also if they
 * come from a subquery, attributes of objects, and explicit casts.
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/backend/parser/parse_ora_columns.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_type.h"
#include "commands/extension.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/tlist.h"
#include "parser/parse_coerce.h"
#include "parser/parse_oper.h"
#include "parser/parse_ora_columns.h"
#include "parser/parse_relation.h"
#include "parser/parser.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/ora_compatible.h"

/* The names of a query level, and of those around it */
typedef struct ColumnScope
{
	List	   *rtable;
	List	   *ctes;
	struct ColumnScope *parent;
} ColumnScope;

/* The select list entries of a query that were written as a cast */
typedef struct QueryCasts
{
	Query	   *query;
	Bitmapset  *resnos;
} QueryCasts;

static bool has_declared_type(Node *expr, ColumnScope *scope, List *casts);
static bool query_column_has_type(Query *query, int resno, ColumnScope *parent,
								  List *casts);

/*
 * OraDefinesNumberColumns - do new columns follow Oracle's rule?
 *
 * pg_dump sets integer_types, so that views are restored as they were.
 */
bool
OraDefinesNumberColumns(void)
{
	return compatible_db == ORA_PARSER &&
		integer_types == INTEGER_TYPES_ORACLE && !creating_extension;
}

/* Is this one of the types of PostgreSQL that Oracle's NUMBER stands for? */
static bool
is_replaced_type(Oid type)
{
	return type == INT2OID || type == INT4OID || type == INT8OID ||
		type == NUMERICOID;
}

/* The state of the statement that a query belongs to */
static ParseState *
outermost_state(ParseState *pstate)
{
	while (pstate->parentParseState != NULL)
		pstate = pstate->parentParseState;
	return pstate;
}

/*
 * OraRememberCasts
 *		Keep in mind which entries of the select list are casts
 *
 * The cast of a constant doesn't leave a trace in the result of the analysis.
 * "targetlist" is the raw list, and the one of the query isn't complete yet.
 */
void
OraRememberCasts(ParseState *pstate, Query *query, List *targetlist)
{
	ParseState *outermost = outermost_state(pstate);
	Bitmapset  *resnos = NULL;
	int			resno = 1;

	if (!outermost->p_number_columns)
		return;

	foreach_node(ResTarget, target, targetlist)
	{
		Node	   *fields = target->val;

		/* A star can stand for any number of columns, so give up */
		if (IsA(fields, ColumnRef) &&
			IsA(llast(((ColumnRef *) fields)->fields), A_Star))
			break;
		if (IsA(fields, A_Indirection) &&
			IsA(llast(((A_Indirection *) fields)->indirection), A_Star))
			break;
		if (IsA(target->val, TypeCast))
			resnos = bms_add_member(resnos, resno);
		resno++;
	}

	if (resnos != NULL)
	{
		QueryCasts *casts = palloc_object(QueryCasts);

		casts->query = query;
		casts->resnos = resnos;
		outermost->p_column_casts = lappend(outermost->p_column_casts, casts);
	}
}

static bool
is_remembered_cast(Query *query, int resno, List *casts)
{
	foreach_ptr(QueryCasts, entry, casts)
	{
		if (entry->query == query)
			return bms_is_member(resno, entry->resnos);
	}
	return false;
}

/* See has_declared_type() */
static bool
var_has_declared_type(Var *var, ColumnScope *scope, List *casts)
{
	RangeTblEntry *rte;
	int			column = var->varattno;

	for (int i = var->varlevelsup; i > 0; i--)
	{
		if ((scope = scope->parent) == NULL)
			return true;		/* can't happen */
	}
	if (column <= 0)
		return true;

	rte = rt_fetch(var->varno, scope->rtable);
	switch (rte->rtekind)
	{
		case RTE_RELATION:
			/* Our dictionary has integers where Oracle has NUMBER */
			return get_rel_namespace(rte->relid) != PG_SYS_NAMESPACE;
		case RTE_SUBQUERY:
			return rte->subquery == NULL ||
				query_column_has_type(rte->subquery, column, scope, casts);
		case RTE_CTE:
			{
				/* The rows of a recursive query don't say more than the others */
				if (rte->self_reference)
					return true;
				for (int i = rte->ctelevelsup; i > 0 && scope != NULL; i--)
					scope = scope->parent;
				if (scope == NULL)
					return true;	/* can't happen */
				foreach_node(CommonTableExpr, cte, scope->ctes)
				{
					if (strcmp(cte->ctename, rte->ctename) == 0)
						return !IsA(cte->ctequery, Query) ||
							query_column_has_type((Query *) cte->ctequery,
												  column, scope, casts);
				}
				return true;
			}
		case RTE_JOIN:
			{
				Node	   *alias = list_nth(rte->joinaliasvars, column - 1);

				/* USING and NATURAL merge two columns */
				if (alias != NULL && IsA(alias, CoalesceExpr))
				{
					foreach_ptr(Node, arg, ((CoalesceExpr *) alias)->args)
					{
						if (!IsA(arg, Var) ||
							!var_has_declared_type((Var *) arg, scope, casts))
							return false;
					}
					return true;
				}
				return alias != NULL && IsA(alias, Var) &&
					var_has_declared_type((Var *) alias, scope, casts);
			}
		case RTE_GROUP:
			{
				Node	   *expr = list_nth(rte->groupexprs, column - 1);

				return has_declared_type(expr, scope, casts);
			}
		case RTE_TABLEFUNC:
			/* FOR ORDINALITY has no type of its own */
			if (rte->tablefunc->functype == TFT_JSON_TABLE)
				return list_nth(rte->tablefunc->colvalexprs, column - 1) != NULL;
			return column - 1 != rte->tablefunc->ordinalitycol;
		case RTE_VALUES:
			return false;
		default:
			return true;
	}
}

/*
 * has_declared_type
 *		Does this expression have its type because somebody has written it?
 */
static bool
has_declared_type(Node *expr, ColumnScope *scope, List *casts)
{
	switch (nodeTag(expr))
	{
		case T_Var:
			return var_has_declared_type((Var *) expr, scope, casts);
		case T_FieldSelect:
		case T_SubscriptingRef:
			return true;
		case T_FuncExpr:
			return ((FuncExpr *) expr)->funcformat == COERCE_EXPLICIT_CAST;
		case T_CoerceViaIO:
			return ((CoerceViaIO *) expr)->coerceformat == COERCE_EXPLICIT_CAST;
		case T_RelabelType:
			return ((RelabelType *) expr)->relabelformat == COERCE_EXPLICIT_CAST ||
				has_declared_type((Node *) ((RelabelType *) expr)->arg,
								  scope, casts);
		case T_SubLink:
			return ((SubLink *) expr)->subLinkType == EXPR_SUBLINK &&
				query_column_has_type((Query *) ((SubLink *) expr)->subselect,
									  1, scope, casts);
		default:
			return false;
	}
}

/* The same for a column of a set operation: all branches must agree */
static bool
set_operation_has_type(Node *node, int column, ColumnScope *scope, List *casts)
{
	if (IsA(node, SetOperationStmt))
	{
		SetOperationStmt *op = (SetOperationStmt *) node;

		return set_operation_has_type(op->larg, column, scope, casts) &&
			set_operation_has_type(op->rarg, column, scope, casts);
	}
	else
	{
		int			rtindex = castNode(RangeTblRef, node)->rtindex;

		return query_column_has_type(rt_fetch(rtindex, scope->rtable)->subquery,
									 column, scope, casts);
	}
}

/* The same for a column of a subquery */
static bool
query_column_has_type(Query *query, int resno, ColumnScope *parent, List *casts)
{
	ColumnScope scope = {query->rtable, query->cteList, parent};
	TargetEntry *tle;

	if (query->setOperations != NULL)
		return set_operation_has_type(query->setOperations, resno, &scope, casts);
	if (is_remembered_cast(query, resno, casts))
		return true;

	tle = get_tle_by_resno(query->commandType == CMD_SELECT ?
						   query->targetList : query->returningList, resno);
	return tle == NULL || has_declared_type((Node *) tle->expr, &scope, casts);
}

/*
 * becomes_number
 *		Do we convert this column of an integer type or numeric?
 *
 * If a view gets a new query, the column keeps the type that it has: CREATE OR
 * REPLACE VIEW mustn't fail, or make other views invalid, only because the view
 * comes from a time without the rule or from a session with another setting.
 */
static bool
becomes_number(ParseState *pstate, int column, Oid type)
{
	if (OidIsValid(pstate->p_replaced_view))
	{
		Oid			old = get_atttype(pstate->p_replaced_view, column);

		if (old == type)
			return false;
		if (old == NUMBEROID)
			return true;
	}
	return OraDefinesNumberColumns();
}

/* Use the operators of NUMBER for a clause that refers to the column */
static void
change_sort_clauses(List *clauses, Index oldref, Index newref)
{
	foreach_node(SortGroupClause, clause, clauses)
	{
		Oid			ltop;
		Oid			eqop;
		Oid			gtop;
		bool		hashable;

		if (clause->tleSortGroupRef != oldref)
			continue;
		get_sort_group_operators(NUMBEROID, true, true, true,
								 &ltop, &eqop, &gtop, &hashable);
		clause->tleSortGroupRef = newref;
		clause->eqop = eqop;
		if (OidIsValid(clause->sortop))
			clause->sortop = clause->reverse_sort ? gtop : ltop;
		clause->hashable = hashable;
	}
}

static bool
is_referenced(Index ref, List *clauses)
{
	return get_sortgroupref_clause_noerr(ref, clauses) != NULL;
}

/*
 * change_column
 *		Convert a column of a SELECT to NUMBER
 *
 * The cast is an implicit one, see OraWriteColumnTypes().
 *
 * GROUP BY, ORDER BY and windows that refer to the column go on with what it
 * was, in a hidden column, which is added to *hidden.  With DISTINCT, the order
 * must be that of the visible columns.
 */
static void
change_column(ParseState *pstate, Query *query, TargetEntry *tle, List **hidden)
{
	Index		ref = tle->ressortgroupref;
	Node	   *expr = (Node *) tle->expr;

	if (ref != 0)
	{
		bool		distinct = is_referenced(ref, query->distinctClause);
		bool		needed = is_referenced(ref, query->groupClause) ||
			(!distinct && is_referenced(ref, query->sortClause));

		foreach_node(WindowClause, window, query->windowClause)
			needed = needed || is_referenced(ref, window->partitionClause) ||
				is_referenced(ref, window->orderClause);

		if (needed)
		{
			TargetEntry *copy = makeTargetEntry(copyObject(tle->expr),
												(AttrNumber) pstate->p_next_resno++,
												NULL, true);

			copy->ressortgroupref = ref;
			*hidden = lappend(*hidden, copy);
			tle->ressortgroupref = 0;
		}
		if (distinct)
		{
			Index		newref = ref;

			if (needed)
			{
				newref = 0;
				foreach_node(TargetEntry, other, query->targetList)
					newref = Max(newref, other->ressortgroupref);
				newref = Max(newref, ref) + 1;
				tle->ressortgroupref = newref;
			}
			change_sort_clauses(query->distinctClause, ref, newref);
			change_sort_clauses(query->sortClause, ref, newref);
		}
	}

	tle->expr = (Expr *) coerce_type(pstate, expr, exprType(expr),
									 NUMBEROID, -1, COERCION_EXPLICIT,
									 COERCE_IMPLICIT_CAST, -1);
}

/*
 * OraChangeColumnTypes
 *		Make the columns of a SELECT that defines columns NUMBERs
 *
 * This comes after all clauses have been analyzed, but before the check for
 * ungrouped columns.
 */
void
OraChangeColumnTypes(ParseState *pstate, Query *query)
{
	ColumnScope scope = {pstate->p_rtable, pstate->p_ctenamespace, NULL};
	List	   *hidden = NIL;

	foreach_node(TargetEntry, tle, query->targetList)
	{
		Oid			type = exprType((Node *) tle->expr);

		if (tle->resjunk || !is_replaced_type(type) ||
			is_remembered_cast(query, tle->resno, pstate->p_column_casts) ||
			has_declared_type((Node *) tle->expr, &scope,
							  pstate->p_column_casts) ||
			!becomes_number(pstate, tle->resno, type))
			continue;
		change_column(pstate, query, tle, &hidden);
	}
	query->targetList = list_concat(query->targetList, hidden);
}

/*
 * OraSetOperationColumnType
 *		The same for a set operation: return the type for one of its columns
 *
 * "type" is the one that the branches have in common.
 */
Oid
OraSetOperationColumnType(ParseState *pstate, SetOperationStmt *op,
						  int column, Oid type)
{
	ColumnScope scope = {pstate->p_rtable, pstate->p_ctenamespace, NULL};

	if (!is_replaced_type(type) ||
		set_operation_has_type((Node *) op, column, &scope,
							   pstate->p_column_casts) ||
		!becomes_number(pstate, column, type))
		return type;
	return NUMBEROID;
}

/*
 * The type of an expression in a view.  Other than exprType(), this doesn't
 * complain if the result type of a function in a package has changed.
 */
static Oid
stored_type(Node *expr)
{
	return IsA(expr, FuncExpr) ? ((FuncExpr *) expr)->funcresulttype : exprType(expr);
}

/* Put an explicit cast to its own type, or to NUMBER, on a column */
static void
add_cast(Query *query, int column, Oid type)
{
	TargetEntry *tle = get_tle_by_resno(query->targetList, column);

	if (stored_type((Node *) tle->expr) == type)
		tle->expr = (Expr *) makeRelabelType(tle->expr, type, -1,
											 exprCollation((Node *) tle->expr),
											 COERCE_EXPLICIT_CAST);
	else
		tle->expr = (Expr *) coerce_type(NULL, (Node *) tle->expr,
										 stored_type((Node *) tle->expr), type, -1,
										 COERCION_EXPLICIT,
										 COERCE_EXPLICIT_CAST, -1);
}

/* Get the queries that a set operation consists of */
static List *
set_operation_queries(Node *node, List *rtable)
{
	if (IsA(node, SetOperationStmt))
		return list_concat(set_operation_queries(((SetOperationStmt *) node)->larg, rtable),
						   set_operation_queries(((SetOperationStmt *) node)->rarg, rtable));
	return list_make1(rt_fetch(castNode(RangeTblRef, node)->rtindex, rtable)->subquery);
}

/* Put a cast on a column that would become a NUMBER, see below */
static void
write_column_type(Query *query, int column, ColumnScope *parent)
{
	ColumnScope scope = {query->rtable, query->cteList, parent};
	TargetEntry *tle = get_tle_by_resno(query->targetList, column);
	Oid			type = stored_type((Node *) tle->expr);

	if (!is_replaced_type(type) ||
		query_column_has_type(query, column, parent, NIL))
		return;

	if (query->setOperations != NULL)
	{
		foreach_node(Query, branch, set_operation_queries(query->setOperations,
														  query->rtable))
			write_column_type(branch, column, &scope);
	}
	else
		add_cast(query, column, type);
}

/* The type of one side of a set operation */
static Oid
set_operation_side_type(Node *node, int column, List *rtable)
{
	Query	   *branch;

	if (IsA(node, SetOperationStmt))
		return list_nth_oid(((SetOperationStmt *) node)->colTypes, column - 1);
	branch = rt_fetch(castNode(RangeTblRef, node)->rtindex, rtable)->subquery;
	return stored_type((Node *) get_tle_by_resno(branch->targetList, column)->expr);
}

/* Is this column of a set operation a NUMBER only because of the rule? */
static bool
is_number_by_rule(Query *query, int column)
{
	TargetEntry *tle = get_tle_by_resno(query->targetList, column);
	SetOperationStmt *op = (SetOperationStmt *) query->setOperations;
	Oid			left;
	Oid			right;

	if (op == NULL || stored_type((Node *) tle->expr) != NUMBEROID)
		return false;
	left = set_operation_side_type(op->larg, column, query->rtable);
	right = set_operation_side_type(op->rarg, column, query->rtable);
	if (left == right)
		return left != NUMBEROID;
	return select_common_type(NULL,
							  list_make2(makeNullConst(left, -1, InvalidOid),
										 makeNullConst(right, -1, InvalidOid)),
							  NULL, NULL) != NUMBEROID;
}

/*
 * Is this a cast that change_column() has added?  There are no other implicit
 * casts at the top of a select list.
 */
static bool
is_added_cast(Node *expr)
{
	if (IsA(expr, FuncExpr))
		return ((FuncExpr *) expr)->funcresulttype == NUMBEROID &&
			((FuncExpr *) expr)->funcformat == COERCE_IMPLICIT_CAST;
	if (IsA(expr, RelabelType))
		return ((RelabelType *) expr)->resulttype == NUMBEROID &&
			((RelabelType *) expr)->relabelformat == COERCE_IMPLICIT_CAST;
	return false;
}

/*
 * OraWriteColumnTypes
 *		Prepare the query of a view for writing it as text
 *
 * The text has to define the same view if the rule doesn't apply, because
 * pg_dump restores views without it.  So show the casts to NUMBER, and add them
 * to the queries of a set operation whose column is a NUMBER only because of the
 * rule.
 *
 * It is the other way round as well: a view from a time without the rule can have
 * a column that is an integer without saying so.  Make it say so if the rule
 * applies now.
 *
 * For the text that a view is compiled from again (to_compile), we take the casts
 * off instead: then the columns have to follow the types of what they are made
 * of, and the rule is applied again.
 */
void
OraWriteColumnTypes(Query *query, bool to_compile)
{
	foreach_node(TargetEntry, tle, query->targetList)
	{
		if (tle->resjunk)
			continue;
		if (is_added_cast((Node *) tle->expr))
		{
			if (IsA(tle->expr, FuncExpr) && to_compile)
				tle->expr = linitial(((FuncExpr *) tle->expr)->args);
			else if (IsA(tle->expr, FuncExpr))
				((FuncExpr *) tle->expr)->funcformat = COERCE_EXPLICIT_CAST;
			else if (to_compile)
				tle->expr = ((RelabelType *) tle->expr)->arg;
			else
				((RelabelType *) tle->expr)->relabelformat = COERCE_EXPLICIT_CAST;
			continue;
		}
		if (to_compile)
			continue;
		if (is_number_by_rule(query, tle->resno))
		{
			foreach_node(Query, branch, set_operation_queries(query->setOperations,
															  query->rtable))
			{
				TargetEntry *column = get_tle_by_resno(branch->targetList, tle->resno);

				if (is_replaced_type(stored_type((Node *) column->expr)))
					add_cast(branch, tle->resno, NUMBEROID);
			}
		}
		else if (OraDefinesNumberColumns())
			write_column_type(query, tle->resno, NULL);
	}
}
