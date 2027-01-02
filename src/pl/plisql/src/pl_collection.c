/*-------------------------------------------------------------------------
 *
 * pl_collection.c
 *		Backing functions for Oracle collection ("TYPE ... IS TABLE OF /
 *		VARRAY") method and constructor syntax.
 *
 * Phase 1 represents a declared collection as an ordinary Postgres array
 * value.  Phase 2 adds Oracle's own collection syntax -- coll(i) indexing,
 * coll.EXISTS(i)/.COUNT/.FIRST/.LAST, the type-name(...) constructor, and
 * the mutating .EXTEND/.TRIM/.DELETE pseudo-procedures -- on top of that
 * representation.  Every one of those forms is implemented as one of the
 * small polymorphic functions in this file; pl_subproc_function.c's parser
 * hook, pl_comp.c's ColumnRef hook and pl_gram.y's statement compilation
 * redirect Oracle collection syntax to them (see
 * try_resolve_collection_call(), build_coll_count_expr()/
 * build_coll_bound_expr(), and the collection-method statement handling in
 * stmt_execsql, respectively).  Even the read-only, argument-less forms
 * (.COUNT/.FIRST/.LAST), which Postgres's own array_length()/array_lower()/
 * array_upper() could otherwise answer, go through functions here so that
 * the one-dimensionality check below applies to them too.
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/pl/plisql/src/pl_collection.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "fmgr.h"
#include "utils/array.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"

#include "plisql.h"

/*
 * The description of a collection type made by CREATE TYPE ... AS TABLE OF or
 * AS VARRAY(n) OF, or NULL if the type isn't one.
 *
 * Unlike for a type declared in PL/iSQL, the type of a variable is the schema
 * type itself, a domain over the element's array type.
 */
PLiSQL_tbl_type *
plisql_schema_collection_type(Oid typeoid)
{
	HeapTuple	tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typeoid));
	Form_pg_type typform;
	PLiSQL_tbl_type *tbl;

	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for type %u", typeoid);
	typform = (Form_pg_type) GETSTRUCT(tup);
	if (typform->typcollkind == TYPCOLL_NONE)
	{
		ReleaseSysCache(tup);
		return NULL;
	}

	tbl = palloc0_object(PLiSQL_tbl_type);
	tbl->row.dtype = PLISQL_DTYPE_ROW;
	tbl->row.dno = -1;			/* not a datum of any function */
	tbl->row.refname = pstrdup(NameStr(typform->typname));
	tbl->tbl_kind = (typform->typcollkind == TYPCOLL_VARRAY) ?
		PLISQL_TBL_VARRAY : PLISQL_TBL_NESTED_TABLE;
	tbl->varray_limit = typform->typcolllimit;
	tbl->arraytypoid = typform->typbasetype;
	tbl->arraytypmod = typform->typtypmod;
	tbl->elemtypoid = get_element_type(typform->typbasetype);
	tbl->elemtypmod = typform->typtypmod;
	tbl->elemcollation = typform->typcollation;
	tbl->schematypoid = typeoid;
	/* What the elements are like matters if they are collections or records */
	tbl->elemtype = plisql_build_datatype(tbl->elemtypoid, tbl->elemtypmod,
										  tbl->elemcollation, NULL);
	/* See plisql_check_type_constraints() */
	if (typform->typcollnotnull)
		tbl->elemtype->notnull = true;
	tbl->row.constrained = plisql_type_has_constraints(tbl->elemtype);
	ReleaseSysCache(tup);

	return tbl;
}

/*
 * Mark a function as pipelined, with this result type.  Returns the type of
 * the rows.
 */
Oid
plisql_make_pipelined(PLiSQL_function *function, PLiSQL_tbl_type *tbltype)
{
	if (tbltype == NULL || OidIsValid(tbltype->keytypoid))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
				 errmsg("pipelined functions must have a supported collection return type"),
				 errdetail("It has to be a nested table or a varray.")));
	if (tbltype->elemtypoid == PLISQL_COLLECTIONOID)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
				 errmsg("pipelined functions must have a supported collection return type"),
				 errdetail("Its elements are collections of a type that SQL does not know."),
				 errhint("Use a type made by CREATE TYPE for the elements.")));

	function->fn_pipelined = true;
	function->fn_retset = true;
	function->fn_rowcoll = tbltype;

	return tbltype->elemtypoid;
}

/*
 * Bridge from the compiler's collection declaration to the runtime's
 * metadata.  This lives here, on the compiler side of the boundary, because
 * the runtime deliberately knows nothing about PLiSQL_tbl_type -- see the
 * note at the top of pl_collection.h.
 */
void
plisql_coll_meta_from_tbltype(const PLiSQL_tbl_type *tbltype,
							  PLiSQL_coll_meta *meta)
{
	meta->elemtypoid = tbltype->elemtypoid;
	meta->elemtypmod = tbltype->elemtypmod;
	meta->elemcollation = tbltype->elemcollation;
	meta->tbl_kind = tbltype->tbl_kind;
	meta->varray_limit = (tbltype->tbl_kind == PLISQL_TBL_VARRAY) ?
		tbltype->varray_limit : -1;
	meta->arraytypoid = tbltype->arraytypoid;
	get_typlenbyvalalign(tbltype->elemtypoid, &meta->elmlen, &meta->elmbyval,
						 &meta->elmalign);
	meta->elemmeta = NULL;
	if (tbltype->elemtype != NULL && tbltype->elemtype->tbltype != NULL)
	{
		PLiSQL_tbl_type *elemtbl = tbltype->elemtype->tbltype;

		/* it is needed again and again, so it stays with the inner type */
		if (elemtbl->meta == NULL)
		{
			PLiSQL_coll_meta *elemmeta;

			elemmeta = MemoryContextAlloc(GetMemoryChunkContext(elemtbl),
										  sizeof(PLiSQL_coll_meta));
			plisql_coll_meta_from_tbltype(elemtbl, elemmeta);
			elemtbl->meta = elemmeta;
		}
		meta->elemmeta = elemtbl->meta;
	}
}

/*
 * The same for a collection type that was made by CREATE TYPE, or NULL if the
 * type isn't one.
 */
const PLiSQL_coll_meta *
plisql_collection_type_meta(Oid typeoid)
{
	PLiSQL_tbl_type *tbltype;
	PLiSQL_coll_meta *meta;

	if (typeoid == PLISQL_COLLECTIONOID)
		return NULL;
	tbltype = plisql_schema_collection_type(typeoid);
	if (tbltype == NULL)
		return NULL;
	meta = palloc_object(PLiSQL_coll_meta);
	plisql_coll_meta_from_tbltype(tbltype, meta);

	return meta;
}


/*
 * Turn a collection variable's value into an expanded collection owned by
 * mc, and hand back the R/W expanded Datum to store in the variable.
 *
 * This is what makes a declared collection variable hold sparse state
 * between statements, instead of the expanded *array* that plisql gives
 * ordinary array variables.  A NULL value stays NULL: an atomically NULL
 * collection is not the same as an initialized empty one, and inventing an
 * object here would erase that distinction at the first assignment.
 */
Datum
plisql_coll_expand_datum(Datum value, bool isnull,
						 const PLiSQL_tbl_type *tbltype,
						 MemoryContext mc, bool *resnull)
{
	PLiSQL_coll_meta meta;
	PLiSQL_expanded_collection *coll;

	if (isnull)
	{
		*resnull = true;
		return (Datum) 0;
	}

	plisql_coll_meta_from_tbltype(tbltype, &meta);
	coll = plisql_collection_from_datum(value, false, &meta, mc);

	return plisql_collection_get_expanded(coll, resnull);
}

/*
 * plisql_coll_construct
 *		Backs the "type_name(...)" collection constructor.  Postgres's own
 *		VARIADIC anyarray parameter-passing convention already packs the
 *		call's scalar arguments into an array of the matching element type
 *		before this function ever runs, so there is nothing left to do.
 */
PG_FUNCTION_INFO_V1(plisql_coll_construct);

Datum
plisql_coll_construct(PG_FUNCTION_ARGS)
{
	ArrayType  *arr;

	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();

	arr = PG_GETARG_ARRAYTYPE_P(0);
	plisql_collection_check_ndim(arr);		/* cannot fail via variadic
											 * packing, but this is also
											 * reachable by a direct SQL
											 * call */
	PG_RETURN_ARRAYTYPE_P(arr);
}

/*
 * plisql_coll_construct_empty
 *		Backs the zero-argument form of the constructor, e.g.
 *		"v tab_t := tab_t();".  Postgres cannot resolve a purely-variadic
 *		ANYELEMENT parameter (plisql_coll_construct above) from zero
 *		actual arguments -- there is nothing to infer the element type
 *		from -- so this takes a single, non-variadic ANYELEMENT argument
 *		used only to anchor the type (the caller passes a typed NULL built
 *		from the collection's compile-time-known element type; the actual
 *		argument value is ignored).
 */
PG_FUNCTION_INFO_V1(plisql_coll_construct_empty);

Datum
plisql_coll_construct_empty(PG_FUNCTION_ARGS)
{
	Oid			elemtype = get_fn_expr_argtype(fcinfo->flinfo, 0);

	if (!OidIsValid(elemtype))
		elog(ERROR, "could not determine collection element type");
	PG_RETURN_ARRAYTYPE_P(construct_empty_array(elemtype));
}


/*
 * I/O functions for the internal collection type (pg_type "plisql_collection").
 *
 * The type is an INTERNAL implementation type: no collection declaration
 * resolves to it as a SQL argument or return type, no public overload
 * resolution uses it, and no ordinary SQL expression can obtain one.  It
 * exists so that the in-memory sparse collection is not typed as an array --
 * see "THE IN-MEMORY COLLECTION IS NOT AN ARRAY TYPE" in pl_collection.h for
 * why that distinction is a safety property and not a stylistic one.
 */

/*
 * There is deliberately no textual input syntax.  The supported way in is
 * plisql_collection_from_datum(), which imports the SQL-visible elem[] form;
 * the internal encoding is produced only by this implementation.  Compare
 * pg_node_tree, which rejects input the same way and for the same reason.
 */
PG_FUNCTION_INFO_V1(plisql_collection_in);

Datum
plisql_collection_in(PG_FUNCTION_ARGS)
{
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("cannot accept a value of type plisql_collection"),
			 errdetail("plisql_collection is an internal type with no textual input syntax; collections enter from their elem[] form.")));

	PG_RETURN_VOID();			/* keep compiler quiet */
}

/*
 * Output is diagnostic, and deliberately not the densified elem[] rendering:
 * showing subscripts alongside values keeps the sparse shape visible and
 * prevents this from quietly becoming a second, lossy densification path.
 */
PG_FUNCTION_INFO_V1(plisql_collection_out);

Datum
plisql_collection_out(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll;
	Datum		array;
	bool		isnull;

	/* like a collection that is not within another one */
	coll = plisql_collection_ref(PG_GETARG_DATUM(0), CurrentMemoryContext);
	array = plisql_collection_flatten_sql(coll, &isnull);
	PG_RETURN_CSTRING(OidOutputFunctionCall(F_ARRAY_OUT, array));
}


/* -------------------------------------------------------------------------
 * Internal-type adapters  (MIGRATION SHIMS -- NOT PUBLIC API)
 *
 * These take the internal pg_catalog.plisql_collection type and dispatch
 * straight to the collection runtime.  They exist only because expression-
 * position collection syntax is evaluated as SQL, so something SQL-callable
 * has to stand between the expression and the runtime.
 *
 * They are NOT an API and must not be treated as one:
 *
 *	- every compiler-generated call is schema-qualified to pg_catalog, so
 *	  resolution never depends on search_path;
 *	- their argument type is plisql_collection, never anyarray, so an
 *	  ordinary SQL expression cannot produce a value to call them with --
 *	  there is no input function and no cast that yields one;
 *	- they are to be REMOVED once direct runtime nodes replace the
 *	  compiler-generated SQL expression path for collection operations.
 *
 * Only plisql_coll_get_internal needs a third argument: with the collection
 * typed plisql_collection there is no polymorphic source for the element
 * return type, so the compiler passes a typed NULL of the declared element
 * type purely to anchor it -- the same device plisql_coll_construct_empty
 * already uses, and for the same reason.
 * -------------------------------------------------------------------------
 */

/* The last flat collection that a function was called with */
typedef struct CollArgCache
{
	Datum		value;
	PLiSQL_expanded_collection *coll;
}			CollArgCache;

/*
 * Adopt the collection behind SQL argument argno of one of the internal-type
 * adapters below, or NULL for a SQL NULL (an atomically NULL collection; the
 * runtime operation itself defines the answer for that, per pl_collection.h).
 *
 * The keyed adapters (coll(i), EXISTS, NEXT, PRIOR) take the subscript as
 * argument 0 and the collection as argument 1.  Arguments are evaluated in
 * order, so the subscript expression -- which can call a routine that
 * reassigns the collection and frees the object -- has finished before the
 * collection is read, and the adapter uses the collection as it is after
 * that, as Oracle does.
 */
static PLiSQL_expanded_collection *
coll_arg(FunctionCallInfo fcinfo, int argno)
{
	Datum		value;
	CollArgCache *cache;

	if (PG_ARGISNULL(argno))
		return NULL;
	value = PG_GETARG_DATUM(argno);
	if (VARATT_IS_EXTERNAL_EXPANDED(DatumGetPointer(value)))
		return plisql_collection_ref(value, CurrentMemoryContext);

	/*
	 * The query of a cursor has a flat copy of the collection as a parameter,
	 * which stays the same.  Expand it only once.
	 */
	cache = (CollArgCache *) fcinfo->flinfo->fn_extra;
	if (cache == NULL)
	{
		cache = MemoryContextAllocZero(fcinfo->flinfo->fn_mcxt,
									   sizeof(CollArgCache));
		fcinfo->flinfo->fn_extra = cache;
	}
	if (cache->coll == NULL || cache->value != value)
	{
		plisql_collection_free(cache->coll);
		cache->coll = NULL;
		cache->coll = plisql_collection_ref(value, fcinfo->flinfo->fn_mcxt);
		cache->value = value;
	}
	return cache->coll;
}

/*
 * The same for functions that depend on the kind of the index: a string, or a
 * number.  PL/iSQL calls the right one, but others can call them as well.
 */
static PLiSQL_expanded_collection *
indexed_coll_arg(FunctionCallInfo fcinfo, int argno, bool by_string)
{
	PLiSQL_expanded_collection *coll = coll_arg(fcinfo, argno);

	if (coll != NULL && (coll->meta.tbl_kind == PLISQL_TBL_ASSOC_STRING) != by_string)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("collection has another type than expected")));
	return coll;
}

/*
 * coll(i)
 */
static Datum
coll_get(FunctionCallInfo fcinfo, const PLiSQL_coll_key *key)
{
	PLiSQL_expanded_collection *coll;
	Datum		result;
	bool		isnull;

	if (key == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("collection subscript must not be null")));

	coll = indexed_coll_arg(fcinfo, 1, key->string != NULL);

	result = plisql_collection_get_key(coll, key, &isnull);
	if (isnull)
		PG_RETURN_NULL();
	if (plisql_element_lobs != NULL)
		plisql_note_element_lobs(fcinfo->flinfo->fn_expr);

	/* can only happen for a field of a record that has no declared type */
	if (coll->meta.elemtypoid != get_fn_expr_rettype(fcinfo->flinfo))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("collection has another type than expected")));

	if (coll->meta.elemmeta != NULL)
		result = plisql_collection_entry_value(coll,
											   &(PLiSQL_collection_entry) {.value = result});

	/*
	 * Return a copy.  The rest of the expression can call a routine that
	 * overwrites or deletes this element, which frees the stored value while
	 * the expression still holds it.
	 */
	PG_RETURN_DATUM(datumCopy(result, coll->meta.elmbyval, coll->meta.elmlen));
}

PG_FUNCTION_INFO_V1(plisql_coll_get_internal);

Datum
plisql_coll_get_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_key key = {0};

	if (PG_ARGISNULL(0))
		return coll_get(fcinfo, NULL);
	key.index = PG_GETARG_INT32(0);
	return coll_get(fcinfo, &key);
}

PG_FUNCTION_INFO_V1(plisql_coll_get_string_internal);

Datum
plisql_coll_get_string_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_key key = {0};

	if (PG_ARGISNULL(0))
		return coll_get(fcinfo, NULL);
	key.string = PG_GETARG_TEXT_PP(0);
	return coll_get(fcinfo, &key);
}

/*
 * coll(i) whose value is a collection, for what follows it in an expression
 * like "coll(i)(j)" or "coll(i).COUNT".
 *
 * This is not a copy.  What uses the result is the next function of this file
 * around it, and that has evaluated its other argument before this one.
 */
static Datum
coll_get_coll(FunctionCallInfo fcinfo, const PLiSQL_coll_key *key)
{
	PLiSQL_expanded_collection *coll;
	Datum		result;
	bool		isnull;

	if (key == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("collection subscript must not be null")));

	coll = indexed_coll_arg(fcinfo, 1, key->string != NULL);
	plisql_collection_check_initialized(coll, "coll(i)");
	if (!PLISQL_COLL_IS_NESTED(&coll->meta))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("collection has another type than expected")));

	result = plisql_collection_get_expanded_ro(plisql_collection_get_child(coll, key),
											   &isnull);
	if (isnull)
		PG_RETURN_NULL();
	PG_RETURN_DATUM(result);
}

PG_FUNCTION_INFO_V1(plisql_coll_get_coll_internal);

Datum
plisql_coll_get_coll_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_key key = {0};

	if (PG_ARGISNULL(0))
		return coll_get_coll(fcinfo, NULL);
	key.index = PG_GETARG_INT32(0);
	return coll_get_coll(fcinfo, &key);
}

PG_FUNCTION_INFO_V1(plisql_coll_get_coll_string_internal);

Datum
plisql_coll_get_coll_string_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_key key = {0};

	if (PG_ARGISNULL(0))
		return coll_get_coll(fcinfo, NULL);
	key.string = PG_GETARG_TEXT_PP(0);
	return coll_get_coll(fcinfo, &key);
}

/*
 * The elem[] form of a collection, for an element of a type declared in
 * PL/iSQL that is used as an ordinary value.  The second argument is only
 * there for the result type.
 */
PG_FUNCTION_INFO_V1(plisql_coll_to_array_internal);

Datum
plisql_coll_to_array_internal(PG_FUNCTION_ARGS)
{
	Oid			arraytype = get_fn_expr_argtype(fcinfo->flinfo, 1);
	PLiSQL_expanded_collection *coll = coll_arg(fcinfo, 0);
	Datum		result;
	bool		isnull;

	result = plisql_collection_flatten_sql(coll, &isnull);
	if (isnull)
		PG_RETURN_NULL();
	if (coll->meta.elemtypoid != get_element_type(getBaseType(arraytype)))
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("collection has another type than expected")));
	PG_RETURN_DATUM(datumCopy(result, false, -1));
}

/*
 * The collection behind an elem[] value, such as a field of a record.
 *
 * The arguments are the array, and the kind, limit, and type modifier and
 * collation of the elements of the collection type.
 */
PG_FUNCTION_INFO_V1(plisql_coll_from_array_internal);

Datum
plisql_coll_from_array_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_meta meta;
	PLiSQL_expanded_collection *coll;

	for (int i = 1; i < 5; i++)
	{
		if (PG_ARGISNULL(i))
			elog(ERROR, "unexpected null argument");
	}

	meta.elemtypoid = get_element_type(getBaseType(get_fn_expr_argtype(fcinfo->flinfo, 0)));
	meta.tbl_kind = PG_GETARG_CHAR(1);
	meta.varray_limit = PG_GETARG_INT32(2);
	meta.elemtypmod = PG_GETARG_INT32(3);
	meta.elemcollation = PG_GETARG_OID(4);
	if (!OidIsValid(meta.elemtypoid))
		elog(ERROR, "could not determine collection element type");
	if (meta.tbl_kind != PLISQL_TBL_NESTED_TABLE &&
		meta.tbl_kind != PLISQL_TBL_VARRAY && !PLISQL_TBL_IS_ASSOC(meta.tbl_kind))
		elog(ERROR, "invalid kind of collection: %d", meta.tbl_kind);
	meta.arraytypoid = get_array_type(meta.elemtypoid);
	get_typlenbyvalalign(meta.elemtypoid, &meta.elmlen, &meta.elmbyval,
						 &meta.elmalign);
	meta.elemmeta = plisql_collection_type_meta(meta.elemtypoid);

	if (PG_ARGISNULL(0))
	{
		if (!PLISQL_TBL_IS_ASSOC(meta.tbl_kind))
			PG_RETURN_NULL();
		coll = plisql_collection_new(&meta, CurrentMemoryContext);
	}
	else
		coll = plisql_collection_from_datum(PG_GETARG_DATUM(0), false, &meta,
											CurrentMemoryContext);

	PG_RETURN_DATUM(EOHPGetRODatum(&coll->hdr));
}

/*
 * EXISTS(i).  No element has a null subscript.
 */
PG_FUNCTION_INFO_V1(plisql_coll_exists_internal);

Datum
plisql_coll_exists_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_key key = {0};

	if (PG_ARGISNULL(0))
		PG_RETURN_BOOL(false);
	key.index = PG_GETARG_INT32(0);
	PG_RETURN_BOOL(plisql_collection_exists_key(indexed_coll_arg(fcinfo, 1, false), &key));
}

PG_FUNCTION_INFO_V1(plisql_coll_exists_string_internal);

Datum
plisql_coll_exists_string_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_coll_key key = {0};

	if (PG_ARGISNULL(0))
		PG_RETURN_BOOL(false);
	key.string = PG_GETARG_TEXT_PP(0);
	PG_RETURN_BOOL(plisql_collection_exists_key(indexed_coll_arg(fcinfo, 1, true), &key));
}

/*
 * NEXT(i) / PRIOR(i): the nearest present subscript after / before i.
 *
 * Oracle returns NULL at the ends of the collection rather than raising.
 * Neither requires i itself to be present -- that is what makes them usable
 * to walk across holes left by DELETE(i).
 *
 * Uninitialized takes precedence over a null subscript, matching coll(i):
 * "t.NEXT(NULL)" on an uninitialized t must raise, not quietly answer NULL.
 */
#define COLL_RETURN_INDEX(entry) \
	do { \
		const PLiSQL_collection_entry *_entry = (entry); \
		if (_entry == NULL) \
			PG_RETURN_NULL(); \
		PG_RETURN_INT32(_entry->index); \
	} while (0)

/* a copy, for the same reason as in coll_get() */
#define COLL_RETURN_STRING(entry) \
	do { \
		const PLiSQL_collection_entry *_entry = (entry); \
		if (_entry == NULL) \
			PG_RETURN_NULL(); \
		PG_RETURN_DATUM(datumCopy(PointerGetDatum(_entry->string), false, -1)); \
	} while (0)

PG_FUNCTION_INFO_V1(plisql_coll_next_internal);

Datum
plisql_coll_next_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll = indexed_coll_arg(fcinfo, 1, false);
	PLiSQL_coll_key key = {0};

	plisql_collection_check_initialized(coll, "NEXT");
	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();
	key.index = PG_GETARG_INT32(0);
	COLL_RETURN_INDEX(plisql_collection_next_entry(coll, &key));
}

PG_FUNCTION_INFO_V1(plisql_coll_next_string_internal);

Datum
plisql_coll_next_string_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll = indexed_coll_arg(fcinfo, 1, true);
	PLiSQL_coll_key key = {0};

	plisql_collection_check_initialized(coll, "NEXT");
	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();
	key.string = PG_GETARG_TEXT_PP(0);
	COLL_RETURN_STRING(plisql_collection_next_entry(coll, &key));
}

PG_FUNCTION_INFO_V1(plisql_coll_prior_internal);

Datum
plisql_coll_prior_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll = indexed_coll_arg(fcinfo, 1, false);
	PLiSQL_coll_key key = {0};

	plisql_collection_check_initialized(coll, "PRIOR");
	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();
	key.index = PG_GETARG_INT32(0);
	COLL_RETURN_INDEX(plisql_collection_prior_entry(coll, &key));
}

PG_FUNCTION_INFO_V1(plisql_coll_prior_string_internal);

Datum
plisql_coll_prior_string_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll = indexed_coll_arg(fcinfo, 1, true);
	PLiSQL_coll_key key = {0};

	plisql_collection_check_initialized(coll, "PRIOR");
	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();
	key.string = PG_GETARG_TEXT_PP(0);
	COLL_RETURN_STRING(plisql_collection_prior_entry(coll, &key));
}

PG_FUNCTION_INFO_V1(plisql_coll_count_internal);

Datum
plisql_coll_count_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll;

	coll = coll_arg(fcinfo, 0);

	PG_RETURN_INT32(plisql_collection_count(coll));
}

/*
 * LIMIT: the declared size of a VARRAY, NULL for a nested table.
 */
PG_FUNCTION_INFO_V1(plisql_coll_limit_internal);

Datum
plisql_coll_limit_internal(PG_FUNCTION_ARGS)
{
	PLiSQL_expanded_collection *coll = coll_arg(fcinfo, 0);

	plisql_collection_check_initialized(coll, "LIMIT");

	if (coll->meta.tbl_kind != PLISQL_TBL_VARRAY)
		PG_RETURN_NULL();
	PG_RETURN_INT32(coll->meta.varray_limit);
}

/*
 * FIRST / LAST: NULL if the collection is empty.
 */
PG_FUNCTION_INFO_V1(plisql_coll_first_internal);

Datum
plisql_coll_first_internal(PG_FUNCTION_ARGS)
{
	COLL_RETURN_INDEX(plisql_collection_first_entry(indexed_coll_arg(fcinfo, 0, false)));
}

PG_FUNCTION_INFO_V1(plisql_coll_first_string_internal);

Datum
plisql_coll_first_string_internal(PG_FUNCTION_ARGS)
{
	COLL_RETURN_STRING(plisql_collection_first_entry(indexed_coll_arg(fcinfo, 0, true)));
}

PG_FUNCTION_INFO_V1(plisql_coll_last_internal);

Datum
plisql_coll_last_internal(PG_FUNCTION_ARGS)
{
	COLL_RETURN_INDEX(plisql_collection_last_entry(indexed_coll_arg(fcinfo, 0, false)));
}

PG_FUNCTION_INFO_V1(plisql_coll_last_string_internal);

Datum
plisql_coll_last_string_internal(PG_FUNCTION_ARGS)
{
	COLL_RETURN_STRING(plisql_collection_last_entry(indexed_coll_arg(fcinfo, 0, true)));
}
