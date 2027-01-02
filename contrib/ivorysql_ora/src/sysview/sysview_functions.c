/*------------------------------------------------------------------
 * Copyright 2025 IvorySQL Global Development Team
 * 
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 * 
 *     http://www.apache.org/licenses/LICENSE-2.0
 * 
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 * 
 * File: sysview_functions.c
 *
 * Abstract: 
 * 		Function which converts all-uppercase text to all-lowercase text 
 * 		and vice versa, and helpers of the dictionary views.
 *
 * Copyright (c) 2023-2026, IvorySQL Global Development Team
 *
 * Identification:
 *		contrib/ivorysql_ora/src/sysview/sysview_functions.c
 *
 *------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "access/relation.h"
#include "access/transam.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/proclang.h"
#include "fmgr.h"
#include "funcapi.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "nodes/parsenodes.h"
#include "parser/scansup.h"
#include "parser/parsetree.h"
#include "partitioning/partdesc.h"
#include "rewrite/rewriteHandler.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/formatting.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/numeric.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"

#include "../include/common_datatypes.h"

PG_FUNCTION_INFO_V1(ora_case_trans);
Datum
ora_case_trans(PG_FUNCTION_ARGS)
{
	char	*string;
	char	*retval;

	if (PG_ARGISNULL(0))
		PG_RETURN_NULL();

	string = (char *) TextDatumGetCString(PG_GETARG_DATUM(0));

	retval = identifier_case_transform(string, strlen(string));

	PG_RETURN_TEXT_P(cstring_to_text(retval));
}

/*
 * Helpers of the dictionary views.
 *
 * Unquoted identifiers are stored in lower case but Oracle shows them in upper
 * case, so the views show names with the case swapped, unless a name has both
 * upper and lower case letters.  That doesn't depend on the setting of
 * ivorysql.identifier_case_switch, as the name is stored already, and it keeps
 * different names different.
 */
PG_FUNCTION_INFO_V1(ora_dict_name);
Datum
ora_dict_name(PG_FUNCTION_ARGS)
{
	Name		name = PG_GETARG_NAME(0);

	PG_RETURN_TEXT_P(cstring_to_text(identifier_case_transform(NameStr(*name),
															   strlen(NameStr(*name)))));
}

/*
 * The owner of an object, given the OIDs of its owner and of its schema.  In
 * Oracle the objects in the schema SYS belong to the user SYS.
 */
PG_FUNCTION_INFO_V1(ora_dict_owner);
Datum
ora_dict_owner(PG_FUNCTION_ARGS)
{
	Oid			roleid = PG_GETARG_OID(0);
	Oid			nspid = PG_GETARG_OID(1);
	char	   *rolename;

	if (nspid == PG_SYS_NAMESPACE)
		PG_RETURN_TEXT_P(cstring_to_text("SYS"));

	rolename = GetUserNameFromId(roleid, true);
	if (rolename == NULL)
		PG_RETURN_NULL();

	PG_RETURN_TEXT_P(cstring_to_text(identifier_case_transform(rolename,
															   strlen(rolename))));
}

/*
 * Replace a domain by the type it is based on.  Some of Oracle's types, such
 * as RAW and CLOB, are domains in the schema sys; these are kept, and so are
 * collection types.
 */
static Oid
dict_base_type(Oid typid, int32 *typmod)
{
	for (;;)
	{
		HeapTuple	tup;
		Form_pg_type typ;

		if (typid < FirstGenbkiObjectId)
			return typid;

		tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));
		if (!HeapTupleIsValid(tup))
			return InvalidOid;
		typ = (Form_pg_type) GETSTRUCT(tup);
		if (typ->typtype != TYPTYPE_DOMAIN ||
			typ->typcollkind != TYPCOLL_NONE ||
			typ->typnamespace == PG_SYS_NAMESPACE)
		{
			ReleaseSysCache(tup);
			return typid;
		}
		typid = typ->typbasetype;
		*typmod = typ->typtypmod;
		ReleaseSysCache(tup);
	}
}

static bool
dict_is_xmltype(Oid typid)
{
	HeapTuple	tup;
	Form_pg_type typ;
	bool		result;

	if (typid == XMLOID)
		return true;
	tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));
	if (!HeapTupleIsValid(tup))
		return false;
	typ = (Form_pg_type) GETSTRUCT(tup);
	result = (typ->typnamespace == PG_SYS_NAMESPACE &&
			  strcmp(NameStr(typ->typname), "xmltype") == 0);
	ReleaseSysCache(tup);
	return result;
}

/* Precision of the fraction of a second */
static int
dict_time_precision(int32 typmod)
{
	return typmod < 0 ? 6 : typmod;
}

/*
 * The name that DATA_TYPE shows for a type and its modifier, for example
 * VARCHAR2 or TIMESTAMP(6).
 */
PG_FUNCTION_INFO_V1(ora_dict_data_type);
Datum
ora_dict_data_type(PG_FUNCTION_ARGS)
{
	int32		typmod = PG_GETARG_INT32(1);
	Oid			typid = dict_base_type(PG_GETARG_OID(0), &typmod);
	const char *result;

	switch (typid)
	{
		case InvalidOid:
			PG_RETURN_NULL();
		case ORAVARCHARCHAROID:
		case ORAVARCHARBYTEOID:
		case VARCHAROID:
		case NAMEOID:
			result = "VARCHAR2";
			break;
		case ORACHARCHAROID:
		case ORACHARBYTEOID:
		case BPCHAROID:
		case CHAROID:
			result = "CHAR";
			break;
		case NUMBEROID:
			result = is_number_float_typmod(typmod) ? "FLOAT" : "NUMBER";
			break;
		case NUMERICOID:
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case OIDOID:
			result = "NUMBER";
			break;
		case FLOAT4OID:
		case FLOAT8OID:
			result = "FLOAT";
			break;
		case BINARY_FLOATOID:
			result = "BINARY_FLOAT";
			break;
		case BINARY_DOUBLEOID:
			result = "BINARY_DOUBLE";
			break;
		case ORADATEOID:
		case DATEOID:
			result = "DATE";
			break;
		case ORATIMESTAMPOID:
		case TIMESTAMPOID:
			result = psprintf("TIMESTAMP(%d)", dict_time_precision(typmod));
			break;
		case ORATIMESTAMPTZOID:
		case TIMESTAMPTZOID:
			result = psprintf("TIMESTAMP(%d) WITH TIME ZONE",
							  dict_time_precision(typmod));
			break;
		case ORATIMESTAMPLTZOID:
			result = psprintf("TIMESTAMP(%d) WITH LOCAL TIME ZONE",
							  dict_time_precision(typmod));
			break;
		case YMINTERVALOID:
			result = psprintf("INTERVAL YEAR(%d) TO MONTH",
							  typmod < 0 ? 2 : INTERVAL_PRECISION(typmod));
			break;
		case DSINTERVALOID:
			result = psprintf("INTERVAL DAY(%d) TO SECOND(%d)",
							  typmod < 0 ? 2 : INTERVAL_DAY_PRECISION(typmod),
							  typmod < 0 ? 6 : INTERVAL_SECOND_PRECISION(typmod));
			break;
		case CLOBOID:
		case TEXTOID:
			result = "CLOB";
			break;
		case NCLOBOID:
			result = "NCLOB";
			break;
		case BLOBOID:
		case BYTEAOID:
			result = "BLOB";
			break;
		case RAWOID:
			result = "RAW";
			break;
		case LONGOID:
			result = "LONG";
			break;
		case LONG_RAWOID:
			result = "LONG RAW";
			break;
		case BOOLOID:
			result = "BOOLEAN";
			break;
		case JSONOID:
		case JSONBOID:
			result = "JSON";
			break;
		default:
			{
				HeapTuple	tup;
				Form_pg_type typ;
				NameData	typname;
				bool		is_array;

				if (dict_is_xmltype(typid))
				{
					result = "XMLTYPE";
					break;
				}

				tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));
				if (!HeapTupleIsValid(tup))
					PG_RETURN_NULL();
				typ = (Form_pg_type) GETSTRUCT(tup);
				typname = typ->typname;
				is_array = IsTrueArrayType(typ);
				ReleaseSysCache(tup);

				/* Arrays have no equivalent, so show them as PostgreSQL does */
				if (is_array)
					result = asc_toupper(format_type_be(typid),
										 strlen(format_type_be(typid)));
				else
					result = identifier_case_transform(NameStr(typname),
													   strlen(NameStr(typname)));
				break;
			}
	}

	PG_RETURN_TEXT_P(cstring_to_text(result));
}

/* The owner of a user-defined type, or NULL for a built-in one */
PG_FUNCTION_INFO_V1(ora_dict_data_type_owner);
Datum
ora_dict_data_type_owner(PG_FUNCTION_ARGS)
{
	int32		typmod = -1;
	Oid			typid = dict_base_type(PG_GETARG_OID(0), &typmod);
	HeapTuple	tup;
	Form_pg_type typ;
	Oid			owner;
	bool		builtin;

	if (!OidIsValid(typid))
		PG_RETURN_NULL();
	if (dict_is_xmltype(typid))
		PG_RETURN_TEXT_P(cstring_to_text("SYS"));

	tup = SearchSysCache1(TYPEOID, ObjectIdGetDatum(typid));
	if (!HeapTupleIsValid(tup))
		PG_RETURN_NULL();
	typ = (Form_pg_type) GETSTRUCT(tup);
	owner = typ->typowner;
	builtin = (typ->typnamespace == PG_CATALOG_NAMESPACE ||
			   typ->typnamespace == PG_SYS_NAMESPACE ||
			   IsTrueArrayType(typ));
	ReleaseSysCache(tup);

	if (builtin)
		PG_RETURN_NULL();

	return DirectFunctionCall2(ora_dict_owner, ObjectIdGetDatum(owner),
							   ObjectIdGetDatum(InvalidOid));
}

/*
 * DATA_LENGTH, DATA_PRECISION, DATA_SCALE and CHAR_LENGTH of a type and its
 * modifier; the third argument tells which one.
 */
PG_FUNCTION_INFO_V1(ora_dict_type_size);
Datum
ora_dict_type_size(PG_FUNCTION_ARGS)
{
	int32		typmod = PG_GETARG_INT32(1);
	Oid			typid = dict_base_type(PG_GETARG_OID(0), &typmod);
	char	   *which = text_to_cstring(PG_GETARG_TEXT_PP(2));
	int			length = 0;
	int			precision = -1;
	int			char_length = 0;
	int			scale = 0;
	bool		has_scale = false;

	switch (typid)
	{
		case InvalidOid:
			PG_RETURN_NULL();
		case ORAVARCHARBYTEOID:
		case ORACHARBYTEOID:
			/* without a length, 4000 is what Oracle allows at most */
			length = typmod > VARHDRSZ ? typmod - VARHDRSZ : 4000;
			char_length = length;
			break;
		case ORAVARCHARCHAROID:
		case ORACHARCHAROID:
		case VARCHAROID:
		case BPCHAROID:
			char_length = typmod > VARHDRSZ ? typmod - VARHDRSZ : 4000;
			/* a VARCHAR2 column of Oracle has at most 4000 bytes */
			length = Max(char_length,
						 Min((int64) char_length * pg_database_encoding_max_length(), 4000));
			break;
		case NAMEOID:
			length = char_length = NAMEDATALEN - 1;
			break;
		case CHAROID:
			length = char_length = 1;
			break;
		case NUMBEROID:
		case NUMERICOID:
			length = 22;
			if (typmod >= VARHDRSZ)
			{
				precision = ((typmod - VARHDRSZ) >> 16) & 0xffff;
				if (is_number_float_typmod(typmod))
					break;
				/* the scale is a signed number of 11 bits */
				scale = (((typmod - VARHDRSZ) & 0x7ff) ^ 1024) - 1024;
				has_scale = true;

				/*
				 * This is most likely INTEGER or another name of NUMBER(*,0),
				 * where Oracle doesn't show a precision.
				 */
				if (precision == 38 && scale == 0)
					precision = -1;
			}
			break;
		case INT2OID:
		case INT4OID:
			/* SMALLINT and INTEGER are NUMBER(*,0), without a precision */
			length = 22;
			has_scale = true;
			break;
		case OIDOID:
			length = 22;
			precision = 10;
			has_scale = true;
			break;
		case INT8OID:
			length = 22;
			precision = 19;
			has_scale = true;
			break;
		case FLOAT4OID:
			length = 22;
			precision = 63;
			break;
		case FLOAT8OID:
			length = 22;
			precision = 126;
			break;
		case BINARY_FLOATOID:
			length = 4;
			break;
		case BINARY_DOUBLEOID:
			length = 8;
			break;
		case ORADATEOID:
		case DATEOID:
			length = 7;
			break;
		case ORATIMESTAMPOID:
		case TIMESTAMPOID:
		case ORATIMESTAMPLTZOID:
			scale = dict_time_precision(typmod);
			has_scale = true;
			length = scale == 0 ? 7 : 11;
			break;
		case ORATIMESTAMPTZOID:
		case TIMESTAMPTZOID:
			scale = dict_time_precision(typmod);
			has_scale = true;
			length = 13;
			break;
		case YMINTERVALOID:
			precision = typmod < 0 ? 2 : INTERVAL_PRECISION(typmod);
			has_scale = true;
			length = 5;
			break;
		case DSINTERVALOID:
			precision = typmod < 0 ? 2 : INTERVAL_DAY_PRECISION(typmod);
			scale = typmod < 0 ? 6 : INTERVAL_SECOND_PRECISION(typmod);
			has_scale = true;
			length = 11;
			break;
		case RAWOID:
			length = typmod > VARHDRSZ ? typmod - VARHDRSZ : 2000;
			break;
		case CLOBOID:
		case NCLOBOID:
		case TEXTOID:
		case BLOBOID:
		case BYTEAOID:
			length = 4000;
			break;
		case LONGOID:
		case LONG_RAWOID:
			break;
		case BOOLOID:
			length = 1;
			break;
		case ROWIDOID:
			length = 10;
			break;
		case UROWIDOID:
			length = 4000;
			break;
		case JSONOID:
		case JSONBOID:
			length = 8200;
			break;
		default:
			length = dict_is_xmltype(typid) ? 2000 : Max(get_typlen(typid), 1);
			break;
	}

	switch (which[0])
	{
		case 'l':
			PG_RETURN_INT32(length);
		case 'p':
			if (precision < 0)
				PG_RETURN_NULL();
			PG_RETURN_INT32(precision);
		case 's':
			if (!has_scale)
				PG_RETURN_NULL();
			PG_RETURN_INT32(scale);
		case 'c':
			PG_RETURN_INT32(char_length);
		default:
			elog(ERROR, "unrecognized size: %s", which);
			PG_RETURN_NULL();	/* keep compiler quiet */
	}
}

/* CHAR_USED: whether the length of a string type counts bytes or characters */
PG_FUNCTION_INFO_V1(ora_dict_char_used);
Datum
ora_dict_char_used(PG_FUNCTION_ARGS)
{
	int32		typmod = -1;

	switch (dict_base_type(PG_GETARG_OID(0), &typmod))
	{
		case ORAVARCHARBYTEOID:
		case ORACHARBYTEOID:
		case CHAROID:
		case NAMEOID:
			PG_RETURN_TEXT_P(cstring_to_text("B"));
		case ORAVARCHARCHAROID:
		case ORACHARCHAROID:
		case VARCHAROID:
		case BPCHAROID:
			PG_RETURN_TEXT_P(cstring_to_text("C"));
		default:
			PG_RETURN_NULL();
	}
}

/*
 * PIPELINED: is it a pipelined function?  The same rule as in
 * get_func_pipelined_rowtype(), but this doesn't look up the type, because the
 * package with the type can be gone or not accessible for the user.
 */
PG_FUNCTION_INFO_V1(ora_dict_is_pipelined);
Datum
ora_dict_is_pipelined(PG_FUNCTION_ARGS)
{
	HeapTuple	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(PG_GETARG_OID(0)));
	Form_pg_proc proc;
	char	   *rettypename = NULL;
	bool		result = false;

	if (!HeapTupleIsValid(tup))
		PG_RETURN_NULL();
	proc = (Form_pg_proc) GETSTRUCT(tup);
	if (proc->proretset && proc->prolang == LANG_PLISQL_OID)
	{
		if (get_typcollkind(proc->prorettype) != TYPCOLL_NONE)
			result = true;
		else if (OidIsValid(get_element_type(proc->prorettype)))
		{
			get_func_typename_info(tup, NULL, &rettypename);
			if (rettypename != NULL)
			{
				TypeName   *name = (TypeName *) stringToNode(rettypename);

				result = !name->pct_type && !name->row_type;
			}
		}
	}
	ReleaseSysCache(tup);
	PG_RETURN_BOOL(result);
}

/* DATE, in the time zone of the session, of a point in time */
PG_FUNCTION_INFO_V1(ora_dict_date);
Datum
ora_dict_date(PG_FUNCTION_ARGS)
{
	Timestamp	result;

	result = DatumGetTimestamp(DirectFunctionCall1(timestamptz_timestamp,
												   PG_GETARG_DATUM(0)));
	if (!TIMESTAMP_NOT_FINITE(result))
	{
		Timestamp	fraction = result % USECS_PER_SEC;

		if (fraction < 0)
			fraction += USECS_PER_SEC;
		result -= fraction;
	}

	PG_RETURN_TIMESTAMP(result);
}

/*
 * Whether the views show objects of this schema at all.  The system catalogs
 * of PostgreSQL mean nothing to a program that was written for Oracle, and the
 * temporary objects of other sessions can't be used.
 */
PG_FUNCTION_INFO_V1(ora_dict_shows_schema);
Datum
ora_dict_shows_schema(PG_FUNCTION_ARGS)
{
	Oid			nspid = PG_GETARG_OID(0);
	char	   *nspname;
	bool		result;

	if (nspid == PG_SYS_NAMESPACE || nspid == PG_PUBLIC_NAMESPACE)
		PG_RETURN_BOOL(true);
	if (IsCatalogNamespace(nspid) || IsToastNamespace(nspid) ||
		isOtherTempNamespace(nspid))
		PG_RETURN_BOOL(false);

	nspname = get_namespace_name(nspid);
	if (nspname == NULL)
		PG_RETURN_BOOL(false);
	result = strcmp(nspname, "information_schema") != 0;
	pfree(nspname);

	PG_RETURN_BOOL(result);
}

/*
 * Whether the current user may use a table or view in any way, or owns it.
 * This decides what the ALL_ views show.
 */
PG_FUNCTION_INFO_V1(ora_dict_rel_visible);
Datum
ora_dict_rel_visible(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	Oid			nspid = PG_GETARG_OID(1);
	Oid			ownerid = PG_GETARG_OID(2);
	Oid			userid = GetUserId();
	bool		is_missing = false;

	if (has_privs_of_role(userid, ownerid))
		PG_RETURN_BOOL(true);

	if (object_aclcheck_ext(NamespaceRelationId, nspid, userid, ACL_USAGE,
							&is_missing) != ACLCHECK_OK || is_missing)
		PG_RETURN_BOOL(false);

	/* Any privilege on the relation or on one of its columns will do */
	if (pg_class_aclcheck_ext(relid, userid, ACL_ALL_RIGHTS_RELATION,
							  &is_missing) == ACLCHECK_OK && !is_missing)
		PG_RETURN_BOOL(true);

	PG_RETURN_BOOL(pg_attribute_aclcheck_all_ext(relid, userid,
												 ACL_ALL_RIGHTS_COLUMN, ACLMASK_ANY,
												 &is_missing) == ACLCHECK_OK && !is_missing);
}

/* The position of a partition in its table, in the order of the bounds */
PG_FUNCTION_INFO_V1(ora_dict_partition_position);
Datum
ora_dict_partition_position(PG_FUNCTION_ARGS)
{
	Oid			parentid = PG_GETARG_OID(0);
	Oid			partid = PG_GETARG_OID(1);
	Relation	rel;
	int			result = 0;

	rel = try_relation_open(parentid, AccessShareLock);
	if (rel == NULL)
		PG_RETURN_NULL();

	if (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE)
	{
		PartitionDesc partdesc = RelationGetPartitionDesc(rel, true);

		for (int i = 0; i < partdesc->nparts; i++)
		{
			if (partdesc->oids[i] == partid)
			{
				result = i + 1;
				break;
			}
		}
	}

	relation_close(rel, AccessShareLock);

	if (result == 0)
		PG_RETURN_NULL();
	PG_RETURN_INT32(result);
}

/*
 * Do all types in the signature of a routine exist?
 */
PG_FUNCTION_INFO_V1(ora_dict_routine_is_valid);
Datum
ora_dict_routine_is_valid(PG_FUNCTION_ARGS)
{
	HeapTuple	tuple;
	Form_pg_proc proc;
	Datum		datum;
	bool		isnull;
	Oid		   *types;
	int			ntypes;
	bool		result;

	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(PG_GETARG_OID(0)));
	if (!HeapTupleIsValid(tuple))
		PG_RETURN_NULL();
	proc = (Form_pg_proc) GETSTRUCT(tuple);

	/* proallargtypes is only set if there are OUT arguments */
	datum = SysCacheGetAttr(PROCOID, tuple, Anum_pg_proc_proallargtypes, &isnull);
	if (isnull)
	{
		types = proc->proargtypes.values;
		ntypes = proc->pronargs;
	}
	else
	{
		ArrayType  *array = DatumGetArrayTypeP(datum);

		types = (Oid *) ARR_DATA_PTR(array);
		ntypes = ArrayGetNItems(ARR_NDIM(array), ARR_DIMS(array));
	}

	result = SearchSysCacheExists1(TYPEOID, ObjectIdGetDatum(proc->prorettype));
	for (int i = 0; result && i < ntypes; i++)
		result = SearchSysCacheExists1(TYPEOID, ObjectIdGetDatum(types[i]));

	ReleaseSysCache(tuple);
	PG_RETURN_BOOL(result);
}

/*
 * Does a column of a table or view never have a null?  A column of a view
 * doesn't if it is such a column of another relation, and no outer join or
 * grouping set can make it null.  For anything else, the answer is false.
 */
static bool
relation_column_not_null(Oid relid, AttrNumber attnum)
{
	Relation	rel;
	bool		result = false;

	check_stack_depth();

	rel = try_relation_open(relid, AccessShareLock);
	if (rel == NULL)
		return false;

	if (attnum < 1 || attnum > RelationGetNumberOfAttributes(rel))
		 /* a system column */ ;
	else if (rel->rd_rel->relkind != RELKIND_VIEW)
		result = TupleDescAttr(RelationGetDescr(rel), attnum - 1)->attnotnull;
	else if (rel->rd_rules != NULL) /* an invalid view can have none */
	{
		Query	   *query = get_view_query(rel);

		/* go through subqueries in FROM */
		while (query != NULL && query->setOperations == NULL &&
			   query->groupingSets == NIL && attnum >= 1 &&
			   attnum <= list_length(query->targetList))
		{
			TargetEntry *tle = list_nth_node(TargetEntry, query->targetList, attnum - 1);
			Node	   *expr = (Node *) tle->expr;
			Query	   *subquery = NULL;

			for (;;)
			{
				Var		   *var;
				RangeTblEntry *rte;

				if (expr == NULL || !IsA(expr, Var))
					break;
				var = (Var *) expr;
				if (var->varlevelsup != 0 || var->varattno < 1 ||
					!bms_is_empty(var->varnullingrels))
					break;
				rte = rt_fetch(var->varno, query->rtable);
				if (rte->rtekind == RTE_RELATION)
				{
					result = relation_column_not_null(rte->relid, var->varattno);
					break;
				}
				if (rte->rtekind == RTE_SUBQUERY)
				{
					subquery = rte->subquery;
					attnum = var->varattno;
					break;
				}
				if (rte->rtekind == RTE_JOIN &&
					var->varattno <= list_length(rte->joinaliasvars))
					expr = list_nth(rte->joinaliasvars, var->varattno - 1);
				else if (rte->rtekind == RTE_GROUP &&
						 var->varattno <= list_length(rte->groupexprs))
					expr = list_nth(rte->groupexprs, var->varattno - 1);
				else
					break;
			}
			query = subquery;
		}
	}
	relation_close(rel, AccessShareLock);

	return result;
}

PG_FUNCTION_INFO_V1(ora_dict_view_column_not_null);

/* For NULLABLE in the views of columns */
Datum
ora_dict_view_column_not_null(PG_FUNCTION_ARGS)
{
	PG_RETURN_BOOL(relation_column_not_null(PG_GETARG_OID(0), PG_GETARG_INT16(1)));
}
