/*-------------------------------------------------------------------------
 *
 * pl_lob.c
 *	  LOBs of tables in PL/iSQL values
 *
 * In Oracle a variable of type CLOB or BLOB has a locator.  If DBMS_LOB writes
 * to it, and the locator came from a query, then the LOB in the table changes.
 * Here the variable has the value.  A query gives us a reference to the LOB
 * along with it, see utils/adt/ora_lob.c, and we keep that next to the value:
 * with the variable, the record or the element of a collection.  This file has
 * the functions for that.  How references follow the values through
 * assignments and calls is in pl_exec.c, see "LOBs of a table" there.
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/pl/plisql/src/pl_lob.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_type.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "plisql.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

#define SizeOfLobs(n)	(offsetof(PLiSQL_lobs, refs) + (n) * sizeof(PLiSQL_lob_ref))

/* A value that has a LOB of a table, but we don't know where */
const PLiSQL_lobs *
plisql_unknown_lobs(void)
{
	static PLiSQL_lobs *unknown = NULL;

	if (unknown == NULL)
	{
		PLiSQL_lobs *lobs = MemoryContextAllocZero(TopMemoryContext, SizeOfLobs(1));

		lobs->nrefs = 1;
		lobs->refs[0].field = PLISQL_LOB_ANY_FIELD;
		unknown = lobs;
	}
	return unknown;
}

PLiSQL_lobs *
plisql_copy_lobs(MemoryContext cxt, const PLiSQL_lobs *lobs)
{
	PLiSQL_lobs *result;

	if (lobs == NULL)
		return NULL;
	result = MemoryContextAlloc(cxt, SizeOfLobs(lobs->nrefs));
	memcpy(result, lobs, SizeOfLobs(lobs->nrefs));
	return result;
}

/* Could a value of the type be a LOB or have one? */
bool
plisql_can_have_lob(Oid typid)
{
	return OraTypeIsLob(typid, NULL) || type_is_rowtype(typid) ||
		OidIsValid(get_base_element_type(typid)) || typid == PLISQL_COLLECTIONOID;
}

/* The position of a column among those that are not dropped, from 1 */
int
plisql_field_position(TupleDesc tupdesc, int attnum)
{
	int			result = 0;

	for (int i = 0; i < attnum && i < tupdesc->natts; i++)
		result += !TupleDescAttr(tupdesc, i)->attisdropped;
	return result;
}

/* What does a field of a record have, if the record has this? */
PLiSQL_lobs *
plisql_lobs_of_field(const PLiSQL_lobs *lobs, int field, Oid typid)
{
	if (lobs == NULL || !plisql_can_have_lob(typid))
		return NULL;

	for (int i = 0; i < lobs->nrefs; i++)
	{
		const PLiSQL_lob_ref *ref = &lobs->refs[i];

		if (ref->field == PLISQL_LOB_ANY_FIELD)
			return plisql_copy_lobs(CurrentMemoryContext, lobs);
		if (ref->field == field)
		{
			PLiSQL_lobs *result;

			if (!OraTypeIsLob(typid, NULL))
				return plisql_copy_lobs(CurrentMemoryContext, plisql_unknown_lobs());
			result = palloc(SizeOfLobs(1));
			result->nrefs = 1;
			result->refs[0] = *ref;
			result->refs[0].field = 0;
			return result;
		}
	}
	return NULL;
}

/*
 * Get what a value of a LOB type or of a row type (then with its descriptor)
 * has after something with "lobs" was assigned to it.  This is where
 * PLISQL_LOB_ANY_FIELD gets replaced, as a later change of one field must not
 * change what we know about the others.
 */
PLiSQL_lobs *
plisql_lobs_for_type(MemoryContext cxt, Oid typid, TupleDesc tupdesc, const PLiSQL_lobs *lobs)
{
	PLiSQL_lobs *result;
	int			field = 0;
	bool		is_clob;

	if (lobs == NULL)
		return NULL;

	if (tupdesc == NULL)
	{
		if (!OraTypeIsLob(typid, &is_clob))
			return NULL;
		result = MemoryContextAllocZero(cxt, SizeOfLobs(1));
		result->nrefs = 1;
		if (lobs->refs[0].field == 0 && (bool) lobs->refs[0].lob.ref.is_clob == is_clob)
			result->refs[0] = lobs->refs[0];
		return result;
	}

	result = MemoryContextAllocZero(cxt, SizeOfLobs(tupdesc->natts));
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);

		if (att->attisdropped)
			continue;
		field++;
		if (!plisql_can_have_lob(att->atttypid))
			continue;
		for (int j = 0; j < lobs->nrefs; j++)
		{
			const PLiSQL_lob_ref *ref = &lobs->refs[j];
			PLiSQL_lob_ref *new = &result->refs[result->nrefs];

			if (ref->field != field && ref->field != PLISQL_LOB_ANY_FIELD)
				continue;
			if (ref->field == field && OraTypeIsLob(att->atttypid, &is_clob) &&
				(bool) ref->lob.ref.is_clob == is_clob)
				new->lob = ref->lob;
			new->field = field;
			result->nrefs++;
			break;
		}
	}
	if (result->nrefs == 0)
	{
		pfree(result);
		return NULL;
	}
	return result;
}

/* A field of a record gets a new value, which has "new" */
PLiSQL_lobs *
plisql_replace_lobs_of_field(MemoryContext cxt, const PLiSQL_lobs *lobs, int field,
							 const PLiSQL_lobs *new)
{
	int			nrefs = lobs ? lobs->nrefs : 0;
	PLiSQL_lobs *result = MemoryContextAllocZero(cxt, SizeOfLobs(nrefs + 1));

	for (int i = 0; i < nrefs; i++)
	{
		if (lobs->refs[i].field != field)
			result->refs[result->nrefs++] = lobs->refs[i];
	}
	if (new != NULL)
	{
		if (new->refs[0].field == 0)
			result->refs[result->nrefs] = new->refs[0];
		result->refs[result->nrefs++].field = field;
	}
	if (result->nrefs == 0)
	{
		pfree(result);
		return NULL;
	}
	return result;
}

/*
 * Take the columns with references from the result of a query.  Returns what
 * each row has, or NULL if there are no such columns.
 */
PLiSQL_lobs **
plisql_take_lob_columns(SPITupleTable *tuptab)
{
	PLiSQL_lobs **result;
	int			nlobs = tuptab ? OraLobCountReferences(tuptab->tupdesc) : 0;
	int			natts;
	TupleDesc	tupdesc;
	Datum	   *values;
	bool	   *nulls;
	MemoryContext oldcontext;

	if (nlobs == 0)
		return NULL;

	oldcontext = MemoryContextSwitchTo(tuptab->tuptabcxt);
	natts = tuptab->tupdesc->natts - nlobs;
	tupdesc = CreateTupleDescTruncatedCopy(tuptab->tupdesc, natts);
	result = palloc0_array(PLiSQL_lobs *, tuptab->numvals + 1);
	values = palloc_array(Datum, natts + nlobs);
	nulls = palloc_array(bool, natts + nlobs);

	for (uint64 row = 0; row < tuptab->numvals; row++)
	{
		HeapTuple	tuple = tuptab->vals[row];
		PLiSQL_lobs *lobs = NULL;

		if (row % 1024 == 0)
			CHECK_FOR_INTERRUPTS();

		heap_deform_tuple(tuple, tuptab->tupdesc, values, nulls);
		for (int pos = natts; pos < natts + nlobs; pos++)
		{
			int			i = OraLobReferencedColumn(tuptab->tupdesc, pos) - 1;

			if (!nulls[i] && !nulls[pos])
			{
				if (lobs == NULL)
					lobs = palloc0(SizeOfLobs(nlobs));
				lobs->refs[lobs->nrefs].field = i + 1;
				OraLobInitVar(&lobs->refs[lobs->nrefs++].lob,
							  (OraLobRef *) DatumGetPointer(values[pos]),
							  values[i]);
			}
		}
		result[row] = lobs;
		tuptab->vals[row] = heap_form_tuple(tupdesc, values, nulls);
		tuptab->vals[row]->t_self = tuple->t_self;
		tuptab->vals[row]->t_tableOid = tuple->t_tableOid;
		heap_freetuple(tuple);
	}
	tuptab->tupdesc = tupdesc;
	MemoryContextSwitchTo(oldcontext);
	return result;
}

/*
 * The same for the rows of a cursor that was opened without references, for
 * example with DECLARE CURSOR: a LOB could be one of a table.
 */
PLiSQL_lobs **
plisql_unknown_lob_columns(SPITupleTable *tuptab, List *targetlist)
{
	PLiSQL_lobs *lobs = NULL;
	PLiSQL_lobs **result;
	MemoryContext oldcontext = MemoryContextSwitchTo(tuptab->tuptabcxt);

	foreach_node(TargetEntry, tle, targetlist)
	{
		if (tle->resjunk || !OidIsValid(tle->resorigtbl) ||
			!OraTypeHasLob(exprType((Node *) tle->expr)))
			continue;
		if (lobs == NULL)
			lobs = palloc0(SizeOfLobs(list_length(targetlist)));
		lobs->refs[lobs->nrefs++].field = tle->resno;
	}
	if (lobs == NULL)
	{
		MemoryContextSwitchTo(oldcontext);
		return NULL;
	}
	result = palloc_array(PLiSQL_lobs *, tuptab->numvals + 1);
	for (uint64 row = 0; row < tuptab->numvals; row++)
		result[row] = lobs;
	MemoryContextSwitchTo(oldcontext);
	return result;
}
