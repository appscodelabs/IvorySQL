/*-------------------------------------------------------------------------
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
 * File:packagecache.c
 *
 * Abstract:
 *		Definitions for the PLISQL Package cache
 *
 *
 * Authored by dwdai@highgo.com,20220929.
 *
 * Copyright (c) 2022-2026, IvorySQL Global Development Team
 *
 * IDENTIFICATION
 *	  src/backend/utils/cache/packagecache.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "c.h"
#include "utils/memutils.h"
#include "utils/catcache.h"
#include "utils/ora_compatible.h"
#include "utils/packagecache.h"
#include "utils/hsearch.h"
#include "utils/syscache.h"
#include "utils/lsyscache.h"
#include "utils/inval.h"
#include "utils/guc.h"
#include "utils/plancache.h"
#include "utils/builtins.h"
#include "utils/tuplestore.h"
#include "catalog/pg_package.h"
#include "catalog/pg_package_body.h"
#include "catalog/pg_language.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_synonym.h"
#include "access/htup_details.h"
#include "access/genam.h"
#include "access/table.h"
#include "catalog/indexing.h"
#include "commands/packagecmds.h"
#include "commands/extension.h"
#include "nodes/makefuncs.h"
#include "parser/parse_func.h"
#include "storage/lmgr.h"
#include "utils/fmgroids.h"


static HTAB *PackageCache = NULL;
MemoryContext PackageCacheContext = NULL;

static void BuildPackageCache(void);
static void InvalidatePackageCacheCallback(Datum arg,
						  int cacheid, uint32 hashvalue);
static Oid get_plisql_validator(void);


/*
 * Is the row with this OID still the one with this xmin?
 *
 * Only changes by other sessions can have been missed, and they had another
 * transaction.  The row can have been moved by VACUUM FULL, so its TID doesn't
 * matter.
 */
static bool
row_is_current(SysCacheIdentifier cacheid, Oid oid, TransactionId xmin)
{
	HeapTuple	tuple = SearchSysCache1(cacheid, ObjectIdGetDatum(oid));
	bool		result;

	if (!HeapTupleIsValid(tuple))
		return false;
	result = HeapTupleHeaderGetRawXmin(tuple->t_data) == xmin;
	ReleaseSysCache(tuple);
	return result;
}

/*
 * The whole catalog cache was reset, for example because other sessions have
 * sent more invalidation messages than fit into the queue.  We don't know what
 * they were about.  Assuming the worst would discard the variables of the
 * package, so find out whether anything has changed that the package depends on.
 */
static void
check_package(PackageCacheItem *item)
{
	/* If this happens again meanwhile, the next use checks again. */
	item->cachestatus &= ~PACKAGE_UNCHECKED_FLAG;

	if (!row_is_current(PKGOID, item->pkey, item->package_xmin))
		item->cachestatus |= PACKAGE_SPECIFICATION_UPDATE_FLAG;
	if (PACKAGE_HAS_BODY(item->cachestatus) &&
		!row_is_current(PKGBODYOID, item->body_oid, item->body_xmin))
		item->cachestatus |= PACKAGE_BODY_UPDATE_FLAG;

	for (int i = 0; i < item->nsynonyms; i++)
	{
		if (!SynonymUseIsCurrent(&item->synonyms[i]))
		{
			item->cachestatus |=
				PACKAGE_SPECIFICATION_UPDATE_FLAG | PACKAGE_BODY_UPDATE_FLAG;
			break;
		}
	}
}

/*
 * lookup a package in cache
 */
PackageCacheItem *
PackageCacheLookup(PackageCacheKey *key)
{
	PackageCacheEntry *entry;

	if (PackageCache == NULL)
		BuildPackageCache();

	entry = hash_search(PackageCache, key, HASH_FIND, NULL);
	if (entry == NULL)
		return NULL;

	if (entry->item->cachestatus & PACKAGE_UNCHECKED_FLAG)
		check_package(entry->item);

	return entry->item;
}

/*
* check package cache whether is valid
*/

bool
PackageCacheIsValid(PackageCacheKey *key, bool check_body)
{
	PackageCacheItem *item;
	HeapTuple tuple;
	bool is_valid = true;

	Assert(key != NULL);
	tuple = SearchSysCache1(PKGOID, ObjectIdGetDatum(*key));
	if (!HeapTupleIsValid(tuple))
		return false;

	item = PackageCacheLookup(key);
	if (item == NULL)
	{
		is_valid = false;
	}
	else
	{
		/* package specification isn't updated */
		if (PACKAGE_SPECIFICATION_IS_UPDATED(item->cachestatus))
			is_valid = false;
	}

	ReleaseSysCache(tuple);
	if (!is_valid)
		return false;

	if (check_body)
	{
		/* has no body or body has been updated */
		if (!PACKAGE_HAS_BODY(item->cachestatus) ||
			PACKAGE_BODY_IS_UPDATED(item->cachestatus))
			is_valid = false;
	}
	return is_valid;
}


/*
 * We validate a package or a package body.  Without check, errors in the
 * source are ignored, and only its dependencies are recorded.
 */
void
ValidatroPackage(Oid objectid, bool is_body, bool check)
{
	plisql_internel_funcs_init();

	plisql_internal_funcs.package_validator(objectid, is_body, check);
}


/*
 * found package'var and type
 * we should compile it
 */
PackageCacheItem *
PackageHandle(Oid objectid, bool is_body)
{
	plisql_internel_funcs_init();

	return plisql_internal_funcs.package_handle(objectid, is_body);
}

/*
 * free a package from cache
 * which include delete and free its memory
 */
void
FreePackageCache(PackageCacheKey *key)
{
	PackageCacheItem *item = PackageCacheDelete(key);

	if (item == NULL)
		return;

	plisql_internel_funcs_init();

	plisql_internal_funcs.package_free(item);
}


/*
* Delete a package from cache
*/
PackageCacheItem *
PackageCacheDelete(PackageCacheKey *key)
{
	 PackageCacheEntry *entry;

	 /* package cache doesn't init */
	 if (PackageCache == NULL)
		 return NULL;

	 entry = (PackageCacheEntry *) hash_search(PackageCache,
											 (void *) key,
											 HASH_REMOVE,
											 NULL);

	 if (entry != NULL)
	 {
		 elog(DEBUG1, "PackCache Delete %u", entry->item->pkey);
		 setPlanCacheInvalidForPackage(*key);
		 return entry->item;
	 }
	 return NULL;
}

/*
* Insert a Package into cache
*/
void
PackageCacheInsert(PackageCacheKey *key, PackageCacheItem *item)
{
	PackageCacheEntry *entry;
	bool	 found;

	/* if doesn't init, we init cache */
	if (PackageCache == NULL)
		BuildPackageCache();

	entry = (PackageCacheEntry *) hash_search(PackageCache,
										 (void *) key,
										 HASH_ENTER,
										 &found);
	if (found)
	{
		plisql_internel_funcs_init();
		plisql_internal_funcs.package_free(item);
		elog(ERROR, "trying to insert a package that already exists");
	}
	entry->item = item;
	entry->key = *key;
	item->intable = true;

	return;
}


/*
* release all package cache in this session
*
* we don't free package during seq search in
* hash table, but we build list during seq search
* and after seq search then we free package list
*/
void
ResetPackageCaches(void)
{
	HASH_SEQ_STATUS status;
	PackageCacheEntry *entry;
	List *pkglist = NIL;

	if (PackageCache == NULL)
		return;

	plisql_internel_funcs_init();

	hash_seq_init(&status, PackageCache);
	while ((entry = (PackageCacheEntry *) hash_seq_search(&status)) != NULL)
	{
		pkglist = lappend(pkglist, entry->item);
		/* Now we can remove the hash table entry */
		hash_search(PackageCache, (void *) &entry->key, HASH_REMOVE, NULL);
	}
	plisql_internel_funcs_init();
	plisql_internal_funcs.package_free_list(pkglist);

	return;
}


/*
 * Reset a single PL/iSQL package (Oracle RESET_PACKAGE semantics).
 *
 * Returns true if the package was actually reset, false otherwise.
 */
bool
ResetPackageContext(Oid pkg_oid)
{
	/*
	 * If PLiSQL has not been initialized in this session there is no package
	 * runtime state to reset.  Guard before calling plisql_internel_funcs_init()
	 * because that function errors out when the plisql language is not
	 * installed in the current database.
	 */
	if (!plisql_internal_funcs.isload)
		return false;

	return plisql_internal_funcs.package_reset_context(pkg_oid);
}

/*
 * List all packages from the PackageCache hash table.
 *
 * Returns a palloc'd List of PackageCacheItem pointers, or NIL
 * if cache is not initialized.
 */
List *
PackageCacheListItems(void)
{
	HASH_SEQ_STATUS status;
	PackageCacheEntry *entry;
	List	   *result = NIL;

	if (PackageCache == NULL)
		return NIL;

	hash_seq_init(&status, PackageCache);
	while ((entry = (PackageCacheEntry *) hash_seq_search(&status)) != NULL)
	{
		result = lappend(result, entry->item);
	}

	return result;
}


/*
 * InvalidateDependentPackage
 *		Something has changed that a package or package body refers to, for
 *		example the type of a column that it uses with %TYPE.
 *
 * Write a new version of its row, without any other change.  So all sessions
 * get an invalidation message, and can see it from the xmin of the row in case
 * the message got lost (see check_package()).  They then compile the package
 * again at its next use, and report it if that discards any state.  Nothing is
 * compiled here, because that would discard the state without a report.
 */
void
InvalidateDependentPackage(Oid classId, Oid objectId)
{
	SysCacheIdentifier cacheid = classId == PackageRelationId ?
		PKGOID : PKGBODYOID;
	Relation	rel;
	HeapTuple	tuple;

	Assert(classId == PackageRelationId || classId == PackageBodyRelationId);

	/*
	 * Another session could do the same because of another table.  Wait for it
	 * before looking at the row.
	 */
	LockDatabaseObject(classId, objectId, 0, ShareUpdateExclusiveLock);

	rel = table_open(classId, RowExclusiveLock);
	tuple = SearchSysCacheCopy1(cacheid, ObjectIdGetDatum(objectId));
	if (HeapTupleIsValid(tuple))	/* else it was dropped meanwhile */
	{
		CatalogTupleUpdate(rel, &tuple->t_self, tuple);
		heap_freetuple(tuple);
	}
	table_close(rel, RowExclusiveLock);
}


/*
 * Reset all PL/iSQL packages that have state (two-phase approach).
 *
 * Returns the number of packages that were actually reset.
 */
int
ResetAllPackagesContext(void)
{
	List *pkglist = NIL;
	ListCell *lc;
	int			count = -1;

	/* -1 means PL/iSQL is not loaded at all */
	if (!plisql_internal_funcs.isload)
		return count;

	pkglist = PackageCacheListItems();
	count = 0;
	foreach (lc, pkglist)
	{
		PackageCacheItem *item = lfirst(lc);

		if (ResetPackageContext(item->pkey))
			count++;
	}
	list_free(pkglist);

	return count;
}


/*
* build a hash tab for package
*/
static void
BuildPackageCache(void)
{
	HASHCTL	 ctl;
	HTAB		*cache;
	MemoryContext oldcontext;

	Assert(PackageCacheContext == NULL);

	/*
	* This is our first time attempting to build the cache, so we need to
	* set up the memory context.
	*/
	if (CacheMemoryContext == NULL)
		CreateCacheMemoryContext();

	PackageCacheContext =
		 AllocSetContextCreate(CacheMemoryContext, "PackageCache",
							 ALLOCSET_DEFAULT_SIZES);

	/* register invalid cache */
	CacheRegisterSyscacheCallback(PKGBODYOID, InvalidatePackageCacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(PKGOID, InvalidatePackageCacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(SYNONYMOID, InvalidatePackageCacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(TYPEOID, InvalidatePackageCacheCallback, (Datum) 0);
	CacheRegisterSyscacheCallback(RELOID, InvalidatePackageCacheCallback, (Datum) 0);

	/* Switch to correct memory context. */
	oldcontext = MemoryContextSwitchTo(PackageCacheContext);

	/* Create new hash table. */
	MemSet(&ctl, 0, sizeof(ctl));
	ctl.keysize = sizeof(PackageCacheKey);
	ctl.entrysize = sizeof(PackageCacheEntry);
	ctl.hcxt = PackageCacheContext;
	cache = hash_create("Package Cache", 32, &ctl,
					 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	/* Restore previous memory context. */
	MemoryContextSwitchTo(oldcontext);

	/* Install new cache. */
	PackageCache = cache;

	return;
}

/*
* when ora_package or ora_package_body update or delete
* we should remove package'cache
*/
static void
InvalidatePackageCacheCallback(Datum arg,
						  int cacheid, uint32 hashvalue)
{
	HASH_SEQ_STATUS status;
	PackageCacheEntry *entry;
	bool	 invalid = false;

	hash_seq_init(&status, PackageCache);
	while ((entry = (PackageCacheEntry *) hash_seq_search(&status)) != NULL)
	{
		/* A reset of the whole cache tells nothing about this package */
		if (hashvalue == 0)
		{
			entry->item->cachestatus |= PACKAGE_UNCHECKED_FLAG;
			continue;
		}

		/*
		 * We don't know if a synonym was used in the specification or in the
		 * body.  The collection and object types used are in the same array.
		 */
		if (cacheid == SYNONYMOID || cacheid == TYPEOID || cacheid == RELOID)
		{
			for (int i = 0; i < entry->item->nsynonyms; i++)
			{
				if (entry->item->synonyms[i].cacheid == cacheid &&
					entry->item->synonyms[i].hashvalue == hashvalue)
				{
					entry->item->cachestatus |=
						PACKAGE_SPECIFICATION_UPDATE_FLAG | PACKAGE_BODY_UPDATE_FLAG;
					break;
				}
			}
			continue;
		}

		invalid = false;

		if (cacheid == PKGOID && entry->item->package_hash_value == hashvalue)
			invalid = true;
		else if (cacheid == PKGBODYOID && entry->item->body_hash_value == hashvalue)
			invalid = true;

		if (invalid)
		{
			if (cacheid == PKGOID)
				entry->item->cachestatus =
					PACKAGE_SET_SPECIFICATION_UPDATE_FLAG(entry->item->cachestatus);
			else
				entry->item->cachestatus = PACKAGE_SET_BODY_UPDATE_FLAG(entry->item->cachestatus);
		 }
	}
	return;
}


/*
 * get plisq language validator
 */
static Oid
get_plisql_validator(void)
{
	char	   *language = "plisql";
	HeapTuple	languageTuple;
	Form_pg_language languageStruct;
	Oid			languageOid;
	Oid			languageValidator;

	/* Look up the language and validate permissions */
	languageTuple = SearchSysCache1(LANGNAME, PointerGetDatum(language));
	if (!HeapTupleIsValid(languageTuple))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("language \"%s\" does not exist", language),
				 (extension_file_exists(language) ?
				  errhint("Use CREATE EXTENSION to load the language into the database.") : 0)));

	languageStruct = (Form_pg_language) GETSTRUCT(languageTuple);
	languageOid = languageStruct->oid;

	if (languageStruct->lanpltrusted)
	{
		/* if trusted language, need USAGE privilege */
		AclResult	aclresult;

		aclresult = object_aclcheck(LanguageRelationId, languageOid, GetUserId(), ACL_USAGE);
		if (aclresult != ACLCHECK_OK)
			aclcheck_error(aclresult, OBJECT_LANGUAGE,
						   NameStr(languageStruct->lanname));
	}
	else
	{
		/* if untrusted language, must be superuser */
		if (!superuser())
			aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_LANGUAGE,
						   NameStr(languageStruct->lanname));
	}

	languageValidator = languageStruct->lanvalidator;
	ReleaseSysCache(languageTuple);

	return languageValidator;
}

/*
 * init plisql_internel funcs
 */
void
plisql_internel_funcs_init(void)
{
	 if (!plisql_internal_funcs.isload)
	 {
		 FmgrInfo flifo;
		 /* load plsql library */
		 fmgr_info(get_plisql_validator(), &flifo);
		 Assert(plisql_internal_funcs.isload);
	 }
	 return;
}


/*
 * Make a stand-in for an argument that the call of a subprogram in a package
 * or another routine leaves out.
 *
 * The default value of the parameter can use names that only the package or
 * routine knows, and can have another value for each call.  So the subprogram
 * computes it itself, when it finds this in the place of the argument.
 *
 * nextnames has the names of the parameters after this one, as Strings.  They
 * are needed to get the call without the stand-ins, see
 * remove_default_arguments().
 */
Node *
make_default_argument(Oid argtype, List *nextnames)
{
	Datum		names = CStringGetTextDatum(nodeToString(nextnames));

	return (Node *) makeFuncExpr(F_PLISQL_DEFAULT_ARGUMENT, argtype,
								 list_make1(makeConst(TEXTOID, -1, InvalidOid,
													  -1, names, false, false)),
								 InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
}

bool
is_default_argument(Node *arg)
{
	return IsA(arg, FuncExpr) &&
		((FuncExpr *) arg)->funcid == F_PLISQL_DEFAULT_ARGUMENT &&
		FUNC_EXPR_FROM_PG_PROC(((FuncExpr *) arg)->function_from) &&
		list_length(((FuncExpr *) arg)->args) == 1 &&
		IsA(linitial(((FuncExpr *) arg)->args), Const) &&
		!linitial_node(Const, ((FuncExpr *) arg)->args)->constisnull;
}

/*
 * The stand-in has a value only because all arguments need one.
 */
Datum
plisql_default_argument(PG_FUNCTION_ARGS)
{
	PG_RETURN_NULL();
}

/*
 * Get the arguments of a call as they have been written: without those that
 * have been left out, and with the names of the parameters for the arguments
 * after them.  This returns the list itself if none has been left out.
 */
List *
remove_default_arguments(List *args)
{
	List	   *result = NIL;
	List	   *names = NIL;
	int			nextname = 0;
	bool		found = false;

	foreach_ptr(Node, arg, args)
	{
		if (is_default_argument(arg))
		{
			if (!found)
			{
				Const	   *value = linitial_node(Const, ((FuncExpr *) arg)->args);

				names = (List *) stringToNode(TextDatumGetCString(value->constvalue));
				found = true;
			}
			else
				nextname++;
		}
		else if (found)
		{
			NamedArgExpr *named = makeNode(NamedArgExpr);

			named->arg = (Expr *) arg;
			named->name = strVal(list_nth(names, nextname++));
			named->argnumber = -1;
			named->location = -1;
			result = lappend(result, named);
		}
		else
			result = lappend(result, arg);
	}

	return found ? result : args;
}

/*
 * construct funcexpr maybe it is from a view
 */
void
set_pkginfo_from_funcexpr(FuncExpr *expr)
{
	Assert(expr->function_from == FUNC_FROM_PACKAGE);

	/*
	 * expr maybe from a view and doesn't transform
	 * we should according function name to reconstruct
	 * funcexpr
	 */
	if (expr->parent_func == NULL && expr->function_name != NULL)
	{
		ParseState *pstate;
		FuncCall	 *fn;
		FuncExpr	 *funcexpr;
		int			nestlevel;

		/* only Oracle mode looks for the name in packages */
		nestlevel = enter_oracle_mode();
		fn = makeNode(FuncCall);
		pstate = make_parsestate(NULL);
		if (expr->funcretset)
		{
			pstate->p_expr_kind = EXPR_KIND_FROM_FUNCTION;
			pstate->p_from_function = (Node *) fn;
		}

		fn->funcname = (List *) stringToNode(expr->function_name);
		funcexpr = (FuncExpr *) ParseFuncOrColumn(pstate,
							 fn->funcname,
							 list_copy(remove_default_arguments(expr->args)),
							 NULL,
							 fn,
							 false,
							 fn->location);
		if (funcexpr->function_from != FUNC_FROM_PACKAGE)
			elog(ERROR, "maybe search_path has changed from view create");

		/*
		 * PIPELINED can have been added or removed.  The query around the
		 * call has been made for the type that the function had.
		 */
		if (funcexpr->funcretset != expr->funcretset ||
			funcexpr->funcresulttype != expr->funcresulttype)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("result type of function \"%s\" has changed",
							strVal(llast(fn->funcname))),
					 errhint("Create the view or other object that calls the function again.")));

		expr->parent_func = funcexpr->parent_func;
		expr->funcid = funcexpr->funcid;
		expr->funcvariadic = funcexpr->funcvariadic;
		expr->pkgoid = funcexpr->pkgoid;

		/* The parameters can have changed too */
		expr->args = funcexpr->args;
		list_free(fn->funcname);
		pfree(fn);
		pfree(pstate);
		pfree(funcexpr);
		leave_oracle_mode(nestlevel);
	}
	return;
}

/*
 * construct funcexpr maybe it is from view
 * if it references pakcage'type
 */
void
set_pkgtype_from_funcexpr(FuncExpr *expr)
{
	Assert(expr->function_from == FUNC_FROM_PG_PROC);

	/*
	 * expr maybe from a view and doesn't transform
	 * we should according funcid and function name
	 */
	if (expr->ref_pkgtype)
	{
		ParseState *pstate;
		FuncCall	 *fn;
		FuncExpr	 *funcexpr;
		char 		*func_name = get_func_name(expr->funcid);
		char		*chema_name = get_namespace_name(get_func_namespace(expr->funcid));
		Oid			funcrettype;
		TupleDesc	tupdesc;
		char		f_kind = get_func_prokind(expr->funcid);
		int			nestlevel;

		nestlevel = enter_oracle_mode();
		fn = makeNode(FuncCall);
		pstate = make_parsestate(NULL);
		if (expr->funcretset)
		{
			pstate->p_expr_kind = EXPR_KIND_FROM_FUNCTION;
			pstate->p_from_function = (Node *) fn;
		}

		fn->funcname = list_make2(makeString(chema_name), makeString(func_name));
		funcexpr = (FuncExpr *) ParseFuncOrColumn(pstate,
							 fn->funcname,
							 expr->args,
							 NULL,
							 fn,
							 f_kind == PROKIND_PROCEDURE ? true : false,
							 fn->location);
		if (funcexpr->function_from != FUNC_FROM_PG_PROC ||
			funcexpr->funcid != expr->funcid)
			elog(ERROR, "maybe search_path has changed from view create");

		/*
		 * PIPELINED can have been added or removed.  The query around the
		 * call has been made for the type that the function had.
		 */
		if (funcexpr->funcretset != expr->funcretset ||
			funcexpr->funcresulttype != expr->funcresulttype)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("result type of function \"%s\" has changed",
							strVal(llast(fn->funcname))),
					 errhint("Create the view or other object that calls the function again.")));

		/*
		 * maybe out parameter has change its resulttype
		 */
		get_expr_result_type((Node *)funcexpr,
							&funcrettype,
							&tupdesc);
		expr->funcresulttype = funcexpr->funcresulttype;
		expr->funcvariadic = funcexpr->funcvariadic;
		list_free(fn->funcname);
		pfree(fn);
		pfree(pstate);
		pfree(funcexpr);
		pfree(func_name);
		pfree(chema_name);
		leave_oracle_mode(nestlevel);
	}
	return;
}



/*
 * get top function or package oid
 */
Oid
get_top_function_info(FuncExpr *fexpr, bool *is_package)
{
	plisql_internel_funcs_init();

	if (FUNC_EXPR_FROM_PACKAGE(fexpr->function_from))
		set_pkginfo_from_funcexpr(fexpr);

	if (fexpr->parent_func == NULL)
		return InvalidOid;

	return plisql_internal_funcs.get_top_function_id(fexpr->parent_func,
									is_package);
}

/*
 * get all subprocs in package
 */
Datum
pg_get_subprocs_in_package(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;
	Relation pkg_rel;
	SysScanDesc pkg_sd;
	HeapTuple pkg_tuple;
	bool init = false;

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));
	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not allowed in this context")));

	/* need to build tuplestore in query context */
	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	/*
	 * build tupdesc for result tuples.
	 */
	tupdesc = CreateTemplateTupleDesc(26);
	TupleDescInitEntry(tupdesc, (AttrNumber) 1, "oid",
					   OIDOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 2, "namespace",
					   OIDOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 3, "owner",
					   OIDOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 4, "package_name",
					   TEXTOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 5, "proc_name",
					   TEXTOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 6, "fno",
					   INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 7, "kind",
					   CHAROID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 8, "nargs",
					   INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 9, "ndefaults",
					   INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 10, "rettype",
					   OIDOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 11, "rettypname",
					   TEXTOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 12, "argtypes",
					   OIDVECTOROID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 13, "argtypenames",
					   TEXTARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 14, "argmodes",
					   CHARARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 15, "argnames",
					   TEXTARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 16, "argdefaults",
					   TEXTARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 17, "prosecdef",
					   BOOLOID, -1, 0);

	/*
	 * In the following views:
	 * SYS.ALL_PACKAGE_ARGUMENTS,
	 * SYS.USER_PACKAGE_ARGUMENTS, 
	 * SYS.DBA_PACKAGE_ARGUMENTS,
	 * type_names is used for TYPE_NAME,
	 * type_object_types is used for TYPE_OBJECT_TYPE,
	 * data_lengths is used for DATA_LENGTHS,
	 * data_precisions is used for DATA_PRECISION,
	 * data_scales is used for DATA_SCALERS.
	 */
	TupleDescInitEntry(tupdesc, (AttrNumber) 18, "type_names",
					   TEXTARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 19, "type_object_types",
					   TEXTARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 20, "data_lengths",
					   INT4ARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 21, "data_precisions",
					   INT4ARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 22, "data_scales",
					   INT4ARRAYOID, -1, 0);

	/* see plisql_get_package_type_kind() */
	TupleDescInitEntry(tupdesc, (AttrNumber) 23, "type_kinds",
					   CHARARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 24, "type_packages",
					   OIDARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 25, "type_subnames",
					   TEXTARRAYOID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 26, "pipelined",
					   BOOLOID, -1, 0);

	/*
	 * We put all the tuples into a tuplestore in one scan of the hashtable.
	 * This avoids any issue of the hashtable possibly changing between calls.
	 */
	tupstore =
		tuplestore_begin_heap(rsinfo->allowedModes & SFRM_Materialize_Random,
							  false, work_mem);

	/* generate junk in short-term context */
	MemoryContextSwitchTo(oldcontext);

	pkg_rel = table_open(PackageRelationId, AccessShareLock);

	pkg_sd = systable_beginscan(pkg_rel, InvalidOid, false,
							NULL, 0, NULL);

	while ((pkg_tuple = systable_getnext(pkg_sd)) != NULL)
	{
		Form_pg_package form_pkg = (Form_pg_package) GETSTRUCT(pkg_tuple);

		if (!init)
		{
			plisql_internel_funcs_init();
			init = true;
		}
		plisql_internal_funcs.get_subprocs_from_package(form_pkg->oid,
									tupdesc, tupstore);
	}

	systable_endscan(pkg_sd);

	/* clean up and return the tuplestore */
	table_close(pkg_rel, NoLock);

	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	return (Datum) 0;
}

/*
 * Get the records and collections that are declared in the specifications of
 * packages.  As a specification is not for everybody, only those that the user
 * may execute are considered.
 */
Datum
pg_get_types_in_package(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Relation	rel;
	SysScanDesc scan;
	HeapTuple	tuple;

	InitMaterializedSRF(fcinfo, 0);
	plisql_internel_funcs_init();

	rel = table_open(PackageRelationId, AccessShareLock);
	scan = systable_beginscan(rel, InvalidOid, false, NULL, 0, NULL);
	while ((tuple = systable_getnext(scan)) != NULL)
	{
		Oid			pkgoid = ((Form_pg_package) GETSTRUCT(tuple))->oid;

		if (object_aclcheck(PackageRelationId, pkgoid, GetUserId(),
							ACL_EXECUTE) == ACLCHECK_OK)
			plisql_internal_funcs.get_types_from_package(pkgoid, rsinfo->setDesc,
														 rsinfo->setResult);
	}
	systable_endscan(scan);
	table_close(rel, AccessShareLock);

	return (Datum) 0;
}
