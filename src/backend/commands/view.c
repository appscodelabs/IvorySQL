/*-------------------------------------------------------------------------
 *
 * view.c
 *	  use rewrite rules to construct views
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/commands/view.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/reloptions.h"
#include "access/xact.h"
#include "access/table.h"
#include "catalog/dependency.h"
#include "catalog/heap.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/pg_attrdef.h"
#include "catalog/pg_depend.h"
#include "catalog/pg_force_view.h"
#include "catalog/pg_package.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_rewrite.h"
#include "catalog/pg_seclabel.h"
#include "catalog/pg_type.h"
#include "commands/comment.h"
#include "commands/defrem.h"
#include "commands/seclabel.h"
#include "commands/tablecmds.h"
#include "commands/view.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/pg_list.h"
#include "parser/analyze.h"
#include "parser/parse_coerce.h"
#include "parser/parse_package.h"
#include "parser/parse_target.h"
#include "parser/parse_type.h"
#include "parser/parser.h"
#include "parser/scansup.h"
#include "rewrite/rewriteDefine.h"
#include "rewrite/rewriteHandler.h"
#include "rewrite/rewriteSupport.h"
#include "storage/lmgr.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/formatting.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "utils/lsyscache.h"
#include "utils/guc.h"
#include "utils/guc_tables.h"
#include "utils/ora_compatible.h"
#include "utils/ora_errnum.h"
#include "utils/rel.h"
#include "utils/ruleutils.h"
#include "utils/regproc.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"

static void checkViewColumns(TupleDesc newdesc, TupleDesc olddesc);
static List *get_view_options(Oid viewid);
static Oid	get_select_rule_relation(Oid ruleid);

/*
 * The settings that matter when the definition of a view is read or written.
 *
 * "exact" is what we use for a definition that the server writes and reads
 * again: no digits get lost, and everybody reads it in the same way.  "other"
 * replaces a value that the session has chosen, when the view of somebody else
 * is compiled.  Setting nls_territory changes others, so it comes first.
 */
typedef struct ViewSetting
{
	const char *name;
	const char *exact;
	const char *other;
} ViewSetting;

static const ViewSetting view_settings[] = {
	{"nls_territory", "AMERICA", "AMERICA"},
	{"nls_date_language", "AMERICAN", "AMERICAN"},
	{"nls_calendar", "GREGORIAN", "GREGORIAN"},
	{"nls_numeric_characters", ".,", ".,"},
	{"nls_date_format", "SYYYY-MM-DD HH24:MI:SS", "YYYY-MM-DD"},
	{"nls_timestamp_format", "SYYYY-MM-DD HH24:MI:SS.FF6", "YYYY-MM-DD HH24:MI:SS.FF6"},
	{"nls_timestamp_tz_format", "SYYYY-MM-DD HH24:MI:SS.FF6 TZR", "YYYY-MM-DD HH24:MI:SS.FF6 TZR"},
	{"ivorysql.iso_datetime_io", "on", "off"},	/* exact, with all time zones */
	{"nls_length_semantics", "byte", "byte"},
	{"DateStyle", "ISO, MDY", "ISO, MDY"},
	{"IntervalStyle", "postgres", "postgres"},
	{"TimeZone", "GMT", "GMT"},
	{"lc_monetary", "C", "C"},	/* for constants of type money */
	{"extra_float_digits", "3", "1"},
	{"array_nulls", "on", "on"},
	{"transform_null_equals", "off", "off"},
	{"xmloption", "content", "content"},
	{"ivorysql.enable_emptystring_to_NULL", "off", "on"},
	{"ivorysql.integer_types", "oracle", "oracle"},
};

/* The views that are being compiled, the innermost one first */
typedef struct CompilingView
{
	Oid			viewoid;
	bool		for_owner;		/* as another user than the session's */
	struct CompilingView *previous;
} CompilingView;

static CompilingView *compiling_view = NULL;

/*
 * While an object changes, the views that depend on it become invalid, and must
 * not be compiled until that is done.
 */
bool		no_view_compilation = false;

/*
 * What belongs to a column of an invalid view.  The columns are still in
 * pg_attribute, marked as dropped, so that this is not lost until the view is
 * valid again.
 */
typedef struct InvalidViewColumn
{
	char	   *name;
	AttrNumber	attnum;
	Acl		   *acl;
	Node	   *default_expr;
	char	   *comment;
	List	   *providers;		/* of security labels */
	List	   *labels;
} InvalidViewColumn;

/*---------------------------------------------------------------------
 * DefineVirtualRelation
 *
 * Create a view relation and use the rules system to store the query
 * for the view.
 *
 * EventTriggerAlterTableStart must have been called already.
 *---------------------------------------------------------------------
 */
static ObjectAddress
DefineVirtualRelation(RangeVar *relation, List *tlist, bool replace,
					  List *options, Query *viewParse)
{
	Oid			viewOid;
	LOCKMODE	lockmode;
	List	   *attrList;
	ListCell   *t;

	/*
	 * create a list of ColumnDef nodes based on the names and types of the
	 * (non-junk) targetlist items from the view's SELECT list.
	 */
	attrList = NIL;
	foreach(t, tlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(t);

		if (!tle->resjunk)
		{
			ColumnDef  *def = makeColumnDef(tle->resname,
											exprType((Node *) tle->expr),
											exprTypmod((Node *) tle->expr),
											exprCollation((Node *) tle->expr));

			/*
			 * It's possible that the column is of a collatable type but the
			 * collation could not be resolved, so double-check.
			 */
			if (type_is_collatable(exprType((Node *) tle->expr)))
			{
				if (!OidIsValid(def->collOid))
					ereport(ERROR,
							(errcode(ERRCODE_INDETERMINATE_COLLATION),
							 errmsg("could not determine which collation to use for view column \"%s\"",
									def->colname),
							 errhint("Use the COLLATE clause to set the collation explicitly.")));
			}
			else
				Assert(!OidIsValid(def->collOid));

			attrList = lappend(attrList, def);
		}
	}

	/*
	 * Look up, check permissions on, and lock the creation namespace; also
	 * check for a preexisting view with the same name.  This will also set
	 * relation->relpersistence to RELPERSISTENCE_TEMP if the selected
	 * namespace is temporary.
	 */
	lockmode = replace ? AccessExclusiveLock : NoLock;
	(void) RangeVarGetAndCheckCreationNamespace(relation, lockmode, &viewOid);

	if (ORA_PARSER == compatible_db &&
		OidIsValid(viewOid) &&
		rel_is_force_view(viewOid))
	{
		if (replace)
		{
			ObjectAddress address;

			make_view_valid(tlist, viewOid, options, viewParse);
			ObjectAddressSet(address, RelationRelationId, viewOid);
			recordDependencyOnCurrentExtension(&address, true);
			return address;
		}
	}

	if (OidIsValid(viewOid) && replace)
	{
		Relation	rel;
		TupleDesc	descriptor;
		List	   *atcmds = NIL;
		AlterTableCmd *atcmd;
		ObjectAddress address;

		/* Relation is already locked, but we must build a relcache entry. */
		rel = relation_open(viewOid, NoLock);

		/* Make sure it *is* a view. */
		if (rel->rd_rel->relkind != RELKIND_VIEW)
			ereport(ERROR,
					(errcode(ERRCODE_WRONG_OBJECT_TYPE),
					 errmsg("\"%s\" is not a view",
							RelationGetRelationName(rel))));

		/* Also check it's not in use already */
		CheckTableNotInUse(rel, "CREATE OR REPLACE VIEW");

		/*
		 * Due to the namespace visibility rules for temporary objects, we
		 * should only end up replacing a temporary view with another
		 * temporary view, and similarly for permanent views.
		 */
		Assert(relation->relpersistence == rel->rd_rel->relpersistence);

		/*
		 * Create a tuple descriptor to compare against the existing view, and
		 * verify that the old column list is an initial prefix of the new
		 * column list.
		 */
		descriptor = BuildDescForRelation(attrList);
		checkViewColumns(descriptor, rel->rd_att);

		/*
		 * If new attributes have been added, we must add pg_attribute entries
		 * for them.  It is convenient (although overkill) to use the ALTER
		 * TABLE ADD COLUMN infrastructure for this.
		 *
		 * Note that we must do this before updating the query for the view,
		 * since the rules system requires that the correct view columns be in
		 * place when defining the new rules.
		 *
		 * Also note that ALTER TABLE doesn't run parse transformation on
		 * AT_AddColumnToView commands.  The ColumnDef we supply must be ready
		 * to execute as-is.
		 */
		if (list_length(attrList) > rel->rd_att->natts)
		{
			ListCell   *c;
			int			skip = rel->rd_att->natts;

			foreach(c, attrList)
			{
				if (skip > 0)
				{
					skip--;
					continue;
				}
				atcmd = makeNode(AlterTableCmd);
				atcmd->subtype = AT_AddColumnToView;
				atcmd->def = (Node *) lfirst(c);
				atcmds = lappend(atcmds, atcmd);
			}

			/* EventTriggerAlterTableStart called by ProcessUtilitySlow */
			AlterTableInternal(viewOid, atcmds, true);

			/* Make the new view columns visible */
			CommandCounterIncrement();
		}

		/*
		 * Update the query for the view.
		 *
		 * Note that we must do this before updating the view options, because
		 * the new options may not be compatible with the old view query (for
		 * example if we attempt to add the WITH CHECK OPTION, we require that
		 * the new view be automatically updatable, but the old view may not
		 * have been).
		 */
		StoreViewQuery(viewOid, viewParse, replace);

		/* Make the new view query visible */
		CommandCounterIncrement();

		/*
		 * Update the view's options.
		 *
		 * The new options list replaces the existing options list, even if
		 * it's empty.
		 */
		atcmd = makeNode(AlterTableCmd);
		atcmd->subtype = AT_ReplaceRelOptions;
		atcmd->def = (Node *) options;
		atcmds = list_make1(atcmd);

		/* EventTriggerAlterTableStart called by ProcessUtilitySlow */
		AlterTableInternal(viewOid, atcmds, true);

		/*
		 * There is very little to do here to update the view's dependencies.
		 * Most view-level dependency relationships, such as those on the
		 * owner, schema, and associated composite type, aren't changing.
		 * Because we don't allow changing type or collation of an existing
		 * view column, those dependencies of the existing columns don't
		 * change either, while the AT_AddColumnToView machinery took care of
		 * adding such dependencies for new view columns.  The dependencies of
		 * the view's query could have changed arbitrarily, but that was dealt
		 * with inside StoreViewQuery.  What remains is only to check that
		 * view replacement is allowed when we're creating an extension.
		 */
		ObjectAddressSet(address, RelationRelationId, viewOid);

		recordDependencyOnCurrentExtension(&address, true);

		/*
		 * Seems okay, so return the OID of the pre-existing view.
		 */
		relation_close(rel, NoLock);	/* keep the lock! */

		return address;
	}
	else
	{
		CreateStmt *createStmt = makeNode(CreateStmt);
		ObjectAddress address;

		/*
		 * Set the parameters for keys/inheritance etc. All of these are
		 * uninteresting for views...
		 */
		createStmt->relation = relation;
		createStmt->tableElts = attrList;
		createStmt->inhRelations = NIL;
		createStmt->constraints = NIL;
		createStmt->options = options;
		createStmt->oncommit = ONCOMMIT_NOOP;
		createStmt->tablespacename = NULL;
		createStmt->if_not_exists = false;

		/*
		 * Create the relation (this will error out if there's an existing
		 * view, so we don't need more code to complain if "replace" is
		 * false).
		 */
		address = DefineRelation(createStmt, RELKIND_VIEW, InvalidOid, NULL,
								 NULL);
		Assert(address.objectId != InvalidOid);

		/* Make the new view relation visible */
		CommandCounterIncrement();

		/* Store the query for the view */
		StoreViewQuery(address.objectId, viewParse, replace);

		return address;
	}
}

/*
 * CreateForceVirtualPlaceholder
 *
 * This function creates a placeholder for a force view. If a view with the same
 * name already exists and is a force view, it simply returns its address. If
 * "replace" is specified, it marks the metadata for update. If the existing view
 * is a regular view, it can be invalidated if "replace" is true, otherwise it
 * does nothing. If no view exists, a new placeholder view is created.
 */
static ObjectAddress
CreateForceVirtualPlaceholder(RangeVar *relation, bool replace, List *options, bool *need_update)
{
	Oid			viewOid;
	LOCKMODE	lockmode;
	CreateStmt *createStmt = makeNode(CreateStmt);
	List	   *attrList;

	/* Force views do not have a target list */
	attrList = NIL;

	/*
	 * Acquire the appropriate lock and check for an existing view in the target
	 * namespace. This also updates relpersistence if the namespace is temporary.
	 */
	lockmode = replace ? AccessExclusiveLock : NoLock;
	(void) RangeVarGetAndCheckCreationNamespace(relation, lockmode, &viewOid);

	/*
	 * If an existing force view is found, return its address.
	 * If "replace" is requested, indicate that metadata should be updated.
	 */
	if (OidIsValid(viewOid) && rel_is_force_view(viewOid))
	{
		ObjectAddress address;

		ObjectAddressSet(address, RelationRelationId, viewOid);
		if (replace)
			recordDependencyOnCurrentExtension(&address, true);
		*need_update = replace;
		return address;
	}

	/* If a regular view exists, handle replacement or return its address */
	if (OidIsValid(viewOid))
	{
		if (replace)
		{
			ObjectAddress address;

			make_view_invalid(viewOid);
			ObjectAddressSet(address, RelationRelationId, viewOid);
			recordDependencyOnCurrentExtension(&address, true);
			*need_update = true;
			return address;
		}
		else
		{
			ObjectAddress address;

			ObjectAddressSet(address, RelationRelationId, viewOid);
			*need_update = false;
			return address;
		}
	}
	else
	{
		ObjectAddress address;

		/*
		 * Set up the parameters for the new placeholder view.
		 * Keys, inheritance, and constraints are not relevant for force views.
		 */
		createStmt->relation = relation;
		createStmt->tableElts = attrList;
		createStmt->inhRelations = NIL;
		createStmt->constraints = NIL;
		createStmt->options = options;
		createStmt->oncommit = ONCOMMIT_NOOP;
		createStmt->tablespacename = NULL;
		createStmt->if_not_exists = false;

		address = DefineRelation(createStmt, RELKIND_VIEW, InvalidOid, NULL, NULL);
		Assert(address.objectId != InvalidOid);
		*need_update = true;
		return address;
	}
}

/*
 * Verify that the columns associated with proposed new view definition match
 * the columns of the old view.  This is similar to equalRowTypes(), with code
 * added to generate specific complaints.  Also, we allow the new view to have
 * more columns than the old.
 */
static void
checkViewColumns(TupleDesc newdesc, TupleDesc olddesc)
{
	int			i;

	if (newdesc->natts < olddesc->natts)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
				 errmsg("cannot drop columns from view")));

	for (i = 0; i < olddesc->natts; i++)
	{
		Form_pg_attribute newattr = TupleDescAttr(newdesc, i);
		Form_pg_attribute oldattr = TupleDescAttr(olddesc, i);

		/* XXX msg not right, but we don't support DROP COL on view anyway */
		if (newattr->attisdropped != oldattr->attisdropped)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
					 errmsg("cannot drop columns from view")));

		if (strcmp(NameStr(newattr->attname), NameStr(oldattr->attname)) != 0)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
					 errmsg("cannot change name of view column \"%s\" to \"%s\"",
							NameStr(oldattr->attname),
							NameStr(newattr->attname)),
					 errhint("Use ALTER VIEW ... RENAME COLUMN ... to change name of view column instead.")));

		/*
		 * We cannot allow type, typmod, or collation to change, since these
		 * properties may be embedded in Vars of other views/rules referencing
		 * this one.  Other column attributes can be ignored.
		 */
		if (newattr->atttypid != oldattr->atttypid ||
			newattr->atttypmod != oldattr->atttypmod)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
					 errmsg("cannot change data type of view column \"%s\" from %s to %s",
							NameStr(oldattr->attname),
							format_type_with_typemod(oldattr->atttypid,
													 oldattr->atttypmod),
							format_type_with_typemod(newattr->atttypid,
													 newattr->atttypmod))));

		/*
		 * At this point, attcollations should be both valid or both invalid,
		 * so applying get_collation_name unconditionally should be fine.
		 */
		if (newattr->attcollation != oldattr->attcollation)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
					 errmsg("cannot change collation of view column \"%s\" from \"%s\" to \"%s\"",
							NameStr(oldattr->attname),
							get_collation_name(oldattr->attcollation),
							get_collation_name(newattr->attcollation))));
	}

	/*
	 * We ignore the constraint fields.  The new view desc can't have any
	 * constraints, and the only ones that could be on the old view are
	 * defaults, which we are happy to leave in place.
	 */
}

static void
DefineViewRules(Oid viewOid, Query *viewParse, bool replace)
{
	/*
	 * Set up the ON SELECT rule.  Since the query has already been through
	 * parse analysis, we use DefineQueryRewrite() directly.
	 */
	DefineQueryRewrite(pstrdup(ViewSelectRuleName),
					   viewOid,
					   NULL,
					   CMD_SELECT,
					   true,
					   replace,
					   list_make1(viewParse));

	/*
	 * Someday: automatic ON INSERT, etc
	 */
}

/*
 * DefineView
 *		Execute a CREATE VIEW command.
 */
ObjectAddress
DefineView(ViewStmt *stmt, const char *queryString,
		   int stmt_location, int stmt_len)
{
	RawStmt    *rawstmt;
	Query	   *viewParse;
	RangeVar   *view;
	ListCell   *cell;
	bool		check_option;
	bool		compile_failed = false;
	ObjectAddress address;
	ObjectAddress temp_object;
	Oid			replaced = InvalidOid;

	/* Columns that exist already can keep their types */
	if (stmt->replace && compatible_db == ORA_PARSER)
	{
		RangeVar   *name = copyObject(stmt->view);

		replaced = get_relname_relid(name->relname,
									 RangeVarGetCreationNamespace(name));
		if (OidIsValid(replaced) && get_rel_relkind(replaced) != RELKIND_VIEW)
			replaced = InvalidOid;
	}

	/*
	 * Run parse analysis to convert the raw parse tree to a Query.  Note this
	 * also acquires sufficient locks on the source table(s).
	 */
	rawstmt = makeNode(RawStmt);
	rawstmt->stmt = stmt->query;
	rawstmt->stmt_location = stmt_location;
	rawstmt->stmt_len = stmt_len;

	PG_TRY();
	{
		if (stmt->aliases == NIL)
			checkExpressionAliases(stmt->query, queryString);
		viewParse = parse_analyze_view(rawstmt, queryString, replaced);
		truncateExpressionNames(viewParse->targetList);
	}
	PG_CATCH();
	{
		if (ORA_PARSER == compatible_db && stmt->force)
		{
			compile_failed = true;
			FlushErrorState();
		}
		else
			PG_RE_THROW();
	}
	PG_END_TRY();


	/*
	 * When a force view fails to compile, handle the following scenarios:
	 *   1. If no view exists with the given name, create a placeholder entry
	 *      in pg_class and record the failed view's metadata in pg_force_view.
	 *   2. If a valid view already exists with the same name, do nothing unless
	 *      the replace option is specified; if replace is requested, overwrite
	 *      the existing view and mark the new force view as invalid.
	 *   3. If an invalid view exists with the same name, do nothing unless
	 *      the replace option is specified; if replace is requested, update
	 *      the metadata in pg_force_view for the new view definition.
	 */
	if (stmt->force && compile_failed)
	{
		bool	need_store;

		/* NOTE: The grammar does not prevent SELECT INTO in this case */
		view = copyObject(stmt->view);		/* avoid modifying the original command */

		/*
		 * Apply WITH READ ONLY to the placeholder's reloptions now, before
		 * CreateForceVirtualPlaceholder, so the option is stored even while
		 * the view is still invalid (the regular code path below does this
		 * after parse analysis succeeds, which never runs for force views).
		 *
		 * After FlushErrorState(), CurrentMemoryContext is ErrorContext, which
		 * will be reset by the subsequent elog(WARNING,...).  Allocate in
		 * TopTransactionContext so the new ListCell and its nodes survive that
		 * reset and remain valid when EventTriggerCollectSimpleCommand later
		 * calls copyObject(parsetree).
		 */
		if (stmt->readOnly)
		{
			MemoryContext savedcxt = MemoryContextSwitchTo(TopTransactionContext);

			stmt->options = lappend(stmt->options,
									makeDefElem("read_only",
												(Node *) makeBoolean(true), -1));
			MemoryContextSwitchTo(savedcxt);
		}

		address = CreateForceVirtualPlaceholder(view, stmt->replace, stmt->options, &need_store);

		CommandCounterIncrement();

		/* Insert or update the pg_force_view catalog as needed */
		if (need_store)
		{
			char	ident_case;

			if (exact_view_definitions)
				ident_case = IDENT_CASE_UNDEFINE;	/* see make_view_invalid() */
			else if (identifier_case_switch == NORMAL)
				ident_case = IDENT_CASE_NORMAL;
			else if (identifier_case_switch == INTERCHANGE)
				ident_case = IDENT_CASE_INTERCHANGE;
			else if (identifier_case_switch == LOWERCASE)
				ident_case = IDENT_CASE_LOWERCASE;
			else
			{
				/* This branch should not be reached unless identifier_case_switch is extended */
				ident_case = IDENT_CASE_UNDEFINE;	/* silence compiler warning */
				elog(ERROR, "Unexpected identifier_case_switch value");
			}

			StoreForceViewQuery(address.objectId, stmt->replace, ident_case, stmt->stmt_literal ? stmt->stmt_literal : queryString);
		}

		/* Oracle issues a warning in this situation */
		elog(WARNING, "View created with compilation errors");
		return address;
	}

	/*
	 * The grammar should ensure that the result is a single SELECT Query.
	 * However, it doesn't forbid SELECT INTO, so we have to check for that.
	 */
	if (!IsA(viewParse, Query))
		elog(ERROR, "unexpected parse analysis result");
	if (viewParse->utilityStmt != NULL &&
		IsA(viewParse->utilityStmt, CreateTableAsStmt))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("views must not contain SELECT INTO")));
	if (viewParse->commandType != CMD_SELECT)
		elog(ERROR, "unexpected parse analysis result");

	/*
	 * Check for unsupported cases.  These tests are redundant with ones in
	 * DefineQueryRewrite(), but that function will complain about a bogus ON
	 * SELECT rule, and we'd rather the message complain about a view.
	 */
	if (viewParse->hasModifyingCTE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("views must not contain data-modifying statements in WITH")));

	/*
	 * If the user specified the WITH CHECK OPTION, add it to the list of
	 * reloptions.
	 */
	if (stmt->withCheckOption == LOCAL_CHECK_OPTION)
		stmt->options = lappend(stmt->options,
								makeDefElem("check_option",
											(Node *) makeString("local"), -1));
	else if (stmt->withCheckOption == CASCADED_CHECK_OPTION)
		stmt->options = lappend(stmt->options,
								makeDefElem("check_option",
											(Node *) makeString("cascaded"), -1));

	/*
	 * If the user specified WITH READ ONLY, validate and record it.
	 * WITH READ ONLY is mutually exclusive with WITH CHECK OPTION.
	 */
	if (stmt->readOnly)
	{
		if (stmt->withCheckOption != NO_CHECK_OPTION)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("WITH READ ONLY and WITH CHECK OPTION are mutually exclusive")));
		stmt->options = lappend(stmt->options,
								makeDefElem("read_only",
											(Node *) makeBoolean(true), -1));
	}

	/*
	 * Check that the view is auto-updatable if WITH CHECK OPTION was
	 * specified.
	 */
	check_option = false;

	foreach(cell, stmt->options)
	{
		DefElem    *defel = (DefElem *) lfirst(cell);

		if (strcmp(defel->defname, "check_option") == 0)
			check_option = true;
	}

	/*
	 * If the check option is specified, look to see if the view is actually
	 * auto-updatable or not.
	 */
	if (check_option)
	{
		const char *view_updatable_error =
		view_query_is_auto_updatable(viewParse, true);

		if (view_updatable_error)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("WITH CHECK OPTION is supported only on automatically updatable views"),
					 errhint("%s", _(view_updatable_error))));
	}

	/*
	 * If a list of column names was given, run through and insert these into
	 * the actual query tree. - thomas 2000-03-08
	 */
	if (stmt->aliases != NIL)
	{
		ListCell   *alist_item = list_head(stmt->aliases);
		ListCell   *targetList;

		foreach(targetList, viewParse->targetList)
		{
			TargetEntry *te = lfirst_node(TargetEntry, targetList);

			/* junk columns don't get aliases */
			if (te->resjunk)
				continue;
			te->resname = pstrdup(strVal(lfirst(alist_item)));
			alist_item = lnext(stmt->aliases, alist_item);
			if (alist_item == NULL)
				break;			/* done assigning aliases */
		}

		if (alist_item != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("CREATE VIEW specifies more column "
							"names than columns")));
	}

	/* Unlogged views are not sensible. */
	if (stmt->view->relpersistence == RELPERSISTENCE_UNLOGGED)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("views cannot be unlogged because they do not have storage")));

	/*
	 * If the user didn't explicitly ask for a temporary view, check whether
	 * we need one implicitly.  We allow TEMP to be inserted automatically as
	 * long as the CREATE command is consistent with that --- no explicit
	 * schema name.
	 */
	view = copyObject(stmt->view);	/* don't corrupt original command */
	if (view->relpersistence == RELPERSISTENCE_PERMANENT
		&& query_uses_temp_object(viewParse, &temp_object))
	{
		view->relpersistence = RELPERSISTENCE_TEMP;
		ereport(NOTICE,
				(errmsg("view \"%s\" will be a temporary view",
						view->relname),
				 errdetail("It depends on temporary %s.",
						   getObjectDescription(&temp_object, false))));
	}

	/*
	 * Create the view relation
	 *
	 * NOTE: if it already exists and replace is false, the xact will be
	 * aborted.
	 */
	address = DefineVirtualRelation(view, viewParse->targetList,
									stmt->replace, stmt->options, viewParse);

	return address;
}

/*
 * Use the rules system to store the query for the view.
 */
void
StoreViewQuery(Oid viewOid, Query *viewParse, bool replace)
{
	/*
	 * Now create the rules associated with the view.
	 */
	DefineViewRules(viewOid, viewParse, replace);
}
/*
 * StoreForceViewQuery
 *
 * Save or update the SQL definition and identifier case for a force view in pg_force_view.
 * If the view already exists and 'replace' is true, update its metadata.
 */
void
StoreForceViewQuery(Oid viewOid, bool replace, char ident_case ,const char *queryString)
{
	Datum		values[Natts_pg_force_view];
	bool		nulls[Natts_pg_force_view];
	bool		replaces[Natts_pg_force_view];
	HeapTuple	tup,
				oldtup;
	Relation	pg_force_view_desc;

	MemSet(nulls, false, sizeof(nulls));

	values[Anum_pg_force_view_fvoid - 1] = ObjectIdGetDatum(viewOid);
	values[Anum_pg_force_view_ident_case - 1] = CharGetDatum(ident_case);
	values[Anum_pg_force_view_source - 1] = CStringGetTextDatum(queryString);

	/*
	 * Insert or update the pg_force_view catalog entry.
	 */
	pg_force_view_desc = table_open(ForceViewRelationId, RowExclusiveLock);

	/*
	 * Check if a tuple for this view already exists.
	 */
	oldtup = SearchSysCache1(FORCEVIEWOID, ObjectIdGetDatum(viewOid));

	if (HeapTupleIsValid(oldtup))
	{
		if (!replace)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_OBJECT),
					 errmsg("force view \"%s\" already exists",
							get_rel_name(viewOid))));

		MemSet(replaces, false, sizeof(replaces));
		replaces[Anum_pg_force_view_source - 1] = true;
		replaces[Anum_pg_force_view_ident_case - 1] = true;

		tup = heap_modify_tuple(oldtup, RelationGetDescr(pg_force_view_desc),
								values, nulls, replaces);

		CatalogTupleUpdate(pg_force_view_desc, &tup->t_self, tup);

		ReleaseSysCache(oldtup);
	}
	else
	{
		tup = heap_form_tuple(pg_force_view_desc->rd_att, values, nulls);
		CatalogTupleInsert(pg_force_view_desc, tup);
	}

	heap_freetuple(tup);
	table_close(pg_force_view_desc, RowExclusiveLock);
}

/*
 * DeleteForceView
 *
 * Remove the pg_force_view entry for the given OID, if it exists.
 */
void
DeleteForceView(Oid forceviewid)
{
	Relation	force_view_rel;
	HeapTuple	tup;

	force_view_rel = table_open(ForceViewRelationId, RowExclusiveLock);

	tup = SearchSysCache1(FORCEVIEWOID, ObjectIdGetDatum(forceviewid));

	#if 0
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for force view %u", forceviewid);
	#endif

	if (!HeapTupleIsValid(tup))
	{
		table_close(force_view_rel, RowExclusiveLock);
		return;	
	}

	CatalogTupleDelete(force_view_rel, &tup->t_self);
	ReleaseSysCache(tup);
	table_close(force_view_rel, RowExclusiveLock);
}

/*
 * rel_is_force_view
 *
 *		Given an OID checks whether a relation is a force view.
 */
bool
rel_is_force_view(Oid relid)
{
	if (IsUnderPostmaster &&
		get_rel_relkind(relid) == RELKIND_VIEW)
	{
		HeapTuple	tuple;

		tuple = SearchSysCache2(RULERELNAME, ObjectIdGetDatum(relid), CStringGetDatum("_RETURN"));
		if (HeapTupleIsValid(tuple))
		{
			ReleaseSysCache(tuple);
			return false;
		}
		else
			return true;
	}
	else
		return false;
}

/*
 * Parse the stored text of a force view.  Quoted names mean what they meant
 * when the text was stored.
 */
static ViewStmt *
parse_force_view_def(Oid viewoid, const char *source, char ident_case)
{
	volatile int save_case_switch = identifier_case_switch;
	List	   *volatile parsetree_list = NIL;
	Node	   *stmt;

	PG_TRY();
	{
		identifier_case_switch =
			ident_case == IDENT_CASE_INTERCHANGE ? INTERCHANGE :
			ident_case == IDENT_CASE_LOWERCASE ? LOWERCASE : NORMAL;
		parsetree_list = ora_raw_parser(source, RAW_PARSE_DEFAULT, true);
	}
	PG_FINALLY();
	{
		identifier_case_switch = save_case_switch;
	}
	PG_END_TRY();

	if (list_length(parsetree_list) != 1)
		elog(ERROR, "The definition of force view is wrong");
	stmt = linitial_node(RawStmt, parsetree_list)->stmt;
	if (!IsA(stmt, ViewStmt))
		elog(ERROR, "force view %u compile fail due to metadata wrong", viewoid);
	return (ViewStmt *) stmt;
}

/*
 * Skip spaces and comments
 */
static const char *
skip_spaces(const char *p)
{
	for (;;)
	{
		if (scanner_isspace(*p))
			p++;
		else if (p[0] == '-' && p[1] == '-')
			p += strcspn(p, "\n\r");
		else if (p[0] == '/' && p[1] == '*')
		{
			const char *end = strstr(p + 2, "*/");

			if (end == NULL)
				return p;
			p = end + 2;
		}
		else
			return p;
	}
}

/*
 * Skip a name with or without quotes
 */
static const char *
skip_name(const char *p)
{
	if (*p != '"')
	{
		while (IS_HIGHBIT_SET(*p) || isalnum((unsigned char) *p) ||
			   *p == '_' || *p == '$' || *p == '#')
			p++;
		return p;
	}
	for (p++; *p != '\0'; p++)
	{
		if (*p == '"' && *++p != '"')
			break;
	}
	return p;
}

/*
 * Append a name in quotes, in such a way that it is read back as the same with
 * this setting of ivorysql.identifier_case_switch.
 */
static void
append_name_for_case(StringInfo buf, const char *name, char ident_case)
{
	char	   *lower = asc_tolower(name, strlen(name));
	char	   *upper = asc_toupper(name, strlen(name));

	if (ident_case == IDENT_CASE_INTERCHANGE)
	{
		if (strcmp(name, lower) == 0)
			name = upper;
		else if (strcmp(name, upper) == 0)
			name = lower;
	}
	appendStringInfoChar(buf, '"');
	for (; *name != '\0'; name++)
	{
		if (*name == '"')
			appendStringInfoChar(buf, '"');
		appendStringInfoChar(buf, *name);
	}
	appendStringInfoChar(buf, '"');
}

/*
 * get_force_view_def
 *
 * Retrieve the SQL definition of a force view.  This is the text as it was
 * stored, but with the schema and the name that the view has now.
 */
char *
get_force_view_def(Oid viewoid)
{
	HeapTuple	tup;
	Datum		view_source;
	bool		isnull;
	char	   *source;
	char	   *nspname = get_namespace_name(get_rel_namespace(viewoid));
	char	   *relname = get_rel_name(viewoid);
	char		ident_case;
	RangeVar   *view;
	const char *start;
	const char *end;
	StringInfoData buf;

	tup = SearchSysCache1(FORCEVIEWOID, ObjectIdGetDatum(viewoid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for force view %u", viewoid);

	view_source = SysCacheGetAttr(FORCEVIEWOID, tup,
									 Anum_pg_force_view_source,
									 &isnull);
	if (isnull)
		elog(ERROR, "the definition of force view %u is lost", viewoid);

	source = TextDatumGetCString(view_source);
	ident_case = ((Form_pg_force_view) GETSTRUCT(tup))->ident_case;
	ReleaseSysCache(tup);

	view = parse_force_view_def(viewoid, source, ident_case)->view;
	if (nspname == NULL || relname == NULL ||
		(strcmp(view->relname, relname) == 0 &&
		 (view->schemaname == NULL || strcmp(view->schemaname, nspname) == 0)))
		return source;

	/* The view or its schema has another name now, or it was moved */
	if (view->location < 0 || view->location > strlen(source))
		return source;
	start = source + view->location;
	end = skip_name(start);
	while (*skip_spaces(end) == '.')
		end = skip_name(skip_spaces(skip_spaces(end) + 1));

	initStringInfo(&buf);
	appendBinaryStringInfo(&buf, source, start - source);
	append_name_for_case(&buf, nspname, ident_case);
	appendStringInfoChar(&buf, '.');
	append_name_for_case(&buf, relname, ident_case);
	appendStringInfoString(&buf, end);
	return buf.data;
}

/*
 * compile_force_view_internal
 *
 * Analyze the query of an invalid view, and make the view valid.  Raises an
 * error if that is impossible.  "analyzed" is set as soon as the query is known
 * to be valid.
 */
static void
compile_force_view_internal(ViewStmt *stmt, const char *queryString, Oid viewoid,
							volatile bool *analyzed)
{
	RawStmt    *rawstmt;
	Query	   *viewParse;
	ListCell   *cell;
	bool		check_option;
	ObjectAddress temp_object;

	/*
	 * Parse the SQL statement and analyze it.
	 */
	rawstmt = makeNode(RawStmt);
	rawstmt->stmt = stmt->query;
	rawstmt->stmt_location = 0;
	rawstmt->stmt_len = 0;

	if (stmt->aliases == NIL)
		checkExpressionAliases(stmt->query, queryString);
	viewParse = parse_analyze_view(rawstmt, queryString, viewoid);
	truncateExpressionNames(viewParse->targetList);

	/*
	 * Ensure the result is a valid SELECT query for a view.
	 */
	if (!IsA(viewParse, Query))
		elog(ERROR, "unexpected parse analysis result");
	if (viewParse->utilityStmt != NULL &&
		IsA(viewParse->utilityStmt, CreateTableAsStmt))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("views must not contain SELECT INTO")));
	if (viewParse->commandType != CMD_SELECT)
		elog(ERROR, "unexpected parse analysis result");

	/*
	 * Disallow modifying CTEs in views.
	 */
	if (viewParse->hasModifyingCTE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("views must not contain data-modifying statements in WITH")));

	/*
	 * Add WITH CHECK OPTION if requested.
	 */
	if (stmt->withCheckOption == LOCAL_CHECK_OPTION)
		stmt->options = lappend(stmt->options,
								makeDefElem("check_option",
											(Node *) makeString("local"), -1));
	else if (stmt->withCheckOption == CASCADED_CHECK_OPTION)
		stmt->options = lappend(stmt->options,
								makeDefElem("check_option",
											(Node *) makeString("cascaded"), -1));

	/*
	 * Add WITH READ ONLY if requested (Oracle compat).
	 * WITH READ ONLY is mutually exclusive with WITH CHECK OPTION.
	 */
	if (stmt->readOnly)
	{
		if (stmt->withCheckOption != NO_CHECK_OPTION)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("WITH READ ONLY and WITH CHECK OPTION are mutually exclusive")));
		stmt->options = lappend(stmt->options,
								makeDefElem("read_only",
											(Node *) makeBoolean(true), -1));
	}

	/*
	 * Validate auto-updatability if WITH CHECK OPTION is present.
	 */
	check_option = false;

	foreach(cell, stmt->options)
	{
		DefElem    *defel = (DefElem *) lfirst(cell);

		if (strcmp(defel->defname, "check_option") == 0)
			check_option = true;
	}

	if (check_option)
	{
		const char *view_updatable_error =
		view_query_is_auto_updatable(viewParse, true);

		if (view_updatable_error)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("WITH CHECK OPTION is supported only on automatically updatable views"),
					 errhint("%s", _(view_updatable_error))));
	}

	/*
	 * Assign column aliases if provided.
	 */
	if (stmt->aliases != NIL)
	{
		ListCell   *alist_item = list_head(stmt->aliases);
		ListCell   *targetList;

		foreach(targetList, viewParse->targetList)
		{
			TargetEntry *te = lfirst_node(TargetEntry, targetList);

			/* junk columns don't get aliases */
			if (te->resjunk)
				continue;
			te->resname = pstrdup(strVal(lfirst(alist_item)));
			alist_item = lnext(stmt->aliases, alist_item);
			if (alist_item == NULL)
				break;			/* done assigning aliases */
		}

		if (alist_item != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("CREATE VIEW specifies more column "
							"names than columns")));
	}

	/* Disallow unlogged and global temp views. */
	if (stmt->view->relpersistence == RELPERSISTENCE_UNLOGGED)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("views cannot be unlogged because they do not have storage")));

	/*
	 * A permanent view can't depend on the temporary objects of the session
	 * that happens to compile it.
	 */
	if (!isTempNamespace(get_rel_namespace(viewoid)) &&
		query_uses_temp_object(viewParse, &temp_object))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
				 errmsg("view \"%s\" cannot depend on temporary %s",
						get_rel_name(viewoid),
						getObjectDescription(&temp_object, false))));
	*analyzed = true;

	make_view_valid(viewParse->targetList, viewoid, stmt->options, viewParse);
}

/*
 * Set what matters for reading and writing the definition of a view: always the
 * same for a text that the server writes, otherwise only what the current
 * session has chosen for itself.  The caller undoes this.
 */
static void
set_view_settings(bool exact)
{
	for (int i = 0; i < lengthof(view_settings); i++)
	{
		const char *value = view_settings[i].exact;

		if (!exact)
		{
			struct config_generic *conf =
				find_option(view_settings[i].name, false, false, ERROR);

			if (conf->source <= PGC_S_DATABASE)
				continue;
			value = conf->reset_source <= PGC_S_DATABASE ? NULL :
				view_settings[i].other;
		}
		(void) set_config_option(view_settings[i].name, value,
								 PGC_USERSET, PGC_S_SESSION,
								 GUC_ACTION_SAVE, true, 0, false);
	}
}

/*
 * Compile the view from its stored text, which raises an error if that is
 * impossible.  "analyzed" is set as soon as the query is known to be valid.
 */
static void
compile_stored_view(Oid viewoid, bool for_owner, volatile bool *analyzed)
{
	bool		isnull;
	char	   *source;
	Datum		view_source;
	ViewStmt   *stmt;
	HeapTuple	tup;
	char		ident_case;

	/* Fetch the stored SQL for the force view. */
	tup = SearchSysCache1(FORCEVIEWOID, ObjectIdGetDatum(viewoid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for force view %u", viewoid);

	view_source = SysCacheGetAttr(FORCEVIEWOID, tup,
								  Anum_pg_force_view_source,
								  &isnull);
	if (isnull)
		elog(ERROR, "the definition of force view %u is lost", viewoid);

	source = TextDatumGetCString(view_source);
	ident_case = ((Form_pg_force_view) GETSTRUCT(tup))->ident_case;
	ReleaseSysCache(tup);

	if (ident_case == IDENT_CASE_UNDEFINE)
		set_view_settings(true);
	else if (for_owner)
		set_view_settings(false);

	stmt = parse_force_view_def(viewoid, source, ident_case);

	/* If it is the definition of a view that became invalid, keep its options */
	if (ident_case == IDENT_CASE_UNDEFINE)
		stmt->options = get_view_options(viewoid);

	compile_force_view_internal(stmt, source, viewoid, analyzed);
	pfree(source);
}

/*
 * compile_force_view
 *
 * Try to compile an invalid view from its stored definition.
 * Returns true if it is valid now, false if its definition has errors.
 *
 * The view belongs to its owner, and who compiles it may just have the
 * privilege to select from it, see compile_view_for_use().  So this runs with
 * the rights of the owner, and nothing in the session of the user may have an
 * influence on the result: names are looked up as in a routine in the schema of
 * the view, and not in the user's search_path, and the settings are not the
 * user's.  If the owner does it, search_path and the settings apply, as for
 * CREATE VIEW.
 *
 * It is a subtransaction, so that nothing is left of a failed attempt.
 */
bool
compile_force_view(Oid viewoid)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	RoutineSchemaFrame frame;
	CompilingView current;
	Oid			save_userid;
	int			save_sec_context;
	volatile bool analyzed = false;
	volatile bool in_schema = false;
	volatile bool result = false;

	for (CompilingView *v = compiling_view; v != NULL; v = v->previous)
	{
		/* it depends on itself */
		if (v->viewoid == viewoid)
			return false;
	}

	PreventCommandDuringRecovery("ALTER VIEW COMPILE");
	PreventCommandIfParallelMode("ALTER VIEW COMPILE");

	GetUserIdAndSecContext(&save_userid, &save_sec_context);
	current.viewoid = viewoid;
	current.previous = compiling_view;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcontext);

	PG_TRY();
	{
		HeapTuple	tuple;
		int			nestlevel;

		/*
		 * Somebody else may be compiling it, so look again after we have the
		 * lock.  If the view is gone, the caller will find out.
		 */
		LockRelationOid(viewoid, AccessExclusiveLock);
		tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(viewoid));
		if (HeapTupleIsValid(tuple))
		{
			Oid			owner = ((Form_pg_class) GETSTRUCT(tuple))->relowner;
			Oid			nsp = ((Form_pg_class) GETSTRUCT(tuple))->relnamespace;

			ReleaseSysCache(tuple);
			if (rel_is_force_view(viewoid))
			{
				/*
				 * In a routine with the rights of the owner, the settings are
				 * still those of its caller.  A command such as REFRESH
				 * MATERIALIZED VIEW has a search_path of its own.
				 */
				current.for_owner = owner != save_userid ||
					save_userid != GetOuterUserId() ||
					save_sec_context != 0 ||
					(compiling_view != NULL && compiling_view->for_owner);

				nestlevel = NewGUCNestLevel();
				if (current.for_owner)
				{
					SetUserIdAndSecContext(owner,
										   save_sec_context |
										   SECURITY_LOCAL_USERID_CHANGE |
										   SECURITY_RESTRICTED_OPERATION);
					EnterRoutineSchema(&frame, nsp);
					in_schema = true;
				}
				compiling_view = &current;

				compile_stored_view(viewoid, current.for_owner, &analyzed);

				compiling_view = current.previous;
				if (in_schema)
				{
					LeaveRoutineSchema(&frame);
					in_schema = false;
				}
				AtEOXact_GUC(false, nestlevel);
				SetUserIdAndSecContext(save_userid, save_sec_context);
			}
		}

		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;
		result = true;
	}
	PG_CATCH();
	{
		ErrorData  *edata;
		int			category;

		compiling_view = current.previous;
		if (in_schema)
			LeaveRoutineSchema(&frame);

		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();

		/* This also restores the user and the settings */
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;

		/*
		 * These say nothing about the definition of the view.  Otherwise, only
		 * the owner gets to know what is wrong with it.
		 */
		category = ERRCODE_TO_CATEGORY(edata->sqlerrcode);
		if (category == ERRCODE_OPERATOR_INTERVENTION ||
			category == ERRCODE_TRANSACTION_ROLLBACK ||
			category == ERRCODE_INSUFFICIENT_RESOURCES ||
			edata->sqlerrcode == ERRCODE_LOCK_NOT_AVAILABLE ||
			(analyzed && !current.for_owner))
			ReThrowError(edata);
		FreeErrorData(edata);
	}
	PG_END_TRY();

	return result;
}

/*
 * May this user have the view compiled?  As in Oracle, a privilege on the view
 * is enough for that, also if it is for a column.
 */
static bool
may_compile_view(Oid viewoid, Oid userid)
{
	HeapTuple	tuple;
	int			natts;
	Oid			owner;

	if (pg_class_aclmask(viewoid, userid,
						 ACL_SELECT | ACL_INSERT | ACL_UPDATE | ACL_DELETE,
						 ACLMASK_ANY) != 0 ||
		object_ownercheck(RelationRelationId, viewoid, userid))
		return true;

	/* The columns are hidden now, see hide_view_columns() */
	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(viewoid));
	if (!HeapTupleIsValid(tuple))
		return false;
	natts = ((Form_pg_class) GETSTRUCT(tuple))->relnatts;
	owner = ((Form_pg_class) GETSTRUCT(tuple))->relowner;
	ReleaseSysCache(tuple);
	for (AttrNumber attno = 1; attno <= natts; attno++)
	{
		bool		granted = false;
		Datum		acl;
		bool		isnull;

		tuple = SearchSysCache2(ATTNUM, ObjectIdGetDatum(viewoid),
								Int16GetDatum(attno));
		if (!HeapTupleIsValid(tuple))
			continue;
		acl = SysCacheGetAttr(ATTNUM, tuple, Anum_pg_attribute_attacl, &isnull);
		if (!isnull)
			granted = aclmask(DatumGetAclP(acl), userid, owner,
							  ACL_SELECT | ACL_INSERT | ACL_UPDATE,
							  ACLMASK_ANY) != 0;
		ReleaseSysCache(tuple);
		if (granted)
			return true;
	}
	return false;
}

/*
 * compile_view_for_use
 *
 * A query uses this view with the privileges of this user, so compile it if it
 * is invalid.  Without a privilege on the view, this raises the same error as
 * for a valid view, before any lock is taken that would be in the way of others.
 */
void
compile_view_for_use(Oid viewoid, Oid userid)
{
	char	   *nspname = get_namespace_name(get_rel_namespace(viewoid));
	char	   *viewname = get_rel_name(viewoid);

	if (viewname == NULL)
		return;					/* it was dropped, which the caller finds out */

	if (!may_compile_view(viewoid, userid))
		aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_VIEW, viewname);

	if (!compile_force_view(viewoid))
		ereport(ERROR,
				(ora_errcode(-4063),
				 errmsg("ORA-04063: view \"%s.%s\" has errors",
						nspname, viewname)));
}

/*
 * compile_view_for_type
 *
 * A %TYPE or %ROWTYPE refers to this relation.  If it is an invalid view, try to
 * compile it.  If that isn't possible, the caller finds no column.
 */
void
compile_view_for_type(Oid relid)
{
	if (compatible_db == ORA_PARSER && !no_view_compilation &&
		!XactReadOnly && !IsInParallelMode() &&
		!RecoveryInProgress() && OidIsValid(relid) &&
		get_rel_relkind(relid) == RELKIND_VIEW && rel_is_force_view(relid) &&
		may_compile_view(relid, GetUserId()))
		(void) compile_force_view(relid);
}

/*
 * Delete what pg_depend knows about the columns of a view, such as their types.
 * The dependencies of the view itself, such as its schema, are kept.
 */
static void
delete_column_dependencies(Oid viewid)
{
	Relation	depRel;
	ScanKeyData key[2];
	SysScanDesc scan;
	HeapTuple	tup;

	depRel = table_open(DependRelationId, RowExclusiveLock);

	ScanKeyInit(&key[0],
				Anum_pg_depend_classid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(RelationRelationId));
	ScanKeyInit(&key[1],
				Anum_pg_depend_objid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(viewid));
	scan = systable_beginscan(depRel, DependDependerIndexId, true,
							  NULL, 2, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		if (((Form_pg_depend) GETSTRUCT(tup))->objsubid != 0)
			CatalogTupleDelete(depRel, &tup->t_self);
	}
	systable_endscan(scan);

	table_close(depRel, RowExclusiveLock);
}

/*
 * Mark the columns of a view as dropped.  Nobody sees them any more, but their
 * privileges, default values, comments and security labels are kept.  GRANT,
 * REVOKE and a change of the owner take them into account, see aclchk.c and
 * change_owner_fix_column_acls().
 */
static void
hide_view_columns(Oid viewid)
{
	Relation	attrel;
	ScanKeyData key[1];
	SysScanDesc scan;
	HeapTuple	tup;

	attrel = table_open(AttributeRelationId, RowExclusiveLock);
	ScanKeyInit(&key[0],
				Anum_pg_attribute_attrelid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(viewid));
	scan = systable_beginscan(attrel, AttributeRelidNumIndexId, true,
							  NULL, 1, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_attribute att;

		tup = heap_copytuple(tup);
		att = (Form_pg_attribute) GETSTRUCT(tup);
		att->attisdropped = true;
		att->atthasdef = false;
		CatalogTupleUpdate(attrel, &tup->t_self, tup);
		heap_freetuple(tup);
	}
	systable_endscan(scan);
	table_close(attrel, RowExclusiveLock);
}

/*
 * Get the security labels of a column, and delete them.
 */
static void
take_column_labels(Oid viewid, InvalidViewColumn *column)
{
	Relation	labelrel;
	ScanKeyData key[3];
	SysScanDesc scan;
	HeapTuple	tup;

	labelrel = table_open(SecLabelRelationId, RowExclusiveLock);
	ScanKeyInit(&key[0],
				Anum_pg_seclabel_objoid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(viewid));
	ScanKeyInit(&key[1],
				Anum_pg_seclabel_classoid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(RelationRelationId));
	ScanKeyInit(&key[2],
				Anum_pg_seclabel_objsubid,
				BTEqualStrategyNumber, F_INT4EQ,
				Int32GetDatum(column->attnum));
	scan = systable_beginscan(labelrel, SecLabelObjectIndexId, true,
							  NULL, 3, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		bool		isnull;
		Datum		datum;

		datum = heap_getattr(tup, Anum_pg_seclabel_provider,
							 RelationGetDescr(labelrel), &isnull);
		column->providers = lappend(column->providers,
									TextDatumGetCString(datum));
		datum = heap_getattr(tup, Anum_pg_seclabel_label,
							 RelationGetDescr(labelrel), &isnull);
		column->labels = lappend(column->labels, TextDatumGetCString(datum));
		CatalogTupleDelete(labelrel, &tup->t_self);
	}
	systable_endscan(scan);
	table_close(labelrel, RowExclusiveLock);
}

/*
 * Get what belongs to the columns that the view had before it became invalid,
 * and remove the columns.  Returns a list of InvalidViewColumn.
 */
static List *
take_hidden_columns(Relation rel)
{
	Oid			viewid = RelationGetRelid(rel);
	TupleDesc	tupdesc = RelationGetDescr(rel);
	List	   *result = NIL;
	Relation	classrel;
	HeapTuple	tup;

	if (tupdesc->natts == 0)
		return NIL;

	for (AttrNumber attnum = 1; attnum <= tupdesc->natts; attnum++)
	{
		InvalidViewColumn *column = palloc0_object(InvalidViewColumn);
		Oid			defoid;
		Datum		acl;
		bool		isnull;

		column->name = pstrdup(NameStr(TupleDescAttr(tupdesc, attnum - 1)->attname));
		column->attnum = attnum;

		tup = SearchSysCache2(ATTNUM, ObjectIdGetDatum(viewid),
							  Int16GetDatum(attnum));
		if (!HeapTupleIsValid(tup))
			elog(ERROR, "cache lookup failed for attribute %d of relation %u",
				 attnum, viewid);
		acl = SysCacheGetAttr(ATTNUM, tup, Anum_pg_attribute_attacl, &isnull);
		if (!isnull)
		{
			Oid		   *members;
			int			nmembers;

			column->acl = DatumGetAclPCopy(acl);
			nmembers = aclmembers(column->acl, &members);
			updateAclDependencies(RelationRelationId, viewid, attnum,
								  rel->rd_rel->relowner,
								  nmembers, members, 0, NULL);
		}
		ReleaseSysCache(tup);

		defoid = GetAttrDefaultOid(viewid, attnum);
		if (OidIsValid(defoid))
		{
			Relation	defrel = table_open(AttrDefaultRelationId, AccessShareLock);
			ScanKeyData key[1];
			SysScanDesc scan;

			ScanKeyInit(&key[0],
						Anum_pg_attrdef_oid,
						BTEqualStrategyNumber, F_OIDEQ,
						ObjectIdGetDatum(defoid));
			scan = systable_beginscan(defrel, AttrDefaultOidIndexId, true,
									  NULL, 1, key);
			tup = systable_getnext(scan);
			if (HeapTupleIsValid(tup))
			{
				Datum		bin = heap_getattr(tup, Anum_pg_attrdef_adbin,
											   RelationGetDescr(defrel), &isnull);

				if (!isnull)
					column->default_expr = stringToNode(TextDatumGetCString(bin));
			}
			systable_endscan(scan);
			table_close(defrel, AccessShareLock);
			RemoveAttrDefault(viewid, attnum, DROP_RESTRICT, false, true);
		}

		column->comment = GetComment(viewid, RelationRelationId, attnum);
		if (column->comment != NULL)
			DeleteComments(viewid, RelationRelationId, attnum);
		take_column_labels(viewid, column);

		result = lappend(result, column);
	}

	CommandCounterIncrement();
	DeleteAttributeTuples(viewid);

	classrel = table_open(RelationRelationId, RowExclusiveLock);
	tup = SearchSysCacheCopy1(RELOID, ObjectIdGetDatum(viewid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for relation %u", viewid);
	((Form_pg_class) GETSTRUCT(tup))->relnatts = 0;
	CatalogTupleUpdate(classrel, &tup->t_self, tup);
	heap_freetuple(tup);
	table_close(classrel, RowExclusiveLock);

	CommandCounterIncrement();
	return result;
}

/*
 * Give the columns of a view that is valid again what the columns with the
 * same names had before.
 */
static void
restore_view_columns(Oid viewid, List *columns)
{
	Relation	rel;
	Relation	attrel;

	if (columns == NIL)
		return;

	rel = relation_open(viewid, NoLock);
	attrel = table_open(AttributeRelationId, RowExclusiveLock);

	foreach_ptr(InvalidViewColumn, column, columns)
	{
		AttrNumber	attnum = get_attnum(viewid, column->name);
		ListCell   *lc1;
		ListCell   *lc2;

		if (attnum == InvalidAttrNumber)
			continue;

		if (column->acl != NULL)
		{
			Datum		values[Natts_pg_attribute] = {0};
			bool		nulls[Natts_pg_attribute] = {0};
			bool		replaces[Natts_pg_attribute] = {0};
			HeapTuple	tup;
			HeapTuple	newtup;
			Oid		   *members;
			int			nmembers;

			tup = SearchSysCache2(ATTNUM, ObjectIdGetDatum(viewid),
								  Int16GetDatum(attnum));
			if (!HeapTupleIsValid(tup))
				elog(ERROR, "cache lookup failed for attribute %d of relation %u",
					 attnum, viewid);
			values[Anum_pg_attribute_attacl - 1] = PointerGetDatum(column->acl);
			replaces[Anum_pg_attribute_attacl - 1] = true;
			newtup = heap_modify_tuple(tup, RelationGetDescr(attrel),
									   values, nulls, replaces);
			CatalogTupleUpdate(attrel, &newtup->t_self, newtup);
			heap_freetuple(newtup);
			ReleaseSysCache(tup);

			nmembers = aclmembers(column->acl, &members);
			updateAclDependencies(RelationRelationId, viewid, attnum,
								  rel->rd_rel->relowner,
								  0, NULL, nmembers, members);
			CommandCounterIncrement();
		}

		if (column->default_expr != NULL)
		{
			Form_pg_attribute att = TupleDescAttr(RelationGetDescr(rel), attnum - 1);
			Node	   *expr;

			/* the type may be another one now */
			expr = coerce_to_target_type(NULL, column->default_expr,
										 exprType(column->default_expr),
										 att->atttypid, att->atttypmod,
										 COERCION_ASSIGNMENT,
										 COERCE_IMPLICIT_CAST, -1);
			if (expr == NULL)
				ereport(WARNING,
						(errcode(ERRCODE_DATATYPE_MISMATCH),
						 errmsg("default for column \"%s\" of view \"%s\" is removed, because it cannot be cast to type %s",
								column->name, RelationGetRelationName(rel),
								format_type_be(att->atttypid))));
			else
			{
				StoreAttrDefault(rel, attnum, expr, true);
				CommandCounterIncrement();
			}
		}

		if (column->comment != NULL)
			CreateComments(viewid, RelationRelationId, attnum, column->comment);

		forboth(lc1, column->providers, lc2, column->labels)
		{
			ObjectAddress address;

			ObjectAddressSubSet(address, RelationRelationId, viewid, attnum);
			SetSecurityLabel(&address, lfirst(lc1), lfirst(lc2));
		}
	}

	table_close(attrel, RowExclusiveLock);
	relation_close(rel, NoLock);
}

/*
 * Get the options of a view, such as security_invoker.  Those for WITH CHECK
 * OPTION and WITH READ ONLY are among them.
 */
static List *
get_view_options(Oid viewid)
{
	HeapTuple	tuple;
	Datum		reloptions;
	bool		isnull;
	List	   *result = NIL;

	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(viewid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for relation %u", viewid);
	reloptions = SysCacheGetAttr(RELOID, tuple, Anum_pg_class_reloptions,
								 &isnull);
	if (!isnull)
		result = untransformRelOptions(reloptions);
	ReleaseSysCache(tuple);
	return result;
}

/*
 * Append these options to a CREATE VIEW command
 */
static void
append_view_options(StringInfo buf, Oid viewid)
{
	const char *separator = " WITH (";
	List	   *options = get_view_options(viewid);

	foreach_node(DefElem, option, options)
	{
		appendStringInfo(buf, "%s%s = %s", separator,
						 quote_identifier(option->defname),
						 quote_literal_cstr(defGetString(option)));
		separator = ", ";
	}
	if (options != NIL)
		appendStringInfoChar(buf, ')');
}

/*
 * Find the views and materialized views with a query that uses this view or
 * table.  Each is returned once.
 */
static List *
find_dependent_views(Oid relid)
{
	List	   *result = NIL;
	Relation	depRel;
	ScanKeyData key[2];
	SysScanDesc scan;
	HeapTuple	tup;

	depRel = table_open(DependRelationId, AccessShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_depend_refclassid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(RelationRelationId));
	ScanKeyInit(&key[1],
				Anum_pg_depend_refobjid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(relid));
	scan = systable_beginscan(depRel, DependReferenceIndexId, true,
							  NULL, 2, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_depend dep = (Form_pg_depend) GETSTRUCT(tup);
		Oid			viewid;

		if (dep->classid != RewriteRelationId)
			continue;
		viewid = get_select_rule_relation(dep->objid);
		if (OidIsValid(viewid) && viewid != relid)
			result = list_append_unique_oid(result, viewid);
	}
	systable_endscan(scan);
	table_close(depRel, AccessShareLock);
	return result;
}

/*
 * If the rule is the query of a view or a materialized view, return the OID of
 * that, otherwise InvalidOid.
 */
static Oid
get_select_rule_relation(Oid ruleid)
{
	Oid			result = InvalidOid;
	Relation	ruleRel;
	ScanKeyData key[1];
	SysScanDesc scan;
	HeapTuple	tup;

	ruleRel = table_open(RewriteRelationId, AccessShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_rewrite_oid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(ruleid));
	scan = systable_beginscan(ruleRel, RewriteOidIndexId, true,
							  NULL, 1, key);
	tup = systable_getnext(scan);
	if (HeapTupleIsValid(tup) &&
		strcmp(NameStr(((Form_pg_rewrite) GETSTRUCT(tup))->rulename),
			   ViewSelectRuleName) == 0)
		result = ((Form_pg_rewrite) GETSTRUCT(tup))->ev_class;
	systable_endscan(scan);
	table_close(ruleRel, AccessShareLock);
	return result;
}

/*
 * The type of something that this view uses is about to change.  A materialized
 * view has stored values of the old type, so that isn't possible if there is
 * one that depends on the view.
 */
static void
check_no_dependent_matview(Oid viewid)
{
	check_stack_depth();

	foreach_oid(depid, find_dependent_views(viewid))
	{
		if (get_rel_relkind(depid) == RELKIND_MATVIEW)
		{
			ObjectAddress matview;
			ObjectAddress view;

			ObjectAddressSet(matview, RelationRelationId, depid);
			ObjectAddressSet(view, RelationRelationId, viewid);
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot alter type of a column used by a view or rule"),
					 errdetail("%s depends on %s.",
							   getObjectDescription(&matview, false),
							   getObjectDescription(&view, false))));
		}
		check_no_dependent_matview(depid);
	}
}

/*
 * Does a materialized view depend on this view, directly or through others?
 */
static bool
has_dependent_matview(Oid viewid)
{
	check_stack_depth();

	foreach_oid(depid, find_dependent_views(viewid))
	{
		if (get_rel_relkind(depid) == RELKIND_MATVIEW ||
			has_dependent_matview(depid))
			return true;
	}
	return false;
}

/*
 * invalidate_view_of_rule
 *
 * The type of a column or function that this rule uses is about to change.  If
 * it is the query of a view, make the view invalid, and all views that depend
 * on it.  Returns false if it is another rule, or the query of a materialized
 * view.
 */
bool
invalidate_view_of_rule(Oid ruleid)
{
	Oid			viewid = get_select_rule_relation(ruleid);

	if (!OidIsValid(viewid))
	{
		/*
		 * If the rule is gone, its view has become invalid together with
		 * another one.
		 */
		ObjectAddress rule;

		ObjectAddressSet(rule, RewriteRelationId, ruleid);
		return getObjectDescription(&rule, true) == NULL;
	}
	if (get_rel_relkind(viewid) != RELKIND_VIEW)
		return false;

	check_no_dependent_matview(viewid);
	make_view_invalid(viewid);
	return true;
}

/*
 * Find the rules that call this function, or one of this package
 */
static List *
find_rules_of_routine(Oid classid, Oid objid)
{
	List	   *rules = NIL;
	Relation	depRel;
	ScanKeyData key[2];
	SysScanDesc scan;
	HeapTuple	tup;

	depRel = table_open(DependRelationId, AccessShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_depend_refclassid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(classid));
	ScanKeyInit(&key[1],
				Anum_pg_depend_refobjid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(objid));
	scan = systable_beginscan(depRel, DependReferenceIndexId, true,
							  NULL, 2, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_depend dep = (Form_pg_depend) GETSTRUCT(tup);

		if (dep->classid == RewriteRelationId)
			rules = list_append_unique_oid(rules, dep->objid);
	}
	systable_endscan(scan);
	table_close(depRel, AccessShareLock);
	return rules;
}

/*
 * invalidate_views_of_routine
 *
 * The same for all views that call this function, or one of this package.
 * Other objects are left alone: PL/iSQL checks the types when the function is
 * called.
 */
void
invalidate_views_of_routine(Oid classid, Oid objid)
{
	foreach_oid(ruleid, find_rules_of_routine(classid, objid))
		(void) invalidate_view_of_rule(ruleid);
}

typedef struct changed_call_context
{
	Oid			funcid;
	int			nargs;
	Oid		   *argtypes;		/* present types */
	Oid			rettype;
} changed_call_context;

static bool
changed_call_walker(Node *node, changed_call_context *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, changed_call_walker, context, 0);
	if (IsA(node, FuncExpr) &&
		((FuncExpr *) node)->function_from == FUNC_FROM_PG_PROC &&
		((FuncExpr *) node)->funcid == context->funcid)
	{
		FuncExpr   *call = (FuncExpr *) node;
		int			i = 0;

		if (call->funcresulttype != context->rettype)
			return true;
		foreach_ptr(Node, arg, call->args)
		{
			if (i < context->nargs &&
				!IsBinaryCoercible(exprType(arg), context->argtypes[i]))
				return true;
			i++;
		}
	}
	return expression_tree_walker(node, changed_call_walker, context);
}

/*
 * The present type for the name of a type that pg_proc has for a function, or
 * InvalidOid if it doesn't exist any more
 */
static Oid
present_type(const char *name, Oid declared)
{
	TypeName   *tname;
	PkgType    *pkgtype;
	Oid			result = InvalidOid;
	Type		typtup;

	if (name == NULL || name[0] == '\0')
		return declared;
	tname = (TypeName *) stringToNode(name);
	pkgtype = LookupPkgTypeByTypename(tname, true);
	if (pkgtype != NULL)
		return pkgtype->basetypid;
	typtup = LookupOraTypeName(NULL, tname, NULL, true);
	if (typtup != NULL)
	{
		if (((Form_pg_type) GETSTRUCT(typtup))->typisdefined)
			result = typeTypeId(typtup);
		ReleaseSysCache(typtup);
	}
	return result;
}

/*
 * invalidate_views_of_package_types
 *
 * A package has been replaced, and functions can have a %TYPE of its variables.
 * Make the views invalid that call such a function, if its types are other ones
 * now.  If a type is gone, the function can't be called, which is an error when
 * the view is used.
 */
void
invalidate_views_of_package_types(Oid pkgoid)
{
	List	   *funcs = NIL;
	Relation	depRel;
	ScanKeyData key[2];
	SysScanDesc scan;
	HeapTuple	tup;

	depRel = table_open(DependRelationId, AccessShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_depend_refclassid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(PackageRelationId));
	ScanKeyInit(&key[1],
				Anum_pg_depend_refobjid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(pkgoid));
	scan = systable_beginscan(depRel, DependReferenceIndexId, true,
							  NULL, 2, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_depend dep = (Form_pg_depend) GETSTRUCT(tup);

		if (dep->deptype == DEPENDENCY_TYPE &&
			dep->classid == ProcedureRelationId)
			funcs = list_append_unique_oid(funcs, dep->objid);
	}
	systable_endscan(scan);
	table_close(depRel, AccessShareLock);

	foreach_oid(funcid, funcs)
	{
		changed_call_context context;
		List	   *rules = find_rules_of_routine(ProcedureRelationId, funcid);
		Form_pg_proc proc;
		char	  **argnames = NULL;
		char	   *retname = NULL;
		bool		gone;

		if (rules == NIL)
			continue;
		tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
		if (!HeapTupleIsValid(tup))
			continue;
		proc = (Form_pg_proc) GETSTRUCT(tup);
		get_func_typename_info(tup, &argnames, &retname);
		context.funcid = funcid;
		context.rettype = present_type(retname, proc->prorettype);
		context.nargs = 0;
		gone = !OidIsValid(context.rettype);
		context.argtypes = palloc0_array(Oid, proc->pronargs + 1);

		/* If there are OUT parameters, the names are those of all parameters */
		if (heap_attisnull(tup, Anum_pg_proc_proallargtypes, NULL))
		{
			context.nargs = proc->pronargs;
			for (int i = 0; i < proc->pronargs; i++)
			{
				context.argtypes[i] = present_type(argnames ? argnames[i] : NULL,
												   proc->proargtypes.values[i]);
				gone |= !OidIsValid(context.argtypes[i]);
			}
		}
		ReleaseSysCache(tup);
		if (gone)
			continue;

		foreach_oid(ruleid, rules)
		{
			Oid			viewid = get_select_rule_relation(ruleid);
			Relation	view;
			bool		changed = false;

			if (!OidIsValid(viewid) || get_rel_relkind(viewid) != RELKIND_VIEW)
				continue;
			view = relation_open(viewid, AccessShareLock);
			if (view->rd_rules != NULL)
				changed = changed_call_walker((Node *) get_view_query(view), &context);
			relation_close(view, AccessShareLock);
			if (changed && !has_dependent_matview(viewid))
				make_view_invalid(viewid);
		}
	}
}

/*
 * Check whether a view that became invalid can have these columns now.
 *
 * Views that used it have become invalid, too, but there can be other objects
 * that have been made for the old columns, such as rules and policies.
 */
static void
check_changed_columns(Relation rel, TupleDesc newdesc)
{
	TupleDesc	olddesc = RelationGetDescr(rel);
	Bitmapset  *changed = NULL;
	Relation	depRel;
	ScanKeyData key[2];
	SysScanDesc scan;
	HeapTuple	tup;

	for (int i = 0; i < olddesc->natts; i++)
	{
		Form_pg_attribute oldattr = TupleDescAttr(olddesc, i);
		Form_pg_attribute newattr = i < newdesc->natts ?
			TupleDescAttr(newdesc, i) : NULL;

		if (newattr == NULL ||
			strcmp(NameStr(newattr->attname), NameStr(oldattr->attname)) != 0 ||
			newattr->atttypid != oldattr->atttypid ||
			newattr->attcollation != oldattr->attcollation)
			changed = bms_add_member(changed, i + 1);
	}
	if (changed == NULL)
		return;

	/* A column of a table can have the row type of the view */
	find_composite_type_dependencies(rel->rd_rel->reltype, rel, NULL);

	depRel = table_open(DependRelationId, AccessShareLock);
	ScanKeyInit(&key[0],
				Anum_pg_depend_refclassid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(RelationRelationId));
	ScanKeyInit(&key[1],
				Anum_pg_depend_refobjid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(RelationGetRelid(rel)));
	scan = systable_beginscan(depRel, DependReferenceIndexId, true,
							  NULL, 2, key);
	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_depend dep = (Form_pg_depend) GETSTRUCT(tup);
		ObjectAddress dependent;

		/*
		 * Objects that refer to the view as a whole may still work.  If not,
		 * the rewriter finds out when they are used.
		 */
		if (dep->deptype != DEPENDENCY_NORMAL ||
			dep->classid == AttrDefaultRelationId ||
			!bms_is_member(dep->refobjsubid, changed))
			continue;

		ObjectAddressSubSet(dependent, dep->classid, dep->objid, dep->objsubid);
		ereport(ERROR,
				(errcode(ERRCODE_DEPENDENT_OBJECTS_STILL_EXIST),
				 errmsg("cannot change the columns of view \"%s\" because other objects depend on them",
						RelationGetRelationName(rel)),
				 errdetail("%s depends on column \"%s\", which has another type or name now.",
						   getObjectDescription(&dependent, false),
						   NameStr(TupleDescAttr(olddesc, dep->refobjsubid - 1)->attname)),
				 errhint("Drop the object, and create it again after the view has been compiled.")));
	}
	systable_endscan(scan);
	table_close(depRel, AccessShareLock);
}

/* 
 * make_view_invalid
 *
 *		Make a view to force view, which is an invalid state.
 *		Currently, the invalidation of a view cannot be issued explicitly. 
 *		In most cases, it is caused by the deletion of dependent objects.
 *		The views that use this view become invalid, too, because its columns
 *		can have other types when it is compiled again.
 */
bool
make_view_invalid(Oid viewid)
{
	Relation	viewrel;
	Relation	relation;
	HeapTuple	tuple;
	StringInfo	buf;
	Form_pg_class classForm;
	Datum		viewdef;
	Oid			ruleoid = InvalidOid;
	int			nestlevel;
	bool		isnull;
	bool		save_no_compilation;

	if (rel_is_force_view(viewid))
		return true;

	check_stack_depth();
	foreach_oid(depid, find_dependent_views(viewid))
	{
		if (get_rel_relkind(depid) == RELKIND_VIEW)
			make_view_invalid(depid);
	}

	/* Routines that use its type have to be compiled again */
	check_function_depend_on_relation(viewid);

	/*
	 * The definition is written in such a way that everybody reads it again as
	 * the same, whoever caused this and with which settings: with the schemas
	 * of all names, for example.  compile_force_view() knows about it.
	 *
	 * The view can be newer than our snapshot, if we waited for a lock that
	 * the transaction creating the view held.
	 */
	nestlevel = NewGUCNestLevel();
	set_view_settings(true);
	(void) set_config_option("search_path", "",
							 PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_SAVE, true, 0, false);
	(void) set_config_option("ivorysql.identifier_case_switch", "normal",
							 PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_SAVE, true, 0, false);
	PushActiveSnapshot(GetLatestSnapshot());
	save_no_compilation = no_view_compilation;
	PG_TRY();
	{
		no_view_compilation = true;
		viewdef = CStringGetTextDatum(get_viewdef_to_compile(viewid));
	}
	PG_FINALLY();
	{
		no_view_compilation = save_no_compilation;
	}
	PG_END_TRY();
	PopActiveSnapshot();

	viewrel = relation_open(viewid, AccessExclusiveLock);
	CheckTableNotInUse(viewrel, "INVALID VIEW");

	/*
	 * 1.pg_attribute
	 * Create or replace force view maybe change targetlist of view.  Until
	 * then, keep what belongs to the columns.
	 */
	hide_view_columns(viewid);
	delete_column_dependencies(viewid);

	/*
	 *  2.pg_class
	 * Update the relhasrules of pg_class.
	 */
	relation = table_open(RelationRelationId, RowExclusiveLock);
	tuple = SearchSysCacheCopy1(RELOID, ObjectIdGetDatum(viewid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for relation %u", viewid);
	classForm = (Form_pg_class) GETSTRUCT(tuple);
	classForm->relhasrules = false;
	CatalogTupleUpdate(relation, &tuple->t_self, tuple);
	heap_freetuple(tuple);
	table_close(relation, RowExclusiveLock);

	/*
	 * Close relcache entry, but *keep* AccessExclusiveLock on the relation
	 * until transaction commit.  This ensures no one else will try to do
	 * something with the doomed relation.
	 */
	relation_close(viewrel, NoLock);

	/*
	 * 3.pg_rewrite
	 * Only delete the _RETURN rule of view.
	 * Are other non-SELECT type rules considered for deletion?
	 */
	relation = table_open(RewriteRelationId, RowExclusiveLock);
	tuple = SearchSysCache2(RULERELNAME, ObjectIdGetDatum(viewid), CStringGetDatum("_RETURN"));
	if (!HeapTupleIsValid(tuple)) /* should not happen */
		elog(ERROR, "Unable to get the view's rules when invalid the view");
	ruleoid = heap_getattr(tuple, Anum_pg_rewrite_oid, RelationGetDescr(relation), &isnull);
	if (isnull)
		elog(ERROR, "Unable to get the view rule's OID when invalid the view");
	CatalogTupleDelete(relation, &tuple->t_self);
	ReleaseSysCache(tuple);
	table_close(relation, RowExclusiveLock);

	/*
	 * 4.pg_depend
	 * Get rid of old dependencies for the rule of this force view.
	 */
	deleteDependencyRecordsFor(RewriteRelationId, ruleoid, false);

	/*
	 * 5.pg_force_view
	 * Store the definition of force view.
	 */
	buf = makeStringInfo();
	appendStringInfoString(buf, "CREATE FORCE VIEW ");
	appendStringInfoString(buf, quote_identifier(get_namespace_name(get_rel_namespace(viewid))));
	appendStringInfoChar(buf, '.');
	appendStringInfoString(buf, quote_identifier(get_rel_name(viewid)));
	append_view_options(buf, viewid);
	appendStringInfoString(buf, " AS \n");
	appendStringInfoString(buf, TextDatumGetCString(viewdef));

	/*
	 * When invalidating the view, we do not obtain the view definition directly
	 * from the query text entered by the user, but obtain it through pg_get_viewdef.
	 * Therefore, the correctness of the meaning of double quotes in obtaining the view
	 * definition should depend on pg_get_viewdef, so we use IDENT_CASE_UNDEFINE directly.
	 */
	AtEOXact_GUC(true, nestlevel);
	StoreForceViewQuery(viewid, false, IDENT_CASE_UNDEFINE, buf->data);

	/* Make change visible */
	CommandCounterIncrement();

	return true;
}

/*
 * make_view_valid
 *
 * Transform a force view into a valid view by updating its catalog entries and definition.
 * Returns true if the operation succeeds or is unnecessary.
 */
bool
make_view_valid(List *tlist, Oid viewOid, List *options, Query *viewParse)
{
	Relation	rel;
	Relation	relation;
	HeapTuple	tuple;
	Form_pg_class classForm;
	TupleDesc	descriptor;
	List	   *atcmds = NIL;
	AlterTableCmd *atcmd;
	List	   *attrList;
	List	   *oldcolumns;
	ListCell   *t;

	if (!rel_is_force_view(viewOid))
		return true;

	/*
	 * Build a list of ColumnDef nodes from the target list.
	 */
	attrList = NIL;
	foreach(t, tlist)
	{
		TargetEntry *tle = (TargetEntry *) lfirst(t);

		if (!tle->resjunk)
		{
			ColumnDef  *def = makeColumnDef(tle->resname,
											exprType((Node *) tle->expr),
											exprTypmod((Node *) tle->expr),
											exprCollation((Node *) tle->expr));

			/*
			 * Ensure collation is valid for collatable types.
			 */
			if (type_is_collatable(exprType((Node *) tle->expr)))
			{
				if (!OidIsValid(def->collOid))
					ereport(ERROR,
							(errcode(ERRCODE_INDETERMINATE_COLLATION),
							 errmsg("could not determine which collation to use for view column \"%s\"",
									def->colname),
							 errhint("Use the COLLATE clause to set the collation explicitly.")));
			}
			else
				Assert(!OidIsValid(def->collOid));

			attrList = lappend(attrList, def);
		}
	}

	rel = relation_open(viewOid, AccessExclusiveLock);

	/* Confirm the relation is a view. */
	if (rel->rd_rel->relkind != RELKIND_VIEW)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not a view",
						RelationGetRelationName(rel))));

	/* Ensure the view is not currently in use. */
	CheckTableNotInUse(rel, "COMPILE FORCE VIEW");

	/* Compare the columns with those that the view had before */
	descriptor = BuildDescForRelation(attrList);
	check_changed_columns(rel, descriptor);
	oldcolumns = take_hidden_columns(rel);

	/*
	 * Add new columns if needed using ALTER TABLE infrastructure.
	 */
	if (list_length(attrList) > rel->rd_att->natts)
	{
		ListCell   *c;
		int			skip = rel->rd_att->natts;

		foreach(c, attrList)
		{
			if (skip > 0)
			{
				skip--;
				continue;
			}
			atcmd = makeNode(AlterTableCmd);
			atcmd->subtype = AT_AddColumnToView;
			atcmd->def = (Node *) lfirst(c);
			atcmds = lappend(atcmds, atcmd);
		}

		AlterTableInternal(viewOid, atcmds, true);

		/* Make the new view columns visible */
		CommandCounterIncrement();
	}

	/*
	 * Update the view's query and options.
	 */
	StoreViewQuery(viewOid, viewParse, false);

	/* Make the new view query visible */
	CommandCounterIncrement();

	atcmd = makeNode(AlterTableCmd);
	atcmd->subtype = AT_ReplaceRelOptions;
	atcmd->def = (Node *) options;
	atcmds = list_make1(atcmd);

	AlterTableInternal(viewOid, atcmds, true);
	relation_close(rel, NoLock);	/* keep the lock! */

	/* Update pg_class to indicate rules are present. */
	relation = table_open(RelationRelationId, RowExclusiveLock);
	tuple = SearchSysCacheCopy1(RELOID, ObjectIdGetDatum(viewOid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for relation %u", viewOid);
	classForm = (Form_pg_class) GETSTRUCT(tuple);
	classForm->relhasrules = true;
	CatalogTupleUpdate(relation, &tuple->t_self, tuple);
	heap_freetuple(tuple);
	table_close(relation, RowExclusiveLock);

	DeleteForceView(viewOid);

	/* Make all changes visible */
	CommandCounterIncrement();

	restore_view_columns(viewOid, oldcolumns);

	/* Make all changes visible */
	CommandCounterIncrement();

	return true;
}
