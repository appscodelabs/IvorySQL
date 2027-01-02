/*-------------------------------------------------------------------------
 *
 * ora_collection.c
 *	  Support functions for Oracle's collection types, CREATE TYPE ... AS
 *	  TABLE OF and AS VARRAY(n) OF.
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/backend/utils/adt/ora_collection.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_type.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/ora_errnum.h"
#include "utils/sortsupport.h"
#include "utils/typcache.h"

/*
 * ora_collection_check(value anyarray, varray_limit int4, no_nulls bool)
 *
 * This is the check constraint of a collection type.  It raises the error
 * itself, because that tells more than the name of the constraint.
 */
Datum
ora_collection_check(PG_FUNCTION_ARGS)
{
	ArrayType  *array = PG_GETARG_ARRAYTYPE_P(0);
	int32		limit = PG_GETARG_INT32(1);
	int			nelems = ArrayGetNItems(ARR_NDIM(array), ARR_DIMS(array));

	if (limit >= 0 && nelems > limit)
		ereturn(fcinfo->context, (Datum) 0,
				(errcode(errnum_to_oracle_class_sqlstate(-6532)),
				 errmsg("the limit of the VARRAY type is %d elements, but the value has %d",
						limit, nelems)));
	if (PG_GETARG_BOOL(2) && array_contains_nulls(array))
		ereturn(fcinfo->context, (Datum) 0,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("elements of this collection type must not be null")));

	PG_RETURN_BOOL(true);
}

/*
 * ora_collect_finalfn(internal, anynonarray)
 *
 * The final function of the aggregate COLLECT is that of array_agg, but
 * without any input the result is an empty collection.
 */
Datum
ora_collect_finalfn(PG_FUNCTION_ARGS)
{
	if (PG_ARGISNULL(0))
		PG_RETURN_ARRAYTYPE_P(construct_empty_array(get_fn_expr_argtype(fcinfo->flinfo, 1)));
	return array_agg_finalfn(fcinfo);
}

typedef struct
{
	FmgrInfo   *cmp;
	Oid			collation;
} ElementCompare;

static int
compare_elements(const void *a, const void *b, void *arg)
{
	ElementCompare *state = arg;

	return DatumGetInt32(FunctionCall2Coll(state->cmp, state->collation,
										   *(const Datum *) a,
										   *(const Datum *) b));
}

/*
 * Elements that are collections are not compared.  The operators of arrays
 * would take the order of the elements into account.
 */
static void
check_comparable_elements(Oid elemtype, TypeCacheEntry *typentry)
{
	if (elemtype == PLISQL_COLLECTIONOID ||
		get_typcollkind(elemtype) != TYPCOLL_NONE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("collections whose elements are collections cannot be compared")));
	if (!OidIsValid(typentry->eq_opr_finfo.fn_oid))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_FUNCTION),
				 errmsg("could not identify an equality operator for type %s",
						format_type_be(elemtype))));
}

/*
 * ora_nested_table_eq(anyarray, anyarray)
 *
 * Nested tables are equal if they have the same number of elements and each
 * element occurs in both equally often.  Like for other comparisons, null
 * elements make the result null unless it is false in any case.
 */
Datum
ora_nested_table_eq(PG_FUNCTION_ARGS)
{
	ArrayType  *array1 = PG_GETARG_ARRAYTYPE_P(0);
	ArrayType  *array2 = PG_GETARG_ARRAYTYPE_P(1);
	Oid			elemtype = ARR_ELEMTYPE(array1);
	Oid			collation = PG_GET_COLLATION();
	TypeCacheEntry *typentry;
	Datum	   *values1;
	Datum	   *values2;
	int			nelems1;
	int			nelems2;
	bool		result = true;

	if (elemtype != ARR_ELEMTYPE(array2))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("cannot compare collections of different element types")));
	if (ArrayGetNItems(ARR_NDIM(array1), ARR_DIMS(array1)) !=
		ArrayGetNItems(ARR_NDIM(array2), ARR_DIMS(array2)))
		PG_RETURN_BOOL(false);
	if (array_contains_nulls(array1) || array_contains_nulls(array2))
		PG_RETURN_NULL();

	typentry = lookup_type_cache(elemtype,
								 TYPECACHE_EQ_OPR_FINFO | TYPECACHE_CMP_PROC_FINFO);
	check_comparable_elements(elemtype, typentry);

	deconstruct_array(array1, elemtype, typentry->typlen, typentry->typbyval,
					  typentry->typalign, &values1, NULL, &nelems1);
	deconstruct_array(array2, elemtype, typentry->typlen, typentry->typbyval,
					  typentry->typalign, &values2, NULL, &nelems2);

	if (OidIsValid(typentry->cmp_proc_finfo.fn_oid))
	{
		ElementCompare state = {&typentry->cmp_proc_finfo, collation};

		qsort_arg(values1, nelems1, sizeof(Datum), compare_elements, &state);
		qsort_arg(values2, nelems2, sizeof(Datum), compare_elements, &state);
		for (int i = 0; i < nelems1 && result; i++)
			result = compare_elements(&values1[i], &values2[i], &state) == 0;
	}
	else
	{
		bool	   *used = palloc0_array(bool, nelems2);

		for (int i = 0; i < nelems1 && result; i++)
		{
			CHECK_FOR_INTERRUPTS();
			result = false;
			for (int j = 0; j < nelems2 && !result; j++)
			{
				if (!used[j] &&
					DatumGetBool(FunctionCall2Coll(&typentry->eq_opr_finfo, collation,
												   values1[i], values2[j])))
					result = used[j] = true;
			}
		}
	}

	PG_RETURN_BOOL(result);
}

Datum
ora_nested_table_ne(PG_FUNCTION_ARGS)
{
	Datum		result = ora_nested_table_eq(fcinfo);

	if (fcinfo->isnull)
		return (Datum) 0;
	PG_RETURN_BOOL(!DatumGetBool(result));
}

/*
 * The distinct values of some elements, and how often they occur.  Nulls are
 * the same value here.
 */
typedef struct
{
	TypeCacheEntry *typentry;
	Oid			collation;
	bool		sorted;			/* else there is no order, so search them all */
	Datum	   *values;
	int		   *counts;
	int			nvalues;
	int			nulls;
} ElementCounts;

static ElementCounts *
count_elements(TypeCacheEntry *typentry, Oid collation,
			   const Datum *values, const bool *nulls, int nelems)
{
	ElementCounts *result = palloc0_object(ElementCounts);
	ElementCompare state = {&typentry->cmp_proc_finfo, collation};
	int			n = 0;

	result->typentry = typentry;
	result->collation = collation;
	result->sorted = OidIsValid(typentry->cmp_proc_finfo.fn_oid);
	result->values = palloc_array(Datum, nelems + 1);
	result->counts = palloc0_array(int, nelems + 1);
	for (int i = 0; i < nelems; i++)
	{
		if (nulls[i])
			result->nulls++;
		else
			result->values[n++] = values[i];
	}
	if (result->sorted && n > 1)
		qsort_arg(result->values, n, sizeof(Datum), compare_elements, &state);

	/* keep one of each */
	for (int i = 0; i < n; i++)
	{
		int			j;

		CHECK_FOR_INTERRUPTS();
		if (result->sorted)
		{
			j = result->nvalues;
			if (j > 0 && compare_elements(&result->values[j - 1],
										  &result->values[i], &state) == 0)
				j--;
		}
		else
		{
			for (j = 0; j < result->nvalues; j++)
			{
				if (DatumGetBool(FunctionCall2Coll(&typentry->eq_opr_finfo, collation,
												   result->values[j], result->values[i])))
					break;
			}
		}
		if (j == result->nvalues)
			result->values[result->nvalues++] = result->values[i];
		result->counts[j]++;
	}

	return result;
}

/* Return the counter for a value, or NULL if it doesn't occur. */
static int *
find_element(ElementCounts *elements, Datum value, bool isnull)
{
	if (isnull)
		return elements->nulls > 0 ? &elements->nulls : NULL;

	if (elements->sorted)
	{
		ElementCompare state = {&elements->typentry->cmp_proc_finfo,
		elements->collation};
		Datum	   *found = bsearch_arg(&value, elements->values,
										elements->nvalues, sizeof(Datum),
										compare_elements, &state);

		return found ? &elements->counts[found - elements->values] : NULL;
	}

	for (int i = 0; i < elements->nvalues; i++)
	{
		if (DatumGetBool(FunctionCall2Coll(&elements->typentry->eq_opr_finfo,
										   elements->collation,
										   elements->values[i], value)))
			return &elements->counts[i];
	}
	return NULL;
}

/*
 * Do one of Oracle's MULTISET operations: 'u'nion, 'e'xcept or 'i'ntersect.
 */
static ArrayType *
multiset_operation(ArrayType *array1, ArrayType *array2, char op,
				   bool distinct, Oid collation)
{
	Oid			elemtype = ARR_ELEMTYPE(array1);
	TypeCacheEntry *typentry;
	ElementCounts *own = NULL;
	ElementCounts *other = NULL;
	Datum	   *values;
	Datum	   *values2;
	bool	   *nulls;
	bool	   *nulls2;
	int			nelems;
	int			nelems2;
	int			n = 0;
	int			lb = 1;

	if (op != 'u' && op != 'e' && op != 'i')
		elog(ERROR, "unrecognized operation: %d", op);
	if (elemtype != ARR_ELEMTYPE(array2))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("cannot combine collections of different element types")));

	typentry = lookup_type_cache(elemtype,
								 TYPECACHE_EQ_OPR_FINFO | TYPECACHE_CMP_PROC_FINFO);
	deconstruct_array(array1, elemtype, typentry->typlen, typentry->typbyval,
					  typentry->typalign, &values, &nulls, &nelems);
	deconstruct_array(array2, elemtype, typentry->typlen, typentry->typbyval,
					  typentry->typalign, &values2, &nulls2, &nelems2);

	if (op == 'u')
	{
		values = repalloc_array(values, Datum, nelems + nelems2 + 1);
		nulls = repalloc_array(nulls, bool, nelems + nelems2 + 1);
		memcpy(values + nelems, values2, nelems2 * sizeof(Datum));
		memcpy(nulls + nelems, nulls2, nelems2 * sizeof(bool));
		nelems += nelems2;
	}

	/* UNION ALL works for any type, all others have to compare */
	if (op != 'u' || distinct)
		check_comparable_elements(elemtype, typentry);
	if (distinct)
		own = count_elements(typentry, collation, values, nulls, nelems);
	if (op != 'u')
		other = count_elements(typentry, collation, values2, nulls2, nelems2);

	for (int i = 0; i < nelems; i++)
	{
		CHECK_FOR_INTERRUPTS();

		if (other != NULL)
		{
			int		   *count = find_element(other, values[i], nulls[i]);
			bool		found = count != NULL && *count > 0;

			/* without DISTINCT, each element there stands for one here */
			if (found && !distinct)
				(*count)--;
			if (found != (op == 'i'))
				continue;
		}
		if (own != NULL)
		{
			int		   *count = find_element(own, values[i], nulls[i]);

			if (count == NULL || *count == 0)
				continue;		/* had that already */
			*count = 0;
		}
		values[n] = values[i];
		nulls[n++] = nulls[i];
	}

	if (n == 0)
		return construct_empty_array(elemtype);
	return construct_md_array(values, nulls, 1, &n, &lb, elemtype,
							  typentry->typlen, typentry->typbyval,
							  typentry->typalign);
}

/*
 * ora_multiset_op(anyarray, anyarray, op "char", distinct bool)
 */
Datum
ora_multiset_op(PG_FUNCTION_ARGS)
{
	PG_RETURN_ARRAYTYPE_P(multiset_operation(PG_GETARG_ARRAYTYPE_P(0),
											 PG_GETARG_ARRAYTYPE_P(1),
											 PG_GETARG_CHAR(2),
											 PG_GETARG_BOOL(3),
											 PG_GET_COLLATION()));
}

/*
 * ora_collection_set(anyarray)
 *
 * Oracle's SET(collection) removes duplicates.
 */
Datum
ora_collection_set(PG_FUNCTION_ARGS)
{
	ArrayType  *array = PG_GETARG_ARRAYTYPE_P(0);

	PG_RETURN_ARRAYTYPE_P(multiset_operation(array,
											 construct_empty_array(ARR_ELEMTYPE(array)),
											 'u', true, PG_GET_COLLATION()));
}
