/*-------------------------------------------------------------------------
 *
 * parse_ora_args.c
 *	  Oracle's implicit conversions of routine arguments
 *
 * Oracle converts the arguments of a call between NUMBER, VARCHAR2 and DATE
 * where that is possible, and INTEGER is only a NUMBER without a fraction.
 * Here INTEGER is a type of its own, and the casts from NUMBER to it must not
 * be implicit, because that would change which operator or function is meant
 * in many places.  So in Oracle mode these conversions are a last resort: a
 * call is looked at again with the rules in this file only if it would fail
 * otherwise, since no routine of that name accepts the arguments as they are
 * or after implicit casts.  A call that is valid without these rules never
 * gets here and keeps its meaning.
 *
 * An argument can then be converted
 *	- from any numeric type to any other one,
 *	- from a character type to a numeric or datetime type, and back,
 *	- from a character type to RAW, LONG RAW or BLOB, and from RAW or LONG RAW
 *	  to a character type.
 *
 * If several routines accept the arguments after such conversions, the one
 * that changes them least is called.  See compare_candidates() for the rules.
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 *
 *
 * IDENTIFICATION
 *	  src/backend/parser/parse_ora_args.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_namespace.h"
#include "catalog/pg_type.h"
#include "nodes/makefuncs.h"
#include "nodes/miscnodes.h"
#include "nodes/nodeFuncs.h"
#include "parser/parse_coerce.h"
#include "parser/parse_func.h"
#include "parser/parse_ora_args.h"
#include "parser/parse_ora_raw.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/ora_compatible.h"
#include "utils/ora_errnum.h"

/* The kinds of types we know conversions for */
typedef enum
{
	ARGCLASS_OTHER,
	ARGCLASS_NUMERIC,
	ARGCLASS_STRING,
	ARGCLASS_DATETIME,
} ArgClass;

/* Results of comparing two candidates */
typedef enum
{
	MATCH_BETTER,
	MATCH_WORSE,
	MATCH_SAME,
	MATCH_CONFLICT,
} MatchOrder;

/*
 * The types of a class from the closest to the farthest, for the various
 * types of the argument.  A double precision number is not exact anyway, so
 * the exact types come after the floating-point ones there.
 */
static const Oid integer_order[] = {
	INT2OID, INT4OID, INT8OID, NUMBEROID, NUMERICOID,
	BINARY_DOUBLEOID, FLOAT8OID, BINARY_FLOATOID, FLOAT4OID
};
static const Oid number_order[] = {
	NUMBEROID, NUMERICOID, BINARY_DOUBLEOID, FLOAT8OID,
	BINARY_FLOATOID, FLOAT4OID, INT8OID, INT4OID, INT2OID
};
static const Oid double_order[] = {
	BINARY_DOUBLEOID, FLOAT8OID, NUMBEROID, NUMERICOID,
	BINARY_FLOATOID, FLOAT4OID, INT8OID, INT4OID, INT2OID
};
static const Oid single_order[] = {
	BINARY_FLOATOID, FLOAT4OID, BINARY_DOUBLEOID, FLOAT8OID,
	NUMBEROID, NUMERICOID, INT8OID, INT4OID, INT2OID
};

/* ordinary overload resolution prefers text among the character types, too */
static const Oid string_order[] = {
	TEXTOID, ORAVARCHARCHAROID, ORAVARCHARBYTEOID, VARCHAROID,
	ORACHARCHAROID, ORACHARBYTEOID, BPCHAROID
};

/* but what is not a string becomes a VARCHAR2 first */
static const Oid to_string_order[] = {
	ORAVARCHARCHAROID, ORAVARCHARBYTEOID, VARCHAROID, TEXTOID,
	ORACHARCHAROID, ORACHARBYTEOID, BPCHAROID
};
static const Oid datetime_order[] = {
	ORADATEOID, ORATIMESTAMPOID, ORATIMESTAMPTZOID, ORATIMESTAMPLTZOID
};

/* Distances that are farther than any position in the lists above */
#define RANK_NARROWER		10	/* an integer type with a smaller range */
#define RANK_POLYMORPHIC	20	/* a parameter that takes any type */
#define RANK_OTHER_CLASS	30	/* a type of another class */
#define RANK_UNRELATED		50	/* some other implicit cast */

#define TYPE_RANK(list, type)	type_rank(list, lengthof(list), type)


/*
 * Position of a type in one of the lists above, counted from 1
 */
static int
type_rank(const Oid *list, int len, Oid type)
{
	for (int i = 0; i < len; i++)
	{
		if (list[i] == type)
			return i + 1;
	}
	return RANK_UNRELATED;
}

/*
 * Class of a type, which must not be a domain
 */
static ArgClass
type_class(Oid type)
{
	if (TYPE_RANK(number_order, type) != RANK_UNRELATED)
		return ARGCLASS_NUMERIC;
	if (TYPE_RANK(string_order, type) != RANK_UNRELATED)
		return ARGCLASS_STRING;
	if (TYPE_RANK(datetime_order, type) != RANK_UNRELATED)
		return ARGCLASS_DATETIME;
	return ARGCLASS_OTHER;
}

static bool
is_integer_type(Oid type)
{
	return type == INT2OID || type == INT4OID || type == INT8OID;
}

static bool
is_floating_type(Oid type)
{
	return type == FLOAT4OID || type == FLOAT8OID ||
		type == BINARY_FLOATOID || type == BINARY_DOUBLEOID;
}

/*
 * Is this a number of any type, or a domain over one?
 */
bool
OraIsNumberType(Oid type)
{
	return type_class(getBaseType(type)) == ARGCLASS_NUMERIC;
}

/*
 * Can a value of the first type be passed without these rules?
 */
static bool
is_implicitly_coercible(Oid source, Oid target)
{
	return source == target ||
		can_coerce_type(1, &source, &target, COERCION_IMPLICIT);
}

/*
 * Is there one of the additional conversions between the types?
 */
static bool
conversion_exists(Oid source, Oid target)
{
	ArgClass	sourceclass;
	ArgClass	targetclass;
	Oid			funcid;

	if (OraIsHexConversion(source, target))
		return true;

	source = getBaseType(source);
	target = getBaseType(target);
	sourceclass = type_class(source);
	targetclass = type_class(target);

	if (sourceclass == ARGCLASS_OTHER || targetclass == ARGCLASS_OTHER)
		return false;
	if (sourceclass != targetclass &&
		sourceclass != ARGCLASS_STRING && targetclass != ARGCLASS_STRING)
		return false;			/* numbers are not dates */

	return find_coercion_pathway(target, source, COERCION_EXPLICIT,
								 &funcid) != COERCION_PATH_NONE;
}

/*
 * Would the call be valid with these conversions?
 */
static bool
candidate_matches(int nargs, const Oid *argtypes, const Oid *declared)
{
	Oid			converted[FUNC_MAX_ARGS];

	for (int i = 0; i < nargs; i++)
	{
		if (is_implicitly_coercible(argtypes[i], declared[i]))
			converted[i] = argtypes[i];
		else if (conversion_exists(argtypes[i], declared[i]))
			converted[i] = declared[i];
		else
			return false;
	}

	/* this checks the consistency of polymorphic parameters */
	return can_coerce_type(nargs, converted, declared, COERCION_IMPLICIT);
}

/*
 * How far is the type of a parameter from the one of the argument?
 *
 * *crosses is set to true if the value must be converted to a type of another
 * class, and *narrows if it must become an integer which may not be able to
 * represent it.
 */
static int
conversion_distance(Oid source, Oid target, bool *crosses, bool *narrows)
{
	ArgClass	sourceclass;
	ArgClass	targetclass;
	int			rank;

	*crosses = false;
	*narrows = false;

	if (source == target)
		return 0;
	if (IsPolymorphicType(target) || target == ANYOID)
		return RANK_POLYMORPHIC;

	source = getBaseType(source);
	target = getBaseType(target);
	if (source == target)
		return 0;

	sourceclass = type_class(source);
	targetclass = type_class(target);

	/* a literal of unknown type is a string, as in Oracle */
	if (source == UNKNOWNOID)
	{
		if (targetclass == ARGCLASS_STRING)
			return TYPE_RANK(string_order, target);
		*crosses = true;
		return RANK_UNRELATED;
	}

	if (targetclass == ARGCLASS_NUMERIC && is_integer_type(target) &&
		(sourceclass != ARGCLASS_NUMERIC || !is_integer_type(source) ||
		 TYPE_RANK(integer_order, target) < TYPE_RANK(integer_order, source)))
		*narrows = true;

	if (sourceclass == ARGCLASS_OTHER || targetclass == ARGCLASS_OTHER)
	{
		*crosses = true;
		return RANK_UNRELATED;
	}

	if (sourceclass != targetclass)
	{
		*crosses = true;
		if (targetclass == ARGCLASS_NUMERIC)
			rank = TYPE_RANK(number_order, target);
		else if (targetclass == ARGCLASS_STRING)
			rank = TYPE_RANK(to_string_order, target);
		else
			rank = TYPE_RANK(datetime_order, target);
		return RANK_OTHER_CLASS + rank;
	}

	if (targetclass == ARGCLASS_STRING)
		return TYPE_RANK(string_order, target);
	if (targetclass == ARGCLASS_DATETIME)
		return TYPE_RANK(datetime_order, target);

	switch (source)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
			rank = TYPE_RANK(integer_order, target);
			/* the wider one of two narrower types is closer */
			if (*narrows)
				rank = RANK_NARROWER + lengthof(integer_order) - rank;
			break;
		case FLOAT8OID:
		case BINARY_DOUBLEOID:
			rank = TYPE_RANK(double_order, target);
			break;
		case FLOAT4OID:
		case BINARY_FLOATOID:
			rank = TYPE_RANK(single_order, target);
			break;
		default:
			rank = TYPE_RANK(number_order, target);
			break;
	}
	return rank;
}

/*
 * OraCountClassChanges
 *		How many arguments does a routine convert to another class of types?
 */
int
OraCountClassChanges(int nargs, const Oid *argtypes, const Oid *declared)
{
	int			n = 0;

	for (int i = 0; i < nargs; i++)
	{
		bool		crosses;
		bool		narrows;

		(void) conversion_distance(argtypes[i], declared[i], &crosses, &narrows);
		n += (int) crosses;
	}
	return n;
}

/*
 * Compare the declared argument types of two candidates.
 *
 * The better one is the one that
 *	1. converts fewer arguments to another class of types, such as a number
 *	   to a string, or else
 *	2. makes fewer arguments an integer that may not be able to represent
 *	   the value, or else
 *	3. has the closer type for at least one argument, and not the farther
 *	   one for any other argument, or else
 *	4. has NUMBER where the other one has numeric, if that is the only
 *	   difference, or else
 *	5. has the very type of more arguments, if the other one has a domain over
 *	   that type, or the base type of it.  A collection type of a schema is
 *	   such a domain.
 *
 * If one of the numbers is a floating-point one, the other ones are converted
 * to that type rather than to NUMBER, as in Oracle.
 */
static MatchOrder
compare_candidates(int nargs, const Oid *argtypes,
				   const Oid *declared1, const Oid *declared2)
{
	int			ncrosses = 0;
	int			nnarrows = 0;
	bool		closer = false;
	bool		farther = false;
	bool		conflict = false;
	bool		number_first = false;
	bool		numeric_first = false;
	bool		other_types = false;
	bool		floating = false;
	int			nexact = 0;

	for (int i = 0; i < nargs; i++)
	{
		if (declared1[i] != declared2[i] &&
			is_floating_type(getBaseType(argtypes[i])))
			floating = true;
	}

	for (int i = 0; i < nargs; i++)
	{
		Oid			argtype = argtypes[i];
		bool		crosses1,
					crosses2;
		bool		narrows1,
					narrows2;
		int			rank1,
					rank2;

		if (floating && OraIsNumberType(argtype) &&
			!is_floating_type(getBaseType(argtype)) &&
			!is_integer_type(declared1[i]) && !is_integer_type(declared2[i]))
			argtype = FLOAT8OID;

		rank1 = conversion_distance(argtype, declared1[i],
									&crosses1, &narrows1);
		rank2 = conversion_distance(argtype, declared2[i],
									&crosses2, &narrows2);

		nexact += (int) (argtypes[i] == declared1[i]) -
			(int) (argtypes[i] == declared2[i]);
		ncrosses += (int) crosses1 - (int) crosses2;
		nnarrows += (int) narrows1 - (int) narrows2;
		if (rank1 != rank2)
		{
			if (declared1[i] == NUMBEROID && declared2[i] == NUMERICOID)
				number_first = true;
			else if (declared1[i] == NUMERICOID && declared2[i] == NUMBEROID)
				numeric_first = true;
			else
				other_types = true;
		}
		if (rank1 < rank2)
			closer = true;
		else if (rank1 > rank2)
			farther = true;

		/* Is a string rather meant to be a number or a date?  Who knows. */
		if (crosses1 && crosses2 &&
			type_class(getBaseType(declared1[i])) !=
			type_class(getBaseType(declared2[i])))
			conflict = true;
	}

	if (ncrosses != 0)
		return ncrosses < 0 ? MATCH_BETTER : MATCH_WORSE;
	if (conflict)
		return MATCH_CONFLICT;
	if (nnarrows != 0)
		return nnarrows < 0 ? MATCH_BETTER : MATCH_WORSE;
	if (closer && farther)
	{
		/* NUMBER and numeric are the same, hence this is not ambiguous */
		if (!other_types && number_first != numeric_first)
			return number_first ? MATCH_BETTER : MATCH_WORSE;
		return MATCH_CONFLICT;
	}
	if (closer)
		return MATCH_BETTER;
	if (farther)
		return MATCH_WORSE;
	if (nexact != 0)
		return nexact > 0 ? MATCH_BETTER : MATCH_WORSE;
	return MATCH_SAME;
}

/*
 * OraChooseCandidate
 *		Find the routine to call if none accepts the arguments as they are.
 *
 * declared[] has the types of the parameters of each candidate, in the order
 * of the arguments.  If pathpos isn't NULL, it has the positions of their
 * schemas in the search path, and the first one wins if there is no other
 * difference.
 *
 * Returns the index of the candidate that is better than all the others.  If
 * there is none, returns ORA_CANDIDATE_NONE if no candidate accepts the
 * arguments and ORA_CANDIDATE_AMBIGUOUS if there are several.
 */
int
OraChooseCandidate(int nargs, const Oid *argtypes,
				   int ncandidates, Oid **declared, const int *pathpos)
{
	bool	   *matches;
	bool		found = false;
	int			result = ORA_CANDIDATE_NONE;

	if (compatible_db != ORA_PARSER || nargs <= 0 || nargs > FUNC_MAX_ARGS)
		return ORA_CANDIDATE_NONE;

	matches = palloc_array(bool, ncandidates);
	for (int i = 0; i < ncandidates; i++)
	{
		matches[i] = candidate_matches(nargs, argtypes, declared[i]);
		found |= matches[i];
	}

	/*
	 * "Better" is not transitive, so compare each candidate with all the
	 * others.
	 */
	for (int i = 0; i < ncandidates && found && result < 0; i++)
	{
		bool		best = matches[i];

		for (int j = 0; j < ncandidates && best; j++)
		{
			MatchOrder	order;

			if (j == i || !matches[j])
				continue;
			order = compare_candidates(nargs, argtypes,
									   declared[i], declared[j]);
			best = (order == MATCH_BETTER ||
					(order == MATCH_SAME && pathpos != NULL &&
					 pathpos[i] < pathpos[j]));
		}
		if (best)
			result = i;
	}

	pfree(matches);

	if (found && result < 0)
		return ORA_CANDIDATE_AMBIGUOUS;
	return result;
}

/*
 * Which arguments does the choice between the candidates depend on?
 *
 * varies[] is set for the arguments for which the candidates are not declared
 * alike.  Returns false unless these are numbers, or strings that must become
 * one, and all candidates take a number there.
 */
static bool
find_varying_numbers(int nargs, const Oid *argtypes,
					 FuncCandidateList candidates, bool *varies)
{
	for (int i = 0; i < nargs; i++)
	{
		ArgClass	argclass = type_class(getBaseType(argtypes[i]));
		bool		all_numeric = true;

		varies[i] = false;
		for (FuncCandidateList cand = candidates; cand; cand = cand->next)
		{
			if (cand->args[i] != candidates->args[i])
				varies[i] = true;
			if (type_class(cand->args[i]) != ARGCLASS_NUMERIC)
				all_numeric = false;
		}

		if (varies[i] &&
			(!all_numeric ||
			 (argclass != ARGCLASS_NUMERIC && argclass != ARGCLASS_STRING &&
			  argtypes[i] != UNKNOWNOID)))
			return false;
	}
	return true;
}

/*
 * OraSelectUnknownCandidate
 *		Choose the function for a single argument that is NULL or a string in
 *		quotes, as in SUM(NULL).
 *
 * In Oracle, such an argument is a VARCHAR2, which is converted if the function
 * needs a number.  The usual rules look for a type of PostgreSQL, or find none.
 * Returns NULL if there is no candidate for either type.
 */
FuncCandidateList
OraSelectUnknownCandidate(int nargs, const Oid *argtypes,
						  FuncCandidateList candidates)
{
	FuncCandidateList number = NULL;

	if (nargs != 1 || argtypes[0] != UNKNOWNOID)
		return NULL;

	for (FuncCandidateList c = candidates; c != NULL; c = c->next)
	{
		if (c->args[0] == ORAVARCHARCHAROID || c->args[0] == ORAVARCHARBYTEOID)
			return c;
		if (c->args[0] == NUMBEROID && number == NULL)
			number = c;
	}
	return number;
}

/*
 * OraSelectNumericCandidate
 *		Apply Oracle's numeric precedence to a call of a built-in function.
 *
 * NUMBER casts implicitly to numeric and to the floating-point types, and the
 * preferred type among these is double precision, so that the ordinary rules
 * would often choose a function that loses digits.  In Oracle, a function is
 * calculated in floating point only if an argument is BINARY_DOUBLE or
 * BINARY_FLOAT, and all the other arguments are converted to that type.
 * Otherwise, it is calculated as NUMBER.
 *
 * The candidates must accept the arguments with implicit casts.  This is only
 * about built-in functions that differ in nothing but the numeric types of
 * their parameters; returns NULL to leave the choice to the ordinary rules.
 * They also decide if there is no NUMBER among the arguments, unless they could
 * choose floating point for arguments that are all exact, or could not tell
 * NUMBER from numeric because no argument is either of them.
 */
FuncCandidateList
OraSelectNumericCandidate(int nargs, const Oid *argtypes,
						  FuncCandidateList candidates)
{
	static const Oid number_types[] = {NUMBEROID};
	static const Oid double_types[] = {BINARY_DOUBLEOID, FLOAT8OID};
	static const Oid single_types[] = {
		BINARY_FLOATOID, FLOAT4OID, BINARY_DOUBLEOID, FLOAT8OID
	};
	const Oid  *types = number_types;
	int			ntypes = lengthof(number_types);
	bool		varies[FUNC_MAX_ARGS];
	bool		has_number = false;
	bool		has_single = false;
	bool		has_double = false;
	bool		has_numeric = false;
	bool		has_integer = false;
	bool		floating_candidate = false;
	bool		integer_candidate = false;

	if (nargs <= 0 || nargs > FUNC_MAX_ARGS)
		return NULL;

	if (!find_varying_numbers(nargs, argtypes, candidates, varies))
		return NULL;

	for (int i = 0; i < nargs; i++)
	{
		Oid			argtype = getBaseType(argtypes[i]);

		if (!varies[i])
			continue;
		if (argtype == NUMBEROID)
			has_number = true;
		else if (argtype == FLOAT8OID || argtype == BINARY_DOUBLEOID)
			has_double = true;
		else if (is_floating_type(argtype))
			has_single = true;
		else if (argtype == NUMERICOID)
			has_numeric = true;
		else if (type_class(argtype) == ARGCLASS_NUMERIC)
			has_integer = true;
	}

	for (FuncCandidateList cand = candidates; cand; cand = cand->next)
	{
		Oid			namespace = get_func_namespace(cand->oid);
		bool		exact = true;

		if (namespace != PG_CATALOG_NAMESPACE && namespace != PG_SYS_NAMESPACE)
			return NULL;

		for (int i = 0; i < nargs; i++)
		{
			if (!varies[i])
				continue;
			if (is_floating_type(cand->args[i]))
				floating_candidate = true;
			else if (cand->args[i] != NUMBEROID && cand->args[i] != NUMERICOID)
				integer_candidate = true;
			if (cand->args[i] != getBaseType(argtypes[i]))
				exact = false;
		}

		/* the ordinary rules will find this one */
		if (exact)
			return NULL;
	}

	if (!has_number)
	{
		/* floating point is what the ordinary rules prefer */
		if (has_single || has_double)
			return NULL;

		/* these are exact, and the ordinary rules can choose one */
		if (!floating_candidate &&
			(has_numeric || (has_integer && integer_candidate)))
			return NULL;
	}

	if (has_double)
	{
		types = double_types;
		ntypes = lengthof(double_types);
	}
	else if (has_single)
	{
		types = single_types;
		ntypes = lengthof(single_types);
	}

	for (int t = 0; t < ntypes; t++)
	{
		FuncCandidateList result = NULL;
		int			nmatches = 0;

		for (FuncCandidateList cand = candidates; cand; cand = cand->next)
		{
			bool		matches = true;

			for (int i = 0; i < nargs && matches; i++)
				matches = !varies[i] || cand->args[i] == types[t];

			if (matches)
			{
				result = cand;
				nmatches++;
			}
		}

		if (nmatches > 0)
			return (nmatches == 1) ? result : NULL;
	}

	return NULL;
}

/*
 * Convert an argument to an integer type.
 *
 * Oracle rounds the value, and a half away from zero, if a routine has an
 * INTEGER parameter.  The cast of a NUMBER does that, while the casts of
 * strings reject a fraction and those of floating-point numbers round a half
 * to even, so go through NUMBER.  But a bigint can have more digits than we
 * get when a floating-point number is converted to NUMBER, hence cast directly
 * in this case.
 *
 * The built-in functions, such as SUBSTR and ROUND, ignore the fraction of a
 * position, length or number of digits instead.
 */
static Node *
convert_to_integer(ParseState *pstate, Node *node, Oid source, Oid target,
				   bool builtin, CoercionForm cformat)
{
	Oid			basesource = getBaseType(source);
	Oid			inttype = getBaseType(target);
	bool		is_float;
	Oid			via;

	if (!is_integer_type(basesource))
	{
		is_float = (basesource == FLOAT4OID || basesource == FLOAT8OID ||
					basesource == BINARY_FLOATOID ||
					basesource == BINARY_DOUBLEOID);

		if (type_class(basesource) == ARGCLASS_STRING ||
			(is_float && !builtin && inttype != INT8OID))
		{
			node = coerce_type(pstate, node, source, NUMBEROID, -1,
							   COERCION_EXPLICIT, cformat, -1);
			source = NUMBEROID;
		}

		if (builtin)
		{
			via = is_float ? FLOAT8OID : NUMERICOID;
			if (source != via)
				node = coerce_type(pstate, node, source, via, -1,
								   COERCION_EXPLICIT, cformat, -1);
			node = (Node *) makeFuncExpr(is_float ? F_TRUNC_FLOAT8 : F_TRUNC_NUMERIC,
										 via, list_make1(node),
										 InvalidOid, InvalidOid,
										 COERCE_EXPLICIT_CALL);
			source = via;
		}
	}

	return coerce_type(pstate, node, source, target, -1,
					   COERCION_EXPLICIT, cformat, -1);
}

/*
 * OraTruncateToInt8
 *		Convert a number that can have a fraction to bigint by ignoring that.
 *
 * Other expressions are returned as they are, and so is a call of TRUNC, such
 * that we do not add another one when a view is created from its definition.
 */
Node *
OraTruncateToInt8(ParseState *pstate, Node *node)
{
	Oid			type = exprType(node);
	Oid			basetype = getBaseType(type);

	if (type_class(basetype) != ARGCLASS_NUMERIC || is_integer_type(basetype))
		return node;
	if (IsA(node, FuncExpr) &&
		(func_expr_proc_oid((FuncExpr *) node) == F_TRUNC_NUMERIC ||
		 func_expr_proc_oid((FuncExpr *) node) == F_TRUNC_FLOAT8))
		return node;

	return convert_to_integer(pstate, node, type, INT8OID, true,
							  COERCE_IMPLICIT_CAST);
}

/*
 * OraConvertArguments
 *		Add the conversions that candidate_matches() promised.
 *
 * Arguments that need no more than an implicit cast are left to
 * make_fn_arguments().  actual_arg_types[] is updated for the others.
 *
 * builtin tells that the routine is a built-in function.
 *
 * In a stored view or index the conversion should not depend on finding the
 * same routine again, hence the caller normally passes COERCE_EXPLICIT_CAST
 * as cformat, and the cast is shown.
 */
void
OraConvertArguments(ParseState *pstate, List *fargs,
					Oid *actual_arg_types, const Oid *declared_arg_types,
					bool builtin, CoercionForm cformat)
{
	int			i = -1;
	ListCell   *lc;

	foreach(lc, fargs)
	{
		Node	   *node = (Node *) lfirst(lc);
		NamedArgExpr *na = NULL;
		Oid			source;
		Oid			target;

		i++;
		source = actual_arg_types[i];
		target = declared_arg_types[i];

		if (is_implicitly_coercible(source, target) ||
			!conversion_exists(source, target))
			continue;

		if (IsA(node, NamedArgExpr))
		{
			na = (NamedArgExpr *) node;
			node = (Node *) na->arg;
		}

		if (is_integer_type(getBaseType(target)))
			node = convert_to_integer(pstate, node, source, target,
									  builtin, cformat);
		else
			node = coerce_type(pstate, node, source, target, -1,
							   COERCION_EXPLICIT, cformat, -1);

		if (na != NULL)
			na->arg = (Expr *) node;
		else
			lfirst(lc) = node;
		actual_arg_types[i] = target;
	}
}

/*
 * OraIsComparison
 *		Is this one of =, <>, <, <=, > and >=?
 */
bool
OraIsComparison(List *opname)
{
	const char *name = strVal(llast(opname));

	return strcmp(name, "=") == 0 || strcmp(name, "<>") == 0 ||
		strcmp(name, "<") == 0 || strcmp(name, "<=") == 0 ||
		strcmp(name, ">") == 0 || strcmp(name, ">=") == 0;
}

/*
 * OraCheckOperandTypes
 *		There is no operator for these types.  Raise Oracle's error if one of
 *		them is a number and the other one a date, an interval or a RAW.
 */
void
OraCheckOperandTypes(ParseState *pstate, List *opname, Oid ltype, Oid rtype,
					 int location)
{
	const char *name = strVal(llast(opname));
	Oid			lbase = getBaseType(ltype);
	Oid			rbase = getBaseType(rtype);
	bool		lnumber = (type_class(lbase) == ARGCLASS_NUMERIC);
	bool		rnumber = (type_class(rbase) == ARGCLASS_NUMERIC);
	Oid			other = lnumber ? rbase : lbase;
	bool		left_is_wrong = false;

	if (lnumber == rnumber ||
		(type_class(other) != ARGCLASS_DATETIME &&
		 other != DSINTERVALOID && other != YMINTERVALOID &&
		 !OidIsValid(OraBinaryType(lnumber ? rtype : ltype))))
		return;

	/* only numbers can be multiplied */
	if (strcmp(name, "*") == 0 || strcmp(name, "/") == 0)
		left_is_wrong = rnumber;

	ereport(ERROR,
			(ora_errcode(932),
			 errmsg("ORA-00932: expression is of data type %s, which is incompatible with expected data type %s",
					format_type_be(left_is_wrong ? ltype : rtype),
					format_type_be(left_is_wrong ? rtype : ltype)),
			 parser_errposition(pstate, location)));
}

/*
 * OraIsUntypedParam
 *		Is this a parameter whose type the client hasn't given, and nothing else
 *		has decided yet?
 */
bool
OraIsUntypedParam(Node *node)
{
	return node != NULL && IsA(node, Param) &&
		((Param *) node)->paramkind == PARAM_EXTERN &&
		((Param *) node)->paramtype == UNKNOWNOID;
}

/*
 * OraIsNumberLiteral
 *		Is this a string literal that isn't valid for an integer type, but is a
 *		number?
 *
 * '2.5' is a NUMBER then, while '2' gets the integer type, as elsewhere.
 */
bool
OraIsNumberLiteral(Node *node, Oid integer_type)
{
	ErrorSaveContext escontext = {T_ErrorSaveContext};
	Const	   *con = (Const *) node;
	FmgrInfo	flinfo;
	char	   *string;
	Oid			typinput;
	Oid			typioparam;
	Datum		value;

	integer_type = getBaseType(integer_type);
	if (node == NULL || !IsA(node, Const) || con->consttype != UNKNOWNOID ||
		con->constisnull || !is_integer_type(integer_type))
		return false;

	string = DatumGetCString(con->constvalue);
	getTypeInputInfo(integer_type, &typinput, &typioparam);
	fmgr_info(typinput, &flinfo);
	if (InputFunctionCallSafe(&flinfo, string, typioparam, -1,
							  (Node *) &escontext, &value))
		return false;

	escontext.error_occurred = false;
	return DirectInputFunctionCallSafe(numeric_in, string, InvalidOid, -1,
									   (Node *) &escontext, &value) &&
		!numeric_is_nan(DatumGetNumeric(value)) &&
		!numeric_is_inf(DatumGetNumeric(value));
}

/*
 * OraParamToNumber
 *		Give such a parameter or literal the type NUMBER.
 */
Node *
OraParamToNumber(ParseState *pstate, Node *node)
{
	return coerce_type(pstate, node, UNKNOWNOID, NUMBEROID, -1,
					   COERCION_IMPLICIT, COERCE_IMPLICIT_CAST, -1);
}

static bool
is_exact_number(Oid type)
{
	return is_integer_type(type) || type == NUMERICOID || type == NUMBEROID;
}

/*
 * OraIntegersToNumbers
 *		Convert the operands of an addition, subtraction or multiplication if
 *		all are integers.  A negation has only the right one.
 *
 * In SQL, Oracle has no other numbers than NUMBER, so 100000 * 100000 or
 * LENGTH(s) * 1000000000 must not exceed the range of an INTEGER.  Division
 * needs nothing, as its operators for integers return a NUMBER.
 *
 * The conversion is an explicit one, so that views have the same meaning if
 * their text is read in PostgreSQL mode.
 */
void
OraIntegersToNumbers(ParseState *pstate, Node **ltree, Node **rtree)
{
	if ((*ltree == NULL || is_integer_type(getBaseType(exprType(*ltree)))) &&
		is_integer_type(getBaseType(exprType(*rtree))))
	{
		if (*ltree != NULL)
			*ltree = coerce_type(pstate, *ltree, exprType(*ltree), NUMBEROID, -1,
								 COERCION_EXPLICIT, COERCE_EXPLICIT_CAST, -1);
		*rtree = coerce_type(pstate, *rtree, exprType(*rtree), NUMBEROID, -1,
							 COERCION_EXPLICIT, COERCE_EXPLICIT_CAST, -1);
	}
}

/*
 * OraNumberToInteger
 *		If this is an integer that was converted to NUMBER, return the integer.
 *		If it is arithmetic with such integers, return the same expression with
 *		PostgreSQL's operators for integers.  Otherwise return NULL.
 *
 * The result has the same value, unless it raises an error because it is out of
 * range.  So it must not be evaluated, but the planner can look for an index on
 * it, and it tells the type that the expression has in PostgreSQL.
 */
Node *
OraNumberToInteger(Node *node)
{
	if (exprType(node) != NUMBEROID)
		return NULL;

	if (IsA(node, FuncExpr))
	{
		FuncExpr   *func = (FuncExpr *) node;
		Node	   *arg;
		Oid			funcid;

		if (list_length(func->args) != 1)
			return NULL;
		arg = linitial(func->args);
		if (!is_integer_type(exprType(arg)) ||
			find_coercion_pathway(NUMBEROID, exprType(arg), COERCION_EXPLICIT,
								  &funcid) != COERCION_PATH_FUNC ||
			funcid != func_expr_proc_oid(func))
			return NULL;
		return arg;
	}

	if (IsA(node, Const))
	{
		Const	   *con = (Const *) node;
		ErrorSaveContext escontext = {T_ErrorSaveContext};
		int64		value;

		if (con->constisnull)
			return NULL;
		value = numeric_int8_safe(DatumGetNumeric(con->constvalue),
								  (Node *) &escontext);
		if (escontext.error_occurred ||
			!DatumGetBool(DirectFunctionCall2(numeric_eq, con->constvalue,
											  NumericGetDatum(int64_to_numeric(value)))))
			return NULL;

		/* the type that the grammar gives to such a constant */
		if (value >= PG_INT32_MIN && value <= PG_INT32_MAX)
			return (Node *) makeConst(INT4OID, -1, InvalidOid, sizeof(int32),
									  Int32GetDatum((int32) value), false, true);
		return (Node *) makeConst(INT8OID, -1, InvalidOid, sizeof(int64),
								  Int64GetDatum(value), false, true);
	}

	if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;
		Oid			types[2] = {InvalidOid, InvalidOid};
		List	   *args = NIL;
		char	   *name;
		Oid			opno;
		OpExpr	   *result;
		bool		has_integer = false;

		foreach_ptr(Node, arg, op->args)
		{
			Node	   *integer = OraNumberToInteger(arg);

			if (integer == NULL)
				return NULL;
			has_integer = has_integer || !IsA(integer, Const);
			types[2 - list_length(op->args) + foreach_current_index(arg)] =
				exprType(integer);
			args = lappend(args, integer);
		}

		/* A calculation with nothing but constants has no use. */
		if (!has_integer)
			return NULL;
		name = get_opname(op->opno);
		if (name == NULL ||
			(strcmp(name, "+") != 0 && strcmp(name, "-") != 0 &&
			 strcmp(name, "*") != 0))
			return NULL;
		opno = OpernameGetOprid(list_make2(makeString("pg_catalog"),
										   makeString(name)),
								types[0], types[1]);
		if (!OidIsValid(opno))
			return NULL;

		result = makeNode(OpExpr);
		result->opno = opno;
		result->opfuncid = get_opcode(opno);
		result->opresulttype = get_op_rettype(opno);
		result->args = args;
		result->location = -1;
		return (Node *) result;
	}

	return NULL;
}

/*
 * OraIntegerArithmeticType
 *		If this is a NUMBER only because of OraIntegersToNumbers(), return the type
 *		that the result has in PostgreSQL, otherwise InvalidOid.
 *
 * Operators and functions that want an integer accept it then.
 */
Oid
OraIntegerArithmeticType(Node *node)
{
	Oid			result = InvalidOid;
	List	   *args;

	if (node == NULL || exprType(node) != NUMBEROID)
		return InvalidOid;
	if (IsA(node, OpExpr))
	{
		char	   *name = get_opname(((OpExpr *) node)->opno);

		if (name == NULL ||
			(strcmp(name, "+") != 0 && strcmp(name, "-") != 0 &&
			 strcmp(name, "*") != 0))
			return InvalidOid;
		args = ((OpExpr *) node)->args;
	}
	else if (IsA(node, FuncExpr))
	{
		FuncExpr   *func = (FuncExpr *) node;

		if (func->funcformat != COERCE_EXPLICIT_CALL ||
			func->function_from != FUNC_FROM_PG_PROC ||
			get_func_namespace(func->funcid) != PG_SYS_NAMESPACE ||
			strcmp(get_func_name(func->funcid), "abs") != 0)
			return InvalidOid;
		args = func->args;
	}
	else
		return InvalidOid;

	foreach_ptr(Node, arg, args)
	{
		Oid			type;

		/* an operand is an integer that was converted, or has operands itself */
		if (IsA(arg, FuncExpr) &&
			((FuncExpr *) arg)->funcformat != COERCE_EXPLICIT_CALL &&
			list_length(((FuncExpr *) arg)->args) == 1)
		{
			type = getBaseType(exprType(linitial(((FuncExpr *) arg)->args)));
			if (!is_integer_type(type))
				return InvalidOid;
		}
		else
			type = OraIntegerArithmeticType(arg);

		if (!OidIsValid(type))
			return InvalidOid;
		if (!OidIsValid(result) || get_typlen(type) > get_typlen(result))
			result = type;
	}
	return result;
}

/*
 * Can a value with a fraction be compared with this integer without converting
 * it to NUMBER?  See number_compare_support() in ivorysql_ora.  For a column of
 * type BIGINT, there is no such way, so that the index could not be used.
 */
static bool
compares_with_fraction(Node *node)
{
	Oid			type = getBaseType(exprType(node));

	return type == INT2OID || type == INT4OID ||
		(type == INT8OID && !IsA(strip_implicit_coercions(node), Var));
}

/*
 * OraResolveOperandParams
 *		Find the type of a parameter or literal that is an operand of an
 *		operator.
 *
 * Oracle's drivers send numbers as strings, too.  Elsewhere, such a parameter
 * gets the type of the other operand, but "2.5" isn't an INTEGER, and a number
 * that is added to a date is no date.  So it's a NUMBER in arithmetic and if it
 * is compared with an integer.  The same holds for the literal '2.5'.
 */
void
OraResolveOperandParams(ParseState *pstate, List *opname,
						Node **ltree, Node **rtree)
{
	const char *name = strVal(llast(opname));
	Node	  **param;
	Node	   *other;
	Oid			type;
	bool		literal = false;

	if (list_length(opname) != 1)
		return;
	if (OraIsNumberLiteral(*ltree, exprType(*rtree)))
	{
		param = ltree;
		other = *rtree;
		literal = true;
	}
	else if (OraIsNumberLiteral(*rtree, exprType(*ltree)))
	{
		param = rtree;
		other = *ltree;
		literal = true;
	}
	else if (OraIsUntypedParam(*ltree) && !OraIsUntypedParam(*rtree))
	{
		param = ltree;
		other = *rtree;
	}
	else if (OraIsUntypedParam(*rtree) && !OraIsUntypedParam(*ltree))
	{
		param = rtree;
		other = *ltree;
	}
	else
		return;

	type = getBaseType(exprType(other));
	if (strcmp(name, "+") == 0 || strcmp(name, "-") == 0)
	{
		if (!is_exact_number(type) &&
			type != ORADATEOID && type != ORATIMESTAMPOID &&
			type != ORATIMESTAMPTZOID && type != ORATIMESTAMPLTZOID)
			return;
	}
	else if (strcmp(name, "*") == 0 || strcmp(name, "/") == 0)
	{
		if (!is_exact_number(type))
			return;
	}
	else if (OraIsComparison(opname))
	{
		if (!literal && !compares_with_fraction(other))
			return;
	}
	else
		return;

	*param = OraParamToNumber(pstate, *param);
}

static bool
converts_from_string(Oid type)
{
	ArgClass	class = type_class(getBaseType(type));

	return class == ARGCLASS_NUMERIC || class == ARGCLASS_DATETIME;
}

/*
 * OraConvertTextOperands
 *		Treat an operand of type text like a VARCHAR2 if the other one is a
 *		number or a date, or both are operands of an arithmetic operator.
 *
 * The result of || and of many functions is text, which has no conversions like
 * those of VARCHAR2.  A string that is added to a date, or subtracted from it, is
 * a number of days.
 */
void
OraConvertTextOperands(ParseState *pstate, List *opname,
					   Node **ltree, Node **rtree)
{
	const char *name = strVal(llast(opname));
	Oid			ltype = exprType(*ltree);
	Oid			rtype = exprType(*rtree);
	Oid			varchar2type;
	bool		arithmetic;

	if (list_length(opname) == 1 &&
		(strcmp(name, "+") == 0 || strcmp(name, "-") == 0) &&
		!OidIsValid(OpernameGetOprid(opname, ltype, rtype)))
	{
		bool		ldate = type_class(getBaseType(ltype)) == ARGCLASS_DATETIME;
		bool		rdate = type_class(getBaseType(rtype)) == ARGCLASS_DATETIME;
		Node	  **string = ldate ? rtree : ltree;
		Oid			type = ldate ? rtype : ltype;

		if (ldate != rdate &&
			(type == UNKNOWNOID ||
			 type_class(getBaseType(type)) == ARGCLASS_STRING))
		{
			Node	   *number = *string;

			if (type == TEXTOID)
				number = coerce_type(pstate, number, type, ora_varchar2_type(),
									 -1, COERCION_IMPLICIT,
									 COERCE_IMPLICIT_CAST, -1);
			*string = coerce_type(pstate, number, exprType(number), NUMBEROID,
								  -1, COERCION_IMPLICIT, COERCE_IMPLICIT_CAST,
								  -1);
			return;
		}
	}

	if (ltype != TEXTOID && rtype != TEXTOID)
		return;
	arithmetic = strcmp(name, "+") == 0 || strcmp(name, "-") == 0 ||
		strcmp(name, "*") == 0 || strcmp(name, "/") == 0;
	if (!arithmetic &&
		(!OraIsComparison(opname) ||
		 !(converts_from_string(ltype) || converts_from_string(rtype))))
		return;
	if (OidIsValid(OpernameGetOprid(opname, ltype, rtype)))
		return;

	varchar2type = ora_varchar2_type();
	if (ltype == TEXTOID)
		*ltree = coerce_type(pstate, *ltree, TEXTOID, varchar2type, -1,
							 COERCION_IMPLICIT, COERCE_IMPLICIT_CAST, -1);
	if (rtype == TEXTOID)
		*rtree = coerce_type(pstate, *rtree, TEXTOID, varchar2type, -1,
							 COERCION_IMPLICIT, COERCE_IMPLICIT_CAST, -1);
}

/*
 * OraResolveInParams
 *		The same for IN with a list, which becomes an array.
 *
 * If the left side is an integer, the numbers are converted to bigint, such that
 * the comparison has the same result and an index can be used.  This needs a
 * bigint that is no possible value, hence the left side becomes a NUMBER if it is
 * a bigint.
 */
void
OraResolveInParams(ParseState *pstate, Node **lexpr, List *rexprs)
{
	bool		found = false;
	bool		literal = false;
	Oid			argtype = NUMBEROID;
	Oid			funcid;

	foreach_ptr(Node, rexpr, rexprs)
	{
		if (OraIsNumberLiteral(*lexpr, exprType(rexpr)))
		{
			*lexpr = OraParamToNumber(pstate, *lexpr);
			return;
		}
		if (OraIsUntypedParam(rexpr))
			found = true;
		else if (OraIsNumberLiteral(rexpr, exprType(*lexpr)) ||
				 OidIsValid(OraIntegerArithmeticType(rexpr)))
			literal = true;
		else if (exprType(rexpr) != UNKNOWNOID &&
				 !is_exact_number(getBaseType(exprType(rexpr))))
			return;
	}

	if (OraIsUntypedParam(*lexpr))
	{
		foreach_ptr(Node, rexpr, rexprs)
		{
			if (exprType(rexpr) != UNKNOWNOID)
			{
				*lexpr = OraParamToNumber(pstate, *lexpr);
				return;
			}
		}
		return;
	}

	if (!literal && (!found || !compares_with_fraction(*lexpr)))
		return;
	if (getBaseType(exprType(*lexpr)) == INT8OID)
	{
		*lexpr = coerce_type(pstate, *lexpr, exprType(*lexpr), NUMBEROID, -1,
							 COERCION_IMPLICIT, COERCE_IMPLICIT_CAST, -1);
		foreach_ptr(Node, rexpr, rexprs)
		{
			if (OraIsUntypedParam(rexpr) || exprType(rexpr) == UNKNOWNOID)
				lfirst(list_nth_cell(rexprs, foreach_current_index(rexpr))) =
					OraParamToNumber(pstate, rexpr);
		}
		return;
	}
	funcid = LookupFuncName(list_make2(makeString("sys"),
									   makeString("number_int8_exact")),
							1, &argtype, true);
	if (!OidIsValid(funcid))
		return;

	foreach_ptr(Node, rexpr, rexprs)
	{
		Oid			type = getBaseType(exprType(rexpr));
		Node	   *number;

		if (OraIsUntypedParam(rexpr) ||
			OraIsNumberLiteral(rexpr, exprType(*lexpr)))
			number = OraParamToNumber(pstate, rexpr);
		else if (type == NUMERICOID || type == NUMBEROID)
			number = coerce_type(pstate, rexpr, exprType(rexpr), NUMBEROID, -1,
								 COERCION_IMPLICIT, COERCE_IMPLICIT_CAST, -1);
		else
			continue;
		lfirst(list_nth_cell(rexprs, foreach_current_index(rexpr))) =
			makeFuncExpr(funcid, INT8OID, list_make1(number),
						 InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
	}
}
