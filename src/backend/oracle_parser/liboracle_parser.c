/*-------------------------------------------------------------------------
 *
 * liboracle_parser.c
 *		Main entry point/driver for Oracle grammar
 *
 * Note that the grammar is not allowed to perform any table access
 * (since we need to be able to do basic parsing even while inside an
 * aborted transaction).  Therefore, the data structures returned by
 * the grammar are "raw" parsetrees that still need to be analyzed by
 * analyze.c and related files.
 *
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/oracle_parser/liboracle_parser.c
 *
 * add the file for requirement "SQL PARSER"
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"
#include "fmgr.h"

#include "catalog/pg_trigger.h"
#include "catalog/pg_type.h"
#include "oracle_parser/ora_keywords.h"
#include "mb/pg_wchar.h"
#include "funcapi.h"
#include "oracle_parser/ora_scanner.h"
#include "ora_gramparse.h"
#include "parser/parser.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "oracle_parser/ora_parser_hook.h"
#include "parser/parse_ora_condcomp.h"
#include "parser/scansup.h"
#include "utils/ora_compatible.h"
#include "parser/parse_param.h"
#include "nodes/queryjumble.h"

PG_MODULE_MAGIC_EXT(
					.name = "oracle_parser",
					.version = PG_VERSION
);

/* saved hook value */
static raw_parser_hook_type prev_raw_parser = NULL;
static get_keywords_hook_type prev_pg_get_keywords = NULL;
static fill_in_constant_lengths_hook_type prev_fill_in_contant_lengths = NULL;
static quote_identifier_hook_type prev_quote_identifier = NULL;

void _PG_init(void);
void _PG_fini(void);

static int	oracle_comp_location(const void *a, const void *b);

static List * oracle_raw_parser(const char *str, RawParseMode mode, bool ora_names);
static Datum oracle_pg_get_keywords(PG_FUNCTION_ARGS);
static void oracle_fill_in_constant_lengths(void *jjstate, const char *query, int query_loc);
static const char *oracle_quote_identifier(const char *ident, int case_switch,
										   bool quote_all);

/*
 * Module load callback
 */
void
_PG_init(void)
{
	prev_raw_parser 			  = ora_raw_parser;
	prev_pg_get_keywords 		  = get_keywords_hook;
	prev_fill_in_contant_lengths  = fill_in_constant_lengths_hook;
	prev_quote_identifier 		  = quote_identifier_hook;

	ora_raw_parser 			  	  = oracle_raw_parser;
	get_keywords_hook 			  = oracle_pg_get_keywords;
	fill_in_constant_lengths_hook = oracle_fill_in_constant_lengths;
	quote_identifier_hook		  = oracle_quote_identifier;
}

/*
 * Module unload callback
 */
void
_PG_fini(void)
{
	ora_raw_parser 			  = prev_raw_parser;
	get_keywords_hook 			  = prev_pg_get_keywords;
	fill_in_constant_lengths_hook = prev_fill_in_contant_lengths;
	quote_identifier_hook		  = prev_quote_identifier;
}

/*
 * comp_location: comparator for qsorting LocationLen structs by location
 */
static int
oracle_comp_location(const void *a, const void *b)
{
	int			l = ((const LocationLen *) a)->location;
	int			r = ((const LocationLen *) b)->location;

	if (l < r)
		return -1;
	else if (l > r)
		return +1;
	else
		return 0;
}

static bool check_uescapechar(unsigned char escape);
static char *str_udeescape(const char *str, char escape,
						   int position, ora_core_yyscan_t yyscanner);
static int	ora_filtered_yylex(YYSTYPE *lvalp, YYLTYPE *llocp,
							   ora_core_yyscan_t yyscanner);


/* Report the position of an error in a directive, for OraCondComp */
static void
condcomp_error_position(int location, void *arg)
{
	errposition(pg_mbstrlen_with_len((const char *) arg, location) + 1);
}

/*
 * oracle_raw_parser
 *		Given a query in string form, do lexical and grammatical analysis.
 *
 * Returns a list of raw (un-analyzed) parse trees.  The contents of the
 * list have the form required by the specified RawParseMode.
 */

static List *
oracle_raw_parser(const char *str, RawParseMode mode, bool ora_names)
{
	ora_core_yyscan_t yyscanner;
	ora_base_yy_extra_type yyextra;
	int			yyresult;
	OraCondComp condcomp = {.source = str,.result = unconstify(char *, str)};

	yyextra.pg_number_names = (mode & RAW_PARSE_PG_NUMBER_NAMES) != 0;
	yyextra.ora_integers = !yyextra.pg_number_names &&
		integer_types == INTEGER_TYPES_ORACLE;
	mode = RAW_PARSE_WITHOUT_FLAGS(mode);

	/* The expressions of PL/SQL calculate with PLS_INTEGER, SQL doesn't */
	yyextra.ora_arithmetic = mode == RAW_PARSE_DEFAULT &&
		yyextra.ora_integers;

	/*
	 * The expressions of PL/iSQL come from source that has been processed
	 * already.
	 */
	if (mode == RAW_PARSE_DEFAULT && OraHasConditionalText(str))
	{
		condcomp.offsets_only = true;
		condcomp.error_position = condcomp_error_position;
		condcomp.error_arg = unconstify(char *, str);
		OraConditionalCompile(&condcomp);
	}

	/* initialize the flex scanner */
	yyscanner = ora_scanner_init(condcomp.result, &yyextra.core_yy_extra,
							 &OraScanKeywords, OraScanKeywordTokens);
	if (condcomp.result != str)
		yyextra.core_yy_extra.sourcetext = str;
	yyextra.unknown_conditions = condcomp.unknown;

	yyextra.ora_names = ora_names;

	yyextra.max_pushbacks = MAX_PUSHBACKS;
	yyextra.pushback_token = palloc(sizeof(int)* MAX_PUSHBACKS);
	yyextra.pushback_auxdata = palloc(sizeof(TokenAuxData)* MAX_PUSHBACKS);
	yyextra.num_pushbacks = 0;
	yyextra.loc_pushback = 0;
	yyextra.lookahead_end = NULL;
	yyextra.insert_target_state = ORA_INSERT_TARGET_NONE;
	yyextra.prev_token = 0;
	yyextra.prev_location = 0;
	yyextra.unit_follows = false;
	yyextra.unit_location = -1;
	yyextra.statement_location = 0;
	yyextra.prev_password = false;
	yyextra.has_connect_by = -1;

	set_oracle_plsql_body(yyscanner, OraBody_UNKOWN);


	/* base_yylex() only needs us to initialize the lookahead token, if any */
	if (mode != RAW_PARSE_DEFAULT)
	{
		/* this array is indexed by RawParseMode enum */
		static const int mode_token[] = {
			[RAW_PARSE_DEFAULT] = 0,
			[RAW_PARSE_TYPE_NAME] = MODE_TYPE_NAME,
			[RAW_PARSE_PLPGSQL_EXPR] = MODE_PLPGSQL_EXPR,
			[RAW_PARSE_PLPGSQL_ASSIGN1] = MODE_PLPGSQL_ASSIGN1,
			[RAW_PARSE_PLPGSQL_ASSIGN2] = MODE_PLPGSQL_ASSIGN2,
			[RAW_PARSE_PLPGSQL_ASSIGN3] = MODE_PLPGSQL_ASSIGN3,
			[RAW_PARSE_PLISQL_EXPR] = MODE_PLISQL_EXPR,
			[RAW_PARSE_PLISQL_ASSIGN1] = MODE_PLISQL_ASSIGN1,
			[RAW_PARSE_PLISQL_ASSIGN2] = MODE_PLISQL_ASSIGN2,
			[RAW_PARSE_PLISQL_ASSIGN3] = MODE_PLISQL_ASSIGN3,
		};

		TokenAuxData auxdata;

		auxdata.lval.core_yystype.str = " ";	/* token value doesn't matter, no one uses it */
		auxdata.lloc = 0;
		auxdata.leng = 1;
		yyextra.pushback_token[yyextra.num_pushbacks] = mode_token[mode];
		yyextra.pushback_auxdata[yyextra.num_pushbacks] = auxdata;
		yyextra.num_pushbacks++;
	}

	/* initialize the bison parser */
	ora_parser_init(&yyextra);

	/* Parse! */
	yyresult = ora_base_yyparse(yyscanner);

	/* Clean up (release memory) */
	ora_scanner_finish(yyscanner);

	pfree(yyextra.pushback_token);
	pfree(yyextra.pushback_auxdata);

	if (yyresult)				/* error */
		return NIL;

	/* The PL/iSQL compiler deals with those in the body of a unit. */
	if (yyextra.unknown_conditions != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("the value of this condition is not known here"),
				 errdetail("Outside of the body of a unit, conditions can use only literals, the constants of DBMS_DB_VERSION, and inquiry directives that do not depend on the unit."),
				 errposition(pg_mbstrlen_with_len(str, linitial_int(yyextra.unknown_conditions)) + 1)));

	calculate_oraparamnumbers(yyextra.parsetree);

	return yyextra.parsetree;
}

/*
 * Push a token into cache arrays using the token number and TokenAuxData.
 */
static void
push_back_token(ora_core_yyscan_t yyscanner,  int token, TokenAuxData *auxdata)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);

	/* ensure enough space */
	if (yyextra->num_pushbacks >= yyextra->max_pushbacks)
	{
		yyextra->max_pushbacks = yyextra->max_pushbacks * 2;
		yyextra->pushback_token = repalloc(yyextra->pushback_token, sizeof(int) * yyextra->max_pushbacks);
		yyextra->pushback_auxdata = repalloc(yyextra->pushback_auxdata, sizeof(TokenAuxData)* yyextra->max_pushbacks);

	}

	yyextra->pushback_token[yyextra->num_pushbacks] = token;
	yyextra->pushback_auxdata[yyextra->num_pushbacks] = *auxdata;
	yyextra->num_pushbacks++;
}

/*
 * Push a token into cache arrays using yylval, yylloc and token number.
 */
static void
ora_push_back_token(ora_core_yyscan_t yyscanner, int token, ora_core_YYSTYPE lval, YYLTYPE lloc, int length)
{
	TokenAuxData auxdata;

	auxdata.lval.core_yystype = lval;
	auxdata.lloc = lloc;
	auxdata.leng = length;
	push_back_token(yyscanner, token, &auxdata);
}

static void
forward_token(ora_core_yyscan_t yyscanner, int token, TokenAuxData *auxdata)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);

	if (yyextra->loc_pushback >= yyextra->num_pushbacks)
	{
		push_back_token(yyscanner, token, auxdata);
	}
	else
	{
		Assert(yyextra->loc_pushback > 0);

		yyextra->pushback_token[yyextra->loc_pushback-1] = token;
		yyextra->pushback_auxdata[yyextra->loc_pushback-1] = *auxdata;
		yyextra->loc_pushback--;
	}
}

/* Get next token using ora_core_yylex() */
static int
ora_internal_yylex(ora_core_yyscan_t yyscanner, YYLTYPE *llocp, TokenAuxData *auxdata)
{

	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	int			token;
	const char *yytext;

	token = ora_core_yylex(&auxdata->lval.core_yystype,
		llocp,
		yyscanner);
	auxdata->lloc = *llocp;

	/* remember the length of yytext before it gets changed */
	yytext = yyextra->core_yy_extra.scanbuf + auxdata->lloc;
	auxdata->leng = strlen(yytext);

	return token;
}

/*
 * Get next token directly from the cache when cache array
 * in yyextra is available, otherwise call ora_core_yylex()
 * to get the next token.
 */
static int
internal_yylex(ora_core_yyscan_t yyscanner, YYLTYPE *llocp, TokenAuxData *auxdata)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	int token;

	/* get token from cache arrays */
	if (yyextra->loc_pushback < yyextra->num_pushbacks)
	{
		token = yyextra->pushback_token[yyextra->loc_pushback];
		*auxdata = yyextra->pushback_auxdata[yyextra->loc_pushback];
		yyextra->loc_pushback++;
		*llocp = auxdata->lloc;

		/* If this is the last token in the cache array, reset it */
		if (yyextra->loc_pushback >= yyextra->num_pushbacks)
		{
			yyextra->loc_pushback = 0;
			yyextra->num_pushbacks = 0;
		}
	}
	else
	{
		token = ora_internal_yylex(yyscanner, llocp, auxdata);
	}

	return token;
}

static bool
token_is_col_id(int token)
{
	int	i = 0;

	if (token == IDENT)
		return true;

	/* Get the subscript of token in the keyword array */
	for (i = 0; i < OraScanKeywords.num_keywords; i++)
	{
		if (OraScanKeywordTokens[i] == token)
			break;
	}

	if (i < OraScanKeywords.num_keywords &&
		(OraScanKeywordCategories[i]== UNRESERVED_KEYWORD ||
		OraScanKeywordCategories[i]== COL_NAME_KEYWORD))
		return true;
	return false;
}

/*
 * Get the length of the STORAGE clause of Oracle, such as
 * STORAGE (INITIAL 64K NEXT 1M MAXEXTENTS UNLIMITED), after the word that ends at
 * p, or 0 if it's something else.
 *
 * It has no effect.  As its sizes aren't valid tokens, it is skipped as a whole.
 * STORAGE can also be a name, but then the parentheses have something else in
 * them.
 */
static int
storage_clause_length(ora_core_yyscan_t yyscanner, ora_base_yy_extra_type *yyextra,
					  const char *start)
{
	static const char *const sizes[] = {
		"initial", "next", "minextents", "maxextents", "pctincrease", "freelists",
		"groups", "optimal", "maxsize"
	};
	static const char *const pools[] = {
		"buffer_pool", "flash_cache", "cell_flash_cache"
	};
	static const char *const values[] = {
		"default", "keep", "recycle", "none"
	};
	const char *p = start;
	const char *end = yyextra->core_yy_extra.scanbuf +
		yyextra->core_yy_extra.scanbuflen;
	char		hold = ora_scanner_hold_char(yyscanner);
	bool		open = false;
	int			expect = 0;		/* 1: size, 2: name of a pool */
	int			items = 0;

#define CHAR_AT(q)	((q) >= end ? '\0' : *(q) == '\0' ? hold : *(q))

	while (p < end)
	{
		char		c = CHAR_AT(p);
		char		word[24];
		int			len = 0;
		bool		found = false;

		if (scanner_isspace(c))
		{
			p++;
			continue;
		}
		if (!open)
		{
			if (c != '(')
				return 0;
			open = true;
			p++;
			continue;
		}
		if (c == ')')
			return expect == 0 && items > 0 ? p + 1 - start : 0;

		while (p < end && (isalnum((unsigned char) CHAR_AT(p)) || CHAR_AT(p) == '_'))
		{
			if (len < sizeof(word) - 1)
				word[len++] = pg_ascii_tolower((unsigned char) CHAR_AT(p));
			p++;
		}
		word[len] = '\0';
		if (len == 0)
			return 0;

		if (expect == 1)
		{
			int			digits = strspn(word, "0123456789");

			if (strcmp(word, "unlimited") != 0 && strcmp(word, "null") != 0 &&
				!(digits > 0 && (word[digits] == '\0' ||
								 (strchr("kmgtpe", word[digits]) != NULL &&
								  word[digits + 1] == '\0'))))
				return 0;
			expect = 0;
			items++;
			continue;
		}
		if (expect == 2)
		{
			for (int i = 0; i < lengthof(values); i++)
				found |= strcmp(word, values[i]) == 0;
			if (!found)
				return 0;
			expect = 0;
			items++;
			continue;
		}
		if (strcmp(word, "freelist") == 0 || strcmp(word, "encrypt") == 0)
		{
			/* FREELIST GROUPS n */
			if (word[0] == 'e')
				return 0;
			continue;
		}
		for (int i = 0; i < lengthof(sizes); i++)
		{
			if (strcmp(word, sizes[i]) == 0)
				expect = 1;
		}
		for (int i = 0; i < lengthof(pools); i++)
		{
			if (strcmp(word, pools[i]) == 0)
				expect = 2;
		}
		if (expect == 0)
			return 0;
	}
	return 0;

#undef CHAR_AT
}

/*
 * Are DAY or YEAR, which are after a closing parenthesis and end at p, followed by
 * [(number)] TO SECOND or TO MONTH?  Otherwise they can be the alias of a subquery.
 */
static bool
is_interval_expression(ora_core_yyscan_t yyscanner, ora_base_yy_extra_type *yyextra,
					   const char *p, const char *last_word)
{
	const char *end = yyextra->core_yy_extra.scanbuf +
		yyextra->core_yy_extra.scanbuflen;
	char		hold = ora_scanner_hold_char(yyscanner);
	const char *words[] = {"TO", last_word};

#define CHAR_AT(q)	((q) >= end ? '\0' : *(q) == '\0' ? hold : *(q))
#define SKIP_SPACE(q) \
	while (scanner_isspace(CHAR_AT(q))) \
		(q)++

	SKIP_SPACE(p);
	if (CHAR_AT(p) == '(')
	{
		p++;
		SKIP_SPACE(p);
		if (!isdigit((unsigned char) CHAR_AT(p)))
			return false;
		while (isdigit((unsigned char) CHAR_AT(p)))
			p++;
		SKIP_SPACE(p);
		if (CHAR_AT(p) != ')')
			return false;
		p++;
		SKIP_SPACE(p);
	}
	for (int i = 0; i < lengthof(words); i++)
	{
		for (const char *w = words[i]; *w; w++, p++)
		{
			if (pg_ascii_toupper((unsigned char) CHAR_AT(p)) != *w)
				return false;
		}
		if (isalnum((unsigned char) CHAR_AT(p)) || CHAR_AT(p) == '_')
			return false;
		SKIP_SPACE(p);
	}
	return true;

#undef SKIP_SPACE
#undef CHAR_AT
}

/*
 * Is the word PIVOT or UNPIVOT, which ends at p, the clause and not a name?
 *
 * They are not keywords, as a function or a table alias can have the name.  The
 * clause has a word FOR directly in the parentheses, which can't be there in the
 * arguments of a function or in a list of column names.
 */
static bool
is_pivot_clause(ora_core_yyscan_t yyscanner, ora_base_yy_extra_type *yyextra,
				const char *p)
{
	const char *end = yyextra->core_yy_extra.scanbuf +
		yyextra->core_yy_extra.scanbuflen;
	char		hold = ora_scanner_hold_char(yyscanner);
	int			depth = 0;
	int			words = 0;

#define CHAR_AT(q)	((q) >= end ? '\0' : *(q) == '\0' ? hold : *(q))
#define IS_WORD_CHAR(c) \
	(isalnum((unsigned char) (c)) || (c) == '_' || (c) == '$' || (c) == '#' || \
	 IS_HIGHBIT_SET(c))

	while (p < end)
	{
		char		c = CHAR_AT(p);

		if (c == '\'' || c == '"')
		{
			if (depth == 0)
				return false;
			p++;
			while (p < end && CHAR_AT(p) != c)
				p++;
			p++;
		}
		else if (c == '-' && CHAR_AT(p + 1) == '-')
		{
			while (p < end && CHAR_AT(p) != '\n' && CHAR_AT(p) != '\r')
				p++;
		}
		else if (c == '/' && CHAR_AT(p + 1) == '*')
		{
			p += 2;
			while (p < end && !(CHAR_AT(p) == '*' && CHAR_AT(p + 1) == '/'))
				p++;
			p += 2;
		}
		else if (c == '(')
		{
			depth++;
			p++;
		}
		else if (c == ')')
		{
			if (--depth <= 0)
				return false;
			p++;
		}
		else if (IS_WORD_CHAR(c))
		{
			char		word[8];
			int			len = 0;

			while (p < end && IS_WORD_CHAR(CHAR_AT(p)))
			{
				if (len < sizeof(word) - 1)
					word[len++] = CHAR_AT(p);
				p++;
			}
			word[len] = '\0';
			if (depth == 1 && pg_strcasecmp(word, "for") == 0)
				return true;
			if (depth == 0)
			{
				/* PIVOT XML, UNPIVOT INCLUDE NULLS and EXCLUDE NULLS */
				words++;
				if (!(words == 1 && (pg_strcasecmp(word, "xml") == 0 ||
									 pg_strcasecmp(word, "include") == 0 ||
									 pg_strcasecmp(word, "exclude") == 0)) &&
					!(words == 2 && pg_strcasecmp(word, "nulls") == 0))
					return false;
			}
		}
		else if (scanner_isspace(c) || depth > 0)
			p++;
		else
			return false;
	}
	return false;

#undef CHAR_AT
#undef IS_WORD_CHAR
}

/*
 * Does CURSOR, which ends at p, start an expression CURSOR(SELECT ...)?
 *
 * CURSOR isn't a reserved word, so CURSOR(x) is a call of a function.
 */
static bool
is_cursor_expression(ora_core_yyscan_t yyscanner,
					 ora_base_yy_extra_type *yyextra, const char *p)
{
	const char *end = yyextra->core_yy_extra.scanbuf +
		yyextra->core_yy_extra.scanbuflen;
	char		hold = ora_scanner_hold_char(yyscanner);
	bool		parens = false;

#define CHAR_AT(q)	((q) >= end ? '\0' : *(q) == '\0' ? hold : *(q))

	while (p < end)
	{
		char		c = CHAR_AT(p);

		if (c == '-' && CHAR_AT(p + 1) == '-')
		{
			while (p < end && CHAR_AT(p) != '\n' && CHAR_AT(p) != '\r')
				p++;
		}
		else if (c == '/' && CHAR_AT(p + 1) == '*')
		{
			p += 2;
			while (p < end && !(CHAR_AT(p) == '*' && CHAR_AT(p + 1) == '/'))
				p++;
			p += 2;
		}
		else if (c == '(')
		{
			parens = true;
			p++;
		}
		else if (scanner_isspace(c))
			p++;
		else
		{
			char		word[7];
			int			len = 0;

			if (!parens)
				return false;
			while (len < sizeof(word) - 1 &&
				   isalpha((unsigned char) CHAR_AT(p + len)))
			{
				word[len] = CHAR_AT(p + len);
				len++;
			}
			word[len] = '\0';
			c = CHAR_AT(p + len);
			if (isalnum((unsigned char) c) || c == '_' || c == '$' ||
				c == '#' || IS_HIGHBIT_SET(c))
				return false;
			return pg_strcasecmp(word, "select") == 0 ||
				pg_strcasecmp(word, "with") == 0;
		}
	}
	return false;

#undef CHAR_AT
}

/*
 * Does the source text contain the words CONNECT BY?
 *
 * PRIOR, START and CONNECT_BY_ROOT are ordinary identifiers outside
 * hierarchical queries, and START WITH is also a sequence option.  Checking
 * the text once keeps all of them out of the way of other statements.  A
 * match inside a literal is harmless: it only makes us look at the next token.
 */
static bool
source_has_connect_by(ora_base_yy_extra_type *yyextra)
{
	const char *buf = yyextra->core_yy_extra.scanbuf;
	const char *end = buf + yyextra->core_yy_extra.scanbuflen;

	if (yyextra->has_connect_by >= 0)
		return yyextra->has_connect_by > 0;

	yyextra->has_connect_by = 0;
	for (const char *p = buf; p + 10 <= end; p++)
	{
		const char *q;

		if ((*p != 'c' && *p != 'C') || pg_strncasecmp(p, "connect", 7) != 0)
			continue;

		/*
		 * Skip whitespace and comments.  The core scanner may have put a
		 * temporary '\0' after the current token, so treat that as a space.
		 */
		q = p + 7;
		while (q < end)
		{
			if (*q == '\0' || scanner_isspace(*q))
				q++;
			else if (q + 1 < end && q[0] == '-' && q[1] == '-')
			{
				while (q < end && *q != '\n' && *q != '\r')
					q++;
			}
			else if (q + 1 < end && q[0] == '/' && q[1] == '*')
			{
				q += 2;
				while (q + 1 < end && !(q[0] == '*' && q[1] == '/'))
					q++;
				q += 2;
			}
			else
				break;
		}

		if (q > p + 7 && q + 2 <= end && pg_strncasecmp(q, "by", 2) == 0)
		{
			yyextra->has_connect_by = 1;
			break;
		}
	}

	return yyextra->has_connect_by > 0;
}

/*
 * Can this token begin the operand of a prefix operator?
 *
 * Used to tell the operators PRIOR and CONNECT_BY_ROOT from columns that have
 * these names.
 */
static bool
token_begins_operand(int token)
{
	switch (token)
	{
		case IDENT:
		case UIDENT:
		case ICONST:
		case FCONST:
		case SCONST:
		case USCONST:
		case PARAM:
		case ORAPARAM:
		case '(':
		case '+':
		case '-':
		case CASE:
		case CAST:
		case NULL_P:
		case TRUE_P:
		case FALSE_P:
			return true;
		default:
			break;
	}

	for (int i = 0; i < OraScanKeywords.num_keywords; i++)
	{
		if (OraScanKeywordTokens[i] == token)
			return OraScanKeywordCategories[i] == UNRESERVED_KEYWORD ||
				OraScanKeywordCategories[i] == COL_NAME_KEYWORD;
	}
	return false;
}

/* Recognize a bare alias only after the name of an INSERT target. */
static int
insert_target_token(ora_base_yy_extra_type *yyextra, int token, YYSTYPE *lvalp)
{
	switch (yyextra->insert_target_state)
	{
		case ORA_INSERT_TARGET_NONE:
			break;
		case ORA_INSERT_TARGET_NAME:
			/* a parenthesis starts an inline view, see insert_target */
			yyextra->insert_target_state = token == '(' ?
				ORA_INSERT_TARGET_NONE : ORA_INSERT_TARGET_AFTER_NAME;
			break;
		case ORA_INSERT_TARGET_AFTER_NAME:
			if (token == '.')
			{
				yyextra->insert_target_state = ORA_INSERT_TARGET_NAME;
				break;
			}
			yyextra->insert_target_state = ORA_INSERT_TARGET_NONE;

			/* These tokens begin clauses that can follow a target name. */
			if (token == VALUES || token == '(' || token == SELECT ||
				token == AS || token == OVERRIDING)
				break;

			if (token_is_col_id(token))
			{
				if (token != IDENT)
					lvalp->str = pstrdup(lvalp->keyword);
				return INSERT_TARGET_ALIAS;
			}
			break;
	}
	return token;
}


/* Can this token be the name of an Oracle partition in ora_gram.y? */
static bool
token_is_partition_name(int token)
{
	if (token == IDENT || token == UIDENT)
		return true;

	for (int i = 0; i < OraScanKeywords.num_keywords; i++)
	{
		if (OraScanKeywordTokens[i] == token)
			return OraScanKeywordCategories[i] == UNRESERVED_KEYWORD;
	}
	return false;
}

/*
 * Does [SUB]PARTITION followed by next_token name an Oracle partition, rather
 * than a column called "partition"?
 */
static bool
partition_follows_alter_action(int prev_token, int next_token)
{
	switch (prev_token)
	{
		case ADD_P:
			/* ADD PARTITION [name] VALUES ..., but not ADD partition int */
			return next_token == VALUES || token_is_partition_name(next_token);
		case DROP:
			/* DROP PARTITION name, but not DROP partition [CASCADE] */
			return next_token == FOR ||
				(next_token != CASCADE && next_token != RESTRICT &&
				 token_is_partition_name(next_token));
		case RENAME:
			/* RENAME PARTITION name TO ..., but not RENAME partition TO */
			return next_token == FOR || token_is_partition_name(next_token);
		default:
			return false;
	}
}

/*
 * Get the source text from beginpos up to endpos for the body of a unit, as
 * the user has written it.  It is processed again when it is compiled.
 *
 * In Oracle, line 1 of a function or package is the one with that word.  So that
 * error messages have the same numbers, the body begins with as many empty lines
 * as are missing.  For a trigger, line 1 is that of its body, and for an anonymous
 * block the first one of the statement.
 */
static char *
unit_source(ora_base_yy_extra_type *yyextra, int beginpos, int endpos)
{
	const char *text = yyextra->core_yy_extra.sourcetext;
	int			begin;
	int			nlines = 0;
	char	   *result;

	if (text == NULL)
		text = yyextra->core_yy_extra.scanbuf;

	foreach_int(location, yyextra->unknown_conditions)
	{
		if (location >= beginpos && location < endpos)
			yyextra->unknown_conditions =
				foreach_delete_current(yyextra->unknown_conditions, location);
	}

	begin = yyextra->body_style == OraBody_ANONYMOUS_BLOCK ?
		yyextra->statement_location : yyextra->unit_location;
	if (begin >= 0)
	{
		for (int pos = begin; pos < beginpos; pos++)
			nlines += (text[pos] == '\n');
	}

	result = palloc(nlines + endpos - beginpos + 1);
	memset(result, '\n', nlines);
	memcpy(result + nlines, text + beginpos, endpos - beginpos);
	result[nlines + endpos - beginpos] = '\0';
	return result;
}

/*
 * The body of a unit begins with the token at beginpos.  But if there is a
 * directive for conditional compilation between that and the token before it,
 * then the body begins there.
 */
static int
unit_begin(ora_base_yy_extra_type *yyextra, int beginpos)
{
	const char *source = yyextra->core_yy_extra.sourcetext;
	const char *scanbuf = yyextra->core_yy_extra.scanbuf;

	if (source == NULL)
		return beginpos;

	for (int pos = yyextra->prev_location; pos < beginpos; pos++)
	{
		if (scanbuf[pos] != source[pos] && scanbuf[pos] != '\0')
			return pos;
	}
	return beginpos;
}

/*
 * Return the body of a trigger, which starts at beginpos and ends before the
 * given token, as one string.
 *
 * It ends with its last END.  The name that may follow is left to the grammar:
 * it is not part of the stored body, because the trigger can be renamed.
 */
static int
return_trigger_body(ora_core_yyscan_t yyscanner, int next_token, int beginpos,
					TokenAuxData *next_aux, YYSTYPE *lvalp, YYLTYPE *llocp)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	int			endpos = next_aux->lloc;

	while (endpos > beginpos &&
		   scanner_isspace(yyextra->core_yy_extra.scanbuf[endpos - 1]))
		endpos--;

	push_back_token(yyscanner, next_token, next_aux);
	yyextra->lookahead_end = yyextra->core_yy_extra.scanbuf + next_aux->lloc;
	yyextra->lookahead_hold_char = *(yyextra->lookahead_end);
	*(yyextra->lookahead_end) = '\0';

	lvalp->core_yystype.str = unit_source(yyextra, beginpos, endpos);
	*llocp = beginpos;
	set_oracle_plsql_body(yyscanner, OraBody_UNKOWN);
	return SCONST;
}

/*
 * Read the words BEFORE STATEMENT, BEFORE EACH ROW, AFTER EACH ROW, AFTER
 * STATEMENT or INSTEAD OF EACH ROW, of which *token is the first one.  Returns
 * the TRIGGER_TYPE bit for that section of a compound trigger, or 0 if it is
 * something else.  *token becomes the first token that does not belong to it.
 */
static int
scan_trigger_section(ora_core_yyscan_t yyscanner, int *token, YYLTYPE *llocp,
					 TokenAuxData *aux)
{
	int			first = *token;

	*token = internal_yylex(yyscanner, llocp, aux);
	if (first == INSTEAD)
	{
		if (*token != OF)
			return 0;
		*token = internal_yylex(yyscanner, llocp, aux);
	}
	else if (*token == STATEMENT)
	{
		*token = internal_yylex(yyscanner, llocp, aux);
		return first == BEFORE ? TRIGGER_TYPE_BEFORE_STATEMENT :
			TRIGGER_TYPE_AFTER_STATEMENT;
	}

	if (*token != EACH)
		return 0;
	*token = internal_yylex(yyscanner, llocp, aux);
	if (*token != ROW)
		return 0;
	*token = internal_yylex(yyscanner, llocp, aux);

	return first == BEFORE ? TRIGGER_TYPE_BEFORE_EACH_ROW :
		first == AFTER ? TRIGGER_TYPE_AFTER_EACH_ROW :
		TRIGGER_TYPE_INSTEAD_EACH_ROW;
}

/*
 * Find the end of a compound trigger, and note which sections it has.
 *
 * No other PL/iSQL code has the words that start and end a section in this
 * order, so it doesn't matter what else is in the trigger.  The END of the
 * trigger follows that of its last section.  The PL/iSQL compiler checks the
 * syntax, but it may not run when a dump is restored.
 *
 * Returns the token after that END, or 0 at the end of the input.
 */
static int
scan_compound_trigger(ora_core_yyscan_t yyscanner, int token, YYLTYPE *llocp,
					  TokenAuxData *aux)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	bool		after_end = false;	/* was the last token END? */
	bool		after_section = false;	/* did a section just end? */

	yyextra->trigger_sections = 0;

	while (token != 0)
	{
		if (token == BEFORE || token == AFTER || token == INSTEAD)
		{
			int			section = scan_trigger_section(yyscanner, &token,
													   llocp, aux);

			after_section = (section != 0 && after_end && token == ';');
			if (section != 0 && !after_end && (token == IS || token == AS))
				yyextra->trigger_sections |= section;
			after_end = false;
			if (!after_section)
				continue;
		}
		else if (token == END_P)
		{
			if (after_section)
				return internal_yylex(yyscanner, llocp, aux);
			after_end = true;
		}
		else
			after_end = after_section = false;

		token = internal_yylex(yyscanner, llocp, aux);
	}

	return 0;
}

/*
 * Intermediate filter between parser and core lexer (core_yylex in scan.l).
 *
 * This filter is needed because in some cases the standard SQL grammar
 * requires more than one token lookahead.  We reduce these cases to one-token
 * lookahead by replacing tokens here, in order to keep the grammar LALR(1).
 *
 * Using a filter is simpler than trying to recognize multiword tokens
 * directly in scan.l, because we'd have to allow for comments between the
 * words.  Furthermore it's not clear how to do that without re-introducing
 * scanner backtrack, which would cost more performance than this filter
 * layer does.
 *
 * We also use this filter to convert UIDENT and USCONST sequences into
 * plain IDENT and SCONST tokens.  While that could be handled by additional
 * productions in the main grammar, it's more efficient to do it like this.
 *
 * The filter also provides a convenient place to translate between
 * the core_YYSTYPE and YYSTYPE representations (which are really the
 * same thing anyway, but notationally they're different).
 */
int
ora_base_yylex(YYSTYPE *lvalp, YYLTYPE *llocp, ora_core_yyscan_t yyscanner)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	bool		prev_password = yyextra->prev_password;
	int			token = ora_filtered_yylex(lvalp, llocp, yyscanner);

	/*
	 * The password in IDENTIFIED BY password [REPLACE password] must not be
	 * treated as an identifier, which would change its case, and truncate it
	 * with a message that shows it.  The unit in QUOTA 10M is part of the
	 * number.
	 */
	if ((token == BY && yyextra->prev_token == IDENTIFIED) ||
		(token == REPLACE && prev_password))
		yyextra->core_yy_extra.special_token = ORA_TOKEN_PASSWORD;
	else if (token == QUOTA)
		yyextra->core_yy_extra.special_token = ORA_TOKEN_SIZE;

	if (token == CREATE)
	{
		yyextra->unit_follows = true;
		yyextra->unit_location = -1;
	}
	else if (yyextra->unit_follows &&
			 (token == FUNCTION || token == PROCEDURE || token == PACKAGE ||
			  token == PACKAGE_BODY || token == TYPE_BODY))
	{
		yyextra->unit_follows = false;
		yyextra->unit_location = *llocp;
	}
	else if (token == ';')
	{
		yyextra->unit_follows = false;
		yyextra->statement_location = *llocp + 1;
	}

	yyextra->prev_token = token;
	yyextra->prev_location = *llocp;
	return token;
}

static int
ora_filtered_yylex(YYSTYPE *lvalp, YYLTYPE *llocp, ora_core_yyscan_t yyscanner)
{
	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	int			cur_token;
	int			next_token;
	int			cur_token_length;
	YYLTYPE		cur_yylloc;
	OraSpecialToken special_token;

	TokenAuxData aux1;

	/* Get next token --- we might already have it */
	cur_token = internal_yylex(yyscanner, llocp, &aux1);

	lvalp->core_yystype = aux1.lval.core_yystype;

	if (yyextra->lookahead_end)
	{
		*(yyextra->lookahead_end) = yyextra->lookahead_hold_char;
		yyextra->lookahead_end = NULL;
	}

	/* The token after IDENTIFIED BY, or QUOTA, see ora_base_yylex() */
	special_token = yyextra->core_yy_extra.special_token;
	yyextra->core_yy_extra.special_token = ORA_TOKEN_NORMAL;
	yyextra->prev_password = false;
	if (special_token == ORA_TOKEN_PASSWORD)
	{
		if (cur_token == IDENT)
			yyextra->prev_password = true;
		else if (cur_token != VALUES)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PASSWORD),
					 errmsg("missing or invalid password"),
					 errhint("Put the password in double quotes, unless it begins with a letter and consists of letters, digits, \"_\", \"$\" and \"#\"."),
					 ora_scanner_errposition(*llocp, yyscanner)));
		return cur_token;
	}

	if (yyextra->body_style == OraBody_MAYBE_ANONYMOUS_BLOCK_BEGIN)
	{
		/* If it is the beginning of BEGIN, maybe it is a Transaction or routine_body of function */
		if (cur_token != WORK &&
			cur_token != TRANSACTION &&
			cur_token != ATOMIC &&
			cur_token != ';' &&
			cur_token != ISOLATION &&
			cur_token != READ &&
			cur_token != DEFERRABLE &&
			cur_token != NOT &&
			cur_token != 0)
		{
			yyextra->body_style = OraBody_ANONYMOUS_BLOCK;
		}
	}

	else if (yyextra->body_style == OraBody_MAYBE_ANONYMOUS_BLOCK_DECLARE)
	{
		/* If it is the beginning of DECLARE, maybe the transaction defines a cursor */
		int	token = cur_token;
		bool is_def_cursor_stmt = false;

		if (token_is_col_id(cur_token))
		{
			bool has_cursor = false;

			token = ora_internal_yylex(yyscanner, llocp, &aux1);
			push_back_token(yyscanner, token, &aux1);

			is_def_cursor_stmt = false;
			while (token != 0 && token != ';')
			{
				/*
				 * support anonymous block.
				 * In the PLSQL, the cursor declare must be 'CURSOR ...',
				 * not '... CURSOR ...'.
				 *
				 * PLSQL supports "type xxx is ref cursor" grammer
				 * so we check the last token is ref or not.
				 * declare cursor doesn't support ref for the cursor name.
				 *
				 * Inline function supports cursor
				 * we know it is the cursor of SQL, if the next token
				 * is WITH or FOR or WITHOUT. see details for ora_gram.y about
				 * declare cursor stmt.
				 */
				if (token == CURSOR)
					has_cursor = true;

				token = ora_internal_yylex(yyscanner, llocp, &aux1);
				push_back_token(yyscanner, token, &aux1);

				if (has_cursor &&
					(token == WITH ||
					token == FOR ||
					token == WITHOUT))
				{
					is_def_cursor_stmt = true;
					break;
				}
				else if (has_cursor)
					break;
			}
		}

		if (!is_def_cursor_stmt)
		{
			yyextra->body_style = OraBody_ANONYMOUS_BLOCK;
		}
	}

	if (yyextra->body_style == OraBody_COMPOUND_TRIGGER ||
		yyextra->body_style == OraBody_TRIGGER_CALL)
	{
		if (yyextra->body_style == OraBody_COMPOUND_TRIGGER)
			cur_token = scan_compound_trigger(yyscanner, cur_token, llocp,
											  &aux1);
		else
		{
			/* This is an SQL statement, so no semicolon can be in it. */
			while (cur_token != ';' && cur_token != 0)
				cur_token = internal_yylex(yyscanner, llocp, &aux1);
		}
		return return_trigger_body(yyscanner, cur_token, yyextra->body_start,
								   &aux1, lvalp, llocp);
	}

	if ((yyextra->body_style == OraBody_FUNC && cur_token != SCONST) ||
		(yyextra->body_style == OraBody_ANONYMOUS_BLOCK) ||
		(yyextra->body_style == OraBody_TRIGGER))
	{
		int beginpos = yyextra->body_start;
		int blocklevel = yyextra->body_level;
		bool found_begin = false;
		bool found_foreign_begin = false;
		int subproc_define_level = 0;
		int declared_cases = 0; /* open CASE expressions of declarations */

		/*
		 * Stored routine bodies start after IS or AS.  Skip whitespace
		 * up to the first comment or token, which keeps leading comments
		 * without changing the stored source of comment-free bodies.
		 */
		if (yyextra->body_style == OraBody_FUNC && beginpos >= 0)
		{
			const char *source = yyextra->core_yy_extra.sourcetext;

			if (source == NULL)
				source = yyextra->core_yy_extra.scanbuf;
			while (beginpos < *llocp && scanner_isspace(source[beginpos]))
				beginpos++;
		}

		if (blocklevel > 0)
		{
			found_begin = true;
			found_foreign_begin = true;
		}

		while (cur_token != 0)
		{
			if (beginpos < 0)
				beginpos = unit_begin(yyextra, *llocp);

			if (cur_token == FUNCTION || cur_token == PROCEDURE)
			{
				while (true)
				{
					cur_token = internal_yylex(yyscanner, llocp, &aux1);

					if (cur_token == IS || cur_token == AS)
					{
						subproc_define_level++;
						break;
					}
					if (cur_token == ';' || cur_token == 0)
						break;
				}
			}
			while (cur_token == BEGIN_P)
			{
				cur_token = internal_yylex(yyscanner, llocp, &aux1);
				if (cur_token != ';' && cur_token != '(')
				{
					blocklevel++;
					found_begin = true;
					if (subproc_define_level == 0)
						found_foreign_begin = true;
				}
			}

			if (found_begin)
			{
				if (cur_token == CASE)
				{
					/* Its END doesn't end a subprogram */
					if (blocklevel == 0)
						declared_cases++;
					else
						blocklevel++;
				}
				else if (cur_token == END_P && declared_cases > 0)
					declared_cases--;
				else if (cur_token == END_P)
				{
					if (blocklevel > 0)
					{
						cur_token = internal_yylex(yyscanner, llocp, &aux1);
						if (cur_token == ';')
						{
							blocklevel--;
						}
						else if (cur_token == 0)
						{
							blocklevel--;
							break;
						}
						else if (cur_token != LOOP_P && cur_token != IF_P)
						{
							blocklevel--;
						}
				}

				if (blocklevel == 0)
				{
						if (found_foreign_begin && subproc_define_level == 0)
							break;
						else if (subproc_define_level > 0)
							subproc_define_level--;
					}
				}
			}

			cur_token = internal_yylex(yyscanner, llocp, &aux1);
		}

		if (yyextra->body_style == OraBody_TRIGGER)
			return return_trigger_body(yyscanner, cur_token, beginpos, &aux1,
									   lvalp, llocp);

		if ((cur_token == ';' && blocklevel == 0 &&
			subproc_define_level == 0) ||
			(cur_token == 0 && blocklevel > 0))
		{
			aux1.lval.str = ";";
			ora_push_back_token(yyscanner, ';', aux1.lval.core_yystype, aux1.lloc, 1);

			/* Now revert the un-truncation of the current token */
			yyextra->lookahead_end = yyextra->core_yy_extra.scanbuf +
				aux1.lloc;
			yyextra->lookahead_hold_char = *(yyextra->lookahead_end);
			*(yyextra->lookahead_end) = '\0';
		}

		lvalp->core_yystype.str =
			unit_source(yyextra, beginpos,
						beginpos + strlen(yyextra->core_yy_extra.scanbuf + beginpos));
		*llocp = beginpos;
		cur_token = SCONST;
	}

	else if ((yyextra->body_style == OraBody_PACKAGE ||
		yyextra->body_style == OraBody_PACKAGEBODY ||
		yyextra->body_style == OraBody_TYPEBODY) &&
			cur_token != SCONST)
	{
		int beginpos = yyextra->body_start;
		int blocklevel = yyextra->body_level;
		bool found_end = false;
		int sub_proc_level = 0;
		int declared_cases = 0; /* as above */

		while (cur_token != 0)
		{
			if (beginpos < 0)
				beginpos = unit_begin(yyextra, *llocp);

			if ((yyextra->body_style == OraBody_PACKAGEBODY ||
				yyextra->body_style == OraBody_TYPEBODY) &&
				(cur_token == FUNCTION || cur_token == PROCEDURE))
			{
				while(true)
				{
					cur_token = internal_yylex(yyscanner, llocp, &aux1);

					if (cur_token == IS || cur_token == AS)
					{
						sub_proc_level++;
						break;
					}
					if (cur_token == ';' || cur_token == 0)
						break;
				}
			}

			while (cur_token == BEGIN_P)
			{
				cur_token = internal_yylex(yyscanner, llocp, &aux1);
				if (cur_token != ';' && cur_token != '(')
				{
					blocklevel++;
				}
			}

			if (cur_token == CASE)
			{
				if (blocklevel == 0)
					declared_cases++;
				else
					blocklevel++;
			}
			else if (cur_token == END_P && declared_cases > 0)
				declared_cases--;
			else if (cur_token == END_P)
			{
				if (blocklevel > 0)
				{
					cur_token = internal_yylex(yyscanner, llocp, &aux1);
					if (cur_token == ';')
					{
						blocklevel--;
					}
					else if (cur_token == 0)
					{
						blocklevel--;
						break;
					}
					else if (cur_token != LOOP_P && cur_token != IF_P)
					{
						blocklevel--;
					}

					/*
					 * package body may have init block
					 */
					if ((yyextra->body_style == OraBody_PACKAGEBODY ||
						yyextra->body_style == OraBody_TYPEBODY) &&
						blocklevel == 0)
					{
						if (sub_proc_level > 0)
							sub_proc_level--;
						else
							found_end = true;
					}
				}
				else
					found_end = true;
			}
			if (blocklevel == 0 && found_end && cur_token == ';')
			{
				break;
			}

			cur_token = internal_yylex(yyscanner, llocp, &aux1);
		}

		if ((cur_token == ';'  && blocklevel == 0) ||
			(cur_token == 0    && blocklevel > 0))
		{
			aux1.lval.str = ";";
			ora_push_back_token(yyscanner, ';', aux1.lval.core_yystype,
				aux1.lloc, 1);


			/* Now revert the un-truncation of the current token */
			yyextra->lookahead_end = yyextra->core_yy_extra.scanbuf +
				aux1.lloc;
			yyextra->lookahead_hold_char = *(yyextra->lookahead_end);
			*(yyextra->lookahead_end) = '\0';
		}

		lvalp->core_yystype.str =
			unit_source(yyextra, beginpos,
						beginpos + strlen(yyextra->core_yy_extra.scanbuf + beginpos));
		*llocp = beginpos;
		cur_token = SCONST;
	}

	set_oracle_plsql_body(yyscanner, OraBody_UNKOWN);

	/*
	 * Keep a target name and its alias separate from multiword tokens.  What
	 * [SUB]PARTITION after the name means depends on the next token, below.
	 */
	if (yyextra->insert_target_state != ORA_INSERT_TARGET_NONE && cur_token != UIDENT &&
		!(yyextra->insert_target_state == ORA_INSERT_TARGET_AFTER_NAME &&
		  (cur_token == PARTITION || cur_token == SUBPARTITION)))
	{
		bool		in_target_name = yyextra->insert_target_state == ORA_INSERT_TARGET_NAME;

		cur_token = insert_target_token(yyextra, cur_token, lvalp);
		if (in_target_name || cur_token == INSERT_TARGET_ALIAS)
			return cur_token;
	}

	/*
	 * If this token isn't one that requires lookahead, just return it.  If it
	 * does, determine the token length.  (We could get that via strlen(), but
	 * since we have such a small set of possibilities, hardwiring seems
	 * feasible and more efficient --- at least for the fixed-length cases.)
	 */
	switch (cur_token)
	{
		case CURSOR:
			if (is_cursor_expression(yyscanner, yyextra,
									 yyextra->core_yy_extra.scanbuf + *llocp + 6))
				return CURSOR_LA;
			return cur_token;
		case COLLATION:
			cur_token_length = 9;
			break;
		case FORMAT:
			cur_token_length = 6;
			break;
		case NOT:
			cur_token_length = 3;
			break;
		case NULLS_P:
			cur_token_length = 5;
			break;
		case WITH:
			cur_token_length = 4;
			break;
		case UIDENT:
		case USCONST:
			cur_token_length = strlen(yyextra->core_yy_extra.scanbuf + *llocp);
			break;
		case WITHOUT:
			cur_token_length = 7;
			break;
		case LONG_P:
			cur_token_length = 4;
			break;
		case PACKAGE:
			cur_token_length = 7;
			break;
		case TYPE_P:
			cur_token_length = 4;
			break;
		case REF_P:
			/* here it is a name:  f(ref type), SELECT t.ref alias, FROM ref alias */
			if (yyextra->prev_token == '(' || yyextra->prev_token == ',' ||
				yyextra->prev_token == '.' || yyextra->prev_token == SELECT ||
				yyextra->prev_token == FROM)
				return cur_token;
			cur_token_length = 3;
			break;
		case MEMBER:
			cur_token_length = 6;
			break;
		case CONSTRUCTOR:
			cur_token_length = 11;
			break;
		case STATIC_P:
			cur_token_length = 6;
			break;
		case CONNECT:
			cur_token_length = 7;
			break;
		case ORDER:
			cur_token_length = 5;
			break;
		case IGNORE_P:
			cur_token_length = 6;
			break;
		case RESPECT_P:
			cur_token_length = 7;
			break;
		case FROM:
			/* only f(...) FROM FIRST or LAST is of interest */
			if (yyextra->prev_token != ')')
				return cur_token;
			cur_token_length = 4;
			break;
		case IDENT:
			{
				const char *p = yyextra->core_yy_extra.scanbuf + *llocp;

				if (*p == 'p' || *p == 'P')
				{
					if (strcmp(lvalp->str, "pivot") == 0 &&
						is_pivot_clause(yyscanner, yyextra, p + 5))
						return PIVOT_LA;
				}
				else if (*p == 'u' || *p == 'U')
				{
					if (strcmp(lvalp->str, "unpivot") == 0 &&
						is_pivot_clause(yyscanner, yyextra, p + 7))
						return UNPIVOT_LA;
				}
				return cur_token;
			}
		case STORAGE:
			{
				const char *p = yyextra->core_yy_extra.scanbuf + *llocp + 7;
				int			len = storage_clause_length(yyscanner, yyextra, p);

				if (len == 0)
					return cur_token;
				ora_scanner_skip(len, yyscanner);
				return ORA_STORAGE_CLAUSE;
			}
		case DAY_P:
			if (yyextra->prev_token == ')' &&
				is_interval_expression(yyscanner, yyextra,
									   yyextra->core_yy_extra.scanbuf + *llocp + 3, "SECOND"))
				return DAY_LA;
			return cur_token;
		case YEAR_P:
			if (yyextra->prev_token == ')' &&
				is_interval_expression(yyscanner, yyextra,
									   yyextra->core_yy_extra.scanbuf + *llocp + 4, "MONTH"))
				return YEAR_LA;
			return cur_token;
		case KEEP:
			/* only f(...) KEEP is of interest */
			if (yyextra->prev_token != ')')
				return cur_token;
			cur_token_length = 4;
			break;
		case START:
		case PRIOR:
			if (!source_has_connect_by(yyextra))
				return cur_token;
			cur_token_length = 5;
			break;
		case CONNECT_BY_ROOT:
			if (!source_has_connect_by(yyextra))
				return cur_token;
			cur_token_length = 15;
			break;
		case PARTITION:
			cur_token_length = 9;
			break;
		case SUBPARTITION:
			cur_token_length = 12;
			break;
		case '(':
			cur_token_length = 1;
			break;
		default:
			return cur_token;
	}

	/*
	 * Identify end+1 of current token.  core_yylex() has temporarily stored a
	 * '\0' here, and will undo that when we call it again.  We need to redo
	 * it to fully revert the lookahead call for error reporting purposes.
	 * (There is no '\0' if a longer lookahead has read this token before, as
	 * for the MEMBER in NOT MEMBER OF, the NULLS in IGNORE NULLS, and the "("
	 * in KEEP (DENSE_RANK.)
	 */
	yyextra->lookahead_end = yyextra->core_yy_extra.scanbuf +
		*llocp + cur_token_length;
	Assert(*(yyextra->lookahead_end) == '\0' || cur_token == MEMBER ||
		   cur_token == NULLS_P || cur_token == '(');

	/*
	 * Save and restore *llocp around the call.  It might look like we could
	 * avoid this by just passing &lookahead_yylloc to core_yylex(), but that
	 * does not work because flex actually holds onto the last-passed pointer
	 * internally, and will use that for error reporting.  We need any error
	 * reports to point to the current token, not the next one.
	 */
	cur_yylloc = aux1.lloc;

	/* Get next token, saving outputs into lookahead variables */
	next_token = internal_yylex(yyscanner, llocp, &aux1);
	forward_token(yyscanner, next_token, &aux1);

	*llocp = cur_yylloc;

	/* Now revert the un-truncation of the current token */
	yyextra->lookahead_hold_char = *(yyextra->lookahead_end);
	*(yyextra->lookahead_end) = '\0';

	yyextra->have_lookahead = true;

	/* Replace cur_token if needed, based on lookahead */
	switch (cur_token)
	{
		case FORMAT:
			/* Replace FORMAT by FORMAT_LA if it's followed by JSON */
			switch (next_token)
			{
				case JSON:
					cur_token = FORMAT_LA;
					break;
			}
			break;

		case COLLATION:
			/* Only COLLATION FOR (...) is special, otherwise it's a name */
			if (next_token == FOR)
				cur_token = COLLATION_LA;
			break;

		case NOT:
			/* Replace NOT by NOT_LA if it's followed by BETWEEN, IN, etc */
			switch (next_token)
			{
				case BETWEEN:
				case IN_P:
				case LIKE:
				case ILIKE:
				case SIMILAR:
					cur_token = NOT_LA;
					break;
				case MEMBER:
					{
						/* It can be a column, so look for OF as well. */
						next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
						push_back_token(yyscanner, next_token, &aux1);
						*llocp = cur_yylloc;

						if (next_token == OF)
							cur_token = NOT_LA;
					}
					break;
			}
			break;

		case NULLS_P:
			/* Replace NULLS_P by NULLS_LA if it's followed by FIRST or LAST */
			switch (next_token)
			{
				case FIRST_P:
				case LAST_P:
					cur_token = NULLS_LA;
					break;
			}
			break;

		case PACKAGE:
			/* Replace PACKAGE by PACKAGE_BODY if it's followed by BODY */
			if (next_token == BODY)
				cur_token = PACKAGE_BODY;
			break;

		case TYPE_P:
			/* Replace TYPE by TYPE_BODY if it's followed by BODY. */
			if (next_token == BODY)
				cur_token = TYPE_BODY;
			break;

		case REF_P:
			/* The type REF name, where the name of a type can be quoted */
			if (next_token == IDENT)
				cur_token = REF_LA;
			break;

		case MEMBER:
			/* Distinguish an object method prefix from an identifier. */
			if (next_token == FUNCTION || next_token == PROCEDURE)
				cur_token = MEMBER_LA;
			/* x MEMBER OF y, as opposed to an alias */
			else if (next_token == OF)
				cur_token = MEMBER_OF_LA;
			break;

		case CONSTRUCTOR:
			if (next_token == FUNCTION)
				cur_token = CONSTRUCTOR_LA;
			break;

		case STATIC_P:
			if (next_token == FUNCTION || next_token == PROCEDURE)
				cur_token = STATIC_LA;
			break;

		case CONNECT:
			/* CONNECT BY, as opposed to an alias or privilege name */
			if (next_token == BY)
				cur_token = CONNECT_LA;
			break;

		case ORDER:
			/* ORDER SIBLINGS BY attaches at another place than ORDER BY */
			if (next_token == SIBLINGS)
				cur_token = ORDER_LA;
			break;

		case IGNORE_P:
		case RESPECT_P:
			/*
			 * In LAG(f(x) IGNORE NULLS, 1) OVER (...), the clause belongs to
			 * LAG, but in LAG(x) IGNORE NULLS OVER (...) to what is before it.
			 */
			if (next_token == NULLS_P)
			{
				next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
				push_back_token(yyscanner, next_token, &aux1);
				*llocp = cur_yylloc;
				if (next_token != ')' && next_token != ',')
					cur_token = (cur_token == IGNORE_P) ? IGNORE_LA : RESPECT_LA;
			}
			break;

		case FROM:
			/* NTH_VALUE(...) FROM LAST OVER (...), not a table "last" */
			if (next_token == FIRST_P || next_token == LAST_P)
			{
				next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
				push_back_token(yyscanner, next_token, &aux1);
				*llocp = cur_yylloc;
				if (next_token == OVER || next_token == RESPECT_P ||
					next_token == IGNORE_P)
					cur_token = FROM_LA;
			}
			break;

		case KEEP:
			/* MAX(...) KEEP (DENSE_RANK FIRST ...), not an alias "keep" */
			if (next_token == '(')
			{
				next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
				push_back_token(yyscanner, next_token, &aux1);
				*llocp = cur_yylloc;
				if (next_token == IDENT &&
					pg_strcasecmp(aux1.lval.str, "dense_rank") == 0)
					cur_token = KEEP_LA;
			}
			break;

		case START:
			/* Without this, START would be taken for a table alias */
			if (next_token == WITH)
				cur_token = START_LA;
			break;

		case PRIOR:
			/* It's a column name if qualified or not followed by an operand */
			if (yyextra->prev_token != '.' && token_begins_operand(next_token))
				cur_token = PRIOR_LA;
			break;

		case CONNECT_BY_ROOT:
			if (yyextra->prev_token != '.' && token_begins_operand(next_token))
				cur_token = CONNECT_BY_ROOT_LA;
			break;

		case PARTITION:
		case SUBPARTITION:
			if (partition_follows_alter_action(yyextra->prev_token, next_token))
				cur_token = (cur_token == PARTITION) ? PARTITION_LA : SUBPARTITION_LA;
			else if (cur_token == PARTITION && next_token == FOR)
			{
				/*
				 * PARTITION FOR (...) names a partition by a key value.  Look
				 * at the third token, since PARTITION can also be an alias
				 * followed by FOR UPDATE.
				 */
				next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
				push_back_token(yyscanner, next_token, &aux1);
				*llocp = cur_yylloc;
				if (next_token == '(')
					cur_token = PARTITION_LA;
			}

			/* INSERT INTO tab PARTITION (p): no alias here */
			if (yyextra->insert_target_state == ORA_INSERT_TARGET_AFTER_NAME &&
				(next_token == '(' || cur_token == PARTITION_LA))
			{
				yyextra->insert_target_state = ORA_INSERT_TARGET_NONE;
				return cur_token;
			}
			break;

		case WITH:
			/* Replace WITH by WITH_LA if it's followed by TIME or ORDINALITY */
			switch (next_token)
			{
				case TIME:
				case ORDINALITY:
					cur_token = WITH_LA;
					break;
				case LOCAL:	
					{
						/*
						 * Get third token, if it is TIME return WITH_LA
						 * otherwise return WITH.
						 */
						next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
						push_back_token(yyscanner, next_token, &aux1);

						if (next_token == TIME)
							cur_token = WITH_LA;
					}
					break;
			}
			break;

		case WITHOUT:
			/* Replace WITHOUT by WITHOUT_LA if it's followed by TIME */
			switch (next_token)
			{
				case TIME:
					cur_token = WITHOUT_LA;
					break;
			}
			break;

		case LONG_P:
			switch (next_token)
				{
				case RAW_P:
					yyextra->loc_pushback++;	/* eat RAW_P token */
					cur_token = LONG_RAW;
					break;
				}
			break;

		case UIDENT:
		case USCONST:
			/* Look ahead for UESCAPE */
			if (next_token == UESCAPE)
			{
				/* Yup, so get third token, which had better be SCONST */
				const char *escstr;

				/* Un-truncate current token so errors point to third token */
				*(yyextra->lookahead_end) = yyextra->lookahead_hold_char;

				/* Get third token using ora_core_yylex() and don't push it into cache arrays */
				next_token = ora_internal_yylex(yyscanner, llocp, &aux1);

				/* If we throw error here, it will point to third token */
				if (next_token != SCONST)
					ora_scanner_yyerror("UESCAPE must be followed by a simple string literal",
									yyscanner);

				escstr = aux1.lval.str;
				if (strlen(escstr) != 1 || !check_uescapechar(escstr[0]))
					ora_scanner_yyerror("invalid Unicode escape character",
									yyscanner);

				/* Apply Unicode conversion */
				lvalp->core_yystype.str =
					str_udeescape(lvalp->core_yystype.str,
								  escstr[0],
								  *llocp,
								  yyscanner);

				/*
				 * We don't need to revert the un-truncation of UESCAPE.  What
				 * we do want to do is  eat one-token within cache array, thereby
				 * consuming all three tokens.
				 */
				yyextra->loc_pushback++;
			}
			else
			{
				/* No UESCAPE, so convert using default escape character */
				lvalp->core_yystype.str =
					str_udeescape(lvalp->core_yystype.str,
								  '\\',
								  *llocp,
								  yyscanner);
			}

			if (cur_token == UIDENT)
			{
				/* It's an identifier, so truncate as appropriate */
				truncate_identifier(lvalp->core_yystype.str,
									strlen(lvalp->core_yystype.str),
									true);
				cur_token = IDENT;
			}
			else if (cur_token == USCONST)
			{
				cur_token = SCONST;
			}
			break;

		case '(':
			/*
			 * Combine the three tokens "(" "+" ")" into one ORAJOINOPR token
			 * (the Oracle outer join operator).  Whitespace and comments may
			 * appear between them, which is why this is done here with
			 * lookahead rather than as a scanner rule.
			 */
			if (next_token == '+')
			{
				/* fetch the third token directly (not via the cache) */
				next_token = ora_internal_yylex(yyscanner, llocp, &aux1);
				if (next_token == ')')
				{
					cur_token = ORAJOINOPR;
					/*
					 * Consume the cached '+'; the ')' just fetched is
					 * simply dropped.  lookahead_end / lookahead_hold_char
					 * were already set up for '(' by the common lookahead
					 * code above and still point one past '(' with the real
					 * character saved, so leave them alone -- recomputing
					 * lookahead_hold_char here would capture the scanner's
					 * temporary '\0' after ')' instead of the real byte.
					 */
					yyextra->loc_pushback++;
				}
				else
				{
					/* not "(+)": keep '(', replay the cached '+' then this token */
					push_back_token(yyscanner, next_token, &aux1);
				}

				/*
				 * ora_internal_yylex() above moved *llocp to the third
				 * token; restore it to '(' so this token is reported at the
				 * right position (matching the matched and unmatched cases).
				 */
				*llocp = cur_yylloc;
			}
			break;
	}

	return insert_target_token(yyextra, cur_token, lvalp);
}

/*
 * Sets the current syntax type.
 */
void set_oracle_plsql_body(ora_core_yyscan_t yyscanner, OraBodyStyle body_style)
{

	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	yyextra->body_style = body_style;

	set_oracle_plsql_bodystart(yyscanner, -1, 0);
}

/*
 * Sets the current syntax position.
 */
void set_oracle_plsql_bodystart(ora_core_yyscan_t yyscanner, int body_start, int body_level)
{

	ora_base_yy_extra_type *yyextra = pg_yyget_extra(yyscanner);
	yyextra->body_start = body_start;
	yyextra->body_level = body_level;
}

/* convert hex digit (caller should have verified that) to value */
static unsigned int
hexval(unsigned char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 0xA;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 0xA;
	elog(ERROR, "invalid hexadecimal digit");
	return 0;					/* not reached */
}

/* is Unicode code point acceptable? */
static void
check_unicode_value(pg_wchar c)
{
	if (!is_valid_unicode_codepoint(c))
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("invalid Unicode escape value")));
}

/* is 'escape' acceptable as Unicode escape character (UESCAPE syntax) ? */
static bool
check_uescapechar(unsigned char escape)
{
	if (isxdigit(escape)
		|| escape == '+'
		|| escape == '\''
		|| escape == '"'
		|| scanner_isspace(escape))
		return false;
	else
		return true;
}

/*
 * Process Unicode escapes in "str", producing a palloc'd plain string
 *
 * escape: the escape character to use
 * position: start position of U&'' or U&"" string token
 * yyscanner: context information needed for error reports
 */
static char *
str_udeescape(const char *str, char escape,
			  int position, ora_core_yyscan_t yyscanner)
{
	const char *in;
	char	   *new,
			   *out;
	size_t		new_len;
	pg_wchar	pair_first = 0;
	OraScannerCallbackState scbstate;

	/*
	 * Guesstimate that result will be no longer than input, but allow enough
	 * padding for Unicode conversion.
	 */
	new_len = strlen(str) + MAX_UNICODE_EQUIVALENT_STRING + 1;
	new = palloc(new_len);

	in = str;
	out = new;
	while (*in)
	{
		/* Enlarge string if needed */
		size_t		out_dist = out - new;

		if (out_dist > new_len - (MAX_UNICODE_EQUIVALENT_STRING + 1))
		{
			new_len *= 2;
			new = repalloc(new, new_len);
			out = new + out_dist;
		}

		if (in[0] == escape)
		{
			/*
			 * Any errors reported while processing this escape sequence will
			 * have an error cursor pointing at the escape.
			 */
			ora_setup_scanner_errposition_callback(&scbstate, yyscanner,
											   in - str + position + 3);	/* 3 for U&" */
			if (in[1] == escape)
			{
				if (pair_first)
					goto invalid_pair;
				*out++ = escape;
				in += 2;
			}
			else if (isxdigit((unsigned char) in[1]) &&
					 isxdigit((unsigned char) in[2]) &&
					 isxdigit((unsigned char) in[3]) &&
					 isxdigit((unsigned char) in[4]))
			{
				pg_wchar	unicode;

				unicode = (hexval(in[1]) << 12) +
					(hexval(in[2]) << 8) +
					(hexval(in[3]) << 4) +
					hexval(in[4]);
				check_unicode_value(unicode);
				if (pair_first)
				{
					if (is_utf16_surrogate_second(unicode))
					{
						unicode = surrogate_pair_to_codepoint(pair_first, unicode);
						pair_first = 0;
					}
					else
						goto invalid_pair;
				}
				else if (is_utf16_surrogate_second(unicode))
					goto invalid_pair;

				if (is_utf16_surrogate_first(unicode))
					pair_first = unicode;
				else
				{
					pg_unicode_to_server(unicode, (unsigned char *) out);
					out += strlen(out);
				}
				in += 5;
			}
			else if (in[1] == '+' &&
					 isxdigit((unsigned char) in[2]) &&
					 isxdigit((unsigned char) in[3]) &&
					 isxdigit((unsigned char) in[4]) &&
					 isxdigit((unsigned char) in[5]) &&
					 isxdigit((unsigned char) in[6]) &&
					 isxdigit((unsigned char) in[7]))
			{
				pg_wchar	unicode;

				unicode = (hexval(in[2]) << 20) +
					(hexval(in[3]) << 16) +
					(hexval(in[4]) << 12) +
					(hexval(in[5]) << 8) +
					(hexval(in[6]) << 4) +
					hexval(in[7]);
				check_unicode_value(unicode);
				if (pair_first)
				{
					if (is_utf16_surrogate_second(unicode))
					{
						unicode = surrogate_pair_to_codepoint(pair_first, unicode);
						pair_first = 0;
					}
					else
						goto invalid_pair;
				}
				else if (is_utf16_surrogate_second(unicode))
					goto invalid_pair;

				if (is_utf16_surrogate_first(unicode))
					pair_first = unicode;
				else
				{
					pg_unicode_to_server(unicode, (unsigned char *) out);
					out += strlen(out);
				}
				in += 8;
			}
			else
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("invalid Unicode escape"),
						 errhint("Unicode escapes must be \\XXXX or \\+XXXXXX.")));

			ora_cancel_scanner_errposition_callback(&scbstate);
		}
		else
		{
			if (pair_first)
				goto invalid_pair;

			*out++ = *in++;
		}
	}

	/* unfinished surrogate pair? */
	if (pair_first)
		goto invalid_pair;

	*out = '\0';
	return new;

	/*
	 * We might get here with the error callback active, or not.  Call
	 * scanner_errposition to make sure an error cursor appears; if the
	 * callback is active, this is duplicative but harmless.
	 */
invalid_pair:
	ereport(ERROR,
			(errcode(ERRCODE_SYNTAX_ERROR),
			 errmsg("invalid Unicode surrogate pair"),
			 ora_scanner_errposition(in - str + position + 3,	/* 3 for U&" */
								 yyscanner)));
	return NULL;				/* keep compiler quiet */
}

static Datum
oracle_pg_get_keywords(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext oldcontext;
		TupleDesc	tupdesc;

		funcctx = SRF_FIRSTCALL_INIT();
		oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
			elog(ERROR, "return type must be a row type");
		funcctx->tuple_desc = tupdesc;
		funcctx->attinmeta = TupleDescGetAttInMetadata(tupdesc);

		MemoryContextSwitchTo(oldcontext);
	}

	funcctx = SRF_PERCALL_SETUP();

	if (funcctx->call_cntr < OraScanKeywords.num_keywords)
	{
		char	   *values[5];
		HeapTuple	tuple;

		/* cast-away-const is ugly but alternatives aren't much better */
		values[0] = unconstify(char *,
							   GetScanKeyword(funcctx->call_cntr,
											  &OraScanKeywords));

		switch (OraScanKeywordCategories[funcctx->call_cntr])
		{
			case UNRESERVED_KEYWORD:
				values[1] = "U";
				values[3] = _("unreserved");
				break;
			case COL_NAME_KEYWORD:
				values[1] = "C";
				values[3] = _("unreserved (cannot be function or type name)");
				break;
			case TYPE_FUNC_NAME_KEYWORD:
				values[1] = "T";
				values[3] = _("reserved (can be function or type name)");
				break;
			case RESERVED_KEYWORD:
				values[1] = "R";
				values[3] = _("reserved");
				break;
			default:			/* shouldn't be possible */
				values[1] = NULL;
				values[3] = NULL;
				break;
		}

		if (OraScanKeywordBareLabel[funcctx->call_cntr])
		{
			values[2] = "true";
			values[4] = _("can be bare label");
		}
		else
		{
			values[2] = "false";
			values[4] = _("requires AS");
		}

		tuple = BuildTupleFromCStrings(funcctx->attinmeta, values);

		SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
	}

	SRF_RETURN_DONE(funcctx);
}

static void
oracle_fill_in_constant_lengths(void *jjstate, const char *query,
						 int query_loc)
{
	JumbleState	*jstate;
	LocationLen *locs;
	ora_core_yyscan_t yyscanner;
	ora_core_yy_extra_type yyextra;
	ora_core_YYSTYPE yylval;
	YYLTYPE		yylloc;
	int			last_loc = -1;
	int			i;

	/*
	 * Sort the records by location so that we can process them in order while
	 * scanning the query text.
	 */
	jstate = (JumbleState *)jjstate;
	if (jstate->clocations_count > 1)
		qsort(jstate->clocations, jstate->clocations_count,
			  sizeof(LocationLen), oracle_comp_location);
	locs = jstate->clocations;

	/* initialize the flex scanner --- should match oracle_raw_parser() */
	yyscanner = ora_scanner_init(query,
							 &yyextra,
							 &OraScanKeywords,
							 OraScanKeywordTokens);

	/* we don't want to re-emit any escape string warnings */
	yyextra.escape_string_warning = false;

	/* Search for each constant, in sequence */
	for (i = 0; i < jstate->clocations_count; i++)
	{
		int			loc = locs[i].location;
		int			tok;

		/* Adjust recorded location if we're dealing with partial string */
		loc -= query_loc;

		Assert(loc >= 0);

		if (locs[i].squashed)
			continue;			/* squashable list, ignore */
		
		if (loc <= last_loc)
			continue;			/* Duplicate constant, ignore */

		/* Lex tokens until we find the desired constant */
		for (;;)
		{
			tok = ora_core_yylex(&yylval, &yylloc, yyscanner);

			/* We should not hit end-of-string, but if we do, behave sanely */
			if (tok == 0)
				break;			/* out of inner for-loop */

			/*
			 * We should find the token position exactly, but if we somehow
			 * run past it, work with that.
			 */
			if (yylloc >= loc)
			{
				if (query[loc] == '-')
				{
					/*
					 * It's a negative value - this is the one and only case
					 * where we replace more than a single token.
					 *
					 * Do not compensate for the core system's special-case
					 * adjustment of location to that of the leading '-'
					 * operator in the event of a negative constant.  It is
					 * also useful for our purposes to start from the minus
					 * symbol.  In this way, queries like "select * from foo
					 * where bar = 1" and "select * from foo where bar = -2"
					 * will have identical normalized query strings.
					 */
					tok = ora_core_yylex(&yylval, &yylloc, yyscanner);
					if (tok == 0)
						break;	/* out of inner for-loop */
				}

				/*
				 * We now rely on the assumption that flex has placed a zero
				 * byte after the text of the current token in scanbuf.
				 */
				locs[i].length = strlen(yyextra.scanbuf + loc);
				break;			/* out of inner for-loop */
			}
		}

		/* If we hit end-of-string, give up, leaving remaining lengths -1 */
		if (tok == 0)
			break;

		last_loc = loc;
	}

	ora_scanner_finish(yyscanner);
}

/*
 * Quote an identifier for Oracle mode, if necessary.
 *
 * The scanner converts a name in double quotes that has only capital letters,
 * or only small ones, to the other case if ivorysql.identifier_case_switch is
 * interchange.  So do the same here for the setting in case_switch, as the
 * result has to be read as this name again.  If it is lowercase, the scanner converts a name with
 * only capital letters, and there is no other way to write this name than
 * U&"NAME", which the scanner never converts.
 */
static const char *
oracle_quote_identifier(const char *ident, int case_switch, bool quote_all)
{
	/*
	 * Can avoid quoting if ident starts with a lowercase letter or underscore
	 * and contains only lowercase letters, digits, underscores, and the
	 * special characters # and $ (for Oracle compatibility), *and* is not any
	 * SQL keyword.  Otherwise, supply quotes.
	 */
	int			nquotes = 0;
	bool		safe;
	const char *ptr;
	char	   *result;
	char	   *optr;

	/*
	 * would like to use <ctype.h> macros here, but they might yield unwanted
	 * locale-specific results...
	 */
	safe = ((ident[0] >= 'a' && ident[0] <= 'z') || ident[0] == '_');

	for (ptr = ident; *ptr; ptr++)
	{
		char		ch = *ptr;

		if ((ch >= 'a' && ch <= 'z') ||
			(ch >= '0' && ch <= '9') ||
			(ch == '_') ||
			(ch == '#') ||
			(ch == '$'))
		{
			/* okay */
		}
		else
		{
			safe = false;
			if (ch == '"')
				nquotes++;
		}
	}

	if (quote_all)
		safe = false;

	if (safe)
	{
		/*
		 * Check for keyword.  We quote keywords except for unreserved ones.
		 * (In some cases we could avoid quoting a col_name or type_func_name
		 * keyword, but it seems much harder than it's worth to tell that.)
		 *
		 * Note: ScanKeywordLookup() does case-insensitive comparison, but
		 * that's fine, since we already know we have all-lower-case.
		 *
		 * PRIOR and CONNECT_BY_ROOT are unreserved, but next to a CONNECT BY
		 * clause a column with such a name could be taken for the operator:
		 * see token_begins_operand().  REF before a name, such as the alias of
		 * a table, is taken for a type.
		 */
		int			kwnum = ScanKeywordLookup(ident, &OraScanKeywords);

		if (kwnum >= 0 &&
			(OraScanKeywordCategories[kwnum] != UNRESERVED_KEYWORD ||
			 OraScanKeywordTokens[kwnum] == PRIOR ||
			 OraScanKeywordTokens[kwnum] == CONNECT_BY_ROOT ||
			 OraScanKeywordTokens[kwnum] == REF_P))
			safe = false;
	}

	if (safe)
		return ident;			/* no change needed */

	if (enable_case_switch && !identifier_case_from_pg_dump)
	{
		if (case_switch == INTERCHANGE)
			ident = identifier_case_transform(ident, strlen(ident));
		else if (case_switch == LOWERCASE &&
				 identifier_is_upper(ident, strlen(ident)))
		{
			StringInfoData buf;

			initStringInfo(&buf);
			appendStringInfoString(&buf, "U&\"");
			for (ptr = ident; *ptr; ptr++)
			{
				if (*ptr == '"' || *ptr == '\\')
					appendStringInfoChar(&buf, *ptr);
				appendStringInfoChar(&buf, *ptr);
			}
			appendStringInfoChar(&buf, '"');
			return buf.data;
		}
	}

	result = (char *) palloc(strlen(ident) + nquotes + 2 + 1);

	optr = result;
	*optr++ = '"';
	for (ptr = ident; *ptr; ptr++)
	{
		char		ch = *ptr;

		if (ch == '"')
			*optr++ = '"';
		*optr++ = ch;
	}
	*optr++ = '"';
	*optr = '\0';

	return result;
}
