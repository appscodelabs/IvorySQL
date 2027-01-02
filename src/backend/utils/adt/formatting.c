/*-------------------------------------------------------------------------
 * formatting.c
 *
 * src/backend/utils/adt/formatting.c
 *
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 *	 Portions Copyright (c) 1999-2026, PostgreSQL Global Development Group
 *
 *
 *	 TO_CHAR(); TO_TIMESTAMP(); TO_DATE(); TO_NUMBER();
 *
 *	 The PostgreSQL routines for a timestamp/int/float/numeric formatting,
 *	 inspired by the Oracle TO_CHAR() / TO_DATE() / TO_NUMBER() routines.
 *
 *
 *	 Cache & Memory:
 *	Routines use (itself) internal cache for format pictures.
 *
 *	The cache uses a static buffer and is persistent across transactions.  If
 *	the format-picture is bigger than the cache buffer, the parser is called
 *	always.
 *
 *	 NOTE for Number version:
 *	All in this version is implemented as keywords ( => not used
 *	suffixes), because a format picture is for *one* item (number)
 *	only. It not is as a timestamp version, where each keyword (can)
 *	has suffix.
 *
 *	 NOTE for Timestamp routines:
 *	In this module the POSIX 'struct tm' type is *not* used, but rather
 *	PgSQL type, which has tm_mon based on one (*non* zero) and
 *	year *not* based on 1900, but is used full year number.
 *	Module supports AD / BC / AM / PM.
 *
 *	Supported types for to_char():
 *
 *		Timestamp, Numeric, int4, int8, float4, float8
 *
 *	Supported types for reverse conversion:
 *
 *		Timestamp	- to_timestamp()
 *		Date		- to_date()
 *		Numeric		- to_number()
 *
 *
 *	Karel Zak
 *
 * TODO
 *	- better number building (formatting) / parsing, now it isn't
 *		  ideal code
 *	- use Assert()
 *	- add support for number spelling
 *	- add support for string to string formatting (we must be better
 *	  than Oracle :-),
 *		to_char('Hello', 'X X X X X') -> 'H e l l o'
 *
 *-------------------------------------------------------------------------
 */

#ifdef DEBUG_TO_FROM_CHAR
#define DEBUG_elog_output	DEBUG3
#endif

#include "postgres.h"

#include <ctype.h>
#include <unistd.h>
#include <math.h>
#include <float.h>
#include <limits.h>

#include "catalog/pg_type.h"
#include "common/int.h"
#include "mb/pg_wchar.h"
#include "nodes/miscnodes.h"
#include "nodes/nodeFuncs.h"
#include "parser/scansup.h"
#include "utils/builtins.h"
#include "utils/date.h"
#include "utils/datetime.h"
#include "utils/formatting.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/ora_compatible.h"
#include "utils/ora_errnum.h"
#include "utils/ora_nls.h"
#include "utils/ora_timestamptz.h"
#include "utils/pg_locale.h"
#include "utils/snapmgr.h"
#include "varatt.h"
#include <time.h>

/*
 * Routines flags
 */
#define DCH_FLAG		0x1		/* DATE-TIME flag	*/
#define NUM_FLAG		0x2		/* NUMBER flag	*/
#define STD_FLAG		0x4		/* STANDARD flag	*/
#define ORA_FLAG		0x8		/* format elements of Oracle */

/*
 * KeyWord Index (ascii from position 32 (' ') to 126 (~))
 */
#define KeyWord_INDEX_SIZE		('~' - ' ')
#define KeyWord_INDEX_FILTER(_c)	((_c) <= ' ' || (_c) >= '~' ? 0 : 1)

/*
 * Maximal length of one node
 */
#define DCH_MAX_ITEM_SIZ	   12	/* max localized day name		*/
#define ORA_DCH_MAX_ITEM_SIZ   32	/* the same for Oracle, which has DL */
#define NUM_MAX_ITEM_SIZ		8	/* roman number (RN has 15 chars)	*/

#define MAX_L10N_DATA			80	/* max localized day or month name */

/*
 * Format parser structs
 */

enum KeySuffixType
{
	SUFFTYPE_PREFIX = 1,
	SUFFTYPE_POSTFIX = 2,
};

typedef struct
{
	const char *name;			/* suffix string		*/
	size_t		len;			/* suffix length		*/
	int			id;				/* used in node->suffix */
	enum KeySuffixType type;	/* prefix / postfix		*/
} KeySuffix;

/*
 * FromCharDateMode
 *
 * This value is used to nominate one of several distinct (and mutually
 * exclusive) date conventions that a keyword can belong to.
 */
typedef enum
{
	FROM_CHAR_DATE_NONE = 0,	/* Value does not affect date mode. */
	FROM_CHAR_DATE_GREGORIAN,	/* Gregorian (day, month, year) style date */
	FROM_CHAR_DATE_ISOWEEK,		/* ISO 8601 week date */
} FromCharDateMode;

typedef struct
{
	const char *name;
	size_t		len;
	int			id;
	bool		is_digit;
	FromCharDateMode date_mode;
} KeyWord;

enum FormatNodeType
{
	NODE_TYPE_END = 1,
	NODE_TYPE_ACTION = 2,
	NODE_TYPE_CHAR = 3,
	NODE_TYPE_SEPARATOR = 4,
	NODE_TYPE_SPACE = 5,
};

typedef struct
{
	enum FormatNodeType type;
	char		character[MAX_MULTIBYTE_CHAR_LEN + 1];	/* if type is CHAR */
	uint8		suffix;			/* keyword prefix/suffix code, if any
								 * (DCH_SUFFIX_*) */
	const KeyWord *key;			/* if type is ACTION */
	bool		sep;
} FormatNode;


/*
 * Full months
 */
static const char *const months_full[] = {
	"January", "February", "March", "April", "May", "June", "July",
	"August", "September", "October", "November", "December", NULL
};

static const char *const days_short[] = {
	"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", NULL
};

/*
 * AD / BC
 *
 *	There is no 0 AD.  Years go from 1 BC to 1 AD, so we make it
 *	positive and map year == -1 to year zero, and shift all negative
 *	years up one.  For interval years, we just return the year.
 */
#define ADJUST_YEAR(year, is_interval)	((is_interval) ? (year) : ((year) <= 0 ? -((year) - 1) : (year)))
#define ORAADJUST_YEAR(year, is_interval)	((is_interval) ? (year) : ((year) <= 0 ? ((year) - 1) : (year)))

#define A_D_STR		"A.D."
#define a_d_STR		"a.d."
#define AD_STR		"AD"
#define ad_STR		"ad"

#define B_C_STR		"B.C."
#define b_c_STR		"b.c."
#define BC_STR		"BC"
#define bc_STR		"bc"

/*
 * AD / BC strings for seq_search.
 *
 * These are given in two variants, a long form with periods and a standard
 * form without.
 *
 * The array is laid out such that matches for AD have an even index, and
 * matches for BC have an odd index.  So the boolean value for BC is given by
 * taking the array index of the match, modulo 2.
 */
static const char *const adbc_strings[] = {ad_STR, bc_STR, AD_STR, BC_STR, NULL};
static const char *const adbc_strings_long[] = {a_d_STR, b_c_STR, A_D_STR, B_C_STR, NULL};

/*
 * AM / PM
 */
#define A_M_STR		"A.M."
#define a_m_STR		"a.m."
#define AM_STR		"AM"
#define am_STR		"am"

#define P_M_STR		"P.M."
#define p_m_STR		"p.m."
#define PM_STR		"PM"
#define pm_STR		"pm"

/*
 * AM / PM strings for seq_search.
 *
 * These are given in two variants, a long form with periods and a standard
 * form without.
 *
 * The array is laid out such that matches for AM have an even index, and
 * matches for PM have an odd index.  So the boolean value for PM is given by
 * taking the array index of the match, modulo 2.
 */
static const char *const ampm_strings[] = {am_STR, pm_STR, AM_STR, PM_STR, NULL};
static const char *const ampm_strings_long[] = {a_m_STR, p_m_STR, A_M_STR, P_M_STR, NULL};

/*
 * Months in roman-numeral
 * (Must be in reverse order for seq_search (in FROM_CHAR), because
 *	'VIII' must have higher precedence than 'V')
 */
static const char *const rm_months_upper[] =
{"XII", "XI", "X", "IX", "VIII", "VII", "VI", "V", "IV", "III", "II", "I", NULL};

static const char *const rm_months_lower[] =
{"xii", "xi", "x", "ix", "viii", "vii", "vi", "v", "iv", "iii", "ii", "i", NULL};

/*
 * Roman numerals
 */
static const char *const rm1[] = {"I", "II", "III", "IV", "V", "VI", "VII", "VIII", "IX", NULL};
static const char *const rm10[] = {"X", "XX", "XXX", "XL", "L", "LX", "LXX", "LXXX", "XC", NULL};
static const char *const rm100[] = {"C", "CC", "CCC", "CD", "D", "DC", "DCC", "DCCC", "CM", NULL};

/*
 * MACRO: Check if the current and next characters form a valid subtraction
 * combination for roman numerals.
 */
#define IS_VALID_SUB_COMB(curr, next) \
	(((curr) == 'I' && ((next) == 'V' || (next) == 'X')) || \
	 ((curr) == 'X' && ((next) == 'L' || (next) == 'C')) || \
	 ((curr) == 'C' && ((next) == 'D' || (next) == 'M')))

/*
 * MACRO: Roman numeral value, or 0 if character isn't a roman numeral.
 */
#define ROMAN_VAL(r) \
	((r) == 'I' ? 1 : \
	 (r) == 'V' ? 5 : \
	 (r) == 'X' ? 10 : \
	 (r) == 'L' ? 50 : \
	 (r) == 'C' ? 100 : \
	 (r) == 'D' ? 500 : \
	 (r) == 'M' ? 1000 : 0)

/*
 * 'MMMDCCCLXXXVIII' (3888) is the longest valid roman numeral (15 characters).
 */
#define MAX_ROMAN_LEN	15

/*
 * Ordinal postfixes
 */
static const char *const numTH[] = {"ST", "ND", "RD", "TH", NULL};
static const char *const numth[] = {"st", "nd", "rd", "th", NULL};

/*
 * Flags & Options:
 */
enum TH_Case
{
	TH_UPPER = 1,
	TH_LOWER = 2,
};

enum NUMDesc_lsign
{
	NUM_LSIGN_PRE = -1,
	NUM_LSIGN_POST = 1,
	NUM_LSIGN_NONE = 0,
};

/*
 * Number description struct
 */
typedef struct
{
	int			pre;			/* (count) numbers before decimal */
	int			post;			/* (count) numbers after decimal */
	enum NUMDesc_lsign lsign;	/* want locales sign */
	int			flag;			/* number parameters (NUM_F_*) */
	int			pre_lsign_num;	/* tmp value for lsign */
	int			multi;			/* multiplier for 'V' */
	int			zero_start;		/* position of first zero */
	int			zero_end;		/* position of last zero */
	bool		need_locale;	/* needs it locale */
} NUMDesc;

/*
 * Flags for NUMBER version
 */
#define NUM_F_DECIMAL		(1 << 1)
#define NUM_F_LDECIMAL		(1 << 2)
#define NUM_F_ZERO			(1 << 3)
#define NUM_F_BLANK			(1 << 4)
#define NUM_F_FILLMODE		(1 << 5)
#define NUM_F_LSIGN			(1 << 6)
#define NUM_F_BRACKET		(1 << 7)
#define NUM_F_MINUS			(1 << 8)
#define NUM_F_PLUS			(1 << 9)
#define NUM_F_ROMAN			(1 << 10)
#define NUM_F_MULTI			(1 << 11)
#define NUM_F_PLUS_POST		(1 << 12)
#define NUM_F_MINUS_POST	(1 << 13)
#define NUM_F_EEEE			(1 << 14)

/*
 * Tests
 */
#define IS_DECIMAL(_f)	((_f)->flag & NUM_F_DECIMAL)
#define IS_LDECIMAL(_f) ((_f)->flag & NUM_F_LDECIMAL)
#define IS_ZERO(_f) ((_f)->flag & NUM_F_ZERO)
#define IS_BLANK(_f)	((_f)->flag & NUM_F_BLANK)
#define IS_FILLMODE(_f) ((_f)->flag & NUM_F_FILLMODE)
#define IS_BRACKET(_f)	((_f)->flag & NUM_F_BRACKET)
#define IS_MINUS(_f)	((_f)->flag & NUM_F_MINUS)
#define IS_LSIGN(_f)	((_f)->flag & NUM_F_LSIGN)
#define IS_PLUS(_f) ((_f)->flag & NUM_F_PLUS)
#define IS_ROMAN(_f)	((_f)->flag & NUM_F_ROMAN)
#define IS_MULTI(_f)	((_f)->flag & NUM_F_MULTI)
#define IS_EEEE(_f)		((_f)->flag & NUM_F_EEEE)

/*
 * Format picture cache
 *
 * We will cache datetime format pictures up to DCH_CACHE_SIZE bytes long;
 * likewise number format pictures up to NUM_CACHE_SIZE bytes long.
 *
 * For simplicity, the cache entries are fixed-size, so they allow for the
 * worst case of a FormatNode for each byte in the picture string.
 *
 * The CACHE_SIZE constants are computed to make sizeof(DCHCacheEntry) and
 * sizeof(NUMCacheEntry) be powers of 2, or just less than that, so that
 * we don't waste too much space by palloc'ing them individually.  Be sure
 * to adjust those macros if you add fields to those structs.
 *
 * The max number of entries in each cache is DCH_CACHE_ENTRIES
 * resp. NUM_CACHE_ENTRIES.
 */
#define DCH_CACHE_OVERHEAD \
	MAXALIGN(sizeof(bool) + sizeof(int))
#define NUM_CACHE_OVERHEAD \
	MAXALIGN(sizeof(bool) + sizeof(int) + sizeof(NUMDesc))

#define DCH_CACHE_SIZE \
	((2048 - DCH_CACHE_OVERHEAD) / (sizeof(FormatNode) + sizeof(char)) - 1)
#define NUM_CACHE_SIZE \
	((1024 - NUM_CACHE_OVERHEAD) / (sizeof(FormatNode) + sizeof(char)) - 1)

#define DCH_CACHE_ENTRIES	20
#define NUM_CACHE_ENTRIES	20

typedef struct
{
	FormatNode	format[DCH_CACHE_SIZE + 1];
	char		str[DCH_CACHE_SIZE + 1];
	bool		std;
	bool		ora;			/* made with the elements of Oracle? */
	int			mode;			/* compatible_db when it was made */
	bool		valid;
	int			age;
} DCHCacheEntry;

typedef struct
{
	FormatNode	format[NUM_CACHE_SIZE + 1];
	char		str[NUM_CACHE_SIZE + 1];
	bool		valid;
	int			age;
	NUMDesc		Num;
} NUMCacheEntry;

/* global cache for date/time format pictures */
static DCHCacheEntry *DCHCache[DCH_CACHE_ENTRIES];
static int	n_DCHCache = 0;		/* current number of entries */
static int	DCHCounter = 0;		/* aging-event counter */

/* global cache for number format pictures */
static NUMCacheEntry *NUMCache[NUM_CACHE_ENTRIES];
static int	n_NUMCache = 0;		/* current number of entries */
static int	NUMCounter = 0;		/* aging-event counter */

/*
 * For char->date/time conversion
 */
typedef struct
{
	FromCharDateMode mode;
	int			hh;
	int			pm;
	int			mi;
	int			ss;
	int			ssss;
	int			d;				/* stored as 1-7, Sunday = 1, 0 means missing */
	int			dd;
	int			ddd;
	int			mm;
	int			ms;
	int			year;
	int			bc;
	int			ww;
	int			w;
	int			cc;
	int			j;
	int			us;
	int			yysz;			/* is it YY or YYYY ?  0 if there is no year */
	int			era;			/* of a calendar of Oracle, from 1 */
	bool		has_mm;			/* was there a month as a number? */
	bool		has_hh;			/* and these, which can be 0 */
	bool		has_mi;
	bool		has_ss;
	bool		has_ssss;
	bool		ora_type;		/* is it for one of Oracle's types? */
	bool		clock_12_hour;	/* 12 or 24 hour clock? */
	int			tzsign;			/* +1, -1, or 0 if no TZH/TZM fields */
	int			tzh;
	int			tzm;
	int			ff;				/* fractional precision */
	bool		has_tz;			/* was there a TZ field? */
	int			gmtoffset;		/* GMT offset of fixed-offset zone abbrev */
	pg_tz	   *tzp;			/* pg_tz for dynamic abbrev */
	const char *abbrev;			/* dynamic abbrev */
	char	   *region;			/* time zone region from TZR */
	char	   *region_abbrev;	/* its abbreviation from TZD */
} TmFromChar;

/* 31 December 9999 */
#define ORA_MAX_JULIAN_DAY	5373484

#define ZERO_tmfc(_X) memset(_X, 0, sizeof(TmFromChar))

struct fmt_tz					/* do_to_timestamp's timezone info output */
{
	bool		has_tz;			/* was there any TZ/TZH/TZM field? */
	int			gmtoffset;		/* GMT offset in seconds */
};

/*
 * Debug
 */
#ifdef DEBUG_TO_FROM_CHAR
#define DEBUG_TMFC(_X) \
		elog(DEBUG_elog_output, "TMFC:\nmode %d\nhh %d\npm %d\nmi %d\nss %d\nssss %d\nd %d\ndd %d\nddd %d\nmm %d\nms: %d\nyear %d\nbc %d\nww %d\nw %d\ncc %d\nj %d\nus: %d\nyysz: %d\nclock: %d", \
			(_X)->mode, (_X)->hh, (_X)->pm, (_X)->mi, (_X)->ss, (_X)->ssss, \
			(_X)->d, (_X)->dd, (_X)->ddd, (_X)->mm, (_X)->ms, (_X)->year, \
			(_X)->bc, (_X)->ww, (_X)->w, (_X)->cc, (_X)->j, (_X)->us, \
			(_X)->yysz, (_X)->clock_12_hour)
#define DEBUG_TM(_X) \
		elog(DEBUG_elog_output, "TM:\nsec %d\nyear %d\nmin %d\nwday %d\nhour %d\nyday %d\nmday %d\nnisdst %d\nmon %d\n",\
			(_X)->tm_sec, (_X)->tm_year,\
			(_X)->tm_min, (_X)->tm_wday, (_X)->tm_hour, (_X)->tm_yday,\
			(_X)->tm_mday, (_X)->tm_isdst, (_X)->tm_mon)
#else
#define DEBUG_TMFC(_X)
#define DEBUG_TM(_X)
#endif

/* Note: this is used to copy pg_tm to fmt_tm, so not quite a bitwise copy */
#define COPY_tm(_DST, _SRC) \
do {	\
	(_DST)->tm_sec = (_SRC)->tm_sec; \
	(_DST)->tm_min = (_SRC)->tm_min; \
	(_DST)->tm_hour = (_SRC)->tm_hour; \
	(_DST)->tm_mday = (_SRC)->tm_mday; \
	(_DST)->tm_mon = (_SRC)->tm_mon; \
	(_DST)->tm_year = (_SRC)->tm_year; \
	(_DST)->tm_wday = (_SRC)->tm_wday; \
	(_DST)->tm_yday = (_SRC)->tm_yday; \
	(_DST)->tm_gmtoff = (_SRC)->tm_gmtoff; \
} while(0)

/* Caution: this is used to zero both pg_tm and fmt_tm structs */
#define ZERO_tm(_X) \
do {	\
	memset(_X, 0, sizeof(*(_X))); \
	(_X)->tm_mday = (_X)->tm_mon = 1; \
} while(0)

#define ZERO_tmtc(_X) \
do { \
	ZERO_tm( tmtcTm(_X) ); \
	tmtcFsec(_X) = 0; \
	tmtcTzn(_X) = NULL; \
	(_X)->fsec_digits = MAX_TIMESTAMP_PRECISION; \
	(_X)->region = NULL; \
	(_X)->ora_type = false; \
} while(0)

/*
 *	to_char(time) appears to to_char() as an interval, so this check
 *	is really for interval and time data types.
 */
#define INVALID_FOR_INTERVAL  \
do { \
	if (is_interval) \
		ereport(ERROR, \
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT), \
				 errmsg("invalid format specification for an interval value"), \
				 errhint("Intervals are not tied to specific calendar dates."))); \
} while(0)

/*****************************************************************************
 *			KeyWord definitions
 *****************************************************************************/

/*
 * Suffixes (FormatNode.suffix is an OR of these codes)
 */
#define DCH_SUFFIX_FM	0x01
#define DCH_SUFFIX_TH	0x02
#define DCH_SUFFIX_th	0x04
#define DCH_SUFFIX_SP	0x08
#define DCH_SUFFIX_TM	0x10
#define DCH_SUFFIX_FM_INH 0x20	/* Oracle mode: FM in effect for this node */
#define DCH_SUFFIX_UPPER 0x40	/* Oracle mode: words like "FIRST" */
#define DCH_SUFFIX_INITCAP 0x80 /* Oracle mode: words like "First" */

/*
 * Suffix tests
 */
static inline bool
IS_SUFFIX_TH(uint8 _s)
{
	return (_s & DCH_SUFFIX_TH);
}

static inline bool
IS_SUFFIX_th(uint8 _s)
{
	return (_s & DCH_SUFFIX_th);
}

static inline bool
IS_SUFFIX_THth(uint8 _s)
{
	return IS_SUFFIX_TH(_s) || IS_SUFFIX_th(_s);
}

static inline enum TH_Case
SUFFIX_TH_TYPE(uint8 _s)
{
	return _s & DCH_SUFFIX_TH ? TH_UPPER : TH_LOWER;
}

/* Oracle toggles FM behavior, we don't; see docs. */
static inline bool
IS_SUFFIX_FM(uint8 _s)
{
	return (_s & DCH_SUFFIX_FM);
}

static inline bool
IS_SUFFIX_TM(uint8 _s)
{
	return (_s & DCH_SUFFIX_TM);
}

/*
 * Suffixes definition for DATE-TIME TO/FROM CHAR
 */
#define TM_SUFFIX_LEN	2

static const KeySuffix DCH_suff[] = {
	{"FM", 2, DCH_SUFFIX_FM, SUFFTYPE_PREFIX},
	{"fm", 2, DCH_SUFFIX_FM, SUFFTYPE_PREFIX},
	{"TM", TM_SUFFIX_LEN, DCH_SUFFIX_TM, SUFFTYPE_PREFIX},
	{"tm", 2, DCH_SUFFIX_TM, SUFFTYPE_PREFIX},
	{"TH", 2, DCH_SUFFIX_TH, SUFFTYPE_POSTFIX},
	{"th", 2, DCH_SUFFIX_th, SUFFTYPE_POSTFIX},
	{"SP", 2, DCH_SUFFIX_SP, SUFFTYPE_POSTFIX},
	/* last */
	{NULL, 0, 0, 0}
};


/*
 * Format-pictures (KeyWord).
 *
 * The KeyWord field; alphabetic sorted, *BUT* strings alike is sorted
 *		  complicated -to-> easy:
 *
 *	(example: "DDD","DD","Day","D" )
 *
 * (this specific sort needs the algorithm for sequential search for strings,
 * which not has exact end; -> How keyword is in "HH12blabla" ? - "HH"
 * or "HH12"? You must first try "HH12", because "HH" is in string, but
 * it is not good.
 *
 * (!)
 *	 - Position for the keyword is similar as position in the enum DCH/NUM_poz.
 * (!)
 *
 * For fast search is used the 'int index[]', index is ascii table from position
 * 32 (' ') to 126 (~), in this index is DCH_ / NUM_ enums for each ASCII
 * position or -1 if char is not used in the KeyWord. Search example for
 * string "MM":
 *	1)	see in index to index['M' - 32],
 *	2)	take keywords position (enum DCH_MI) from index
 *	3)	run sequential search in keywords[] from this position
 */

typedef enum
{
	DCH_A_D,
	DCH_A_M,
	DCH_AD,
	DCH_AM,
	DCH_B_C,
	DCH_BC,
	DCH_CC,
	DCH_DAY,
	DCH_DDD,
	DCH_DD,
	DCH_DL,
	DCH_DS,
	DCH_DY,
	DCH_Day,
	DCH_Dy,
	DCH_D,
	DCH_EE,
	DCH_E,
	DCH_FF1,					/* FFn codes must be consecutive */
	DCH_FF2,
	DCH_FF3,
	DCH_FF4,
	DCH_FF5,
	DCH_FF6,
	DCH_FF7,
	DCH_FF8,
	DCH_FF9,
	DCH_FF,
	DCH_FX,						/* global suffix */
	DCH_HH24,
	DCH_HH12,
	DCH_HH,
	DCH_IDDD,
	DCH_ID,
	DCH_IW,
	DCH_IYYY,
	DCH_IYY,
	DCH_IY,
	DCH_I,
	DCH_J,
	DCH_MI,
	DCH_MM,
	DCH_MONTH,
	DCH_MON,
	DCH_MS,
	DCH_Month,
	DCH_Mon,
	DCH_OF,
	DCH_P_M,
	DCH_PM,
	DCH_Q,
	DCH_RM,
	DCH_RRRR,
	DCH_RR,
	DCH_SSSSS,
	DCH_SSSS,
	DCH_SS,
	DCH_SYYYY,
	DCH_SY_YYY,
	DCH_SYEAR,
	DCH_SCC,
	DCH_TZH,
	DCH_TZM,
	DCH_TZR,
	DCH_TZD,
	DCH_TZ,
	DCH_TS,
	DCH_US,
	DCH_WW,
	DCH_W,
	DCH_X,
	DCH_Y_YYY,
	DCH_YEAR,
	DCH_YYYY,
	DCH_YYY,
	DCH_YY,
	DCH_Y,
	DCH_a_d,
	DCH_a_m,
	DCH_ad,
	DCH_am,
	DCH_b_c,
	DCH_bc,
	DCH_cc,
	DCH_day,
	DCH_ddd,
	DCH_dd,
	DCH_dl,
	DCH_ds,
	DCH_dy,
	DCH_d,
	DCH_ee,
	DCH_e,
	DCH_ff1,
	DCH_ff2,
	DCH_ff3,
	DCH_ff4,
	DCH_ff5,
	DCH_ff6,
	DCH_ff7,
	DCH_ff8,
	DCH_ff9,
	DCH_ff,
	DCH_fx,
	DCH_hh24,
	DCH_hh12,
	DCH_hh,
	DCH_iddd,
	DCH_id,
	DCH_iw,
	DCH_iyyy,
	DCH_iyy,
	DCH_iy,
	DCH_i,
	DCH_j,
	DCH_mi,
	DCH_mm,
	DCH_month,
	DCH_mon,
	DCH_ms,
	DCH_of,
	DCH_p_m,
	DCH_pm,
	DCH_q,
	DCH_rm,
	DCH_rrrr,
	DCH_rr,
	DCH_sssss,
	DCH_ssss,
	DCH_ss,
	DCH_syyyy,
	DCH_sy_yyy,
	DCH_syear,
	DCH_scc,
	DCH_tzh,
	DCH_tzm,
	DCH_tzr,
	DCH_tzd,
	DCH_tz,
	DCH_ts,
	DCH_us,
	DCH_ww,
	DCH_w,
	DCH_x,
	DCH_y_yyy,
	DCH_year,
	DCH_yyyy,
	DCH_yyy,
	DCH_yy,
	DCH_y,

	/* last */
	_DCH_last_
}			DCH_poz;

typedef enum
{
	NUM_COMMA,
	NUM_DEC,
	NUM_0,
	NUM_9,
	NUM_B,
	NUM_C,
	NUM_D,
	NUM_E,
	NUM_FM,
	NUM_G,
	NUM_L,
	NUM_MI,
	NUM_PL,
	NUM_PR,
	NUM_RN,
	NUM_SG,
	NUM_SP,
	NUM_S,
	NUM_TH,
	NUM_V,
	NUM_b,
	NUM_c,
	NUM_d,
	NUM_e,
	NUM_fm,
	NUM_g,
	NUM_l,
	NUM_mi,
	NUM_pl,
	NUM_pr,
	NUM_rn,
	NUM_sg,
	NUM_sp,
	NUM_s,
	NUM_th,
	NUM_v,

	/* last */
	_NUM_last_
}			NUM_poz;

/*
 * KeyWords for DATE-TIME version
 */
static const KeyWord DCH_keywords[] = {
/*	name, len, id, is_digit, date_mode */
	{"A.D.", 4, DCH_A_D, false, FROM_CHAR_DATE_NONE},	/* A */
	{"A.M.", 4, DCH_A_M, false, FROM_CHAR_DATE_NONE},
	{"AD", 2, DCH_AD, false, FROM_CHAR_DATE_NONE},
	{"AM", 2, DCH_AM, false, FROM_CHAR_DATE_NONE},
	{"B.C.", 4, DCH_B_C, false, FROM_CHAR_DATE_NONE},	/* B */
	{"BC", 2, DCH_BC, false, FROM_CHAR_DATE_NONE},
	{"CC", 2, DCH_CC, true, FROM_CHAR_DATE_NONE},	/* C */
	{"DAY", 3, DCH_DAY, false, FROM_CHAR_DATE_NONE},	/* D */
	{"DDD", 3, DCH_DDD, true, FROM_CHAR_DATE_GREGORIAN},
	{"DD", 2, DCH_DD, true, FROM_CHAR_DATE_GREGORIAN},
	{"DL", 2, DCH_DL, false, FROM_CHAR_DATE_NONE},
	{"DS", 2, DCH_DS, false, FROM_CHAR_DATE_NONE},
	{"DY", 2, DCH_DY, false, FROM_CHAR_DATE_NONE},
	{"Day", 3, DCH_Day, false, FROM_CHAR_DATE_NONE},
	{"Dy", 2, DCH_Dy, false, FROM_CHAR_DATE_NONE},
	{"D", 1, DCH_D, true, FROM_CHAR_DATE_GREGORIAN},
	{"EE", 2, DCH_EE, false, FROM_CHAR_DATE_NONE},	/* E */
	{"E", 1, DCH_E, false, FROM_CHAR_DATE_NONE},
	{"FF1", 3, DCH_FF1, true, FROM_CHAR_DATE_NONE},	/* F */
	{"FF2", 3, DCH_FF2, true, FROM_CHAR_DATE_NONE},
	{"FF3", 3, DCH_FF3, true, FROM_CHAR_DATE_NONE},
	{"FF4", 3, DCH_FF4, true, FROM_CHAR_DATE_NONE},
	{"FF5", 3, DCH_FF5, true, FROM_CHAR_DATE_NONE},
	{"FF6", 3, DCH_FF6, true, FROM_CHAR_DATE_NONE},
	{"FF7", 3, DCH_FF7, true, FROM_CHAR_DATE_NONE},
	{"FF8", 3, DCH_FF8, true, FROM_CHAR_DATE_NONE},
	{"FF9", 3, DCH_FF9, true, FROM_CHAR_DATE_NONE},
	{"FF", 2, DCH_FF, false, FROM_CHAR_DATE_NONE},
	{"FX", 2, DCH_FX, false, FROM_CHAR_DATE_NONE},
	{"HH24", 4, DCH_HH24, true, FROM_CHAR_DATE_NONE},	/* H */
	{"HH12", 4, DCH_HH12, true, FROM_CHAR_DATE_NONE},
	{"HH", 2, DCH_HH, true, FROM_CHAR_DATE_NONE},
	{"IDDD", 4, DCH_IDDD, true, FROM_CHAR_DATE_ISOWEEK},	/* I */
	{"ID", 2, DCH_ID, true, FROM_CHAR_DATE_ISOWEEK},
	{"IW", 2, DCH_IW, true, FROM_CHAR_DATE_ISOWEEK},
	{"IYYY", 4, DCH_IYYY, true, FROM_CHAR_DATE_ISOWEEK},
	{"IYY", 3, DCH_IYY, true, FROM_CHAR_DATE_ISOWEEK},
	{"IY", 2, DCH_IY, true, FROM_CHAR_DATE_ISOWEEK},
	{"I", 1, DCH_I, true, FROM_CHAR_DATE_ISOWEEK},
	{"J", 1, DCH_J, true, FROM_CHAR_DATE_NONE}, /* J */
	{"MI", 2, DCH_MI, true, FROM_CHAR_DATE_NONE},	/* M */
	{"MM", 2, DCH_MM, true, FROM_CHAR_DATE_GREGORIAN},
	{"MONTH", 5, DCH_MONTH, false, FROM_CHAR_DATE_GREGORIAN},
	{"MON", 3, DCH_MON, false, FROM_CHAR_DATE_GREGORIAN},
	{"MS", 2, DCH_MS, true, FROM_CHAR_DATE_NONE},
	{"Month", 5, DCH_Month, false, FROM_CHAR_DATE_GREGORIAN},
	{"Mon", 3, DCH_Mon, false, FROM_CHAR_DATE_GREGORIAN},
	{"OF", 2, DCH_OF, false, FROM_CHAR_DATE_NONE},	/* O */
	{"P.M.", 4, DCH_P_M, false, FROM_CHAR_DATE_NONE},	/* P */
	{"PM", 2, DCH_PM, false, FROM_CHAR_DATE_NONE},
	{"Q", 1, DCH_Q, true, FROM_CHAR_DATE_NONE}, /* Q */
	{"RM", 2, DCH_RM, false, FROM_CHAR_DATE_GREGORIAN}, /* R */
	{"RRRR",4, DCH_RRRR, true, FROM_CHAR_DATE_GREGORIAN},
	{"RR", 2, DCH_RR, true, FROM_CHAR_DATE_GREGORIAN},
	{"SSSSS", 5, DCH_SSSS, true, FROM_CHAR_DATE_NONE},	/* S */
	{"SSSS", 4, DCH_SSSS, true, FROM_CHAR_DATE_NONE},
	{"SS", 2, DCH_SS, true, FROM_CHAR_DATE_NONE},
	{"SYYYY", 5, DCH_SYYYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"SY,YYY", 6, DCH_SY_YYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"SYEAR", 5, DCH_SYEAR, false, FROM_CHAR_DATE_GREGORIAN},
	{"SCC", 3, DCH_SCC, true, FROM_CHAR_DATE_NONE},
	{"TZH", 3, DCH_TZH, false, FROM_CHAR_DATE_NONE},	/* T */
	{"TZM", 3, DCH_TZM, true, FROM_CHAR_DATE_NONE},
	{"TZR", 3, DCH_TZR, false, FROM_CHAR_DATE_NONE},
	{"TZD", 3, DCH_TZD, false, FROM_CHAR_DATE_NONE},
	{"TZ", 2, DCH_TZ, false, FROM_CHAR_DATE_NONE},
	{"TS", 2, DCH_TS, false, FROM_CHAR_DATE_NONE},
	{"US", 2, DCH_US, true, FROM_CHAR_DATE_NONE},	/* U */
	{"WW", 2, DCH_WW, true, FROM_CHAR_DATE_GREGORIAN},	/* W */
	{"W", 1, DCH_W, true, FROM_CHAR_DATE_GREGORIAN},
	{"X", 1, DCH_X, false, FROM_CHAR_DATE_NONE},	/* X */
	{"Y,YYY", 5, DCH_Y_YYY, true, FROM_CHAR_DATE_GREGORIAN},	/* Y */
	{"YEAR", 4, DCH_YEAR, false, FROM_CHAR_DATE_GREGORIAN},
	{"YYYY", 4, DCH_YYYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"YYY", 3, DCH_YYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"YY", 2, DCH_YY, true, FROM_CHAR_DATE_GREGORIAN},
	{"Y", 1, DCH_Y, true, FROM_CHAR_DATE_GREGORIAN},
	{"a.d.", 4, DCH_a_d, false, FROM_CHAR_DATE_NONE},	/* a */
	{"a.m.", 4, DCH_a_m, false, FROM_CHAR_DATE_NONE},
	{"ad", 2, DCH_ad, false, FROM_CHAR_DATE_NONE},
	{"am", 2, DCH_am, false, FROM_CHAR_DATE_NONE},
	{"b.c.", 4, DCH_b_c, false, FROM_CHAR_DATE_NONE},	/* b */
	{"bc", 2, DCH_bc, false, FROM_CHAR_DATE_NONE},
	{"cc", 2, DCH_CC, true, FROM_CHAR_DATE_NONE},	/* c */
	{"day", 3, DCH_day, false, FROM_CHAR_DATE_NONE},	/* d */
	{"ddd", 3, DCH_DDD, true, FROM_CHAR_DATE_GREGORIAN},
	{"dd", 2, DCH_DD, true, FROM_CHAR_DATE_GREGORIAN},
	{"dl", 2, DCH_DL, false, FROM_CHAR_DATE_NONE},
	{"ds", 2, DCH_DS, false, FROM_CHAR_DATE_NONE},
	{"dy", 2, DCH_dy, false, FROM_CHAR_DATE_NONE},
	{"d", 1, DCH_D, true, FROM_CHAR_DATE_GREGORIAN},
	{"ee", 2, DCH_EE, false, FROM_CHAR_DATE_NONE},	/* e */
	{"e", 1, DCH_E, false, FROM_CHAR_DATE_NONE},
	{"ff1", 3, DCH_FF1, true, FROM_CHAR_DATE_NONE},	/* f */
	{"ff2", 3, DCH_FF2, true, FROM_CHAR_DATE_NONE},
	{"ff3", 3, DCH_FF3, true, FROM_CHAR_DATE_NONE},
	{"ff4", 3, DCH_FF4, true, FROM_CHAR_DATE_NONE},
	{"ff5", 3, DCH_FF5, true, FROM_CHAR_DATE_NONE},
	{"ff6", 3, DCH_FF6, true, FROM_CHAR_DATE_NONE},
	{"ff7", 3, DCH_FF7, true, FROM_CHAR_DATE_NONE},
	{"ff8", 3, DCH_FF8, true, FROM_CHAR_DATE_NONE},
	{"ff9", 3, DCH_FF9, true, FROM_CHAR_DATE_NONE},
	{"ff", 2, DCH_FF, false, FROM_CHAR_DATE_NONE},
	{"fx", 2, DCH_FX, false, FROM_CHAR_DATE_NONE},
	{"hh24", 4, DCH_HH24, true, FROM_CHAR_DATE_NONE},	/* h */
	{"hh12", 4, DCH_HH12, true, FROM_CHAR_DATE_NONE},
	{"hh", 2, DCH_HH, true, FROM_CHAR_DATE_NONE},
	{"iddd", 4, DCH_IDDD, true, FROM_CHAR_DATE_ISOWEEK},	/* i */
	{"id", 2, DCH_ID, true, FROM_CHAR_DATE_ISOWEEK},
	{"iw", 2, DCH_IW, true, FROM_CHAR_DATE_ISOWEEK},
	{"iyyy", 4, DCH_IYYY, true, FROM_CHAR_DATE_ISOWEEK},
	{"iyy", 3, DCH_IYY, true, FROM_CHAR_DATE_ISOWEEK},
	{"iy", 2, DCH_IY, true, FROM_CHAR_DATE_ISOWEEK},
	{"i", 1, DCH_I, true, FROM_CHAR_DATE_ISOWEEK},
	{"j", 1, DCH_J, true, FROM_CHAR_DATE_NONE}, /* j */
	{"mi", 2, DCH_MI, true, FROM_CHAR_DATE_NONE},	/* m */
	{"mm", 2, DCH_MM, true, FROM_CHAR_DATE_GREGORIAN},
	{"month", 5, DCH_month, false, FROM_CHAR_DATE_GREGORIAN},
	{"mon", 3, DCH_mon, false, FROM_CHAR_DATE_GREGORIAN},
	{"ms", 2, DCH_MS, true, FROM_CHAR_DATE_NONE},
	{"of", 2, DCH_OF, false, FROM_CHAR_DATE_NONE},	/* o */
	{"p.m.", 4, DCH_p_m, false, FROM_CHAR_DATE_NONE},	/* p */
	{"pm", 2, DCH_pm, false, FROM_CHAR_DATE_NONE},
	{"q", 1, DCH_Q, true, FROM_CHAR_DATE_NONE}, /* q */
	{"rm", 2, DCH_rm, false, FROM_CHAR_DATE_GREGORIAN}, /* r */
	{"rrrr",4, DCH_RRRR, true, FROM_CHAR_DATE_GREGORIAN},
	{"rr", 2, DCH_RR, true, FROM_CHAR_DATE_GREGORIAN},
	{"sssss", 5, DCH_SSSS, true, FROM_CHAR_DATE_NONE},	/* s */
	{"ssss", 4, DCH_SSSS, true, FROM_CHAR_DATE_NONE},
	{"ss", 2, DCH_SS, true, FROM_CHAR_DATE_NONE},
	{"syyyy", 5, DCH_SYYYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"sy,yyy", 6, DCH_SY_YYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"syear", 5, DCH_SYEAR, false, FROM_CHAR_DATE_GREGORIAN},
	{"scc", 3, DCH_SCC, true, FROM_CHAR_DATE_NONE},
	{"tzh", 3, DCH_tzh, false, FROM_CHAR_DATE_NONE},
	{"tzm", 3, DCH_tzm, true, FROM_CHAR_DATE_NONE},
	{"tzr", 3, DCH_TZR, false, FROM_CHAR_DATE_NONE},
	{"tzd", 3, DCH_TZD, false, FROM_CHAR_DATE_NONE},
	{"tz", 2, DCH_tz, false, FROM_CHAR_DATE_NONE},
	{"ts", 2, DCH_TS, false, FROM_CHAR_DATE_NONE},
	{"us", 2, DCH_US, true, FROM_CHAR_DATE_NONE},	/* u */
	{"ww", 2, DCH_WW, true, FROM_CHAR_DATE_GREGORIAN},	/* w */
	{"w", 1, DCH_W, true, FROM_CHAR_DATE_GREGORIAN},
	{"x", 1, DCH_X, false, FROM_CHAR_DATE_NONE},	/* x */
	{"y,yyy", 5, DCH_Y_YYY, true, FROM_CHAR_DATE_GREGORIAN},	/* y */
	{"year", 4, DCH_YEAR, false, FROM_CHAR_DATE_GREGORIAN},
	{"yyyy", 4, DCH_YYYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"yyy", 3, DCH_YYY, true, FROM_CHAR_DATE_GREGORIAN},
	{"yy", 2, DCH_YY, true, FROM_CHAR_DATE_GREGORIAN},
	{"y", 1, DCH_Y, true, FROM_CHAR_DATE_GREGORIAN},

	/* last */
	{NULL, 0, 0, 0, 0}
};

/*
 * KeyWords for NUMBER version
 *
 * The is_digit and date_mode fields are not relevant here.
 */
static const KeyWord NUM_keywords[] = {
/*	name, len, id			is in Index */
	{",", 1, NUM_COMMA},		/* , */
	{".", 1, NUM_DEC},			/* . */
	{"0", 1, NUM_0},			/* 0 */
	{"9", 1, NUM_9},			/* 9 */
	{"B", 1, NUM_B},			/* B */
	{"C", 1, NUM_C},			/* C */
	{"D", 1, NUM_D},			/* D */
	{"EEEE", 4, NUM_E},			/* E */
	{"FM", 2, NUM_FM},			/* F */
	{"G", 1, NUM_G},			/* G */
	{"L", 1, NUM_L},			/* L */
	{"MI", 2, NUM_MI},			/* M */
	{"PL", 2, NUM_PL},			/* P */
	{"PR", 2, NUM_PR},
	{"RN", 2, NUM_RN},			/* R */
	{"SG", 2, NUM_SG},			/* S */
	{"SP", 2, NUM_SP},
	{"S", 1, NUM_S},
	{"TH", 2, NUM_TH},			/* T */
	{"V", 1, NUM_V},			/* V */
	{"b", 1, NUM_B},			/* b */
	{"c", 1, NUM_C},			/* c */
	{"d", 1, NUM_D},			/* d */
	{"eeee", 4, NUM_E},			/* e */
	{"fm", 2, NUM_FM},			/* f */
	{"g", 1, NUM_G},			/* g */
	{"l", 1, NUM_L},			/* l */
	{"mi", 2, NUM_MI},			/* m */
	{"pl", 2, NUM_PL},			/* p */
	{"pr", 2, NUM_PR},
	{"rn", 2, NUM_rn},			/* r */
	{"sg", 2, NUM_SG},			/* s */
	{"sp", 2, NUM_SP},
	{"s", 1, NUM_S},
	{"th", 2, NUM_th},			/* t */
	{"v", 1, NUM_V},			/* v */

	/* last */
	{NULL, 0, 0}
};


/*
 * KeyWords index for DATE-TIME version
 */
static const int DCH_index[KeyWord_INDEX_SIZE] = {
/*
 * 0	1	2	3	4	5	6	7	8	9
 */
	/*---- first 0..31 chars are skipped ----*/

	-1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, -1, DCH_A_D, DCH_B_C, DCH_CC, DCH_DAY, DCH_EE,
	DCH_FF1, -1, DCH_HH24, DCH_IDDD, DCH_J, -1, -1, DCH_MI, -1, DCH_OF,
	DCH_P_M, DCH_Q, DCH_RM, DCH_SSSSS, DCH_TZH, DCH_US, -1, DCH_WW, DCH_X, DCH_Y_YYY,
	-1, -1, -1, -1, -1, -1, -1, DCH_a_d, DCH_b_c, DCH_cc,
	DCH_day, DCH_ee, DCH_ff1, -1, DCH_hh24, DCH_iddd, DCH_j, -1, -1, DCH_mi,
	-1, DCH_of, DCH_p_m, DCH_q, DCH_rm, DCH_sssss, DCH_tzh, DCH_us, -1, DCH_ww,
	DCH_x, DCH_y_yyy, -1, -1, -1, -1

	/*---- chars over 126 are skipped ----*/
};

/*
 * KeyWords index for NUMBER version
 */
static const int NUM_index[KeyWord_INDEX_SIZE] = {
/*
 * 0	1	2	3	4	5	6	7	8	9
 */
	/*---- first 0..31 chars are skipped ----*/

	-1, -1, -1, -1, -1, -1, -1, -1,
	-1, -1, -1, -1, NUM_COMMA, -1, NUM_DEC, -1, NUM_0, -1,
	-1, -1, -1, -1, -1, -1, -1, NUM_9, -1, -1,
	-1, -1, -1, -1, -1, -1, NUM_B, NUM_C, NUM_D, NUM_E,
	NUM_FM, NUM_G, -1, -1, -1, -1, NUM_L, NUM_MI, -1, -1,
	NUM_PL, -1, NUM_RN, NUM_SG, NUM_TH, -1, NUM_V, -1, -1, -1,
	-1, -1, -1, -1, -1, -1, -1, -1, NUM_b, NUM_c,
	NUM_d, NUM_e, NUM_fm, NUM_g, -1, -1, -1, -1, NUM_l, NUM_mi,
	-1, -1, NUM_pl, -1, NUM_rn, NUM_sg, NUM_th, -1, NUM_v, -1,
	-1, -1, -1, -1, -1, -1

	/*---- chars over 126 are skipped ----*/
};

/*
 * Number processor struct
 */
typedef struct NUMProc
{
	bool		is_to_char;
	NUMDesc    *Num;			/* number description		*/

	int			sign,			/* '-' or '+'			*/
				sign_wrote,		/* was sign write		*/
				num_count,		/* number of write digits	*/
				num_in,			/* is inside number		*/
				num_curr,		/* current position in number	*/
				out_pre_spaces, /* spaces before first digit	*/

				read_dec,		/* to_number - was read dec. point	*/
				read_post,		/* to_number - number of dec. digit */
				read_pre;		/* to_number - number non-dec. digit */

	char	   *number,			/* string with number	*/
			   *number_p,		/* pointer to current number position */
			   *inout,			/* in / out buffer	*/
			   *inout_p;		/* pointer to current inout position */

	const char *last_relevant,	/* last relevant number after decimal point */

			   *L_negative_sign,	/* Locale */
			   *L_positive_sign,
			   *decimal,
			   *L_thousands_sep,
			   *L_currency_symbol;
} NUMProc;

/* Return flags for DCH_from_char() */
#define DCH_DATED	0x01
#define DCH_TIMED	0x02
#define DCH_ZONED	0x04

/*
 * These macros are used in NUM_processor() and its subsidiary routines.
 * OVERLOAD_TEST: true if we've reached end of input string
 * AMOUNT_TEST(s): true if at least s bytes remain in string
 */
#define OVERLOAD_TEST	(Np->inout_p >= Np->inout + input_len)
#define AMOUNT_TEST(s)	(Np->inout_p <= Np->inout + (input_len - (s)))


/*
 * Functions
 */
static const KeyWord *index_seq_search(const char *str, const KeyWord *kw,
									   const int *index, uint32 flags);
static const KeySuffix *suff_search(const char *str, const KeySuffix *suf, enum KeySuffixType type);
static bool is_separator_char(const char *str);
static void NUMDesc_prepare(NUMDesc *num, FormatNode *n);
static void parse_format(FormatNode *node, const char *str, const KeyWord *kw,
						 const KeySuffix *suf, const int *index, uint32 flags, NUMDesc *Num);

static void DCH_to_char(FormatNode *node, bool is_interval,
						TmToChar *in, char *out, Oid collid);
static void DCH_from_char(FormatNode *node, const char *in, TmFromChar *out,
						  Oid collid, bool std, Node *escontext);

#ifdef DEBUG_TO_FROM_CHAR
static void dump_index(const KeyWord *k, const int *index);
static void dump_node(FormatNode *node, int max);
#endif

static const char *get_th(const char *num, enum TH_Case type);
static char *str_numth(char *dest, const char *num, enum TH_Case type);
static int	adjust_partial_year_to_2020(int year);
static int	ora_adjust_partial_year(int year, int id);
static size_t strspace_len(const char *str);
static bool from_char_set_mode(TmFromChar *tmfc, const FromCharDateMode mode,
							   Node *escontext);
static bool from_char_set_int(int *dest, const int value, const FormatNode *node,
							  Node *escontext);
static int	from_char_parse_int_len(int *dest, const char **src, const size_t len,
									FormatNode *node, Node *escontext);
static int	from_char_parse_int(int *dest, const char **src, FormatNode *node,
								Node *escontext);
static int	seq_search_ascii(const char *name, const char *const *array, size_t *len);
static int	seq_search_localized(const char *name, char **array, size_t *len,
								 Oid collid);
static bool from_char_seq_search(int *dest, const char **src,
								 const char *const *array,
								 char **localized_array, Oid collid,
								 FormatNode *node, Node *escontext);
static bool do_to_timestamp(const text *date_txt, const text *fmt, Oid collid, bool std,
							struct pg_tm *tm, fsec_t *fsec, struct fmt_tz *tz,
							int *fprec, uint32 *flags, Node *escontext);
static char *fill_str(char *str, int c, int max);
static void ora_fix_blank_zero(char *result, NUMDesc *num, const char *numstr, bool overflow);
static FormatNode *NUM_cache(int len, NUMDesc *Num, const text *pars_str, bool *shouldFree);
static char *int_to_roman(int number);
static int	roman_to_int(NUMProc *Np, size_t input_len);
static void NUM_prepare_locale(NUMProc *Np);
static const char *get_last_relevant_decnum(const char *num);
static void NUM_numpart_from_char(NUMProc *Np, int id, size_t input_len);
static void NUM_numpart_to_char(NUMProc *Np, int id);
static void NUM_add_locale_symbol(NUMProc *Np, const char *pattern);
static char *NUM_processor(FormatNode *node, NUMDesc *Num, char *inout,
						   char *number, size_t input_len, int to_char_out_pre_spaces,
						   int sign, bool is_to_char, Oid collid);
static char *ora_NUM_processor(FormatNode *node, NUMDesc *Num, char *inout,
		   char *number, int from_char_input_len, int to_char_out_pre_spaces,
			  int sign, bool is_to_char, Oid collid);
static uint32 datetime_format_flags(bool ora_type, bool std);
static DCHCacheEntry *DCH_cache_getnew(const char *str, uint32 flags);
static DCHCacheEntry *DCH_cache_search(const char *str, uint32 flags);
static DCHCacheEntry *DCH_cache_fetch(const char *str, uint32 flags);
static NUMCacheEntry *NUM_cache_getnew(const char *str);
static NUMCacheEntry *NUM_cache_search(const char *str);
static NUMCacheEntry *NUM_cache_fetch(const char *str);
static int adjust_partial_year_to_2020RR(int year);
static bool ivy_getsep(const char *in);
static int ivy_getnumlength(const char *in);


/*
 * Fast sequential search, use index for data selection which
 * go to seq. cycle (it is very fast for unwanted strings)
 * (can't be used binary search in format parsing)
 */
static const KeyWord *
index_seq_search(const char *str, const KeyWord *kw, const int *index,
				 uint32 flags)
{
	int			poz;
	KeyWord *temk = NULL;

	if (!KeyWord_INDEX_FILTER(*str))
		return NULL;

	if ((poz = index[*str - ' ']) > -1)
	{
		const KeyWord *k = kw + poz;

		do
		{
			/*
			 * PostgreSQL doesn't know these, and has other text there.  An X
			 * makes sense only before a fraction.
			 */
			if (kw == DCH_keywords &&
				(((flags & ORA_FLAG) == 0 &&
				  (k->id == DCH_X || k->id == DCH_TZR || k->id == DCH_TZD ||
				   k->id == DCH_DL || k->id == DCH_DS || k->id == DCH_TS ||
				   k->id == DCH_EE || k->id == DCH_E || k->id == DCH_YEAR ||
				   k->id == DCH_SYEAR || k->id == DCH_SCC || k->id == DCH_SY_YYY ||
				   k->id == DCH_SYYYY)) ||
				 (k->id == DCH_X && pg_strncasecmp(str + 1, "FF", 2) != 0)))
			{
				k++;
				continue;
			}

			if (strncmp(str, k->name, k->len) == 0)
			{
				if(temk == NULL || temk->len <= k->len)
					return k;
				else
					return temk;
			}

			/*
			 *	Record the match success option when case-insensitive,
			 *	preferably matching the second letter with the source data
			 */
			if (pg_strncasecmp(str, k->name, k->len) == 0)
			{
				if(temk == NULL || temk->len < k->len || *(str + 1) >= 'a')
					temk = (KeyWord *)k;
			}

			k++;
		} while (k->name && *str == *k->name);
	}

	if (temk != NULL)
		return temk;
	else
		return NULL;
}

static const KeySuffix *
suff_search(const char *str, const KeySuffix *suf, enum KeySuffixType type)
{
	for (const KeySuffix *s = suf; s->name != NULL; s++)
	{
		if (s->type != type)
			continue;

		if (strncmp(str, s->name, s->len) == 0)
			return s;
	}
	return NULL;
}

static bool
is_separator_char(const char *str)
{
	/* ASCII printable character, but not letter or digit */
	return (*str > 0x20 && *str < 0x7F &&
			!(*str >= 'A' && *str <= 'Z') &&
			!(*str >= 'a' && *str <= 'z') &&
			!(*str >= '0' && *str <= '9'));
}

/*
 * Prepare NUMDesc (number description struct) via FormatNode struct
 */
static void
NUMDesc_prepare(NUMDesc *num, FormatNode *n)
{
	if (n->type != NODE_TYPE_ACTION)
		return;

	if (IS_EEEE(num) && n->key->id != NUM_E)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("\"EEEE\" must be the last pattern used")));

	switch (n->key->id)
	{
		case NUM_9:
			if (IS_BRACKET(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("\"9\" must be ahead of \"PR\"")));
			if (IS_MULTI(num))
			{
				++num->multi;
				break;
			}
			if (IS_DECIMAL(num))
				++num->post;
			else
				++num->pre;
			break;

		case NUM_0:
			if (IS_BRACKET(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("\"0\" must be ahead of \"PR\"")));
			if (!IS_ZERO(num) && !IS_DECIMAL(num))
			{
				num->flag |= NUM_F_ZERO;
				num->zero_start = num->pre + 1;
			}
			if (!IS_DECIMAL(num))
				++num->pre;
			else
				++num->post;

			num->zero_end = num->pre + num->post;
			break;

		case NUM_B:
			if (num->pre == 0 && num->post == 0 && !IS_ZERO(num))
				num->flag |= NUM_F_BLANK;
			break;

		case NUM_D:
			num->flag |= NUM_F_LDECIMAL;
			num->need_locale = true;
			pg_fallthrough;
		case NUM_DEC:
			if (IS_DECIMAL(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("multiple decimal points")));
			if (IS_MULTI(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"V\" and decimal point together")));
			num->flag |= NUM_F_DECIMAL;
			break;

		case NUM_FM:
			num->flag |= NUM_F_FILLMODE;
			break;

		case NUM_S:
			if (IS_LSIGN(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"S\" twice")));
			if (IS_PLUS(num) || IS_MINUS(num) || IS_BRACKET(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"S\" and \"PL\"/\"MI\"/\"SG\"/\"PR\" together")));
			if (!IS_DECIMAL(num))
			{
				num->lsign = NUM_LSIGN_PRE;
				num->pre_lsign_num = num->pre;
				num->need_locale = true;
				num->flag |= NUM_F_LSIGN;
			}
			else if (num->lsign == NUM_LSIGN_NONE)
			{
				num->lsign = NUM_LSIGN_POST;
				num->need_locale = true;
				num->flag |= NUM_F_LSIGN;
			}
			break;

		case NUM_MI:
			if (IS_LSIGN(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"S\" and \"MI\" together")));
			num->flag |= NUM_F_MINUS;
			if (IS_DECIMAL(num))
				num->flag |= NUM_F_MINUS_POST;
			break;

		case NUM_PL:
			if (IS_LSIGN(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"S\" and \"PL\" together")));
			num->flag |= NUM_F_PLUS;
			if (IS_DECIMAL(num))
				num->flag |= NUM_F_PLUS_POST;
			break;

		case NUM_SG:
			if (IS_LSIGN(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"S\" and \"SG\" together")));
			num->flag |= NUM_F_MINUS;
			num->flag |= NUM_F_PLUS;
			break;

		case NUM_PR:
			if (IS_LSIGN(num) || IS_PLUS(num) || IS_MINUS(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"PR\" and \"S\"/\"PL\"/\"MI\"/\"SG\" together")));
			num->flag |= NUM_F_BRACKET;
			break;

		case NUM_rn:
		case NUM_RN:
			if (IS_ROMAN(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"RN\" twice")));
			num->flag |= NUM_F_ROMAN;
			break;

		case NUM_L:
		case NUM_G:
			num->need_locale = true;
			break;

		case NUM_V:
			if (IS_DECIMAL(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"V\" and decimal point together")));
			num->flag |= NUM_F_MULTI;
			break;

		case NUM_E:
			if (IS_EEEE(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("cannot use \"EEEE\" twice")));
			if (IS_BLANK(num) || IS_FILLMODE(num) || IS_LSIGN(num) ||
				IS_BRACKET(num) || IS_MINUS(num) || IS_PLUS(num) ||
				IS_ROMAN(num) || IS_MULTI(num))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("\"EEEE\" is incompatible with other formats"),
						 errdetail("\"EEEE\" may only be used together with digit and decimal point patterns.")));
			num->flag |= NUM_F_EEEE;
			break;
	}

	if (IS_ROMAN(num) &&
		(num->flag & ~(NUM_F_ROMAN | NUM_F_FILLMODE)) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("\"RN\" is incompatible with other formats"),
				 errdetail("\"RN\" may only be used together with \"FM\".")));
}

/*
 * Errors of Oracle's conversion functions.  The number at the start of the
 * message becomes the SQLCODE in PL/iSQL.
 */
pg_noreturn static void
ora_invalid_number(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
			 errmsg("ORA-01722: invalid number")));
}

pg_noreturn static void
ora_invalid_number_format(void)
{
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
			 errmsg("ORA-01481: invalid number format model")));
}

pg_noreturn static void
ora_invalid_day(int day)
{
	ereport(ERROR,
			(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
			 day < 1 || day > 31 ?
			 errmsg("ORA-01847: day of month must be between 1 and last day of month") :
			 errmsg("ORA-01839: date not valid for month specified")));
}

/*
 * In Oracle mode, a number can have both suffixes, TH and SP, in any order and
 * case.  The case of the first two characters of the element decides about that of
 * the result: "DDth" is 1ST, "Ddth" is 1st, and "Jsp" is Twenty-One.
 */
static int
ora_parse_suffixes(const char *element, const char **str)
{
	int			suffix = 0;

	for (;;)
	{
		if ((suffix & DCH_SUFFIX_TH) == 0 && pg_strncasecmp(*str, "TH", 2) == 0)
			suffix |= DCH_SUFFIX_TH;
		else if ((suffix & DCH_SUFFIX_SP) == 0 && pg_strncasecmp(*str, "SP", 2) == 0)
			suffix |= DCH_SUFFIX_SP;
		else
			break;
		*str += 2;
	}
	if (isupper((unsigned char) element[0]))
		suffix |= isupper((unsigned char) element[1]) ? DCH_SUFFIX_UPPER :
			DCH_SUFFIX_INITCAP;
	return suffix;
}

/*
 * Format parser, search small keywords and keyword's suffixes, and make
 * format-node tree.
 *
 * for DATE-TIME & NUMBER version
 */
static void
parse_format(FormatNode *node, const char *str, const KeyWord *kw,
			 const KeySuffix *suf, const int *index, uint32 flags, NUMDesc *Num)
{
	FormatNode *n;
	bool		ora_fm;

#ifdef DEBUG_TO_FROM_CHAR
	elog(DEBUG_elog_output, "to_char/number(): run parser");
#endif

	n = node;

	/*
	 * Oracle's FM applies to the elements that follow it until another FM
	 * toggles it off again, so keep the state in effect across the format.
	 */
	ora_fm = false;

	while (*str)
	{
		int			suffix = 0;
		const KeySuffix *s;
		const char *element;

		/*
		 * Prefix
		 */
		if ((flags & DCH_FLAG) &&
			(s = suff_search(str, suf, SUFFTYPE_PREFIX)) != NULL)
		{
			suffix |= s->id;
			if (s->id & DCH_SUFFIX_FM)
				ora_fm = !ora_fm;
			if (s->len)
				str += s->len;
		}

		/*
		 * Keyword
		 */
		element = str;
		if (*str && (n->key = index_seq_search(str, kw, index, flags)) != NULL)
		{
			n->type = NODE_TYPE_ACTION;
			n->suffix = suffix;
			if ((flags & DCH_FLAG) && ora_fm)
				n->suffix |= DCH_SUFFIX_FM_INH;
			if (n->key->len)
				str += n->key->len;

			/*
			 * NUM version: Prepare global NUMDesc struct
			 */
			if (flags & NUM_FLAG)
				NUMDesc_prepare(Num, n);

			/*
			 * Postfix
			 */
			if ((flags & DCH_FLAG) && (flags & ORA_FLAG))
				n->suffix |= ora_parse_suffixes(element, &str);
			else if ((flags & DCH_FLAG) && *str &&
					 (s = suff_search(str, suf, SUFFTYPE_POSTFIX)) != NULL)
			{
				n->suffix |= s->id;
				if (s->len)
					str += s->len;
			}

			n++;
		}
		else if (*str)
		{
			int			chlen;

			if ((flags & STD_FLAG) && *str != '"')
			{
				/*
				 * Standard mode, allow only following separators: "-./,':; ".
				 * However, we support double quotes even in standard mode
				 * (see below).  This is our extension of standard mode.
				 */
				if (strchr("-./,':; ", *str) == NULL)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("invalid datetime format separator: \"%s\"",
									pnstrdup(str, pg_mblen_cstr(str)))));

				if (*str == ' ')
					n->type = NODE_TYPE_SPACE;
				else
					n->type = NODE_TYPE_SEPARATOR;

				n->character[0] = *str;
				n->character[1] = '\0';
				n->key = NULL;
				n->suffix = 0;
				n++;
				str++;
			}
			else if (*str == '"')
			{
				/*
				 * Process double-quoted literal string, if any
				 */
				str++;
				while (*str)
				{
					if (*str == '"')
					{
						str++;
						break;
					}
					/* backslash quotes the next character, if any */
					if (*str == '\\' && *(str + 1))
						str++;
					chlen = pg_mblen_cstr(str);
					n->type = NODE_TYPE_CHAR;
					memcpy(n->character, str, chlen);
					n->character[chlen] = '\0';
					n->key = NULL;
					n->suffix = 0;
					n++;
					str += chlen;
				}
			}
			else
			{
				/*
				 * Outside double-quoted strings, backslash is only special if
				 * it immediately precedes a double quote.
				 */
				if (*str == '\\' && *(str + 1) == '"')
					str++;
				chlen = pg_mblen_cstr(str);

				if ((flags & DCH_FLAG) && is_separator_char(str))
					n->type = NODE_TYPE_SEPARATOR;
				else if (isspace((unsigned char) *str))
					n->type = NODE_TYPE_SPACE;
				else
				{
					if (ORA_PARSER == compatible_db && !is_separator_char(str))
					{
						if (flags & NUM_FLAG)
							ora_invalid_number_format();
						ereport(ERROR,
								(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								 errmsg("ORA-01821: date format not recognized")));
					}
					else
						n->type = NODE_TYPE_CHAR;
				}

				memcpy(n->character, str, chlen);
				n->character[chlen] = '\0';
				n->key = NULL;
				n->suffix = 0;
				n++;
				str += chlen;
			}
		}
	}

	n->type = NODE_TYPE_END;
	n->suffix = 0;
}

/*
 * DEBUG: Dump the FormatNode Tree (debug)
 */
#ifdef DEBUG_TO_FROM_CHAR

#define DUMP_THth(_suf) (IS_SUFFIX_TH(_suf) ? "TH" : (IS_SUFFIX_th(_suf) ? "th" : " "))
#define DUMP_FM(_suf)	(IS_SUFFIX_FM(_suf) ? "FM" : " ")

static void
dump_node(FormatNode *node, int max)
{
	FormatNode *n;
	int			a;

	elog(DEBUG_elog_output, "to_from-char(): DUMP FORMAT");

	for (a = 0, n = node; a <= max; n++, a++)
	{
		if (n->type == NODE_TYPE_ACTION)
			elog(DEBUG_elog_output, "%d:\t NODE_TYPE_ACTION '%s'\t(%s,%s)",
				 a, n->key->name, DUMP_THth(n->suffix), DUMP_FM(n->suffix));
		else if (n->type == NODE_TYPE_CHAR)
			elog(DEBUG_elog_output, "%d:\t NODE_TYPE_CHAR '%s'",
				 a, n->character);
		else if (n->type == NODE_TYPE_END)
		{
			elog(DEBUG_elog_output, "%d:\t NODE_TYPE_END", a);
			return;
		}
		else
			elog(DEBUG_elog_output, "%d:\t unknown NODE!", a);
	}
}
#endif							/* DEBUG */

/*****************************************************************************
 *			Private utils
 *****************************************************************************/

/*
 * Return ST/ND/RD/TH for simple (1..9) numbers
 */
static const char *
get_th(const char *num, enum TH_Case type)
{
	size_t		len = strlen(num);
	char		last;

	Assert(len > 0);

	last = num[len - 1];
	if (!isdigit((unsigned char) last))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("\"%s\" is not a number", num)));

	/*
	 * All "teens" (<x>1[0-9]) get 'TH/th', while <x>[02-9][123] still get
	 * 'ST/st', 'ND/nd', 'RD/rd', respectively
	 */
	if (len > 1 && num[len - 2] == '1')
		last = 0;

	switch (last)
	{
		case '1':
			if (type == TH_UPPER)
				return numTH[0];
			return numth[0];
		case '2':
			if (type == TH_UPPER)
				return numTH[1];
			return numth[1];
		case '3':
			if (type == TH_UPPER)
				return numTH[2];
			return numth[2];
		default:
			if (type == TH_UPPER)
				return numTH[3];
			return numth[3];
	}
}

/*
 * Convert string-number to ordinal string-number
 */
static char *
str_numth(char *dest, const char *num, enum TH_Case type)
{
	if (dest != num)
		strcpy(dest, num);
	strcat(dest, get_th(num, type));
	return dest;
}

/*
 * Write a number in English words, as Oracle does: TWO HUNDRED TWENTY-ONE, or as
 * ordinal number TWO HUNDRED TWENTY-FIRST.  Returns the end of the string.
 */
static char *
write_number_words(char *s, int64 number, bool ordinal)
{
	static const char *const small[] = {
		"ZERO", "ONE", "TWO", "THREE", "FOUR", "FIVE", "SIX", "SEVEN", "EIGHT", "NINE",
		"TEN", "ELEVEN", "TWELVE", "THIRTEEN", "FOURTEEN", "FIFTEEN", "SIXTEEN",
		"SEVENTEEN", "EIGHTEEN", "NINETEEN"
	};
	static const char *const small_ordinal[] = {
		"ZEROTH", "FIRST", "SECOND", "THIRD", "FOURTH", "FIFTH", "SIXTH", "SEVENTH",
		"EIGHTH", "NINTH", "TENTH", "ELEVENTH", "TWELFTH", "THIRTEENTH", "FOURTEENTH",
		"FIFTEENTH", "SIXTEENTH", "SEVENTEENTH", "EIGHTEENTH", "NINETEENTH"
	};
	static const char *const tens[] = {
		"", "", "TWENT", "THIRT", "FORT", "FIFT", "SIXT", "SEVENT", "EIGHT", "NINET"
	};
	static const struct
	{
		int			value;
		const char *name;
	}			units[] = {
		{1000000, "MILLION"}, {1000, "THOUSAND"}, {100, "HUNDRED"}
	};

	for (int i = 0; i < lengthof(units); i++)
	{
		if (number < units[i].value)
			continue;
		s = write_number_words(s, number / units[i].value, false);
		number %= units[i].value;
		s += sprintf(s, " %s", units[i].name);
		if (number == 0)
			return s + sprintf(s, "%s", ordinal ? "TH" : "");
		*s++ = ' ';
	}
	if (number >= 20)
	{
		s += sprintf(s, "%s%s", tens[number / 10],
					 ordinal && number % 10 == 0 ? "IETH" : "Y");
		if (number % 10 == 0)
			return s;
		*s++ = '-';
		number %= 10;
	}
	return s + sprintf(s, "%s", ordinal ? small_ordinal[number] : small[number]);
}

/* Upper, lower or mixed case for words that are in upper case */
static void
set_words_case(char *s, int suffix)
{
	bool		first = true;

	if (suffix & DCH_SUFFIX_UPPER)
		return;
	for (; *s; s++)
	{
		if (!first || !(suffix & DCH_SUFFIX_INITCAP))
			*s = pg_ascii_tolower((unsigned char) *s);
		first = !isalpha((unsigned char) *s);
	}
}

/*
 * Oracle's format element YEAR.  If the year ends in 10 to 99, this is a number of
 * its own: NINETEEN SEVENTY-TWO, but TWO THOUSAND NINE.
 */
static void
write_year_words(char *s, int year, int suffix)
{
	char	   *start = s;

	if (year >= 100 && year % 100 >= 10)
	{
		s = write_number_words(s, year / 100, false);
		*s++ = ' ';
		year %= 100;
	}
	(void) write_number_words(s, year, false);
	set_words_case(start, suffix);
}

/*
 * Oracle's suffixes for the number that an element has written to "s": TH makes it
 * an ordinal number, SP spells it.  Everything else stays as it is.
 */
static void
ora_apply_suffixes(char *s, int suffix)
{
	int64		number = 0;

	if (*s == '-' || *s == ' ')
		s++;
	if (*s == '\0')
		return;
	for (const char *p = s; *p; p++)
	{
		if (isdigit((unsigned char) *p))
			number = number * 10 + (*p - '0');
		else if (*p != ',')
			return;
	}
	if (suffix & DCH_SUFFIX_SP)
	{
		(void) write_number_words(s, number, (suffix & DCH_SUFFIX_TH) != 0);
		set_words_case(s, suffix);
	}
	else
		str_numth(s, s, suffix & DCH_SUFFIX_UPPER ? TH_UPPER : TH_LOWER);
}

/*****************************************************************************
 *			upper/lower/initcap functions
 *****************************************************************************/

/*
 * collation-aware, wide-character-aware lower function
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
str_tolower(const char *buff, size_t nbytes, Oid collid)
{
	char	   *result;
	pg_locale_t mylocale;

	if (!buff)
		return NULL;

	if (!OidIsValid(collid))
	{
		/*
		 * This typically means that the parser could not resolve a conflict
		 * of implicit collations, so report it that way.
		 */
		ereport(ERROR,
				(errcode(ERRCODE_INDETERMINATE_COLLATION),
				 errmsg("could not determine which collation to use for %s function",
						"lower()"),
				 errhint("Use the COLLATE clause to set the collation explicitly.")));
	}

	mylocale = pg_newlocale_from_collation(collid);

	/* C/POSIX collations use this path regardless of database encoding */
	if (mylocale->ctype_is_c)
	{
		result = asc_tolower(buff, nbytes);
	}
	else
	{
		const char *src = buff;
		size_t		srclen = nbytes;
		size_t		dstsize;
		char	   *dst;
		size_t		needed;

		/* first try buffer of equal size plus terminating NUL */
		dstsize = srclen + 1;
		dst = palloc(dstsize);

		needed = pg_strlower(dst, dstsize, src, srclen, mylocale);
		if (needed + 1 > dstsize)
		{
			/* grow buffer if needed and retry */
			dstsize = needed + 1;
			dst = repalloc(dst, dstsize);
			needed = pg_strlower(dst, dstsize, src, srclen, mylocale);
			Assert(needed + 1 <= dstsize);
		}

		Assert(dst[needed] == '\0');
		result = dst;
	}

	return result;
}

/*
 * collation-aware, wide-character-aware upper function
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
str_toupper(const char *buff, size_t nbytes, Oid collid)
{
	char	   *result;
	pg_locale_t mylocale;

	if (!buff)
		return NULL;

	if (!OidIsValid(collid))
	{
		/*
		 * This typically means that the parser could not resolve a conflict
		 * of implicit collations, so report it that way.
		 */
		ereport(ERROR,
				(errcode(ERRCODE_INDETERMINATE_COLLATION),
				 errmsg("could not determine which collation to use for %s function",
						"upper()"),
				 errhint("Use the COLLATE clause to set the collation explicitly.")));
	}

	mylocale = pg_newlocale_from_collation(collid);

	/* C/POSIX collations use this path regardless of database encoding */
	if (mylocale->ctype_is_c)
	{
		result = asc_toupper(buff, nbytes);
	}
	else
	{
		const char *src = buff;
		size_t		srclen = nbytes;
		size_t		dstsize;
		char	   *dst;
		size_t		needed;

		/* first try buffer of equal size plus terminating NUL */
		dstsize = srclen + 1;
		dst = palloc(dstsize);

		needed = pg_strupper(dst, dstsize, src, srclen, mylocale);
		if (needed + 1 > dstsize)
		{
			/* grow buffer if needed and retry */
			dstsize = needed + 1;
			dst = repalloc(dst, dstsize);
			needed = pg_strupper(dst, dstsize, src, srclen, mylocale);
			Assert(needed + 1 <= dstsize);
		}

		Assert(dst[needed] == '\0');
		result = dst;
	}

	return result;
}

/*
 * collation-aware, wide-character-aware initcap function
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
str_initcap(const char *buff, size_t nbytes, Oid collid)
{
	char	   *result;
	pg_locale_t mylocale;

	if (!buff)
		return NULL;

	if (!OidIsValid(collid))
	{
		/*
		 * This typically means that the parser could not resolve a conflict
		 * of implicit collations, so report it that way.
		 */
		ereport(ERROR,
				(errcode(ERRCODE_INDETERMINATE_COLLATION),
				 errmsg("could not determine which collation to use for %s function",
						"initcap()"),
				 errhint("Use the COLLATE clause to set the collation explicitly.")));
	}

	mylocale = pg_newlocale_from_collation(collid);

	/* C/POSIX collations use this path regardless of database encoding */
	if (mylocale->ctype_is_c)
	{
		result = asc_initcap(buff, nbytes);
	}
	else
	{
		const char *src = buff;
		size_t		srclen = nbytes;
		size_t		dstsize;
		char	   *dst;
		size_t		needed;

		/* first try buffer of equal size plus terminating NUL */
		dstsize = srclen + 1;
		dst = palloc(dstsize);

		needed = pg_strtitle(dst, dstsize, src, srclen, mylocale);
		if (needed + 1 > dstsize)
		{
			/* grow buffer if needed and retry */
			dstsize = needed + 1;
			dst = repalloc(dst, dstsize);
			needed = pg_strtitle(dst, dstsize, src, srclen, mylocale);
			Assert(needed + 1 <= dstsize);
		}

		Assert(dst[needed] == '\0');
		result = dst;
	}

	return result;
}

/*
 * collation-aware, wide-character-aware case folding
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
str_casefold(const char *buff, size_t nbytes, Oid collid)
{
	char	   *result;
	pg_locale_t mylocale;

	if (!buff)
		return NULL;

	if (!OidIsValid(collid))
	{
		/*
		 * This typically means that the parser could not resolve a conflict
		 * of implicit collations, so report it that way.
		 */
		ereport(ERROR,
				(errcode(ERRCODE_INDETERMINATE_COLLATION),
				 errmsg("could not determine which collation to use for %s function",
						"casefold()"),
				 errhint("Use the COLLATE clause to set the collation explicitly.")));
	}

	if (GetDatabaseEncoding() != PG_UTF8)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("Unicode case folding can only be performed if server encoding is UTF8")));

	mylocale = pg_newlocale_from_collation(collid);

	/* C/POSIX collations use this path regardless of database encoding */
	if (mylocale->ctype_is_c)
	{
		result = asc_tolower(buff, nbytes);
	}
	else
	{
		const char *src = buff;
		size_t		srclen = nbytes;
		size_t		dstsize;
		char	   *dst;
		size_t		needed;

		/* first try buffer of equal size plus terminating NUL */
		dstsize = srclen + 1;
		dst = palloc(dstsize);

		needed = pg_strfold(dst, dstsize, src, srclen, mylocale);
		if (needed + 1 > dstsize)
		{
			/* grow buffer if needed and retry */
			dstsize = needed + 1;
			dst = repalloc(dst, dstsize);
			needed = pg_strfold(dst, dstsize, src, srclen, mylocale);
			Assert(needed + 1 <= dstsize);
		}

		Assert(dst[needed] == '\0');
		result = dst;
	}

	return result;
}

/*
 * ASCII-only lower function
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
asc_tolower(const char *buff, size_t nbytes)
{
	char	   *result;

	if (!buff)
		return NULL;

	result = pnstrdup(buff, nbytes);

	for (char *p = result; *p; p++)
		*p = pg_ascii_tolower((unsigned char) *p);

	return result;
}

/*
 * ASCII-only upper function
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
asc_toupper(const char *buff, size_t nbytes)
{
	char	   *result;

	if (!buff)
		return NULL;

	result = pnstrdup(buff, nbytes);

	for (char *p = result; *p; p++)
		*p = pg_ascii_toupper((unsigned char) *p);

	return result;
}

/*
 * ASCII-only initcap function
 *
 * We pass the number of bytes so we can pass varlena and char*
 * to this function.  The result is a palloc'd, null-terminated string.
 */
char *
asc_initcap(const char *buff, size_t nbytes)
{
	char	   *result;
	int			wasalnum = false;

	if (!buff)
		return NULL;

	result = pnstrdup(buff, nbytes);

	for (char *p = result; *p; p++)
	{
		char		c;

		if (wasalnum)
			*p = c = pg_ascii_tolower((unsigned char) *p);
		else
			*p = c = pg_ascii_toupper((unsigned char) *p);
		/* we don't trust isalnum() here */
		wasalnum = ((c >= 'A' && c <= 'Z') ||
					(c >= 'a' && c <= 'z') ||
					(c >= '0' && c <= '9'));
	}

	return result;
}

/* convenience routines for when the input is null-terminated */

static char *
str_tolower_z(const char *buff, Oid collid)
{
	return str_tolower(buff, strlen(buff), collid);
}

static char *
str_toupper_z(const char *buff, Oid collid)
{
	return str_toupper(buff, strlen(buff), collid);
}

static char *
str_initcap_z(const char *buff, Oid collid)
{
	return str_initcap(buff, strlen(buff), collid);
}

static char *
asc_tolower_z(const char *buff)
{
	return asc_tolower(buff, strlen(buff));
}

static char *
asc_toupper_z(const char *buff)
{
	return asc_toupper(buff, strlen(buff));
}

/* asc_initcap_z is not currently needed */


/*
 * Skip TM / th in FROM_CHAR
 *
 * If IS_SUFFIX_THth is on, skip two chars, assuming there are two available
 */
#define SKIP_THth(ptr, _suf) \
	do { \
		if (IS_SUFFIX_THth(_suf)) \
		{ \
			if (*(ptr)) (ptr) += pg_mblen_cstr(ptr); \
			if (*(ptr)) (ptr) += pg_mblen_cstr(ptr); \
		} \
	} while (0)


#ifdef DEBUG_TO_FROM_CHAR
/*
 * DEBUG: Call for debug and for index checking; (Show ASCII char
 * and defined keyword for each used position
 */
static void
dump_index(const KeyWord *k, const int *index)
{
	int			count = 0,
				free_i = 0;

	elog(DEBUG_elog_output, "TO-FROM_CHAR: Dump KeyWord Index:");

	for (int i = 0; i < KeyWord_INDEX_SIZE; i++)
	{
		if (index[i] != -1)
		{
			elog(DEBUG_elog_output, "\t%c: %s, ", i + 32, k[index[i]].name);
			count++;
		}
		else
		{
			free_i++;
			elog(DEBUG_elog_output, "\t(%d) %c %d", i, i + 32, index[i]);
		}
	}
	elog(DEBUG_elog_output, "\n\t\tUsed positions: %d,\n\t\tFree positions: %d",
		 count, free_i);
}
#endif							/* DEBUG */

/*
 * Return true if next format picture is not digit value
 */
static bool
is_next_separator(FormatNode *n)
{
	if (n->type == NODE_TYPE_END)
		return false;

	if (n->type == NODE_TYPE_ACTION && IS_SUFFIX_THth(n->suffix))
		return true;

	/*
	 * Next node
	 */
	n++;

	/* end of format string is treated like a non-digit separator */
	if (n->type == NODE_TYPE_END)
		return true;

	if (n->type == NODE_TYPE_ACTION)
	{
		if (n->key->is_digit)
			return false;

		return true;
	}
	else if (n->character[1] == '\0' &&
			 isdigit((unsigned char) n->character[0]))
		return false;

	return true;				/* some non-digit input (separator) */
}


/*
 * Is the next node the name of a month in a language where this begins with a
 * digit, such as Japanese?  Then only the length of a field can say where a
 * number before it ends.
 */
static bool
is_numbered_month_next(const FormatNode *node)
{
	if (ora_nls->language->english || node->type == NODE_TYPE_END ||
		ora_calendars[ora_nls->calendar].own_months)
		return false;
	node++;
	if (node->type != NODE_TYPE_ACTION)
		return false;
	switch (node->key->id)
	{
		case DCH_MONTH:
		case DCH_Month:
		case DCH_month:
		case DCH_MON:
		case DCH_Mon:
		case DCH_mon:
			return isdigit((unsigned char) ora_nls->language->short_months[0][0]) ||
				isdigit((unsigned char) ora_nls->language->months[0][0]);
		default:
			return false;
	}
}

/* How many digits are there for a field? */
static int
ora_number_length(const FormatNode *node, const char *str)
{
	int			result = ivy_getnumlength(str);

	return is_numbered_month_next(node) ? Min(result, (int) node->key->len) : result;
}

static int
adjust_partial_year_to_2020(int year)
{
	/*
	 * Adjust all dates toward 2020; this is effectively what happens when we
	 * assume '70' is 1970 and '69' is 2069.
	 */
	/* Force 0-69 into the 2000's */
	if (year < 70)
		return year + 2000;
	/* Force 70-99 into the 1900's */
	else if (year < 100)
		return year + 1900;
	/* Force 100-519 into the 2000's */
	else if (year < 520)
		return year + 2000;
	/* Force 520-999 into the 1000's */
	else if (year < 1000)
		return year + 1000;
	else
		return year;
}

/* The offset of the operating system's time zone in seconds, east of Greenwich */
int
GetOraSystemOffset(TimestampTz moment)
{
#ifdef WIN32
	long		west;

	_get_timezone(&west);
	return -west;
#else
	time_t		t = (time_t) timestamptz_to_time_t(moment);

	return localtime(&t)->tm_gmtoff;
#endif
}

/*
 * GetOraSysdate
 *		Get the date and time that SYSDATE returns
 *
 * This is the time of the operating system, in its time zone, when the current
 * statement started.  The parts of a date that are not given default to it.
 */
void
GetOraSysdate(struct pg_tm *tm)
{
	TimestampTz now = GetStatementClockTimestamp();
	fsec_t		fsec;

	if (timestamp2tm(now + GetOraSystemOffset(now) * USECS_PER_SEC, NULL, tm,
					 &fsec, NULL, NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));
}

/*
 * The century for RR and RRRR with two digits: the year is in the same half of
 * a century as the current one, or in the closest other half.
 */
static int
adjust_partial_year_to_2020RR(int year)
{
	struct pg_tm tm;
	int			century;

	if (year >= 100)
		return year;

	GetOraSysdate(&tm);
	if (ora_nls->calendar != ORA_GREGORIAN)
	{
		OraCalendarDate today;

		if (ora_nls->calendar == ORA_JAPANESE_IMPERIAL)
			return year;
		ora_calendar_from_day(ora_nls->calendar,
							  date2j(tm.tm_year, tm.tm_mon, tm.tm_mday), &today);
		tm.tm_year = today.year;
	}
	century = tm.tm_year / 100;
	if (tm.tm_year % 100 < 50 && year >= 50)
		century--;
	else if (tm.tm_year % 100 >= 50 && year < 50)
		century++;

	return century * 100 + year;
}

/* Adjust all dates toward the current century */
static int
ora_adjust_partial_year(int year, int id)
{
	struct pg_tm tt;
	OraCalendarDate today;
	int		curr_year;

	GetOraSysdate(&tt);

	curr_year = tt.tm_year;
	if (ora_nls->calendar != ORA_GREGORIAN)
	{
		/* this is the year of an era, and has no century */
		if (ora_nls->calendar == ORA_JAPANESE_IMPERIAL)
			return year;
		ora_calendar_from_day(ora_nls->calendar,
							  date2j(tt.tm_year, tt.tm_mon, tt.tm_mday), &today);
		curr_year = today.year;
	}
	switch (id)
	{
		case DCH_Y:
		case DCH_I:
			year += curr_year / 10 * 10;
			break;
		case DCH_YY:
		case DCH_IY:
			if (year <= 99)
				year += curr_year / 100 * 100;
			break;
		case DCH_YYY:
		case DCH_IYY:
			year += curr_year / 1000 * 1000;
			break;
		default:
			break;
	}

	return year;
}


static size_t
strspace_len(const char *str)
{
	size_t		len = 0;

	while (*str && isspace((unsigned char) *str))
	{
		str++;
		len++;
	}
	return len;
}

/*
 * Set the date mode of a from-char conversion.
 *
 * Puke if the date mode has already been set, and the caller attempts to set
 * it to a conflicting mode.
 *
 * Returns true on success, false on failure (if escontext points to an
 * ErrorSaveContext; otherwise errors are thrown).
 */
static bool
from_char_set_mode(TmFromChar *tmfc, const FromCharDateMode mode,
				   Node *escontext)
{
	if (mode != FROM_CHAR_DATE_NONE)
	{
		if (tmfc->mode == FROM_CHAR_DATE_NONE)
			tmfc->mode = mode;
		else if (tmfc->mode != mode)
			ereturn(escontext, false,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("invalid combination of date conventions"),
					 errhint("Do not mix Gregorian and ISO week date conventions in a formatting template.")));
	}
	return true;
}

/*
 * Set the integer pointed to by 'dest' to the given value.
 *
 * Puke if the destination integer has previously been set to some other
 * non-zero value.
 *
 * Returns true on success, false on failure (if escontext points to an
 * ErrorSaveContext; otherwise errors are thrown).
 */
static bool
from_char_set_int(int *dest, const int value, const FormatNode *node,
				  Node *escontext)
{
	if (*dest != 0 && *dest != value)
		ereturn(escontext, false,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("conflicting values for \"%s\" field in formatting string",
						node->key->name),
				 errdetail("This value contradicts a previous setting for the same field type.")));
	*dest = value;
	return true;
}

/*
 * Read a single integer from the source string, into the int pointed to by
 * 'dest'. If 'dest' is NULL, the result is discarded.
 *
 * In fixed-width mode (the node does not have the FM suffix), consume at most
 * 'len' characters.  However, any leading whitespace isn't counted in 'len'.
 *
 * We use strtol() to recover the integer value from the source string, in
 * accordance with the given FormatNode.
 *
 * If the conversion completes successfully, src will have been advanced to
 * point at the character immediately following the last character used in the
 * conversion.
 *
 * Returns the number of characters consumed, or -1 on error (if escontext
 * points to an ErrorSaveContext; otherwise errors are thrown).
 *
 * Note that from_char_parse_int() provides a more convenient wrapper where
 * the length of the field is the same as the length of the format keyword (as
 * with DD and MI).
 */
static int
from_char_parse_int_len(int *dest, const char **src, const size_t len, FormatNode *node,
						Node *escontext)
{
	long		result;
	char		copy[DCH_MAX_ITEM_SIZ + 1];
	const char *init = *src;
	size_t		used;

	/*
	 * Skip any whitespace before parsing the integer.
	 */
	*src += strspace_len(*src);

	Assert(len <= DCH_MAX_ITEM_SIZ);
	used = strlcpy(copy, *src, len + 1);


	if (((ORA_PARSER != compatible_db || (node->type != NODE_TYPE_END && (node + 1)->type == NODE_TYPE_END)) && 
		(IS_SUFFIX_FM(node->suffix) || is_next_separator(node)))  ||
		(node->sep && !is_numbered_month_next(node)))
	{
		/*
		 * This node is in Fill Mode, or the next node is known to be a
		 * non-digit value, so we just slurp as many characters as we can get.
		 */
		char	   *endptr;

		errno = 0;
		result = strtol(init, &endptr, 10);
		*src = endptr;
	}
	else
	{
		/*
		 * We need to pull exactly the number of characters given in 'len' out
		 * of the string, and convert those.
		 */
		char	   *last;

		if (used < len && ORA_PARSER != compatible_db)
			ereturn(escontext, -1,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("source string too short for \"%s\" formatting field",
							node->key->name),
					 errdetail("Field requires %zu characters, but only %zu remain.",
							   len, used),
					 errhint("If your source string is not fixed-width, try using the \"FM\" modifier.")));

		errno = 0;
		result = strtol(copy, &last, 10);
		used = last - copy;

		if (used > 0 && used < len && ORA_PARSER != compatible_db)
			ereturn(escontext, -1,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("invalid value \"%s\" for \"%s\"",
							copy, node->key->name),
					 errdetail("Field requires %zu characters, but only %zu could be parsed.",
							   len, used),
					 errhint("If your source string is not fixed-width, try using the \"FM\" modifier.")));

		*src += used;
	}

	if (*src == init && ORA_PARSER == compatible_db)
		ereturn(escontext, -1,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01858: a non-numeric character was found where a numeric was expected"),
				 errdetail("The value \"%s\" is invalid for \"%s\".",
						   copy, node->key->name)));

	if (*src == init)
		ereturn(escontext, -1,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("invalid value \"%s\" for \"%s\"",
						copy, node->key->name),
				 errdetail("Value must be an integer.")));

	if (errno == ERANGE || result < INT_MIN || result > INT_MAX)
		ereturn(escontext, -1,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("value for \"%s\" in source string is out of range",
						node->key->name),
				 errdetail("Value must be in the range %d to %d.",
						   INT_MIN, INT_MAX)));

	if (dest != NULL)
	{
		if (!from_char_set_int(dest, (int) result, node, escontext))
			return -1;
	}

	return *src - init;
}

/*
 * Call from_char_parse_int_len(), using the length of the format keyword as
 * the expected length of the field.
 *
 * Don't call this function if the field differs in length from the format
 * keyword (as with HH24; the keyword length is 4, but the field length is 2).
 * In such cases, call from_char_parse_int_len() instead to specify the
 * required length explicitly.
 */
static int
from_char_parse_int(int *dest, const char **src, FormatNode *node,
					Node *escontext)
{
	return from_char_parse_int_len(dest, src, node->key->len, node, escontext);
}

/*
 * Sequentially search null-terminated "array" for a case-insensitive match
 * to the initial character(s) of "name".
 *
 * Returns array index of match, or -1 for no match.
 *
 * *len is set to the length of the match, or 0 for no match.
 *
 * Case-insensitivity is defined per pg_ascii_tolower, so this is only
 * suitable for comparisons to ASCII strings.
 */
static int
seq_search_ascii(const char *name, const char *const *array, size_t *len)
{
	unsigned char firstc;

	*len = 0;

	/* empty string can't match anything */
	if (!*name)
		return -1;

	/* we handle first char specially to gain some speed */
	firstc = pg_ascii_tolower((unsigned char) *name);

	for (const char *const *a = array; *a != NULL; a++)
	{
		/* compare first chars */
		if (pg_ascii_tolower((unsigned char) **a) != firstc)
			continue;

		/* compare rest of string */
		for (const char *p = *a + 1, *n = name + 1;; p++, n++)
		{
			/* return success if we matched whole array entry */
			if (*p == '\0')
			{
				*len = n - name;
				return a - array;
			}
			/* else, must have another character in "name" ... */
			if (*n == '\0')
				break;
			/* ... and it must match */
			if (pg_ascii_tolower((unsigned char) *p) !=
				pg_ascii_tolower((unsigned char) *n))
				break;
		}
	}

	return -1;
}

/*
 * Compare 'name' with 'element' in a case-insensitive way, by first
 * converting 'name' to upper case, then lower case. ('element' is already
 * case-folded that way.)
 *
 * A helper function for seq_search_localized().
 */
static bool
casefold_str_cmp(const char *name, size_t name_len,
				 const char *element, size_t element_len,
				 pg_locale_t mylocale)
{
	/*
	 * 'name' is expected to fit in MAX_L10N_DATA, even with the case
	 * conversions.
	 */
	char		upper_substr[MAX_L10N_DATA];
	size_t		upper_substr_len;
	char		lower_substr[MAX_L10N_DATA];
	size_t		lower_substr_len;

	upper_substr_len = pg_strupper(upper_substr, sizeof(upper_substr),
								   name, name_len,
								   mylocale);
	if (upper_substr_len > sizeof(upper_substr) - 1)
		return false;			/* shouldn't happen */
	lower_substr_len = pg_strlower(lower_substr, sizeof(lower_substr),
								   upper_substr, upper_substr_len,
								   mylocale);
	if (lower_substr_len > sizeof(lower_substr) - 1)
		return false;			/* shouldn't happen */

	return strcmp(lower_substr, element) == 0;
}

/*
 * Sequentially search an array of possibly non-English words for
 * a case-insensitive match to the initial character(s) of "name".
 *
 * This has the same API as seq_search_ascii(), but we use a more general
 * case-folding transformation to achieve case-insensitivity.  Case folding
 * is done per the rules of the collation identified by "collid".
 *
 * The array is treated as const, but we don't declare it that way because
 * the arrays exported by pg_locale.c aren't const.
 */
static int
seq_search_localized(const char *name, char **array, size_t *len, Oid collid)
{
	size_t		name_len = strlen(name);
	const char *name_end = name + name_len;
	char	   *upper_name;
	char	   *lower_name;
	pg_locale_t mylocale;

	*len = 0;

	/* empty string can't match anything */
	if (!*name)
		return -1;

	/*
	 * The case-folding processing done below is fairly expensive, so before
	 * doing that, make a quick pass to see if there is an exact match.
	 */
	for (char **a = array; *a != NULL; a++)
	{
		size_t		element_len = strlen(*a);

		if (strncmp(name, *a, element_len) == 0)
		{
			*len = element_len;
			return a - array;
		}
	}

	mylocale = pg_newlocale_from_collation(collid);

	/*
	 * Fold to upper case, then to lower case, so that we can match reliably
	 * even in languages in which case conversions are not injective.
	 */
	upper_name = str_toupper(name, name_len, collid);
	lower_name = str_tolower(upper_name, strlen(upper_name), collid);
	pfree(upper_name);

	for (char **a = array; *a != NULL; a++)
	{
		char		upper_element[MAX_L10N_DATA];
		size_t		upper_element_len;
		char		lower_element[MAX_L10N_DATA];
		size_t		lower_element_len;

		/* Likewise upper/lower-case array element */
		upper_element_len = pg_strupper(upper_element, sizeof(upper_element),
										*a, strlen(*a),
										mylocale);
		if (upper_element_len > sizeof(upper_element) - 1)
			continue;			/* shouldn't happen */
		lower_element_len = pg_strlower(lower_element, sizeof(lower_element),
										upper_element, upper_element_len,
										mylocale);
		if (lower_element_len > sizeof(lower_element) - 1)
			continue;			/* shouldn't happen */

		/* Is 'lower_element' a prefix of 'lower_name' ? */
		if (strncmp(lower_name, lower_element, lower_element_len) == 0)
		{
			/*
			 * We have a match, but we still need to figure out how long the
			 * match is.  The case conversions could have changed the lengths
			 * of either string, or both.
			 */
			const char *ep;
			const char *element_end;
			size_t		element_nchars;
			size_t		substr_len;
			size_t		substr_nchars;

			/*
			 * First, check the easy case that the string matches as whole.
			 */
			if (strlen(lower_name) == lower_element_len)
			{
				*len = name_len;
				pfree(lower_name);
				return a - array;
			}

			/*
			 * Another good guess is that the case conversions did not change
			 * the number of characters.
			 */

			/* count characters in the element */
			ep = lower_element;
			element_end = lower_element + lower_element_len;
			for (element_nchars = 0; ep < element_end; element_nchars++)
				ep += pg_mblen_range(ep, element_end);

			/*
			 * count the byte length of a substring of 'name' having the same
			 * character count as the element
			 */
			substr_len = 0;
			for (substr_nchars = 0;
				 substr_nchars < element_nchars && substr_len < name_len;
				 substr_nchars++)
			{
				substr_len += pg_mblen_range(name + substr_len, name_end);
			}

			if (casefold_str_cmp(name, substr_len, lower_element, lower_element_len, mylocale))
			{
				*len = substr_len;
				pfree(lower_name);
				return a - array;
			}

			/*
			 * As last resort, try the case conversion and comparison for
			 * every substring from the beginning of the original string until
			 * we find a match.
			 */
			substr_len = 0;
			while (substr_len < name_len)
			{
				substr_len += pg_mblen_range(name + substr_len, name_end);

				if (casefold_str_cmp(name, substr_len,
									 lower_element, lower_element_len,
									 mylocale))
				{
					*len = substr_len;
					pfree(lower_name);
					return a - array;
				}
			}
		}
	}

	pfree(lower_name);
	return -1;
}

/* seq_search_ascii(), or the same with the names of another language */
static int
ora_nls_seq_search(const char *name, const char *const *array, size_t *len,
				   const FormatNode *node)
{
	if (!ora_nls->language->english || ora_calendars[ora_nls->calendar].own_months)
	{
		switch (node->key->id)
		{
			case DCH_MONTH:
			case DCH_Month:
			case DCH_month:
			case DCH_MON:
			case DCH_Mon:
			case DCH_mon:
				return ora_nls_match_month(name, len);
			case DCH_DAY:
			case DCH_Day:
			case DCH_day:
			case DCH_DY:
			case DCH_Dy:
			case DCH_dy:
				return ora_nls_match_day(name, len);
			case DCH_AM:
			case DCH_PM:
			case DCH_am:
			case DCH_pm:
				return ora_nls_match_name(ORA_NLS_AMPM, name, len);
			case DCH_AD:
			case DCH_BC:
			case DCH_ad:
			case DCH_bc:
				return ora_nls_match_name(ORA_NLS_ERA, name, len);
			default:
				break;
		}
	}
	return seq_search_ascii(name, array, len);
}

/*
 * Perform a sequential search in 'array' (or 'localized_array', if that's
 * not NULL) for an entry matching the first character(s) of the 'src'
 * string case-insensitively.
 *
 * The 'array' is presumed to be English words (all-ASCII), but
 * if 'localized_array' is supplied, that might be non-English
 * so we need a more expensive case-folding transformation
 * (which will follow the rules of the collation 'collid').
 *
 * If a match is found, copy the array index of the match into the integer
 * pointed to by 'dest' and advance 'src' to the end of the part of the string
 * which matched.
 *
 * Returns true on match, false on failure (if escontext points to an
 * ErrorSaveContext; otherwise errors are thrown).
 *
 * 'node' is used only for error reports: node->key->name identifies the
 * field type we were searching for.
 */
static bool
from_char_seq_search(int *dest, const char **src, const char *const *array,
					 char **localized_array, Oid collid,
					 FormatNode *node, Node *escontext)
{
	size_t		len;

	if (localized_array == NULL)
		*dest = ora_nls_seq_search(*src, array, &len, node);
	else
		*dest = seq_search_localized(*src, localized_array, &len, collid);

	if (len <= 0)
	{
		/*
		 * In the error report, truncate the string at the next whitespace (if
		 * any) to avoid including irrelevant data.
		 */
		char	   *copy = pstrdup(*src);

		for (char *c = copy; *c; c++)
		{
			if (scanner_isspace(*c))
			{
				*c = '\0';
				break;
			}
		}

		if (ORA_PARSER == compatible_db)
		{
			const char *message = NULL;

			switch (node->key->id)
			{
				case DCH_MONTH:
				case DCH_Month:
				case DCH_month:
				case DCH_MON:
				case DCH_Mon:
				case DCH_mon:
				case DCH_RM:
				case DCH_rm:
					message = "ORA-01843: not a valid month";
					break;
				case DCH_DAY:
				case DCH_Day:
				case DCH_day:
				case DCH_DY:
				case DCH_Dy:
				case DCH_dy:
					message = "ORA-01846: not a valid day of the week";
					break;
				case DCH_A_M:
				case DCH_P_M:
				case DCH_a_m:
				case DCH_p_m:
				case DCH_AM:
				case DCH_PM:
				case DCH_am:
				case DCH_pm:
					message = "ORA-01855: AM/A.M. or PM/P.M. required";
					break;
				case DCH_A_D:
				case DCH_B_C:
				case DCH_a_d:
				case DCH_b_c:
				case DCH_AD:
				case DCH_BC:
				case DCH_ad:
				case DCH_bc:
					message = "ORA-01856: BC/B.C. or AD/A.D. required";
					break;
				default:
					break;
			}

			if (message != NULL)
				ereturn(escontext, false,
						(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
						 errmsg_internal("%s", message),
						 errdetail("The value \"%s\" is invalid for \"%s\".",
								   copy, node->key->name)));
		}

		ereturn(escontext, false,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("invalid value \"%s\" for \"%s\"",
						copy, node->key->name),
				 errdetail("The given value did not match any of the allowed values for this field.")));
	}
	*src += len;
	return true;
}

/*
 * Read the name of a month for MONTH, MON or MM.  Oracle accepts the full and
 * the abbreviated name for each of them, unless the format has FX.  Returns
 * false if there is none.
 */
static bool
ora_from_char_month(int *dest, const char **src)
{
	size_t		len;
	int			value;

	if (!ora_nls->language->english || ora_calendars[ora_nls->calendar].own_months)
		value = ora_nls_match_month(*src, &len);
	else
	{
		value = seq_search_ascii(*src, months_full, &len);
		if (len == 0)
			value = seq_search_ascii(*src, months, &len);
	}
	if (len == 0)
		return false;

	*dest = value + 1;
	*src += len;
	return true;
}

/*
 * Is this an element for a part of the date, rather than the time?
 */
static bool
ora_is_date_element(const FormatNode *node)
{
	if (node->type != NODE_TYPE_ACTION)
		return false;

	switch (node->key->id)
	{
		case DCH_YYYY:
		case DCH_SYYYY:
		case DCH_SY_YYY:
		case DCH_IYYY:
		case DCH_YYY:
		case DCH_IYY:
		case DCH_YY:
		case DCH_IY:
		case DCH_Y:
		case DCH_I:
		case DCH_Y_YYY:
		case DCH_RR:
		case DCH_RRRR:
		case DCH_MM:
		case DCH_MONTH:
		case DCH_Month:
		case DCH_month:
		case DCH_MON:
		case DCH_Mon:
		case DCH_mon:
		case DCH_RM:
		case DCH_rm:
		case DCH_DD:
		case DCH_DDD:
		case DCH_IDDD:
		case DCH_J:
			return true;
		default:
			return false;
	}
}

/*
 * Write a date or time as the territory has it, for the format elements DS, DL
 * and TS of Oracle.  The territory says in which order, and the language has
 * the names.  The pattern is in UTF-8, with these fields:
 *
 *	%Y	year
 *	%m	month with two digits, %n as it is
 *	%B	name of the month, %b in lower case, %h abbreviated
 *	%d	day with two digits, %e as it is
 *	%A	name of the day, %a in lower case
 *	%H	hour with two digits, %k as it is
 *	%I	hour of a 12-hour clock with two digits, %l as it is
 *	%M	minute, %S second, %p AM or PM
 */
static void
ora_write_date(char *s, const char *pattern, bool is_long, int suffix,
			   const struct fmt_tm *tm)
{
	int			hour = tm->tm_hour % HOURS_PER_DAY;
	int			hour12 = hour % 12 == 0 ? 12 : hour % 12;

	while (*pattern)
	{
		if (*pattern != '%')
		{
			int			len = strcspn(pattern, "%");
			char	   *text = ora_nls_from_utf8(pnstrdup(pattern, len));

			if (text == NULL)
				ereport(ERROR,
						(errcode(ERRCODE_UNTRANSLATABLE_CHARACTER),
						 errmsg("the encoding \"%s\" of the database doesn't have all characters for the dates of the territory \"%s\"",
								GetDatabaseEncodingName(), ora_nls->territory->name),
						 errhint("Use a format with the single elements instead of DL, DS or TS.")));
			s = stpcpy(s, text);
			pattern += len;
			continue;
		}
		switch (pattern[1])
		{
			case 'Y':
				s += sprintf(s, is_long ? "%d" : "%04d",
							 ADJUST_YEAR(tm->tm_year, false));
				break;
			case 'm':
				s += sprintf(s, "%02d", tm->tm_mon);
				break;
			case 'n':
				s += sprintf(s, "%d", tm->tm_mon);
				break;
			case 'B':
				s = ora_nls_write_name(s, ORA_NLS_DATE_MONTH, tm->tm_mon - 1, 'I', false);
				break;
			case 'b':
				s = ora_nls_write_name(s, ORA_NLS_DATE_MONTH, tm->tm_mon - 1, 'L', false);
				break;
			case 'h':
				s = ora_nls_write_name(s, ORA_NLS_SHORT_MONTH, tm->tm_mon - 1, 'I', false);
				break;
			case 'd':
				s += sprintf(s, is_long && IS_SUFFIX_FM(suffix) ? "%d" : "%02d",
							 tm->tm_mday);
				break;
			case 'e':
				s += sprintf(s, "%d", tm->tm_mday);
				break;
			case 'A':
				s = ora_nls_write_name(s, ORA_NLS_DAY, tm->tm_wday, 'I', false);
				break;
			case 'a':
				s = ora_nls_write_name(s, ORA_NLS_DAY, tm->tm_wday, 'L', false);
				break;
			case 'H':
				s += sprintf(s, "%02d", hour);
				break;
			case 'k':
				s += sprintf(s, "%d", hour);
				break;
			case 'I':
				s += sprintf(s, "%02d", hour12);
				break;
			case 'l':
				s += sprintf(s, "%d", hour12);
				break;
			case 'M':
				s += sprintf(s, "%02d", tm->tm_min);
				break;
			case 'S':
				s += sprintf(s, "%02d", tm->tm_sec);
				break;
			case 'p':
				s = ora_nls_write_name(s, ORA_NLS_AMPM, hour >= 12 ? 1 : 0, 'U', false);
				break;
			default:
				elog(ERROR, "invalid date pattern \"%s\"", pattern);
		}
		pattern += 2;
	}
	*s = '\0';
}

/* The space that a pattern of ora_write_date() can need */
static int
ora_date_pattern_size(const char *pattern)
{
	int			result = 0;

	for (const char *p = pattern; *p; p++)
	{
		if (*p != '%')
			result += MAX_CONVERSION_GROWTH;
		else
		{
			p++;
			result += strchr("BbhAap", *p) ? ora_nls_max_name_size() : 12;
		}
	}
	return result;
}

/*
 * The space that a character of a format can need in the result, for the
 * current settings.
 */
static int
ora_max_item_size(void)
{
	const OraTerritory *territory = ora_nls->territory;
	int			result = ORA_DCH_MAX_ITEM_SIZ;

	if (ora_nls->language->english && territory == ora_nls_default.territory &&
		ora_nls->calendar == ORA_GREGORIAN)
		return result;
	result = Max(result, ora_nls_max_name_size());
	result = Max(result, ora_date_pattern_size(territory->short_date));
	result = Max(result, ora_date_pattern_size(territory->long_date));
	return Max(result, ora_date_pattern_size(territory->short_time));
}

pg_noreturn static void
ora_no_era_error(const FormatNode *node)
{
	ereport(ERROR,
			(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
			 ora_nls->calendar == ORA_GREGORIAN ?
			 errmsg("ORA-01821: date format not recognized") :
			 errmsg("ORA-01822: era format code is not valid with this calendar"),
			 errdetail("The calendar \"%s\" has no eras for the format element %s.",
					   ora_calendars[ora_nls->calendar].name, node->key->name)));
}

/*
 * With another calendar than the Gregorian one, some format elements have no
 * meaning that is known.  These are an error, as a wrong number in a date would
 * not be noticed.  "month" is that of the date, or 0 for a string that is read.
 *
 * In TO_CHAR, the centuries, AD and BC, the day of the year and the weeks of the
 * year are those of the Gregorian calendar.  Quarters, weeks of the month and
 * Roman months belong to the date of the calendar.
 */
static void
ora_check_calendar_element(const FormatNode *node, int month)
{
	bool		is_input = month == 0;
	const OraCalendarInfo *info = &ora_calendars[ora_nls->calendar];
	bool		ok = true;

	switch (node->key->id)
	{
		case DCH_EE:
		case DCH_E:
			if (info->neras == 0)
				ora_no_era_error(node);
			break;
		case DCH_A_D:
		case DCH_AD:
		case DCH_B_C:
		case DCH_BC:
		case DCH_a_d:
		case DCH_ad:
		case DCH_b_c:
		case DCH_bc:
		case DCH_CC:
		case DCH_SCC:
		case DCH_IW:
		case DCH_WW:
		case DCH_W:
		case DCH_DDD:
			ok = !is_input;
			break;
		case DCH_Q:
		case DCH_RM:
		case DCH_rm:
			/* the Ethiopian calendar has a month 13 */
			ok = !is_input && month <= 12;
			break;
		case DCH_IYYY:
		case DCH_IYY:
		case DCH_IY:
		case DCH_I:

			/*
			 * This is the year of the calendar, and not that of the week.  For
			 * calendars with other months it isn't clear what the first and
			 * last days of a year have.
			 */
			ok = !is_input && !info->own_months;
			break;
		case DCH_IDDD:
		case DCH_ID:
			/* only PostgreSQL has these */
			ok = false;
			break;
		default:
			break;
	}
	if (!ok)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("format element %s is not supported with the calendar \"%s\"",
						node->key->name, info->name)));
}

/* Replace a date of the Gregorian calendar by that of ora_nls */
static void
ora_convert_to_calendar(TmToChar *in)
{
	OraCalendarDate date;

	in->day = date2j(in->tm.tm_year, in->tm.tm_mon, in->tm.tm_mday);
	ora_calendar_from_day(ora_nls->calendar, in->day, &date);
	in->era = date.era;
	in->tm.tm_year = date.year;
	in->tm.tm_mon = date.month;
	in->tm.tm_mday = date.day;
}

/*
 * The reverse, for the fields of a string.  What isn't there is the first day of
 * the current month of this calendar.  With a Julian day there is nothing to
 * convert.
 */
static void
ora_convert_from_calendar(const TmFromChar *tmfc, struct pg_tm *tm)
{
	OraCalendar calendar = ora_nls->calendar;
	struct pg_tm now;
	OraCalendarDate today;
	OraCalendarDate date;
	bool		has_year = tmfc->yysz != 0;
	bool		has_month = tmfc->mm != 0 || tmfc->has_mm;

	if (tmfc->j != 0)
	{
		j2date(tmfc->j, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
		return;
	}

	GetOraSysdate(&now);
	ora_calendar_from_day(calendar, date2j(now.tm_year, now.tm_mon, now.tm_mday),
						  &today);

	/* A year without an era is one of the present era, which goes on. */
	if (calendar == ORA_JAPANESE_IMPERIAL && tmfc->era != 0 && !has_year)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("a date of the calendar \"%s\" with an era needs the year, too",
						ora_calendars[calendar].name)));

	date.era = tmfc->era != 0 ? tmfc->era - 1 : today.era;
	date.year = has_year ? tmfc->year : today.year;
	date.month = has_month ? tmfc->mm : today.month;
	date.day = tmfc->dd != 0 ? tmfc->dd : 1;
	j2date(ora_calendar_to_day(calendar, &date),
		   &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
}

/*
 * The elements that don't follow the calendar, or not as DCH_to_char would have
 * it, for other calendars than the Gregorian one
 */
static bool
ora_calendar_element(char *s, const FormatNode *node, int suffix, const TmToChar *in)
{
	bool		fill = !IS_SUFFIX_FM(suffix);
	const char *name = node->key->name;
	int			year;
	int			month;
	int			day;
	int			digits;

	j2date(in->day, &year, &month, &day);
	switch (node->key->id)
	{
		case DCH_J:
			sprintf(s, "%d", in->day);
			break;
		case DCH_IW:
			sprintf(s, "%0*d", fill ? 2 : 0, date2isoweek(year, month, day));
			break;
		case DCH_SCC:
		case DCH_CC:
			if (node->key->id == DCH_SCC)
				*s++ = year > 0 ? ' ' : '-';
			sprintf(s, "%0*d", fill ? 2 : 0,
					year > 0 ? (year - 1) / 100 + 1 : 1 - year / 100);
			break;
		case DCH_IYYY:
		case DCH_IYY:
		case DCH_IY:
		case DCH_I:
			digits = strlen(name);
			year = in->tm.tm_year;
			if (digits < 4)
				year %= digits == 3 ? 1000 : digits == 2 ? 100 : 10;
			sprintf(s, "%0*d", fill ? digits : 0, year);
			break;
		case DCH_A_D:
		case DCH_B_C:
			strcpy(s, year > 0 ? A_D_STR : B_C_STR);
			return true;
		case DCH_AD:
		case DCH_BC:
			strcpy(s, year > 0 ? AD_STR : BC_STR);
			return true;
		case DCH_a_d:
		case DCH_b_c:
			strcpy(s, year > 0 ? a_d_STR : b_c_STR);
			return true;
		case DCH_ad:
		case DCH_bc:
			strcpy(s, year > 0 ? ad_STR : bc_STR);
			return true;
		default:
			return false;
	}
	if (IS_SUFFIX_THth(suffix))
		str_numth(s, s, SUFFIX_TH_TYPE(suffix));
	return true;
}

/*
 * Write an element of a format that depends on the language or the territory.
 * Returns false if it is as in the default.
 */
static bool
ora_nls_element(char *s, const FormatNode *node, int suffix, const TmToChar *in)
{
	const struct fmt_tm *tm = &in->tm;
	const OraTerritory *territory = ora_nls->territory;
	bool		own_months = ora_calendars[ora_nls->calendar].own_months;
	bool		fill = !IS_SUFFIX_FM(suffix);
	OraNlsNames kind;
	int			index;
	char		letters;

	if (ora_nls->calendar != ORA_GREGORIAN)
	{
		ora_check_calendar_element(node, tm->tm_mon);
		if (ora_calendar_element(s, node, suffix, in))
			return true;
	}

	switch (node->key->id)
	{
		case DCH_EE:
		case DCH_E:
			if (ora_nls->calendar == ORA_GREGORIAN)
				return false;
			kind = node->key->id == DCH_EE ? ORA_NLS_CALENDAR_ERA :
				ORA_NLS_SHORT_CALENDAR_ERA;
			(void) ora_nls_write_name(s, kind, in->era, 'I', false);
			return true;
		case DCH_DS:
			if (territory == ora_nls_default.territory)
				return false;
			ora_write_date(s, territory->short_date, false, suffix, tm);
			return true;
		case DCH_TS:
			if (territory == ora_nls_default.territory && ora_nls->language->english)
				return false;
			ora_write_date(s, territory->short_time, false, suffix, tm);
			return true;
		case DCH_D:
			if (territory->first_day == 0)
				return false;
			sprintf(s, "%d", (tm->tm_wday + 7 - territory->first_day) % 7 + 1);
			if (IS_SUFFIX_THth(suffix))
				str_numth(s, s, SUFFIX_TH_TYPE(suffix));
			return true;
		default:
			break;
	}

	if (own_months)
	{
		/* these don't depend on the language */
		switch (node->key->id)
		{
			case DCH_MONTH:
			case DCH_Month:
			case DCH_month:
			case DCH_MON:
			case DCH_Mon:
			case DCH_mon:
				break;
			default:
				own_months = false;
		}
	}
	if (!own_months && (ora_nls->language->english || IS_SUFFIX_TM(suffix)))
		return false;
	switch (node->key->id)
	{
		case DCH_MONTH:
		case DCH_Month:
		case DCH_month:
			kind = ORA_NLS_MONTH;
			index = tm->tm_mon - 1;
			letters = node->key->id == DCH_MONTH ? 'U' :
				node->key->id == DCH_Month ? 'I' : 'L';
			break;
		case DCH_MON:
		case DCH_Mon:
		case DCH_mon:
			kind = ORA_NLS_SHORT_MONTH;
			index = tm->tm_mon - 1;
			letters = node->key->id == DCH_MON ? 'U' :
				node->key->id == DCH_Mon ? 'I' : 'L';
			break;
		case DCH_DAY:
		case DCH_Day:
		case DCH_day:
			kind = ORA_NLS_DAY;
			index = tm->tm_wday;
			letters = node->key->id == DCH_DAY ? 'U' :
				node->key->id == DCH_Day ? 'I' : 'L';
			break;
		case DCH_DY:
		case DCH_Dy:
		case DCH_dy:
			kind = ORA_NLS_SHORT_DAY;
			index = tm->tm_wday;
			letters = node->key->id == DCH_DY ? 'U' :
				node->key->id == DCH_Dy ? 'I' : 'L';
			break;
		case DCH_AM:
		case DCH_PM:
		case DCH_am:
		case DCH_pm:
			kind = ORA_NLS_AMPM;
			index = tm->tm_hour % HOURS_PER_DAY >= HOURS_PER_DAY / 2 ? 1 : 0;
			letters = node->key->id == DCH_AM || node->key->id == DCH_PM ? 'U' : 'L';
			fill = false;
			break;
		case DCH_AD:
		case DCH_BC:
		case DCH_ad:
		case DCH_bc:
			kind = ORA_NLS_ERA;
			index = tm->tm_year <= 0 ? 1 : 0;
			letters = node->key->id == DCH_AD || node->key->id == DCH_BC ? 'U' : 'L';
			fill = false;
			break;
		default:
			return false;
	}
	(void) ora_nls_write_name(s, kind, index, letters, fill);
	return true;
}

/*
 * Process a TmToChar struct as denoted by a list of FormatNodes.
 * The formatted data is written to the string pointed to by 'out'.
 */
static void
DCH_to_char(FormatNode *node, bool is_interval, TmToChar *in, char *out, Oid collid)
{
	char	   *s;
	struct fmt_tm *tm = &in->tm;
	int			i;

	/* cache localized days and months */
	cache_locale_time();

	s = out;
	for (FormatNode *n = node; n->type != NODE_TYPE_END; n++)
	{
		int			suffix = n->suffix;
		char	   *element = s;
		bool		has_ora_suffix = false;

		if (n->type != NODE_TYPE_ACTION)
		{
			strcpy(s, n->character);
			s += strlen(s);
			continue;
		}

		/* See ora_apply_suffixes(), which does this for all elements */
		if (ORA_PARSER == compatible_db || in->ora_type)
		{
			has_ora_suffix = (suffix & (DCH_SUFFIX_TH | DCH_SUFFIX_SP)) != 0;
			suffix &= ~(DCH_SUFFIX_TH | DCH_SUFFIX_SP);
		}

		/* Oracle's FM applies to all elements until the next FM. */
		if (ORA_PARSER == compatible_db)
		{
			if (suffix & DCH_SUFFIX_FM_INH)
				suffix |= DCH_SUFFIX_FM;
			else
				suffix &= ~DCH_SUFFIX_FM;
		}

		if (ora_nls != &ora_nls_default && !is_interval &&
			ora_nls_element(s, n, suffix, in))
		{
			if (has_ora_suffix)
				ora_apply_suffixes(element, n->suffix);
			s += strlen(s);
			continue;
		}

		switch (n->key->id)
		{
			case DCH_A_M:
			case DCH_P_M:
				strcpy(s, (tm->tm_hour % HOURS_PER_DAY >= HOURS_PER_DAY / 2)
					   ? P_M_STR : A_M_STR);
				s += strlen(s);
				break;
			case DCH_AM:
			case DCH_PM:
				strcpy(s, (tm->tm_hour % HOURS_PER_DAY >= HOURS_PER_DAY / 2)
					   ? PM_STR : AM_STR);
				s += strlen(s);
				break;
			case DCH_a_m:
			case DCH_p_m:
				strcpy(s, (tm->tm_hour % HOURS_PER_DAY >= HOURS_PER_DAY / 2)
					   ? p_m_STR : a_m_STR);
				s += strlen(s);
				break;
			case DCH_am:
			case DCH_pm:
				strcpy(s, (tm->tm_hour % HOURS_PER_DAY >= HOURS_PER_DAY / 2)
					   ? pm_STR : am_STR);
				s += strlen(s);
				break;
			case DCH_HH:
			case DCH_HH12:

				/*
				 * display time as shown on a 12-hour clock, even for
				 * intervals
				 */
				sprintf(s, "%0*lld", IS_SUFFIX_FM(suffix) ? 0 : (tm->tm_hour >= 0) ? 2 : 3,
						tm->tm_hour % (HOURS_PER_DAY / 2) == 0 ?
						(long long) (HOURS_PER_DAY / 2) :
						(long long) (tm->tm_hour % (HOURS_PER_DAY / 2)));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_HH24:
				sprintf(s, "%0*lld", IS_SUFFIX_FM(suffix) ? 0 : (tm->tm_hour >= 0) ? 2 : 3,
						(long long) tm->tm_hour);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_MI:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : (tm->tm_min >= 0) ? 2 : 3,
						tm->tm_min);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_SS:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : (tm->tm_sec >= 0) ? 2 : 3,
						tm->tm_sec);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;

#define DCH_to_char_fsec(frac_fmt, frac_val) \
				sprintf(s, frac_fmt, (int) (frac_val)); \
				if (IS_SUFFIX_THth(suffix)) \
					str_numth(s, s, SUFFIX_TH_TYPE(suffix)); \
				s += strlen(s)

			case DCH_FF1:		/* tenth of second */
				DCH_to_char_fsec("%01d", in->fsec / 100000);
				break;
			case DCH_FF2:		/* hundredth of second */
				DCH_to_char_fsec("%02d", in->fsec / 10000);
				break;
			case DCH_FF3:
			case DCH_MS:		/* millisecond */
				DCH_to_char_fsec("%03d", in->fsec / 1000);
				break;
			case DCH_FF4:		/* tenth of a millisecond */
				DCH_to_char_fsec("%04d", in->fsec / 100);
				break;
			case DCH_FF5:		/* hundredth of a millisecond */
				DCH_to_char_fsec("%05d", in->fsec / 10);
				break;
			case DCH_FF6:
			case DCH_US:		/* microsecond */
				DCH_to_char_fsec("%06d", in->fsec);
				break;
			case DCH_FF:		/* as many digits as the value has */
				if (in->fsec_digits > 0)
				{
					char		digits[16];

					/* We keep microseconds: the seventh and later ones are 0 */
					snprintf(digits, sizeof(digits), "%06d000", (int) in->fsec);
					digits[Min(in->fsec_digits, 9)] = '\0';
					strcpy(s, digits);
					if (IS_SUFFIX_THth(suffix))
						str_numth(s, s, SUFFIX_TH_TYPE(suffix));
					s += strlen(s);
				}
				break;
			case DCH_FF7:
				DCH_to_char_fsec("%06d", in->fsec);
				sprintf(s, "%s", "0");
				s += 1;
				break;
			case DCH_FF8:
				DCH_to_char_fsec("%06d", in->fsec);
				sprintf(s, "%s", "00");
				s += 2;
				break;
			case DCH_FF9:
				DCH_to_char_fsec("%06d", in->fsec);
				sprintf(s, "%s", "000");
				s += 3;
				break;
#undef DCH_to_char_fsec
			case DCH_SSSS:
				{
					long long	ssss = (long long) (tm->tm_hour * SECS_PER_HOUR +
												  tm->tm_min * SECS_PER_MINUTE +
												  tm->tm_sec);

					/*
					 * Oracle's SSSSS is a five-character field, so pad the
					 * value with leading zeroes unless FM suppresses the
					 * padding.  FM is a toggle that carries over to the
					 * following elements, so only the state in effect for this
					 * node matters.  SSSS is a PostgreSQL-only alias and keeps
					 * the unpadded output.
					 */
					if (ORA_PARSER == compatible_db && n->key->len == 5 &&
						(suffix & DCH_SUFFIX_FM_INH) == 0)
						sprintf(s, "%05lld", ssss);
					else
						sprintf(s, "%lld", ssss);
				}
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_tz:
				INVALID_FOR_INTERVAL;
				if (tmtcTzn(in))
				{
					/*
					 * We assume here that timezone abbreviations aren't
					 * localized, so ASCII-only downcasing is sufficient.
					 */
					char	   *p = asc_tolower_z(tmtcTzn(in));

					if (strlen(p) <= n->key->len * DCH_MAX_ITEM_SIZ)
						strcpy(s, p);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("time zone format value too long")));
					pfree(p);
					s += strlen(s);
				}
				break;
			case DCH_TZ:
				INVALID_FOR_INTERVAL;
				if (tmtcTzn(in))
				{
					const char *p = tmtcTzn(in);

					if (strlen(p) <= n->key->len * DCH_MAX_ITEM_SIZ)
						strcpy(s, p);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("time zone format value too long")));
					s += strlen(s);
				}
				break;
			case DCH_X:
				/* Without fractional digits there is no decimal character */
				if (in->fsec_digits == 0 && n[1].type == NODE_TYPE_ACTION &&
					n[1].key->id == DCH_FF)
					break;
				*s++ = ora_nls->decimal;
				*s = '\0';
				break;
			case DCH_TZR:

				/* the offset for values without a region */
				INVALID_FOR_INTERVAL;
				if (in->region)
				{
					if (strlen(in->region) > n->key->len * DCH_MAX_ITEM_SIZ)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("time zone format value too long")));
					strcpy(s, in->region);
					s += strlen(s);
					break;
				}
				sprintf(s, "%c%02d:%02d",
						(tm->tm_gmtoff >= 0) ? '+' : '-',
						abs((int) tm->tm_gmtoff) / SECS_PER_HOUR,
						(abs((int) tm->tm_gmtoff) % SECS_PER_HOUR) / SECS_PER_MINUTE);
				s += strlen(s);
				break;
			case DCH_TZD:
				/* nothing if the time zone is an offset */
				INVALID_FOR_INTERVAL;
				if (tmtcTzn(in) && isalpha((unsigned char) *tmtcTzn(in)))
				{
					strcpy(s, asc_toupper_z(tmtcTzn(in)));
					s += strlen(s);
				}
				break;
			case DCH_TZH:
			case DCH_tzh:
				INVALID_FOR_INTERVAL;
				sprintf(s, "%c%02d",
						(tm->tm_gmtoff >= 0) ? '+' : '-',
						abs((int) tm->tm_gmtoff) / SECS_PER_HOUR);
				s += strlen(s);
				break;
			case DCH_TZM:
			case DCH_tzm:
				INVALID_FOR_INTERVAL;
				sprintf(s, "%02d",
						(abs((int) tm->tm_gmtoff) % SECS_PER_HOUR) / SECS_PER_MINUTE);
				s += strlen(s);
				break;
			case DCH_OF:
				INVALID_FOR_INTERVAL;
				sprintf(s, "%c%0*d",
						(tm->tm_gmtoff >= 0) ? '+' : '-',
						IS_SUFFIX_FM(suffix) ? 0 : 2,
						abs((int) tm->tm_gmtoff) / SECS_PER_HOUR);
				s += strlen(s);
				if (abs((int) tm->tm_gmtoff) % SECS_PER_HOUR != 0)
				{
					sprintf(s, ":%02d",
							(abs((int) tm->tm_gmtoff) % SECS_PER_HOUR) / SECS_PER_MINUTE);
					s += strlen(s);
				}
				break;
			case DCH_A_D:
			case DCH_B_C:
				INVALID_FOR_INTERVAL;
				strcpy(s, (tm->tm_year <= 0 ? B_C_STR : A_D_STR));
				s += strlen(s);
				break;
			case DCH_AD:
			case DCH_BC:
				INVALID_FOR_INTERVAL;
				strcpy(s, (tm->tm_year <= 0 ? BC_STR : AD_STR));
				s += strlen(s);
				break;
			case DCH_a_d:
			case DCH_b_c:
				INVALID_FOR_INTERVAL;
				strcpy(s, (tm->tm_year <= 0 ? b_c_STR : a_d_STR));
				s += strlen(s);
				break;
			case DCH_ad:
			case DCH_bc:
				INVALID_FOR_INTERVAL;
				strcpy(s, (tm->tm_year <= 0 ? bc_STR : ad_STR));
				s += strlen(s);
				break;
			case DCH_MONTH:
				INVALID_FOR_INTERVAL;
				if (!tm->tm_mon)
					break;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_toupper_z(localized_full_months[tm->tm_mon - 1], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -9,
							asc_toupper_z(months_full[tm->tm_mon - 1]));
				s += strlen(s);
				break;
			case DCH_Month:
				INVALID_FOR_INTERVAL;
				if (!tm->tm_mon)
					break;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_initcap_z(localized_full_months[tm->tm_mon - 1], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -9,
							months_full[tm->tm_mon - 1]);
				s += strlen(s);
				break;
			case DCH_month:
				INVALID_FOR_INTERVAL;
				if (!tm->tm_mon)
					break;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_tolower_z(localized_full_months[tm->tm_mon - 1], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -9,
							asc_tolower_z(months_full[tm->tm_mon - 1]));
				s += strlen(s);
				break;
			case DCH_MON:
				INVALID_FOR_INTERVAL;
				if (!tm->tm_mon)
					break;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_toupper_z(localized_abbrev_months[tm->tm_mon - 1], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					strcpy(s, asc_toupper_z(months[tm->tm_mon - 1]));
				s += strlen(s);
				break;
			case DCH_Mon:
				INVALID_FOR_INTERVAL;
				if (!tm->tm_mon)
					break;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_initcap_z(localized_abbrev_months[tm->tm_mon - 1], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					strcpy(s, months[tm->tm_mon - 1]);
				s += strlen(s);
				break;
			case DCH_mon:
				INVALID_FOR_INTERVAL;
				if (!tm->tm_mon)
					break;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_tolower_z(localized_abbrev_months[tm->tm_mon - 1], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					strcpy(s, asc_tolower_z(months[tm->tm_mon - 1]));
				s += strlen(s);
				break;
			case DCH_MM:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : (tm->tm_mon >= 0) ? 2 : 3,
						tm->tm_mon);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_DAY:
				INVALID_FOR_INTERVAL;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_toupper_z(localized_full_days[tm->tm_wday], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -9,
							asc_toupper_z(days[tm->tm_wday]));
				s += strlen(s);
				break;
			case DCH_Day:
				INVALID_FOR_INTERVAL;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_initcap_z(localized_full_days[tm->tm_wday], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -9,
							days[tm->tm_wday]);
				s += strlen(s);
				break;
			case DCH_day:
				INVALID_FOR_INTERVAL;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_tolower_z(localized_full_days[tm->tm_wday], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -9,
							asc_tolower_z(days[tm->tm_wday]));
				s += strlen(s);
				break;
			case DCH_DY:
				INVALID_FOR_INTERVAL;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_toupper_z(localized_abbrev_days[tm->tm_wday], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					strcpy(s, asc_toupper_z(days_short[tm->tm_wday]));
				s += strlen(s);
				break;
			case DCH_Dy:
				INVALID_FOR_INTERVAL;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_initcap_z(localized_abbrev_days[tm->tm_wday], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					strcpy(s, days_short[tm->tm_wday]);
				s += strlen(s);
				break;
			case DCH_dy:
				INVALID_FOR_INTERVAL;
				if (IS_SUFFIX_TM(suffix))
				{
					char	   *str = str_tolower_z(localized_abbrev_days[tm->tm_wday], collid);

					if (strlen(str) <= (n->key->len + TM_SUFFIX_LEN) * DCH_MAX_ITEM_SIZ)
						strcpy(s, str);
					else
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
								 errmsg("localized string format value too long")));
				}
				else
					strcpy(s, asc_tolower_z(days_short[tm->tm_wday]));
				s += strlen(s);
				break;
			case DCH_DDD:
			case DCH_IDDD:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : 3,
						(n->key->id == DCH_DDD) ?
						tm->tm_yday :
						date2isoyearday(tm->tm_year, tm->tm_mon, tm->tm_mday));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_DD:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : 2, tm->tm_mday);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_EE:
			case DCH_E:
				INVALID_FOR_INTERVAL;
				ora_no_era_error(n);
				break;
			case DCH_DL:
				INVALID_FOR_INTERVAL;
				ora_write_date(s, ora_nls->territory->long_date, true, suffix, tm);
				s += strlen(s);
				break;
			case DCH_DS:
				/* Oracle's short date: month and day without leading zeroes */
				INVALID_FOR_INTERVAL;
				sprintf(s, "%d/%d/%d",
						tm->tm_mon,
						tm->tm_mday,
						ADJUST_YEAR(tm->tm_year, is_interval));
				s += strlen(s);
				break;
			case DCH_TS:
				/* Oracle's time format: 12-hour clock with a bare hour */
				INVALID_FOR_INTERVAL;
				{
					int			hour12 = tm->tm_hour % 12;

					if (hour12 == 0)
						hour12 = 12;
					sprintf(s, "%d:%02d:%02d %s",
							hour12, tm->tm_min, tm->tm_sec,
							(tm->tm_hour < 12) ? "AM" : "PM");
				}
				s += strlen(s);
				break;
			case DCH_D:
				INVALID_FOR_INTERVAL;
				sprintf(s, "%d", tm->tm_wday + 1);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_ID:
				INVALID_FOR_INTERVAL;
				sprintf(s, "%d", (tm->tm_wday == 0) ? 7 : tm->tm_wday);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_WW:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : 2,
						(tm->tm_yday - 1) / 7 + 1);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_IW:
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : 2,
						date2isoweek(tm->tm_year, tm->tm_mon, tm->tm_mday));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_Q:
				if (!tm->tm_mon)
					break;
				sprintf(s, "%d", (tm->tm_mon - 1) / 3 + 1);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_CC:
			case DCH_SCC:
				if (is_interval)	/* straight calculation */
					i = tm->tm_year / 100;
				else
				{
					if (tm->tm_year > 0)
						/* Century 20 == 1901 - 2000 */
						i = (tm->tm_year - 1) / 100 + 1;
					else
						/* Century 6BC == 600BC - 501BC */
						i = tm->tm_year / 100 - 1;
				}
				if (n->key->id == DCH_SCC)
					*s++ = i < 0 ? '-' : ' ';
				if (ORA_PARSER == compatible_db || in->ora_type)
					sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : 2, abs(i));
				else if (i <= 99 && i >= -99)
					sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : (i >= 0) ? 2 : 3, i);
				else
					sprintf(s, "%d", i);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_SY_YYY:
				*s++ = ORAADJUST_YEAR(tm->tm_year, is_interval) < 0 ? '-' : ' ';
				pg_fallthrough;
			case DCH_Y_YYY:
				i = ADJUST_YEAR(tm->tm_year, is_interval) / 1000;
				if (i == 0 && IS_SUFFIX_FM(suffix) &&
					(ORA_PARSER == compatible_db || in->ora_type))
					sprintf(s, "%d", ADJUST_YEAR(tm->tm_year, is_interval));
				else
					sprintf(s, "%d,%03d", i,
							ADJUST_YEAR(tm->tm_year, is_interval) - (i * 1000));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_SYYYY:
				i = ORAADJUST_YEAR(tm->tm_year, is_interval);
				*s++ = i < 0 ? '-' : ' ';
				sprintf(s, "%0*d", IS_SUFFIX_FM(suffix) ? 0 : 4, abs(i));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_YYYY:
			case DCH_IYYY:
			case DCH_RRRR:
				sprintf(s, "%0*d",
						IS_SUFFIX_FM(suffix) ? 0 :
						(ADJUST_YEAR(tm->tm_year, is_interval) >= 0) ? 4 : 5,
						((n->key->id == DCH_YYYY || n->key->id == DCH_RRRR) ?
						 ADJUST_YEAR(tm->tm_year, is_interval) :
						 ADJUST_YEAR(date2isoyear(tm->tm_year,
												  tm->tm_mon,
												  tm->tm_mday),
									 is_interval)));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_YYY:
			case DCH_IYY:
				sprintf(s, "%0*d",
						IS_SUFFIX_FM(suffix) ? 0 :
						(ADJUST_YEAR(tm->tm_year, is_interval) >= 0) ? 3 : 4,
						(n->key->id == DCH_YYY ?
						 ADJUST_YEAR(tm->tm_year, is_interval) :
						 ADJUST_YEAR(date2isoyear(tm->tm_year,
												  tm->tm_mon,
												  tm->tm_mday),
									 is_interval)) % 1000);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_YY:
			case DCH_IY:
			case DCH_RR:
				sprintf(s, "%0*d",
						IS_SUFFIX_FM(suffix) ? 0 :
						(ADJUST_YEAR(tm->tm_year, is_interval) >= 0) ? 2 : 3,
						((n->key->id == DCH_YY || n->key->id == DCH_RR)?
						 ADJUST_YEAR(tm->tm_year, is_interval) :
						 ADJUST_YEAR(date2isoyear(tm->tm_year,
												  tm->tm_mon,
												  tm->tm_mday),
									 is_interval)) % 100);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_Y:
			case DCH_I:
				sprintf(s, "%1d",
						(n->key->id == DCH_Y ?
						 ADJUST_YEAR(tm->tm_year, is_interval) :
						 ADJUST_YEAR(date2isoyear(tm->tm_year,
												  tm->tm_mon,
												  tm->tm_mday),
									 is_interval)) % 10);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_RM:
				pg_fallthrough;
			case DCH_rm:

				/*
				 * For intervals, values like '12 month' will be reduced to 0
				 * month and some years.  These should be processed.
				 */
				if (!tm->tm_mon && !tm->tm_year)
					break;
				else
				{
					int			mon = 0;
					const char *const *months;

					if (n->key->id == DCH_RM)
						months = rm_months_upper;
					else
						months = rm_months_lower;

					/*
					 * Compute the position in the roman-numeral array.  Note
					 * that the contents of the array are reversed, December
					 * being first and January last.
					 */
					if (tm->tm_mon == 0)
					{
						/*
						 * This case is special, and tracks the case of full
						 * interval years.
						 */
						mon = tm->tm_year >= 0 ? 0 : MONTHS_PER_YEAR - 1;
					}
					else if (tm->tm_mon < 0)
					{
						/*
						 * Negative case.  In this case, the calculation is
						 * reversed, where -1 means December, -2 November,
						 * etc.
						 */
						mon = -1 * (tm->tm_mon + 1);
					}
					else
					{
						/*
						 * Common case, with a strictly positive value.  The
						 * position in the array matches with the value of
						 * tm_mon.
						 */
						mon = MONTHS_PER_YEAR - tm->tm_mon;
					}

					sprintf(s, "%*s", IS_SUFFIX_FM(suffix) ? 0 : -4,
							months[mon]);
					s += strlen(s);
				}
				break;
			case DCH_W:
				sprintf(s, "%d", (tm->tm_mday - 1) / 7 + 1);
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_J:
				sprintf(s, "%d", date2j(tm->tm_year, tm->tm_mon, tm->tm_mday));
				if (IS_SUFFIX_THth(suffix))
					str_numth(s, s, SUFFIX_TH_TYPE(suffix));
				s += strlen(s);
				break;
			case DCH_YEAR:
			case DCH_SYEAR:
				i = ORAADJUST_YEAR(tm->tm_year, is_interval);
				if (n->key->id == DCH_SYEAR)
					*s++ = i < 0 ? '-' : ' ';
				write_year_words(s, abs(i), suffix);
				s += strlen(s);
				break;
		}

		if (has_ora_suffix)
		{
			*s = '\0';
			ora_apply_suffixes(element, n->suffix);
			s = element + strlen(element);
		}
	}

	*s = '\0';
}

/* This counts on the entire string,
 * without spaces and separators, and returns true if
 * there are spaces abd separators
 */
static bool ivy_getsep(const char *in)
{
	char *s = pstrdup(in);
	bool res = false;
	bool sepflg = false;
	bool nsepflg = false;
	bool nsepflg1 = false;

	while(*s != '\0')
	{
		if(isspace((unsigned char) *s) || is_separator_char(s))
		{
			if(nsepflg)
				sepflg = true;
		}
		else
		{
			nsepflg = true;

			if(sepflg)
				nsepflg1 = true;
		}

		s++;
	}

	if(nsepflg1)
		res = true;

	return res;
}

/* Calculate the number of consecutive numbers
 *to determine what truncation method is used for the string
 */
static int ivy_getnumlength(const char *in)
{
	char *s = pstrdup(in);
	int numlen = 0;

	while(*s != '\0')
	{
		if(*s >= '0' && *s <= '9')
			numlen++;
		else
			break;

		s++;
	}

	return numlen;
}

/*
 * Process the string 'in' as denoted by the array of FormatNodes 'node[]'.
 * The TmFromChar struct pointed to by 'out' is populated with the results.
 *
 * 'collid' identifies the collation to use, if needed.
 * 'std' specifies standard parsing mode.
 *
 * If escontext points to an ErrorSaveContext, data errors will be reported
 * by filling that struct; the caller must test SOFT_ERROR_OCCURRED() to see
 * whether an error occurred.  Otherwise, errors are thrown.
 *
 * Note: we currently don't have any to_interval() function, so there
 * is no need here for INVALID_FOR_INTERVAL checks.
 */
static void
DCH_from_char(FormatNode *node, const char *in, TmFromChar *out,
			  Oid collid, bool std, Node *escontext)
{
	FormatNode *n;
	const char *s;
	int			len,
				value;
	bool		fx_mode = std;
	bool		pmamflg = false;
	bool		neg;

	/* number of extra skipped characters (more than given in format string) */
	int			extra_skip = 0;


	bool second = false;
	bool skipff = true;
	bool no_fraction = false;
	bool sep;
	int numlen = 0;
	bool fx_mode1 = false;

	sep = ivy_getsep(in);

	/* cache localized days and months */
	cache_locale_time();

	for (n = node, s = in; n->type != NODE_TYPE_END && *s != '\0'; n++)
	{
		if (ora_nls->calendar != ORA_GREGORIAN && n->type == NODE_TYPE_ACTION)
			ora_check_calendar_element(n, 0);

		if(ORA_PARSER == compatible_db)
			n->sep = false;
		/*
		 * Ignore spaces at the beginning of the string and before fields when
		 * not in FX (fixed width) mode.
		 */
		if (!fx_mode && (n->type != NODE_TYPE_ACTION || n->key->id != DCH_FX) &&
			(n->type == NODE_TYPE_ACTION || n == node))
		{
			while (*s != '\0' && isspace((unsigned char) *s))
			{
				s++;
				extra_skip++;
			}
		}

		if (n->type == NODE_TYPE_SPACE || n->type == NODE_TYPE_SEPARATOR)
		{
			if (std)
			{
				/*
				 * Standard mode requires strict matching between format
				 * string separators/spaces and input string.
				 */
				Assert(n->character[0] && !n->character[1]);

				if (*s == n->character[0])
					s++;
				else if (fx_mode1)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("ORA-01861: literal does not match format string")));
				else
					ereturn(escontext,,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("unmatched format separator \"%c\"",
									n->character[0])));
			}
			else if (!fx_mode)
			{
				/*
				 * In non FX (fixed format) mode one format string space or
				 * separator match to one space or separator in input string.
				 * Or match nothing if there is no space or separator in the
				 * current position of input string.
				 */
				extra_skip--;
				if (isspace((unsigned char) *s) || is_separator_char(s))
				{
					s++;
					extra_skip++;
				}
			}
			else
			{
				/*
				 * In FX mode, on format string space or separator we consume
				 * exactly one character from input string.  Notice we don't
				 * insist that the consumed character match the format's
				 * character.
				 */
				s += pg_mblen_cstr(s);
			}
			continue;
		}
		else if (n->type != NODE_TYPE_ACTION)
		{
			/*
			 * Text character, so consume one character from input string.
			 * Notice we don't insist that the consumed character match the
			 * format's character.
			 */
			if (!fx_mode)
			{
				/*
				 * In non FX mode we might have skipped some extra characters
				 * (more than specified in format string) before.  In this
				 * case we don't skip input string character, because it might
				 * be part of field.
				 */
				if (extra_skip > 0)
					extra_skip--;
				else
					s += pg_mblen_cstr(s);
			}
			else
			{
				int			chlen = pg_mblen_cstr(s);

				/*
				 * Standard mode requires strict match of format characters.
				 */
				if (std && n->type == NODE_TYPE_CHAR &&
					strncmp(s, n->character, chlen) != 0)
					ereturn(escontext,,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("unmatched format character \"%s\"",
									n->character)));

				s += chlen;
			}
			continue;
		}

		if (!from_char_set_mode(out, n->key->date_mode, escontext))
			return;

		/* numbers in words, and centuries with a sign, can only be written */
		if (n->key->id == DCH_YEAR || n->key->id == DCH_SYEAR || n->key->id == DCH_SCC ||
			((n->suffix & DCH_SUFFIX_SP) != 0 &&
			 (ORA_PARSER == compatible_db || out->ora_type)))
			ereturn(escontext,,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("ORA-01820: format code cannot appear in date input format")));

		switch (n->key->id)
		{
			case DCH_FX:
				fx_mode = true;
				if (ORA_PARSER == compatible_db)
				{
					fx_mode1 = true;
					std = true;
				}
				break;
			case DCH_A_M:
			case DCH_P_M:
			case DCH_a_m:
			case DCH_p_m:
				if (!from_char_seq_search(&value, &s, ampm_strings_long,
										  NULL, InvalidOid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->pm, value % 2, n, escontext))
					return;
				out->clock_12_hour = true;
				pmamflg = true;
				break;
			case DCH_AM:
			case DCH_PM:
			case DCH_am:
			case DCH_pm:
				if (!from_char_seq_search(&value, &s, ampm_strings,
										  NULL, InvalidOid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->pm, value % 2, n, escontext))
					return;
				out->clock_12_hour = true;
				pmamflg = true;
				break;
			case DCH_HH:
			case DCH_HH12:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 4)
					{
						if(numlen == 3)
							ereport(ERROR,
											(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
											errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != 2)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int_len(&out->hh, &s, 2, n, escontext) < 0)
					return;
				out->has_hh = true;
				out->clock_12_hour = true;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db)
				{
					if (out->hh < 0 || out->hh > 12)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							  errmsg("ORA-01849: hour must be between 1 and 12")));
				}
				break;
			case DCH_HH24:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 4)
					{
						if (numlen == 3)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != 2)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int_len(&out->hh, &s, 2, n, escontext) < 0)
					return;
				out->has_hh = true;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db)
				{
					if (out->hh < 0 || out->hh > 23)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							  errmsg("ORA-01850: hour must be between 0 and 23")));
				}
				break;
			case DCH_MI:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 4)
					{
						if (numlen == 3)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int(&out->mi, &s, n, escontext) < 0)
					return;
				out->has_mi = true;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db)
				{
					if (out->mi < 0 || out->mi > 59)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							  errmsg("ORA-01851: minutes must be between 0 and 59")));
				}
				break;
			case DCH_SS:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 4)
					{
						if (numlen == 3)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int(&out->ss, &s, n, escontext) < 0)
					return;
				out->has_ss = true;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db)
				{
					if (out->ss < 0 || out->ss > 59)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							  errmsg("ORA-01852: seconds must be between 0 and 59")));
				}

				second = true;

				break;
			case DCH_MS:		/* millisecond */
				len = from_char_parse_int_len(&out->ms, &s, 3, n, escontext);
				if (len < 0)
					return;

				/*
				 * 25 is 0.25 and 250 is 0.25 too; 025 is 0.025 and not 0.25
				 */
				out->ms *= len == 1 ? 100 :
					len == 2 ? 10 : 1;

				SKIP_THth(s, n->suffix);
				break;
			case DCH_FF1:
			case DCH_FF2:
			case DCH_FF3:
			case DCH_FF4:
			case DCH_FF5:
			case DCH_FF6:
			case DCH_FF7:
			case DCH_FF8:
			case DCH_FF9:
				out->ff = n->key->id - DCH_FF1 + 1;
				pg_fallthrough;
			case DCH_FF:
				if (n->key->id == DCH_FF)
					out->ff = 6;	/* FF default precision */
				pg_fallthrough;
			case DCH_US:		/* microsecond */
				if (ORA_PARSER == compatible_db)
				{
					if (skipff || no_fraction)
						continue;
					if (*s == '+')
						s++;

					n->sep = true;
				}
				len = from_char_parse_int_len(&out->us, &s,
											  n->key->id == DCH_US ? 6 :
											  out->ff, n, escontext);
				if (len < 0)
					return;

				/*
				 * Compatible oracle, if the number of fractional seconds is greater than
				 * the lenght of format picture item 'FFx' should error out.
				 * eg: select to_timestamp('1990-1-1 11:11:11.1235', 'yyyy-mm-dd hh24:mi:ss.ff3') from dual;
				 * errmsg: ORA-01830: date format picture ends before converting entire input string.
				 */
				if (ORA_PARSER == compatible_db &&
					n->key->id != DCH_US &&
					n->key->id != DCH_FF &&
					out->ff < len)
				{
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
						  errmsg("ORA-01830: date format picture ends before converting entire input string")));
				}

				out->us *= len == 1 ? 100000 :
					len == 2 ? 10000 :
					len == 3 ? 1000 :
					len == 4 ? 100 :
					len == 5 ? 10 : 1;

				if (ORA_PARSER == compatible_db &&
					n->key->id != DCH_US &&
					len > 6)
				{
					/*
					 * More than 1 second after rounding(eg:999999999) what action should we take ?
					 * Perhaps we should use truncation instead of rounding in all cases!
					 */
					int	fsec = out->us;

					switch(len)
					{
						case 7:
							out->us = rint(fsec / 10.0);
							break;
						case 8:
							out->us = rint(fsec / 100.0);
							break;
						case 9:
							out->us = rint(fsec / 1000.0);
							break;
						default:
							ereport(ERROR,
									(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
								  errmsg("ORA-01880: the fractional seconds must be between 0 and 999999999")));
					}
				}

				SKIP_THth(s, n->suffix);
				break;
			case DCH_SSSS:
				if (from_char_parse_int(&out->ssss, &s, n, escontext) < 0)
					return;
				out->has_ssss = true;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db &&
					(out->ssss < 0 || out->ssss >= SECS_PER_DAY))
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							 errmsg("ORA-01853: seconds in day must be between 0 and 86399")));
				break;
			case DCH_X:

				/*
				 * The decimal character.  Where it is missing, so must be the
				 * fraction after it.
				 */
				if (*s == ora_nls->decimal)
				{
					s++;
					skipff = false;
				}
				else if (fx_mode1)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("ORA-01861: literal does not match format string")));
				else
					no_fraction = true;
				break;
			case DCH_EE:
			case DCH_E:
				{
					size_t		era_len;

					if (ora_calendars[ora_nls->calendar].neras == 0)
						ora_no_era_error(n);
					value = ora_nls_match_name(n->key->id == DCH_EE ?
											   ORA_NLS_CALENDAR_ERA :
											   ORA_NLS_SHORT_CALENDAR_ERA,
											   s, &era_len);
					if (era_len == 0)
						ereport(ERROR,
								(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								 errmsg("\"%s\" doesn't begin with an era of the calendar \"%s\"",
										s, ora_calendars[ora_nls->calendar].name)));
					out->era = value + 1;
					s += era_len;
				}
				break;
			case DCH_DL:
			case DCH_DS:
			case DCH_TS:
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("format element %s is only supported in TO_CHAR",
								n->key->name)));
				break;
			case DCH_TZR:
				if (isalpha((unsigned char) *s))
				{
					size_t		zonelen = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_/+-");
					char	   *zone = pnstrdup(s, zonelen);

					if (ora_tz_find_region(zone) < 0)
						ereport(ERROR,
								(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								 errmsg("ORA-01882: timezone region not found")));
					out->region = zone;
					out->tzsign = 0;
					s += zonelen;
					break;
				}
				if (*s == '+' || *s == '-')
					out->tzsign = *s++ == '-' ? -1 : +1;
				else
					out->tzsign = (extra_skip > 0 && *(s - 1) == '-') ? -1 : +1;
				if (!isdigit((unsigned char) *s) ||
					strspn(s, "0123456789") > 2)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							 errmsg("ORA-01882: timezone region not found")));
				if (from_char_parse_int_len(&out->tzh, &s, 2, n, escontext) < 0)
					return;
				if (*s == ':')
				{
					s++;
					if (from_char_parse_int_len(&out->tzm, &s, 2, n,
												escontext) < 0)
						return;
				}
				break;
			case DCH_TZD:
				{
					size_t		abbrevlen = strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");

					if (abbrevlen == 0)
						ereport(ERROR,
								(ora_errcode(1857),
								 errmsg("ORA-01857: not a valid time zone")));
					out->region_abbrev = pnstrdup(s, abbrevlen);
					s += abbrevlen;
				}
				break;
			case DCH_tz:
			case DCH_TZ:
				{
					int			tzlen;

					tzlen = DecodeTimezoneAbbrevPrefix(s,
													   &out->gmtoffset,
													   &out->tzp);
					if (tzlen > 0)
					{
						out->has_tz = true;
						/* we only need the zone abbrev for DYNTZ case */
						if (out->tzp)
							out->abbrev = pnstrdup(s, tzlen);
						out->tzsign = 0;	/* drop any earlier TZH/TZM info */
						s += tzlen;
						break;
					}
					else if (isalpha((unsigned char) *s))
					{
						/*
						 * It doesn't match any abbreviation, but it starts
						 * with a letter.  OF format certainly won't succeed;
						 * assume it's a misspelled abbreviation and complain
						 * accordingly.
						 */
						ereturn(escontext,,
								(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								 errmsg("invalid value \"%s\" for \"%s\"", s, n->key->name),
								 errdetail("Time zone abbreviation is not recognized.")));
					}
					/* otherwise parse it like OF */
				}
				pg_fallthrough;
			case DCH_OF:
				/* OF is equivalent to TZH or TZH:TZM */
				/* see TZH comments below */
				if (*s == '+' || *s == '-' || *s == ' ')
				{
					out->tzsign = *s == '-' ? -1 : +1;
					s++;
				}
				else
				{
					if (extra_skip > 0 && *(s - 1) == '-')
						out->tzsign = -1;
					else
						out->tzsign = +1;
				}
				if (from_char_parse_int_len(&out->tzh, &s, 2, n, escontext) < 0)
					return;
				if (*s == ':')
				{
					s++;
					if (from_char_parse_int_len(&out->tzm, &s, 2, n,
												escontext) < 0)
						return;
				}
				break;
			case DCH_TZH:
			case DCH_tzh:

				/*
				 * Value of TZH might be negative.  And the issue is that we
				 * might swallow minus sign as the separator.  So, if we have
				 * skipped more characters than specified in the format
				 * string, then we consider prepending last skipped minus to
				 * TZH.
				 */
				if (*s == '+' || *s == '-' || *s == ' ')
				{
					out->tzsign = *s == '-' ? -1 : +1;
					s++;
				}
				else
				{
					if (extra_skip > 0 && *(s - 1) == '-')
						out->tzsign = -1;
					else
						out->tzsign = +1;
				}

				if (from_char_parse_int_len(&out->tzh, &s, 2, n, escontext) < 0)
					return;
				break;
			case DCH_TZM:
			case DCH_tzm:
				/* assign positive timezone sign if TZH was not seen before */
				if (!out->tzsign)
					out->tzsign = +1;
				if (from_char_parse_int_len(&out->tzm, &s, 2, n, escontext) < 0)
					return;
				break;
			case DCH_A_D:
			case DCH_B_C:
			case DCH_a_d:
			case DCH_b_c:
				if (!from_char_seq_search(&value, &s, adbc_strings_long,
										  NULL, InvalidOid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->bc, value % 2, n, escontext))
					return;
				break;
			case DCH_AD:
			case DCH_BC:
			case DCH_ad:
			case DCH_bc:
				if (!from_char_seq_search(&value, &s, adbc_strings,
										  NULL, InvalidOid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->bc, value % 2, n, escontext))
					return;
				break;
			case DCH_MONTH:
			case DCH_Month:
			case DCH_month:
				if (ORA_PARSER == compatible_db && !fx_mode1 &&
					ora_from_char_month(&value, &s))
				{
					if (!from_char_set_int(&out->mm, value, n, escontext))
						return;
					break;
				}
				if (!from_char_seq_search(&value, &s, months_full,
										  IS_SUFFIX_TM(n->suffix) ? localized_full_months : NULL,
										  collid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->mm, value + 1, n, escontext))
					return;
				break;
			case DCH_MON:
			case DCH_Mon:
			case DCH_mon:
				if (ORA_PARSER == compatible_db && !fx_mode1 &&
					ora_from_char_month(&value, &s))
				{
					if (!from_char_set_int(&out->mm, value, n, escontext))
						return;
					break;
				}
				if (!from_char_seq_search(&value, &s, months,
										  IS_SUFFIX_TM(n->suffix) ? localized_abbrev_months : NULL,
										  collid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->mm, value + 1, n, escontext))
					return;
				break;
			case DCH_MM:
				if (ORA_PARSER == compatible_db && !fx_mode1 &&
					ora_from_char_month(&value, &s))
				{
					if (!from_char_set_int(&out->mm, value, n, escontext))
						return;
					break;
				}
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 4)
					{
						if (numlen == 3)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int(&out->mm, &s, n, escontext) < 0)
					return;
				out->has_mm = true;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db)
				{
					if (out->mm < 1 ||
						out->mm > (ora_nls->calendar == ORA_ETHIOPIAN ? 13 : 12))
					{
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							  errmsg("ORA-01843: not a valid month")));
					}
				}
				break;
			case DCH_DAY:
			case DCH_Day:
			case DCH_day:
				if (!from_char_seq_search(&value, &s, days,
										  IS_SUFFIX_TM(n->suffix) ? localized_full_days : NULL,
										  collid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->d, value, n, escontext))
					return;
				out->d++;
				break;
			case DCH_DY:
			case DCH_Dy:
			case DCH_dy:
				if (!from_char_seq_search(&value, &s, days_short,
										  IS_SUFFIX_TM(n->suffix) ? localized_abbrev_days : NULL,
										  collid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->d, value, n, escontext))
					return;
				out->d++;
				break;
			case DCH_DDD:
				n->sep = true;
				if (from_char_parse_int(&out->ddd, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db &&
					(out->ddd < 1 || out->ddd > 366))
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							 errmsg("ORA-01848: day of year must be between 1 and 365 (366 for leap year)")));
				break;
			case DCH_IDDD:
				if (from_char_parse_int_len(&out->ddd, &s, 3, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_DD:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 4)
					{
						if (numlen == 3)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int(&out->dd, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db)
				{
					if (out->dd < 1 || out->dd > 31)
						ora_invalid_day(out->dd);

					/*
					 * Check for valid day of month.  February 29 is checked
					 * when the year is known.
					 */
					if (ora_nls->calendar == ORA_GREGORIAN &&
						out->mm != 0 && out->dd > day_tab[1][out->mm - 1])
						ora_invalid_day(out->dd);
				}
				break;
			case DCH_D:
				if (ORA_PARSER == compatible_db)
					n->sep = true;
				if (from_char_parse_int(&out->d, &s, n, escontext) < 0)
					return;
				if (ORA_PARSER == compatible_db && (out->d < 1 || out->d > 7))
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							 errmsg("ORA-01846: not a valid day of the week")));
				if (ora_nls->territory->first_day != 0 && out->d >= 1 && out->d <= 7)
					out->d = (out->d - 1 + ora_nls->territory->first_day) % 7 + 1;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_ID:
				if (from_char_parse_int_len(&out->d, &s, 1, n, escontext) < 0)
					return;
				/* Shift numbering to match Gregorian where Sunday = 1 */
				if (++out->d > 7)
					out->d = 1;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_WW:
			case DCH_IW:
				if (from_char_parse_int(&out->ww, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_Q:

				/*
				 * We ignore 'Q' when converting to date because it is unclear
				 * which date in the quarter to use, and some people specify
				 * both quarter and month, so if it was honored it might
				 * conflict with the supplied month. That is also why we don't
				 * throw an error.
				 *
				 * We still parse the source string for an integer, but it
				 * isn't stored anywhere in 'out'.
				 */
				if (from_char_parse_int((int *) NULL, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_CC:
				if (from_char_parse_int(&out->cc, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_SY_YYY:
			case DCH_Y_YYY:
				{
					int			matched,
								years,
								millennia,
								nch;

					/* the sign may have been taken for a separator, see SYYYY */
					neg = n->key->id == DCH_SY_YYY &&
						(*s == '-' || (extra_skip > 0 && *(s - 1) == '-' && n > node &&
									   (n - 1)->character[0] != '-'));
					if (neg && *s == '-')
						s++;

					matched = sscanf(s, "%d,%03d%n", &millennia, &years, &nch);
					if (matched < 2)
						ereturn(escontext,,
								(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								 errmsg("invalid value \"%s\" for \"%s\"", s, "Y,YYY")));

					/* years += (millennia * 1000); */
					if (pg_mul_s32_overflow(millennia, 1000, &millennia) ||
						pg_add_s32_overflow(years, millennia, &years))
						ereturn(escontext,,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
								 errmsg("value for \"%s\" in source string is out of range", "Y,YYY")));
					if (neg)
						years = -years;

					if (!from_char_set_int(&out->year, years, n, escontext))
						return;
					if (ORA_PARSER == compatible_db && out->year == 0)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
								 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0")));
					out->yysz = 4;
					s += nch;
					SKIP_THth(s, n->suffix);
				}
				break;
			case DCH_YYYY:
			case DCH_IYYY:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 6)
					{
						if (numlen == 5)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}

					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				if (from_char_parse_int(&out->year, &s, n, escontext) < 0)
					return;
				if (ORA_PARSER == compatible_db && out->year == 0)
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0")));
				out->yysz = 4;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_SYYYY:
				/* As with TZH, the sign may have been taken for a separator */
				neg = (extra_skip > 0 && isdigit((unsigned char) *s) &&
					   *(s - 1) == '-' && n > node && (n - 1)->character[0] != '-');
				len = from_char_parse_int(&out->year, &s, n, escontext);
				if (len < 0)
					return;
				if (neg)
					out->year = -out->year;
				if (ORA_PARSER == compatible_db || out->ora_type)
				{
					if (out->year < -4712 || out->year > 9999 || out->year == 0)
						ereport(ERROR,
								(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
								 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0")));
				}
				out->yysz = 4;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_YYY:
			case DCH_IYY:
				if (ORA_PARSER == compatible_db)
				{
					numlen = ora_number_length(n, s);
					if (numlen < 5)
					{
						if (numlen == 4)
							ereport(ERROR,
										(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
										errmsg("ORA-01862: the numeric value does not match the length of the format item")));
					
						n->sep = true;
					}

					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				len = from_char_parse_int(&out->year, &s, n, escontext);
				if (len < 0)
					return;
				if (len < 4)
				{
					if (ORA_PARSER != compatible_db)
						out->year = adjust_partial_year_to_2020(out->year);
					else
					{
						if (len > 3)
							ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								  errmsg("ORA-01862: the numeric value does not match the length of the format item")));
						out->year = ora_adjust_partial_year(out->year, n->key->id);
					}
				}
				out->yysz = 3;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_YY:
			case DCH_IY:
				if (ORA_PARSER == compatible_db)
				{
					if (n->key->id == DCH_YY)
						n->sep = true;

					numlen = ora_number_length(n, s);
					if (fx_mode1 && numlen != n->key->len)
						ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
									errmsg("ORA-01862: the numeric value does not match the length of the format item")));
				}
				len = from_char_parse_int(&out->year, &s, n, escontext);
				if (len < 0)
					return;
				if (len < 4)
				{
					if (ORA_PARSER != compatible_db)
						out->year = adjust_partial_year_to_2020(out->year);
					else
					{
						/*if (len > 2)
							ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								  errmsg("ORA-01862: the numeric value does not match the length of the format item")));*/
						out->year = ora_adjust_partial_year(out->year, n->key->id);
					}
				}
				out->yysz = 2;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_RR:
				/* support format RR and BC year only can use SYYYY format. */
				if (ORA_PARSER == compatible_db && *s == '-')
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("negative YEAR must use SYYYY format")));
				if (ORA_PARSER == compatible_db)
				{
					n->sep = true;
				}
				len = from_char_parse_int(&out->year, &s, n,escontext);
				if (len < 0)
					return;
				if (len < 4)
					out->year = adjust_partial_year_to_2020RR(out->year);
				out->yysz = 2;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_Y:
			case DCH_I:
				len = from_char_parse_int(&out->year, &s, n, escontext);
				if (len < 0)
					return;
				if (len < 4)
				{
					if (ORA_PARSER != compatible_db)
						out->year = adjust_partial_year_to_2020(out->year);
					else
					{
						if (len > 1)
							ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								  errmsg("ORA-01862: the numeric value does not match the length of the format item")));
						out->year = ora_adjust_partial_year(out->year, n->key->id);
					}
				}
				out->yysz = 1;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_RRRR:
				if (ORA_PARSER == compatible_db)
				{
					if (*s == '+')
						s++;
					if (*s == '-')
						ereport(ERROR,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0")));
					numlen = ora_number_length(n, s);
					if (numlen < 6)
					{
						if (numlen == 5)
							ereport(ERROR,
									(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
								  errmsg("ORA-01862: the numeric value does not match the length of the format item")));

						n->sep = true;
					}
				}
				len = from_char_parse_int(&out->year, &s, n, escontext);
				if (len < 0)
					return;
				if (len < 4)
					out->year = adjust_partial_year_to_2020RR(out->year);
				if (ORA_PARSER == compatible_db && out->year == 0)
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0")));
				out->yysz = 4;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_RM:
			case DCH_rm:
				if (!from_char_seq_search(&value, &s, rm_months_lower,
										  NULL, InvalidOid,
										  n, escontext))
					return;
				if (!from_char_set_int(&out->mm, MONTHS_PER_YEAR - value, n,
									   escontext))
					return;
				break;
			case DCH_W:
				if (from_char_parse_int(&out->w, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				break;
			case DCH_J:
				if (ORA_PARSER == compatible_db)
					n->sep = true;
				if (from_char_parse_int(&out->j, &s, n, escontext) < 0)
					return;
				SKIP_THth(s, n->suffix);
				if (ORA_PARSER == compatible_db &&
					(out->j < 1 || out->j > ORA_MAX_JULIAN_DAY))
					ereport(ERROR,
							(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
							 errmsg("ORA-01854: julian date must be between 1 and %d",
									ORA_MAX_JULIAN_DAY)));
				break;
		}

		if (ORA_PARSER == compatible_db && second)
		{
			char *tempstr = pstrdup(s);

			while (*tempstr != '\0')
			{
				if (isspace((unsigned char) *tempstr))
				{
					tempstr++;
					continue;
				}

				if ((*tempstr == '.') || (*tempstr == ':'))
				{
					skipff = false;
					break;
				}
				else
					break;

				tempstr++;
			}

			if (!sep)
				skipff = false;
			second = false;	
		}


		/* Ignore all spaces after fields */
		if (!fx_mode)
		{
			extra_skip = 0;
			while (*s != '\0' && isspace((unsigned char) *s))
			{
				s++;
				extra_skip++;
			}
		}
	}

	if (!pmamflg && out->clock_12_hour && out->hh == 12 && out->pm == 0)
		out->pm = 1;
	/*
	 * Standard parsing mode doesn't allow unmatched format patterns or
	 * trailing characters in the input string.
	 */
	if (std)
	{
		if (n->type != NODE_TYPE_END && fx_mode1)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("ORA-01840: input value not long enough for date format")));
		if (n->type != NODE_TYPE_END)
			ereturn(escontext,,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("input string is too short for datetime format")));

		while (*s != '\0' && isspace((unsigned char) *s))
			s++;

		if (*s != '\0' && fx_mode1)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("ORA-01830: date format picture ends before converting entire input string")));
		if (*s != '\0')
			ereturn(escontext,,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("trailing characters remain in input string after datetime format")));
	}

	if (ORA_PARSER == compatible_db)
	{
		/* Only elements of the time can be left out at the end. */
		for (; n->type != NODE_TYPE_END; n++)
		{
			if (ora_is_date_element(n))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
						 errmsg("ORA-01840: input value not long enough for date format")));
		}

		while(*s != '\0' && *s == ' ')
			s++;
		if (n->type == NODE_TYPE_END && *s != '\0')
			ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				errmsg("ORA-01830: date format picture ends before converting entire input string")));
	}
}

/*
 * Raise an error if a format for a date or timestamp has elements that we don't
 * know.
 */
void
ora_check_datetime_format(const char *fmt)
{
	size_t		len = strlen(fmt);

	if (len > DCH_CACHE_SIZE)
	{
		FormatNode *format = palloc_array(FormatNode, len + 1);

		parse_format(format, fmt, DCH_keywords, DCH_suff, DCH_index,
					 datetime_format_flags(true, false), NULL);
		pfree(format);
	}
	else
		(void) DCH_cache_fetch(fmt, datetime_format_flags(true, false));
}

/*
 * The invariant for DCH cache entry management is that DCHCounter is equal
 * to the maximum age value among the existing entries, and we increment it
 * whenever an access occurs.  If we approach overflow, deal with that by
 * halving all the age values, so that we retain a fairly accurate idea of
 * which entries are oldest.
 */
static inline void
DCH_prevent_counter_overflow(void)
{
	if (DCHCounter >= (INT_MAX - 1))
	{
		for (int i = 0; i < n_DCHCache; i++)
			DCHCache[i]->age >>= 1;
		DCHCounter >>= 1;
	}
}

/*
 * Get mask of date/time/zone components present in format nodes.
 */
static int
DCH_datetime_type(FormatNode *node)
{
	int			flags = 0;

	for (FormatNode *n = node; n->type != NODE_TYPE_END; n++)
	{
		if (n->type != NODE_TYPE_ACTION)
			continue;

		switch (n->key->id)
		{
			case DCH_FX:
				break;
			case DCH_A_M:
			case DCH_P_M:
			case DCH_a_m:
			case DCH_p_m:
			case DCH_AM:
			case DCH_PM:
			case DCH_am:
			case DCH_pm:
			case DCH_HH:
			case DCH_HH12:
			case DCH_HH24:
			case DCH_MI:
			case DCH_SS:
			case DCH_MS:		/* millisecond */
			case DCH_US:		/* microsecond */
			case DCH_FF1:
			case DCH_FF2:
			case DCH_FF3:
			case DCH_FF4:
			case DCH_FF5:
			case DCH_FF6:
			case DCH_FF7:
			case DCH_FF8:
			case DCH_FF9:
			case DCH_FF:
			case DCH_SSSS:
				flags |= DCH_TIMED;
				break;
			case DCH_tz:
			case DCH_TZ:
			case DCH_OF:
			case DCH_TZH:
			case DCH_TZM:
			case DCH_tzh:
			case DCH_tzm:
			case DCH_TZR:
			case DCH_TZD:
				flags |= DCH_ZONED;
				break;
			case DCH_A_D:
			case DCH_B_C:
			case DCH_a_d:
			case DCH_b_c:
			case DCH_AD:
			case DCH_BC:
			case DCH_ad:
			case DCH_bc:
			case DCH_MONTH:
			case DCH_Month:
			case DCH_month:
			case DCH_MON:
			case DCH_Mon:
			case DCH_mon:
			case DCH_MM:
			case DCH_DAY:
			case DCH_Day:
			case DCH_day:
			case DCH_DY:
			case DCH_Dy:
			case DCH_dy:
			case DCH_DDD:
			case DCH_IDDD:
			case DCH_DD:
			case DCH_D:
			case DCH_ID:
			case DCH_WW:
			case DCH_Q:
			case DCH_CC:
			case DCH_SCC:
			case DCH_YEAR:
			case DCH_SYEAR:
			case DCH_SY_YYY:
			case DCH_Y_YYY:
			case DCH_YYYY:
			case DCH_IYYY:
			case DCH_YYY:
			case DCH_IYY:
			case DCH_YY:
			case DCH_IY:
			case DCH_Y:
			case DCH_I:
			case DCH_RM:
			case DCH_rm:
			case DCH_W:
			case DCH_J:
				flags |= DCH_DATED;
				break;
		}
	}

	return flags;
}

/*
 * Flags for parse_format().  Only Oracle mode has the elements of Oracle, but
 * the formats for Oracle's types can have them in both modes.
 */
static uint32
datetime_format_flags(bool ora_type, bool std)
{
	uint32		flags = DCH_FLAG;

	if (ora_type || ORA_PARSER == compatible_db)
		flags |= ORA_FLAG;
	if (std)
		flags |= STD_FLAG;
	return flags;
}

/* select a DCHCacheEntry to hold the given format picture */
static DCHCacheEntry *
DCH_cache_getnew(const char *str, uint32 flags)
{
	DCHCacheEntry *ent;

	/* Ensure we can advance DCHCounter below */
	DCH_prevent_counter_overflow();

	/*
	 * If cache is full, remove oldest entry (or recycle first not-valid one)
	 */
	if (n_DCHCache >= DCH_CACHE_ENTRIES)
	{
		DCHCacheEntry *old = DCHCache[0];

#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "cache is full (%d)", n_DCHCache);
#endif
		if (old->valid)
		{
			for (int i = 1; i < DCH_CACHE_ENTRIES; i++)
			{
				ent = DCHCache[i];
				if (!ent->valid)
				{
					old = ent;
					break;
				}
				if (ent->age < old->age)
					old = ent;
			}
		}
#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "OLD: '%s' AGE: %d", old->str, old->age);
#endif
		old->valid = false;
		strlcpy(old->str, str, DCH_CACHE_SIZE + 1);
		old->std = (flags & STD_FLAG) != 0;
		old->ora = (flags & ORA_FLAG) != 0;
		old->mode = compatible_db;
		old->age = (++DCHCounter);
		/* caller is expected to fill format, then set valid */
		return old;
	}
	else
	{
#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "NEW (%d)", n_DCHCache);
#endif
		Assert(DCHCache[n_DCHCache] == NULL);
		DCHCache[n_DCHCache] = ent = (DCHCacheEntry *)
			MemoryContextAllocZero(TopMemoryContext, sizeof(DCHCacheEntry));
		ent->valid = false;
		strlcpy(ent->str, str, DCH_CACHE_SIZE + 1);
		ent->std = (flags & STD_FLAG) != 0;
		ent->ora = (flags & ORA_FLAG) != 0;
		ent->mode = compatible_db;
		ent->age = (++DCHCounter);
		/* caller is expected to fill format, then set valid */
		++n_DCHCache;
		return ent;
	}
}

/* look for an existing DCHCacheEntry matching the given format picture */
static DCHCacheEntry *
DCH_cache_search(const char *str, uint32 flags)
{
	/* Ensure we can advance DCHCounter below */
	DCH_prevent_counter_overflow();

	for (int i = 0; i < n_DCHCache; i++)
	{
		DCHCacheEntry *ent = DCHCache[i];

		if (ent->valid && strcmp(ent->str, str) == 0 &&
			ent->std == ((flags & STD_FLAG) != 0) &&
			ent->ora == ((flags & ORA_FLAG) != 0) &&
			ent->mode == compatible_db)
		{
			ent->age = (++DCHCounter);
			return ent;
		}
	}

	return NULL;
}

/* Find or create a DCHCacheEntry for the given format picture */
static DCHCacheEntry *
DCH_cache_fetch(const char *str, uint32 flags)
{
	DCHCacheEntry *ent;

	if ((ent = DCH_cache_search(str, flags)) == NULL)
	{
		/*
		 * Not in the cache, must run parser and save a new format-picture to
		 * the cache.  Do not mark the cache entry valid until parsing
		 * succeeds.
		 */
		ent = DCH_cache_getnew(str, flags);

		parse_format(ent->format, str, DCH_keywords, DCH_suff, DCH_index,
					 flags, NULL);

		ent->valid = true;
	}
	return ent;
}

/*
 * Format a date/time or interval into a string according to fmt.
 * We parse fmt into a list of FormatNodes.  This is then passed to DCH_to_char
 * for formatting.
 *
 */
text *
datetime_to_char_body(TmToChar *tmtc, const text *fmt, bool is_interval, Oid collid)
{
	FormatNode *format;
	char	   *fmt_str,
			   *result;
	bool		incache;
	uint32		flags = datetime_format_flags(tmtc->ora_type, false);
	size_t		fmt_len;
	text	   *res;

	/*
	 * Convert fmt to C string
	 */
	fmt_str = text_to_cstring(fmt);
	fmt_len = strlen(fmt_str);

	/*
	 * Allocate workspace for result as C string
	 */
	result = palloc(mul_size(fmt_len, (flags & ORA_FLAG) != 0 ?
							 ora_max_item_size() : DCH_MAX_ITEM_SIZ) + 1);
	*result = '\0';

	if (fmt_len > DCH_CACHE_SIZE)
	{
		/*
		 * Allocate new memory if format picture is bigger than static cache
		 * and do not use cache (call parser always)
		 */
		incache = false;

		format = palloc_array(FormatNode, fmt_len + 1);

		parse_format(format, fmt_str, DCH_keywords,
					 DCH_suff, DCH_index, flags, NULL);
	}
	else
	{
		/*
		 * Use cache buffers
		 */
		DCHCacheEntry *ent = DCH_cache_fetch(fmt_str, flags);

		incache = true;
		format = ent->format;
	}

	if (ora_nls->calendar != ORA_GREGORIAN && !is_interval)
		ora_convert_to_calendar(tmtc);

	/* The real work is here */
	DCH_to_char(format, is_interval, tmtc, result, collid);

	if (!incache)
		pfree(format);

	pfree(fmt_str);

	/* convert C-string result to TEXT format */
	res = cstring_to_text(result);

	pfree(result);
	return res;
}

/****************************************************************************
 *				Public routines
 ***************************************************************************/

/*
 * TIMESTAMP to_char()
 */
Datum
timestamp_to_char(PG_FUNCTION_ARGS)
{
	Timestamp	dt = PG_GETARG_TIMESTAMP(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1),
			   *res;
	TmToChar	tmtc;
	struct pg_tm tt;
	struct fmt_tm *tm;
	int			thisdate;

	if (VARSIZE_ANY_EXHDR(fmt) <= 0 || TIMESTAMP_NOT_FINITE(dt))
		PG_RETURN_NULL();
	if (ORA_PARSER == compatible_db)
		ORA_ZERO_tmtc(&tmtc);
	else
		ZERO_tmtc(&tmtc);
	tm = tmtcTm(&tmtc);

	if (timestamp2tm(dt, NULL, &tt, &tmtcFsec(&tmtc), NULL, NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));

	/* calculate wday and yday, because timestamp2tm doesn't */
	thisdate = date2j(tt.tm_year, tt.tm_mon, tt.tm_mday);
	tt.tm_wday = (thisdate + 1) % 7;
	tt.tm_yday = thisdate - date2j(tt.tm_year, 1, 1) + 1;

	COPY_tm(tm, &tt);

	if (!(res = datetime_to_char_body(&tmtc, fmt, false, PG_GET_COLLATION())))
		PG_RETURN_NULL();

	PG_RETURN_TEXT_P(res);
}

Datum
timestamptz_to_char(PG_FUNCTION_ARGS)
{
	TimestampTz dt = PG_GETARG_TIMESTAMP(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1),
			   *res;
	TmToChar	tmtc;
	int			tz;
	struct pg_tm tt;
	struct fmt_tm *tm;
	int			thisdate;

	if (VARSIZE_ANY_EXHDR(fmt) <= 0)
		PG_RETURN_NULL();

	if (TIMESTAMP_NOT_FINITE(dt))
	{
		if (ORA_PARSER == compatible_db)
			elog(ERROR, "the infinite value isn't supported by \"to_char\"");
		else
			PG_RETURN_NULL();
	}

	if (ORA_PARSER == compatible_db)
		ORA_ZERO_tmtc(&tmtc);
	else
		ZERO_tmtc(&tmtc);
	tm = tmtcTm(&tmtc);

	if (timestamp2tm(dt, &tz, &tt, &tmtcFsec(&tmtc), &tmtcTzn(&tmtc), NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));

	/* calculate wday and yday, because timestamp2tm doesn't */
	thisdate = date2j(tt.tm_year, tt.tm_mon, tt.tm_mday);
	tt.tm_wday = (thisdate + 1) % 7;
	tt.tm_yday = thisdate - date2j(tt.tm_year, 1, 1) + 1;

	COPY_tm(tm, &tt);

	if (!(res = datetime_to_char_body(&tmtc, fmt, false, PG_GET_COLLATION())))
		PG_RETURN_NULL();

	PG_RETURN_TEXT_P(res);
}


/* TZR writes regions in capitals */
static char *
region_in_capitals(int32 zone)
{
	return asc_toupper_z(ora_tz_region_name(zone));
}

static text *
ora_tm_to_char(TmToChar *tmtc, struct pg_tm *tt, const text *fmt, Oid collid)
{
	int			thisdate = date2j(tt->tm_year, tt->tm_mon, tt->tm_mday);

	tmtc->ora_type = true;

	/* calculate wday and yday, because timestamp2tm doesn't */
	tt->tm_wday = (thisdate + 1) % 7;
	tt->tm_yday = thisdate - date2j(tt->tm_year, 1, 1) + 1;
	COPY_tm(tmtcTm(tmtc), tt);

	return datetime_to_char_body(tmtc, fmt, false, collid);
}

/*
 * TO_CHAR for Oracle's types TIMESTAMP and, if tz, TIMESTAMP WITH LOCAL TIME
 * ZONE.  FF stands for this number of digits.  The result is NULL if the format
 * is empty or the value is infinite.
 */
text *
ora_timestamp_to_char(int64 value, bool tz, const text *fmt, int digits, Oid collid)
{
	TmToChar	tmtc;
	int			offset;
	struct pg_tm tt;

	if (VARSIZE_ANY_EXHDR(fmt) <= 0)
		return NULL;
	if (TIMESTAMP_NOT_FINITE(value))
	{
		if (tz && ORA_PARSER == compatible_db)
			elog(ERROR, "the infinite value isn't supported by \"to_char\"");
		return NULL;
	}

	ORA_ZERO_tmtc(&tmtc);
	tmtc.fsec_digits = digits;

	if (timestamp2tm(value, tz ? &offset : NULL, &tt, &tmtcFsec(&tmtc),
					 tz ? &tmtcTzn(&tmtc) : NULL, NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));
	if (tz)
	{
		int32		zone = ora_tz_of(session_timezone, value);

		if (ORA_TZ_IS_REGION(zone))
			tmtc.region = region_in_capitals(zone);
	}
	return ora_tm_to_char(&tmtc, &tt, fmt, collid);
}

/*
 * The same for TIMESTAMP WITH TIME ZONE, whose values have their own time zone.
 * If !show_region, TZR stands for the offset also if the value has a region.
 */
text *
ora_timestamptz_to_char(OraTimestampTz value, const text *fmt, int digits,
						bool show_region, Oid collid)
{
	TmToChar	tmtc;
	struct pg_tm tt;

	if (VARSIZE_ANY_EXHDR(fmt) <= 0)
		return NULL;
	if (TIMESTAMP_NOT_FINITE(value.moment))
	{
		if (ORA_PARSER == compatible_db)
			elog(ERROR, "the infinite value isn't supported by \"to_char\"");
		return NULL;
	}

	ORA_ZERO_tmtc(&tmtc);
	tmtc.fsec_digits = digits;

	if (timestamp2tm(ora_timestamptz_local(value), NULL, &tt, &tmtcFsec(&tmtc),
					 NULL, NULL) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));
	tt.tm_gmtoff = ora_timestamptz_offset(value, &tmtcTzn(&tmtc));
	if (tmtcTzn(&tmtc) == NULL)
	{
		/* as the abbreviations of PostgreSQL's time zones with an offset */
		int			minutes = abs((int) tt.tm_gmtoff) % SECS_PER_HOUR / SECS_PER_MINUTE;

		tmtcTzn(&tmtc) = psprintf(minutes ? "%c%02d:%02d" : "%c%02d",
								  tt.tm_gmtoff >= 0 ? '+' : '-',
								  abs((int) tt.tm_gmtoff) / SECS_PER_HOUR, minutes);
	}
	if (ORA_TZ_IS_REGION(value.zone) && show_region)
		tmtc.region = region_in_capitals(value.zone);
	return ora_tm_to_char(&tmtc, &tt, fmt, collid);
}

/*
 * The number of fractional digits of the value that a function gets as its first
 * argument: the precision of its type, or 6 if that isn't known.
 */
int
ora_argument_digits(FunctionCallInfo fcinfo)
{
	FmgrInfo   *flinfo = fcinfo->flinfo;
	Node	   *expr;
	Node	   *arg = NULL;
	int32		typmod = -1;

	if (flinfo == NULL || flinfo->fn_expr == NULL)
		return MAX_TIMESTAMP_PRECISION;
	if (flinfo->fn_extra != NULL)
		return *(int *) flinfo->fn_extra;

	expr = flinfo->fn_expr;
	if (IsA(expr, FuncExpr) && ((FuncExpr *) expr)->args != NIL)
		arg = linitial(((FuncExpr *) expr)->args);
	else if (IsA(expr, CoerceViaIO))	/* this is the output function */
		arg = (Node *) ((CoerceViaIO *) expr)->arg;
	if (arg != NULL)
	{
		typmod = exprTypmod(arg);
		if (typmod < 0)
			(void) getBaseTypeAndTypmod(exprType(arg), &typmod);
	}

	flinfo->fn_extra = MemoryContextAlloc(flinfo->fn_mcxt, sizeof(int));
	*(int *) flinfo->fn_extra = typmod < 0 ? MAX_TIMESTAMP_PRECISION : typmod;
	return *(int *) flinfo->fn_extra;
}

/*
 * The output function of these types.  It can have the typmod as a second
 * argument, see OutputFunctionCallWithTypmod().
 *
 * Clients in PostgreSQL mode expect offsets in timestamps, and not the names of
 * time zones.
 */
char *
ora_timestamp_output(FunctionCallInfo fcinfo, Oid type, const char *fmt)
{
	int			digits;
	text	   *result;

	if (PG_NARGS() < 2)
		digits = ora_argument_digits(fcinfo);
	else if (PG_GETARG_INT32(1) >= 0)
		digits = PG_GETARG_INT32(1);
	else
		digits = MAX_TIMESTAMP_PRECISION;

	if (type == ORATIMESTAMPTZOID)
		result = ora_timestamptz_to_char(PG_GETARG_ORATIMESTAMPTZ(0),
										 cstring_to_text(fmt), digits,
										 compatible_db == ORA_PARSER, InvalidOid);
	else
		result = ora_timestamp_to_char(PG_GETARG_INT64(0),
									   type == ORATIMESTAMPLTZOID,
									   cstring_to_text(fmt), digits, InvalidOid);
	if (result == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("cannot convert the timestamp to a string with the format \"%s\"",
						fmt)));
	return text_to_cstring(result);
}


/*
 * INTERVAL to_char()
 */
Datum
interval_to_char(PG_FUNCTION_ARGS)
{
	Interval   *it = PG_GETARG_INTERVAL_P(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1),
			   *res;
	TmToChar	tmtc;
	struct fmt_tm *tm;
	struct pg_itm tt,
			   *itm = &tt;

	if (VARSIZE_ANY_EXHDR(fmt) <= 0 || INTERVAL_NOT_FINITE(it))
		PG_RETURN_NULL();

	if (ORA_PARSER == compatible_db)
		ORA_ZERO_tmtc(&tmtc);
	else
		ZERO_tmtc(&tmtc);
	tm = tmtcTm(&tmtc);

	interval2itm(*it, itm);
	tmtc.fsec = itm->tm_usec;
	tm->tm_sec = itm->tm_sec;
	tm->tm_min = itm->tm_min;
	tm->tm_hour = itm->tm_hour;
	tm->tm_mday = itm->tm_mday;
	tm->tm_mon = itm->tm_mon;
	tm->tm_year = itm->tm_year;

	/* wday is meaningless, yday approximates the total span in days */
	tm->tm_yday = (tm->tm_year * MONTHS_PER_YEAR + tm->tm_mon) * DAYS_PER_MONTH + tm->tm_mday;

	if (!(res = datetime_to_char_body(&tmtc, fmt, true, PG_GET_COLLATION())))
		PG_RETURN_NULL();

	PG_RETURN_TEXT_P(res);
}

/*
 * TO_TIMESTAMP()
 *
 * Make Timestamp from date_str which is formatted at argument 'fmt'
 * ( to_timestamp is reverse to_char() )
 */
Datum
to_timestamp(PG_FUNCTION_ARGS)
{
	text	   *date_txt = PG_GETARG_TEXT_PP(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	Oid			collid = PG_GET_COLLATION();
	Timestamp	result;
	int			tz;
	struct pg_tm tm;
	struct fmt_tz ftz;
	fsec_t		fsec;
	int			fprec;

	do_to_timestamp(date_txt, fmt, collid, false,
					&tm, &fsec, &ftz, &fprec, NULL, NULL);

	/* Use the specified time zone, if any. */
	if (ftz.has_tz)
		tz = ftz.gmtoffset;
	else
		tz = DetermineTimeZoneOffset(&tm, session_timezone);

	if (tm2timestamp(&tm, fsec, &tz, &result) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("timestamp out of range")));

	/* Use the specified fractional precision, if any. */
	if (fprec)
		AdjustTimestampForTypmod(&result, fprec, NULL);

	PG_RETURN_TIMESTAMP(result);
}

/*
 * TO_DATE
 *	Make Date from date_str which is formatted at argument 'fmt'
 */
Datum
to_date(PG_FUNCTION_ARGS)
{
	text	   *date_txt = PG_GETARG_TEXT_PP(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	Oid			collid = PG_GET_COLLATION();
	DateADT		result;
	struct pg_tm tm;
	struct fmt_tz ftz;
	fsec_t		fsec;

	do_to_timestamp(date_txt, fmt, collid, false,
					&tm, &fsec, &ftz, NULL, NULL, NULL);

	/* Prevent overflow in Julian-day routines */
	if (!IS_VALID_JULIAN(tm.tm_year, tm.tm_mon, tm.tm_mday))
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("date out of range: \"%s\"", text_to_cstring(date_txt))));

	result = date2j(tm.tm_year, tm.tm_mon, tm.tm_mday) - POSTGRES_EPOCH_JDATE;

	/* Now check for just-out-of-range dates */
	if (!IS_VALID_DATE(result))
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
				 errmsg("date out of range: \"%s\"", text_to_cstring(date_txt))));

	PG_RETURN_DATEADT(result);
}

/*
 * Convert the 'date_txt' input to a datetime type using argument 'fmt'
 * as a format string.  The collation 'collid' may be used for case-folding
 * rules in some cases.  'strict' specifies standard parsing mode.
 *
 * The actual data type (returned in 'typid', 'typmod') is determined by
 * the presence of date/time/zone components in the format string.
 *
 * When a timezone component is present, the corresponding offset is
 * returned in '*tz'.
 *
 * If escontext points to an ErrorSaveContext, data errors will be reported
 * by filling that struct; the caller must test SOFT_ERROR_OCCURRED() to see
 * whether an error occurred.  Otherwise, errors are thrown.
 */
Datum
parse_datetime(text *date_txt, text *fmt, Oid collid, bool strict,
			   Oid *typid, int32 *typmod, int *tz,
			   Node *escontext)
{
	struct pg_tm tm;
	struct fmt_tz ftz;
	fsec_t		fsec;
	int			fprec;
	uint32		flags;

	if (!do_to_timestamp(date_txt, fmt, collid, strict,
						 &tm, &fsec, &ftz, &fprec, &flags, escontext))
		return (Datum) 0;

	*typmod = fprec ? fprec : -1;	/* fractional part precision */

	if (flags & DCH_DATED)
	{
		if (flags & DCH_TIMED)
		{
			if (flags & DCH_ZONED)
			{
				TimestampTz result;

				if (ftz.has_tz)
				{
					*tz = ftz.gmtoffset;
				}
				else
				{
					/*
					 * Time zone is present in format string, but not in input
					 * string.  Assuming do_to_timestamp() triggers no error
					 * this should be possible only in non-strict case.
					 */
					Assert(!strict);

					ereturn(escontext, (Datum) 0,
							(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
							 errmsg("missing time zone in input string for type timestamptz")));
				}

				if (tm2timestamp(&tm, fsec, tz, &result) != 0)
					ereturn(escontext, (Datum) 0,
							(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
							 errmsg("timestamptz out of range")));

				AdjustTimestampForTypmod(&result, *typmod, escontext);

				*typid = TIMESTAMPTZOID;
				return TimestampTzGetDatum(result);
			}
			else
			{
				Timestamp	result;

				if (tm2timestamp(&tm, fsec, NULL, &result) != 0)
					ereturn(escontext, (Datum) 0,
							(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
							 errmsg("timestamp out of range")));

				AdjustTimestampForTypmod(&result, *typmod, escontext);

				*typid = TIMESTAMPOID;
				return TimestampGetDatum(result);
			}
		}
		else
		{
			if (flags & DCH_ZONED)
			{
				ereturn(escontext, (Datum) 0,
						(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
						 errmsg("datetime format is zoned but not timed")));
			}
			else
			{
				DateADT		result;

				/* Prevent overflow in Julian-day routines */
				if (!IS_VALID_JULIAN(tm.tm_year, tm.tm_mon, tm.tm_mday))
					ereturn(escontext, (Datum) 0,
							(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
							 errmsg("date out of range: \"%s\"", text_to_cstring(date_txt))));

				result = date2j(tm.tm_year, tm.tm_mon, tm.tm_mday) -
					POSTGRES_EPOCH_JDATE;

				/* Now check for just-out-of-range dates */
				if (!IS_VALID_DATE(result))
					ereturn(escontext, (Datum) 0,
							(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
							 errmsg("date out of range: \"%s\"", text_to_cstring(date_txt))));

				*typid = DATEOID;
				return DateADTGetDatum(result);
			}
		}
	}
	else if (flags & DCH_TIMED)
	{
		if (flags & DCH_ZONED)
		{
			TimeTzADT  *result = palloc_object(TimeTzADT);

			if (ftz.has_tz)
			{
				*tz = ftz.gmtoffset;
			}
			else
			{
				/*
				 * Time zone is present in format string, but not in input
				 * string.  Assuming do_to_timestamp() triggers no error this
				 * should be possible only in non-strict case.
				 */
				Assert(!strict);

				ereturn(escontext, (Datum) 0,
						(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
						 errmsg("missing time zone in input string for type timetz")));
			}

			if (tm2timetz(&tm, fsec, *tz, result) != 0)
				ereturn(escontext, (Datum) 0,
						(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
						 errmsg("timetz out of range")));

			AdjustTimeForTypmod(&result->time, *typmod);

			*typid = TIMETZOID;
			return TimeTzADTPGetDatum(result);
		}
		else
		{
			TimeADT		result;

			if (tm2time(&tm, fsec, &result) != 0)
				ereturn(escontext, (Datum) 0,
						(errcode(ERRCODE_DATETIME_VALUE_OUT_OF_RANGE),
						 errmsg("time out of range")));

			AdjustTimeForTypmod(&result, *typmod);

			*typid = TIMEOID;
			return TimeADTGetDatum(result);
		}
	}
	else
	{
		ereturn(escontext, (Datum) 0,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("datetime format is not dated and not timed")));
	}
}

/*
 * Parses the datetime format string in 'fmt_str' and returns true if it
 * contains a timezone specifier, false if not.
 */
bool
datetime_format_has_tz(const char *fmt_str)
{
	bool		incache;
	size_t		fmt_len = strlen(fmt_str);
	int			result;
	FormatNode *format;

	if (fmt_len > DCH_CACHE_SIZE)
	{
		/*
		 * Allocate new memory if format picture is bigger than static cache
		 * and do not use cache (call parser always)
		 */
		incache = false;

		format = palloc_array(FormatNode, fmt_len + 1);

		parse_format(format, fmt_str, DCH_keywords,
					 DCH_suff, DCH_index, datetime_format_flags(false, false),
					 NULL);
	}
	else
	{
		/*
		 * Use cache buffers
		 */
		DCHCacheEntry *ent = DCH_cache_fetch(fmt_str,
											 datetime_format_flags(false, false));

		incache = true;
		format = ent->format;
	}

	result = DCH_datetime_type(format);

	if (!incache)
		pfree(format);

	return result & DCH_ZONED;
}

/*
 * do_to_timestamp: shared code for to_timestamp and to_date
 *
 * Parse the 'date_txt' according to 'fmt', return results as a struct pg_tm,
 * fractional seconds, struct fmt_tz, and fractional precision.
 *
 * 'collid' identifies the collation to use, if needed.
 * 'std' specifies standard parsing mode.
 *
 * Bit mask of date/time/zone components found in 'fmt' is returned in 'flags',
 * if that is not NULL.
 *
 * Returns true on success, false on failure (if escontext points to an
 * ErrorSaveContext; otherwise errors are thrown).  Note that currently,
 * soft-error behavior is provided for bad data but not bad format.
 *
 * We parse 'fmt' into a list of FormatNodes, which is then passed to
 * DCH_from_char to populate a TmFromChar with the parsed contents of
 * 'date_txt'.
 *
 * The TmFromChar is then analysed and converted into the final results in
 * struct 'tm', 'fsec', struct 'tz', and 'fprec'.
 */
static bool
do_to_timestamp(const text *date_txt, const text *fmt, Oid collid, bool std,
				struct pg_tm *tm, fsec_t *fsec, struct fmt_tz *tz,
				int *fprec, uint32 *flags, Node *escontext)
{
	FormatNode *format = NULL;
	TmFromChar	tmfc = {0};
	int			fmt_len;
	char	   *date_str;
	int			fmask;
	bool		incache = false;

	Assert(tm != NULL);
	Assert(fsec != NULL);

	date_str = text_to_cstring(date_txt);

	ZERO_tm(tm);
	*fsec = 0;
	tz->has_tz = false;
	if (fprec)
		*fprec = 0;
	if (flags)
		*flags = 0;
	fmask = 0;					/* bit mask for ValidateDate() */

	fmt_len = VARSIZE_ANY_EXHDR(fmt);

	if (fmt_len)
	{
		char	   *fmt_str;

		fmt_str = text_to_cstring(fmt);

		if (fmt_len > DCH_CACHE_SIZE)
		{
			/*
			 * Allocate new memory if format picture is bigger than static
			 * cache and do not use cache (call parser always)
			 */
			format = palloc_array(FormatNode, fmt_len + 1);

			parse_format(format, fmt_str, DCH_keywords, DCH_suff, DCH_index,
						 datetime_format_flags(false, std), NULL);
		}
		else
		{
			/*
			 * Use cache buffers
			 */
			DCHCacheEntry *ent = DCH_cache_fetch(fmt_str,
												 datetime_format_flags(false, std));

			incache = true;
			format = ent->format;
		}

#ifdef DEBUG_TO_FROM_CHAR
		/* dump_node(format, fmt_len); */
		/* dump_index(DCH_keywords, DCH_index); */
#endif

		DCH_from_char(format, date_str, &tmfc, collid, std, escontext);
		pfree(fmt_str);
		if (SOFT_ERROR_OCCURRED(escontext))
			goto fail;

		if (flags)
			*flags = DCH_datetime_type(format);

		if (!incache)
		{
			pfree(format);
			format = NULL;
		}
	}

	DEBUG_TMFC(&tmfc);

	/*
	 * Convert to_date/to_timestamp input fields to standard 'tm'
	 */
	if (tmfc.ssss)
	{
		int			x = tmfc.ssss;

		tm->tm_hour = x / SECS_PER_HOUR;
		x %= SECS_PER_HOUR;
		tm->tm_min = x / SECS_PER_MINUTE;
		x %= SECS_PER_MINUTE;
		tm->tm_sec = x;
	}

	if (tmfc.ss)
		tm->tm_sec = tmfc.ss;
	if (tmfc.mi)
		tm->tm_min = tmfc.mi;
	if (tmfc.hh)
		tm->tm_hour = tmfc.hh;

	if (tmfc.clock_12_hour)
	{
		if (tm->tm_hour < 1 || tm->tm_hour > HOURS_PER_DAY / 2)
		{
			errsave(escontext,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("hour \"%d\" is invalid for the 12-hour clock", tm->tm_hour),
					 errhint("Use the 24-hour clock, or give an hour between 1 and 12.")));
			goto fail;
		}

		if (tmfc.pm && tm->tm_hour < HOURS_PER_DAY / 2)
			tm->tm_hour += HOURS_PER_DAY / 2;
		else if (!tmfc.pm && tm->tm_hour == HOURS_PER_DAY / 2)
			tm->tm_hour = 0;
	}

	if (tmfc.year)
	{
		/*
		 * If CC and YY (or Y) are provided, use YY as 2 low-order digits for
		 * the year in the given century.  Keep in mind that the 21st century
		 * AD runs from 2001-2100, not 2000-2099; 6th century BC runs from
		 * 600BC to 501BC.
		 */
		if (tmfc.cc && tmfc.yysz <= 2)
		{
			if (tmfc.bc)
				tmfc.cc = -tmfc.cc;
			tm->tm_year = tmfc.year % 100;
			if (tm->tm_year)
			{
				int			tmp;

				if (tmfc.cc >= 0)
				{
					/* tm->tm_year += (tmfc.cc - 1) * 100; */
					tmp = tmfc.cc - 1;
					if (pg_mul_s32_overflow(tmp, 100, &tmp) ||
						pg_add_s32_overflow(tm->tm_year, tmp, &tm->tm_year))
					{
						DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
										   text_to_cstring(date_txt), "timestamp",
										   escontext);
						goto fail;
					}
				}
				else
				{
					/* tm->tm_year = (tmfc.cc + 1) * 100 - tm->tm_year + 1; */
					tmp = tmfc.cc + 1;
					if (pg_mul_s32_overflow(tmp, 100, &tmp) ||
						pg_sub_s32_overflow(tmp, tm->tm_year, &tmp) ||
						pg_add_s32_overflow(tmp, 1, &tm->tm_year))
					{
						DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
										   text_to_cstring(date_txt), "timestamp",
										   escontext);
						goto fail;
					}
				}
			}
			else
			{
				/* find century year for dates ending in "00" */
				tm->tm_year = tmfc.cc * 100 + ((tmfc.cc >= 0) ? 0 : 1);
			}
		}
		else
		{
			/* If a 4-digit year is provided, we use that and ignore CC. */
			tm->tm_year = tmfc.year;
			if (tmfc.bc)
				tm->tm_year = -tm->tm_year;
			/* correct for our representation of BC years */
			if (tm->tm_year < 0)
				tm->tm_year++;
		}
		fmask |= DTK_M(YEAR);
	}
	else if (tmfc.cc)
	{
		/* use first year of century */
		if (tmfc.bc)
			tmfc.cc = -tmfc.cc;
		if (tmfc.cc >= 0)
		{
			/* +1 because 21st century started in 2001 */
			/* tm->tm_year = (tmfc.cc - 1) * 100 + 1; */
			if (pg_mul_s32_overflow(tmfc.cc - 1, 100, &tm->tm_year) ||
				pg_add_s32_overflow(tm->tm_year, 1, &tm->tm_year))
			{
				DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
								   text_to_cstring(date_txt), "timestamp",
								   escontext);
				goto fail;
			}
		}
		else
		{
			/* +1 because year == 599 is 600 BC */
			/* tm->tm_year = tmfc.cc * 100 + 1; */
			if (pg_mul_s32_overflow(tmfc.cc, 100, &tm->tm_year) ||
				pg_add_s32_overflow(tm->tm_year, 1, &tm->tm_year))
			{
				DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
								   text_to_cstring(date_txt), "timestamp",
								   escontext);
				goto fail;
			}
		}
		fmask |= DTK_M(YEAR);
	}

	if (tmfc.j)
	{
		j2date(tmfc.j, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
		fmask |= DTK_DATE_M;
	}

	if (tmfc.ww)
	{
		if (tmfc.mode == FROM_CHAR_DATE_ISOWEEK)
		{
			/*
			 * If tmfc.d is not set, then the date is left at the beginning of
			 * the ISO week (Monday).
			 */
			if (tmfc.d)
				isoweekdate2date(tmfc.ww, tmfc.d, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
			else
				isoweek2date(tmfc.ww, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
			fmask |= DTK_DATE_M;
		}
		else
		{
			/* tmfc.ddd = (tmfc.ww - 1) * 7 + 1; */
			if (pg_sub_s32_overflow(tmfc.ww, 1, &tmfc.ddd) ||
				pg_mul_s32_overflow(tmfc.ddd, 7, &tmfc.ddd) ||
				pg_add_s32_overflow(tmfc.ddd, 1, &tmfc.ddd))
			{
				DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
								   date_str, "timestamp", escontext);
				goto fail;
			}
		}
	}

	if (tmfc.w)
	{
		/* tmfc.dd = (tmfc.w - 1) * 7 + 1; */
		if (pg_sub_s32_overflow(tmfc.w, 1, &tmfc.dd) ||
			pg_mul_s32_overflow(tmfc.dd, 7, &tmfc.dd) ||
			pg_add_s32_overflow(tmfc.dd, 1, &tmfc.dd))
		{
			DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
							   date_str, "timestamp", escontext);
			goto fail;
		}
	}
	if (tmfc.dd)
	{
		tm->tm_mday = tmfc.dd;
		fmask |= DTK_M(DAY);
	}
	if (tmfc.mm)
	{
		tm->tm_mon = tmfc.mm;
		fmask |= DTK_M(MONTH);
	}

	if (tmfc.ddd && (tm->tm_mon <= 1 || tm->tm_mday <= 1))
	{
		/*
		 * The month and day field have not been set, so we use the
		 * day-of-year field to populate them.  Depending on the date mode,
		 * this field may be interpreted as a Gregorian day-of-year, or an ISO
		 * week date day-of-year.
		 */

		if (!tm->tm_year && !tmfc.bc)
		{
			errsave(escontext,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("cannot calculate day of year without year information")));
			goto fail;
		}

		if (tmfc.mode == FROM_CHAR_DATE_ISOWEEK)
		{
			int			j0;		/* zeroth day of the ISO year, in Julian */

			j0 = isoweek2j(tm->tm_year, 1) - 1;

			j2date(j0 + tmfc.ddd, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
			fmask |= DTK_DATE_M;
		}
		else
		{
			const int  *y;
			int			i;

			static const int ysum[2][13] = {
				{0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365},
			{0, 31, 60, 91, 121, 152, 182, 213, 244, 274, 305, 335, 366}};

			y = ysum[isleap(tm->tm_year)];

			for (i = 1; i <= MONTHS_PER_YEAR; i++)
			{
				if (tmfc.ddd <= y[i])
					break;
			}
			if (tm->tm_mon <= 1)
				tm->tm_mon = i;

			if (tm->tm_mday <= 1)
				tm->tm_mday = tmfc.ddd - y[i - 1];

			fmask |= DTK_M(MONTH) | DTK_M(DAY);
		}
	}

	if (tmfc.ms)
	{
		int			tmp = 0;

		/* *fsec += tmfc.ms * 1000; */
		if (pg_mul_s32_overflow(tmfc.ms, 1000, &tmp) ||
			pg_add_s32_overflow(*fsec, tmp, fsec))
		{
			DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
							   date_str, "timestamp", escontext);
			goto fail;
		}
	}
	if (tmfc.us)
		*fsec += tmfc.us;
	if (fprec)
		*fprec = tmfc.ff;		/* fractional precision, if specified */

	/* Range-check date fields according to bit mask computed above */
	if (fmask != 0)
	{
		/* We already dealt with AD/BC, so pass isjulian = true */
		int			dterr = ValidateDate(fmask, true, false, false, tm);

		if (dterr != 0)
		{
			/*
			 * Force the error to be DTERR_FIELD_OVERFLOW even if ValidateDate
			 * said DTERR_MD_FIELD_OVERFLOW, because we don't want to print an
			 * irrelevant hint about datestyle.
			 */
			DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
							   date_str, "timestamp", escontext);
			goto fail;
		}
	}

	/* Range-check time fields too */
	if (tm->tm_hour < 0 || tm->tm_hour >= HOURS_PER_DAY ||
		tm->tm_min < 0 || tm->tm_min >= MINS_PER_HOUR ||
		tm->tm_sec < 0 || tm->tm_sec >= SECS_PER_MINUTE ||
		*fsec < INT64CONST(0) || *fsec >= USECS_PER_SEC)
	{
		DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
						   date_str, "timestamp", escontext);
		goto fail;
	}

	/*
	 * If timezone info was present, reduce it to a GMT offset.  (We cannot do
	 * this until we've filled all of the tm struct, since the zone's offset
	 * might be time-varying.)
	 */
	if (tmfc.tzsign)
	{
		/* TZH and/or TZM fields */
		if (tmfc.tzh < 0 || tmfc.tzh > MAX_TZDISP_HOUR ||
			tmfc.tzm < 0 || tmfc.tzm >= MINS_PER_HOUR)
		{
			DateTimeParseError(DTERR_TZDISP_OVERFLOW, NULL,
							   date_str, "timestamp", escontext);
			goto fail;
		}

		tz->has_tz = true;
		tz->gmtoffset = (tmfc.tzh * MINS_PER_HOUR + tmfc.tzm) * SECS_PER_MINUTE;
		/* note we are flipping the sign convention here */
		if (tmfc.tzsign > 0)
			tz->gmtoffset = -tz->gmtoffset;
	}
	else if (tmfc.has_tz)
	{
		/* TZ field */
		tz->has_tz = true;
		if (tmfc.tzp == NULL)
		{
			/* fixed-offset abbreviation; flip the sign convention */
			tz->gmtoffset = -tmfc.gmtoffset;
		}
		else
		{
			/* dynamic-offset abbreviation, resolve using specified time */
			tz->gmtoffset = DetermineTimeZoneAbbrevOffset(tm, tmfc.abbrev,
														  tmfc.tzp);
		}
	}

	DEBUG_TM(tm);

	if (format && !incache)
		pfree(format);
	pfree(date_str);

	return true;

fail:
	if (format && !incache)
		pfree(format);
	pfree(date_str);

	return false;
}

/*
 * Check the fields of a date for Oracle's types.  This is done when all fields
 * are known, as it depends on the year whether a day is valid, and the year can
 * come after the day, be BC, or not be given at all.
 */
static void
ora_check_datetime(const TmFromChar *tmfc, const struct pg_tm *tm)
{
	if (tm->tm_mon < 1 || tm->tm_mon > MONTHS_PER_YEAR ||
		(tmfc->has_mm && tmfc->mm == 0))
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
				 errmsg("ORA-01843: not a valid month")));

	if (tm->tm_mday > day_tab[isleap(tm->tm_year)][tm->tm_mon - 1])
		ora_invalid_day(tm->tm_mday);

	if (tm->tm_hour == HOURS_PER_DAY && (tm->tm_min > 0 || tm->tm_sec > 0))
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
				 errmsg("ORA-01850: hour must be between 0 and 23")));

	/*
	 * 4712 BC is the year -4711 here, and there is no year 0 in the input.  The
	 * first Julian days are in a year before that, as our calendar is the Gregorian
	 * one for all dates.  Let them pass: the way to spell a number n is
	 * TO_CHAR(TO_DATE(n, 'J'), 'JSP').
	 */
	if (tm->tm_year > 9999 || (tm->tm_year < -4711 && tmfc->j == 0) ||
		(tmfc->yysz != 0 && tmfc->year == 0))
		ereport(ERROR,
				(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
				 errmsg("ORA-01841: (full) year must be between -4713 and +9999, and not be 0")));

	/* The day of the week must be right, but doesn't say which date it is */
	if (ORA_PARSER == compatible_db &&
		tmfc->d != 0 && tmfc->mode != FROM_CHAR_DATE_ISOWEEK &&
		tmfc->d != j2day(date2j(tm->tm_year, tm->tm_mon, tm->tm_mday)) + 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01835: day of week conflicts with Julian date")));
}

/*
 * A Julian day is a whole date, and so is a day of the year with its year.  Other
 * fields of the date are not needed then.  If there are any, they must be the
 * same, as it isn't clear which ones are right.  "year" is the year in the
 * string, as in struct pg_tm.
 *
 * A Julian day and a day of the year don't go together at all.
 */
static void
ora_check_day_fields(const TmFromChar *tmfc, int year)
{
	OraCalendarDate date;
	int			jd;

	if (tmfc->j != 0 && tmfc->ddd != 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01811: Julian date precludes use of day of year")));
	if (tmfc->j != 0)
		jd = tmfc->j;
	else if (tmfc->ddd != 0 && tmfc->mode != FROM_CHAR_DATE_ISOWEEK)
	{
		if (tmfc->ddd > (isleap(year) ? 366 : 365))
			ereport(ERROR,
					(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
					 errmsg("ORA-01848: day of year must be between 1 and 365 (366 for leap year)")));
		jd = date2j(year, 1, 1) + tmfc->ddd - 1;
	}
	else
		return;

	ora_calendar_from_day(ora_nls->calendar, jd, &date);
	if ((tmfc->year != 0 &&
		 date.year != (ora_nls->calendar == ORA_GREGORIAN ? year : tmfc->year)) ||
		(tmfc->era != 0 && date.era != tmfc->era - 1))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01831: year conflicts with Julian date")));
	if (tmfc->mm != 0 && tmfc->mm != date.month)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01833: month conflicts with Julian date")));
	if (tmfc->dd != 0 && tmfc->dd != date.day)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01834: day of month conflicts with Julian date")));
}

/* The same for the time, if there are the seconds of the day */
static void
ora_check_time_fields(const TmFromChar *tmfc)
{
	int			hour = tmfc->hh;
	int			ssss = tmfc->ssss;

	if (tmfc->clock_12_hour && tmfc->has_hh)
	{
		if (hour < 1 || hour > 12)
			ereport(ERROR,
					(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
					 errmsg("ORA-01849: hour must be between 1 and 12")));
		hour = hour % 12 + (tmfc->pm ? 12 : 0);
	}
	if (tmfc->has_hh ? hour != ssss / SECS_PER_HOUR :
		(tmfc->clock_12_hour && (tmfc->pm != 0) != (ssss >= SECS_PER_DAY / 2)))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01836: hour conflicts with seconds in day")));
	if (tmfc->has_mi && tmfc->mi != ssss % SECS_PER_HOUR / SECS_PER_MINUTE)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01837: minutes of hour conflicts with seconds in day")));
	if (tmfc->has_ss && tmfc->ss != ssss % SECS_PER_MINUTE)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
				 errmsg("ORA-01838: seconds of minute conflicts with seconds in day")));
}

/*
 * ora_do_to_timestamp
 *	Oracle-compatible datetime datatype input and conversion functions copied from do_to_timestamp.
 */
void
ora_do_to_timestamp(text *date_txt, text *fmt, Oid collid, bool std,
				struct pg_tm *tm, fsec_t *fsec, int *fprec,
				uint32 *flags, Node *escontext)
{
	FormatNode *format = NULL;
	TmFromChar	tmfc;
	int 		fmt_len;
	char	   *date_str;
	int 		fmask;
	bool		incache = false;
	struct		pg_tm cur_tm;

	Assert(tm != NULL);
	Assert(fsec != NULL);

	date_str = text_to_cstring(date_txt);

	ZERO_tmfc(&tmfc);
	tmfc.ora_type = true;
	ORA_ZERO_tm(tm);

	*fsec = 0;
	if (fprec)
		*fprec = 0;
	if (flags)
		*flags = 0;
	fmask = 0;					/* bit mask for ValidateDate() */

	fmt_len = VARSIZE_ANY_EXHDR(fmt);

	if (fmt_len)
	{
		char	   *fmt_str;

		fmt_str = text_to_cstring(fmt);

		if (fmt_len > DCH_CACHE_SIZE)
		{
			/*
			 * Allocate new memory if format picture is bigger than static
			 * cache and do not use cache (call parser always)
			 */
			format = (FormatNode *) palloc((fmt_len + 1) * sizeof(FormatNode));

			parse_format(format, fmt_str, DCH_keywords, DCH_suff, DCH_index,
						 datetime_format_flags(true, std), NULL);
		}
		else
		{
			/*
			 * Use cache buffers
			 */
			DCHCacheEntry *ent = DCH_cache_fetch(fmt_str,
												 datetime_format_flags(true, std));

			incache = true;
			format = ent->format;
		}

#ifdef DEBUG_TO_FROM_CHAR
		/* dump_node(format, fmt_len); */
		/* dump_index(DCH_keywords, DCH_index); */
#endif

		DCH_from_char(format, date_str, &tmfc, collid, std, escontext);

		pfree(fmt_str);

		if (flags)
			*flags = DCH_datetime_type(format);

		if (!incache)
		{
			pfree(format);
			format = NULL;
		}
	}

	DEBUG_TMFC(&tmfc);

	/*
	 * Convert to_date/to_timestamp input fields to standard 'tm'
	 */
	if (tmfc.ssss)
	{
		int 		x = tmfc.ssss;

		tm->tm_hour = x / SECS_PER_HOUR;
		x %= SECS_PER_HOUR;
		tm->tm_min = x / SECS_PER_MINUTE;
		x %= SECS_PER_MINUTE;
		tm->tm_sec = x;
	}
	if (ORA_PARSER == compatible_db && tmfc.has_ssss)
	{
		ora_check_time_fields(&tmfc);
		tmfc.hh = tmfc.mi = tmfc.ss = 0;
		tmfc.clock_12_hour = false;
	}

	if (tmfc.ss)
		tm->tm_sec = tmfc.ss;
	if (tmfc.mi)
		tm->tm_min = tmfc.mi;
	if (tmfc.hh)
		tm->tm_hour = tmfc.hh;

	if (tmfc.clock_12_hour)
	{
		if (tm->tm_hour < 1 || tm->tm_hour > HOURS_PER_DAY / 2)
		{
			if (ORA_PARSER == compatible_db)
				ereport(ERROR,
						(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
						 errmsg("ORA-01849: hour must be between 1 and 12")));
			errsave(escontext,
					(errcode(ERRCODE_INVALID_DATETIME_FORMAT),
					 errmsg("hour \"%d\" is invalid for the 12-hour clock",
							tm->tm_hour),
					 errhint("Use the 24-hour clock, or give an hour between 1 and 12.")));
			goto fail;
		}

		if (tmfc.pm && tm->tm_hour < HOURS_PER_DAY / 2)
			tm->tm_hour += HOURS_PER_DAY / 2;
		else if (!tmfc.pm && tm->tm_hour == HOURS_PER_DAY / 2)
			tm->tm_hour = 0;
	}

	if (tmfc.year)
	{
		/*
		 * If CC and YY (or Y) are provided, use YY as 2 low-order digits for
		 * the year in the given century.  Keep in mind that the 21st century
		 * AD runs from 2001-2100, not 2000-2099; 6th century BC runs from
		 * 600BC to 501BC.
		 */
		if (tmfc.cc && tmfc.yysz <= 2)
		{
			if (tmfc.bc)
				tmfc.cc = -tmfc.cc;
			tm->tm_year = tmfc.year % 100;
			if (tm->tm_year)
			{
				if (tmfc.cc >= 0)
					tm->tm_year += (tmfc.cc - 1) * 100;
				else
					tm->tm_year = (tmfc.cc + 1) * 100 - tm->tm_year + 1;
			}
			else
			{
				/* find century year for dates ending in "00" */
				tm->tm_year = tmfc.cc * 100 + ((tmfc.cc >= 0) ? 0 : 1);
			}
		}
		else
		{
			/* If a 4-digit year is provided, we use that and ignore CC. */
			tm->tm_year = tmfc.year;
			if (tmfc.bc)
				tm->tm_year = -tm->tm_year;
			/* correct for our representation of BC years */
			if (tm->tm_year < 0)
				tm->tm_year++;
		}
		fmask |= DTK_M(YEAR);
	}
	else if (tmfc.cc)
	{
		/* use first year of century */
		if (tmfc.bc)
			tmfc.cc = -tmfc.cc;
		if (tmfc.cc >= 0)
			/* +1 because 21st century started in 2001 */
			tm->tm_year = (tmfc.cc - 1) * 100 + 1;
		else
			/* +1 because year == 599 is 600 BC */
			tm->tm_year = tmfc.cc * 100 + 1;
		fmask |= DTK_M(YEAR);
	}
	else
	{
		/* The default is the current year, as returned by SYSDATE */
		GetOraSysdate(&cur_tm);
		tm->tm_year = cur_tm.tm_year;
	}

	if (ORA_PARSER == compatible_db)
		ora_check_day_fields(&tmfc, tm->tm_year);

	if (tmfc.j)
	{
		j2date(tmfc.j, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
		fmask |= DTK_DATE_M;
	}

	if (tmfc.ww)
	{
		if (tmfc.mode == FROM_CHAR_DATE_ISOWEEK)
		{
			/*
			 * If tmfc.d is not set, then the date is left at the beginning of
			 * the ISO week (Monday).
			 */
			if (tmfc.d)
				isoweekdate2date(tmfc.ww, tmfc.d, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
			else
				isoweek2date(tmfc.ww, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
			fmask |= DTK_DATE_M;
		}
		else
			tmfc.ddd = (tmfc.ww - 1) * 7 + 1;
	}

	if (tmfc.w)
		tmfc.dd = (tmfc.w - 1) * 7 + 1;
	if (tmfc.dd)
	{
		tm->tm_mday = tmfc.dd;
		fmask |= DTK_M(DAY);
	}
	if (tmfc.mm)
	{
		tm->tm_mon = tmfc.mm;
		fmask |= DTK_M(MONTH);
	}

	if (tmfc.ddd && (tm->tm_mon <= 1 || tm->tm_mday <= 1))
	{
		/*
		 * The month and day field have not been set, so we use the
		 * day-of-year field to populate them.	Depending on the date mode,
		 * this field may be interpreted as a Gregorian day-of-year, or an ISO
		 * week date day-of-year.
		 */

		if (tmfc.mode == FROM_CHAR_DATE_ISOWEEK)
		{
			int 		j0; 	/* zeroth day of the ISO year, in Julian */

			j0 = isoweek2j(tm->tm_year, 1) - 1;

			j2date(j0 + tmfc.ddd, &tm->tm_year, &tm->tm_mon, &tm->tm_mday);
			fmask |= DTK_DATE_M;
		}
		else
		{
			const int  *y;
			int 		i;

			static const int ysum[2][13] = {
				{0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365},
			{0, 31, 60, 91, 121, 152, 182, 213, 244, 274, 305, 335, 366}};

			y = ysum[isleap(tm->tm_year)];

			if (tmfc.ddd > y[MONTHS_PER_YEAR])
				ereport(ERROR,
						(errcode(ERRCODE_DATETIME_FIELD_OVERFLOW),
						 errmsg("ORA-01848: day of year must be between 1 and 365 (366 for leap year)")));

			for (i = 1; i <= MONTHS_PER_YEAR; i++)
			{
				if (tmfc.ddd <= y[i])
					break;
			}
			if (tm->tm_mon <= 1)
				tm->tm_mon = i;

			if (tm->tm_mday <= 1)
				tm->tm_mday = tmfc.ddd - y[i - 1];

			fmask |= DTK_M(MONTH) | DTK_M(DAY);
		}
	}

	/* The default is the first day of the current month */
	if (ora_nls->calendar != ORA_GREGORIAN)
	{
		ora_convert_from_calendar(&tmfc, tm);
		fmask |= DTK_DATE_M;
	}
	else if (!(fmask & DTK_M(MONTH)))
	{
		GetOraSysdate(&cur_tm);
		tm->tm_mon = cur_tm.tm_mon;
	}

	ora_check_datetime(&tmfc, tm);

	if (tmfc.ms)
		*fsec += tmfc.ms * 1000;
	if (tmfc.us)
		*fsec += tmfc.us;
	if (fprec)
		*fprec = tmfc.ff;		/* fractional precision, if specified */

	/* Range-check date fields according to bit mask computed above */
	if (fmask != 0)
	{
		/* We already dealt with AD/BC, so pass isjulian = true */
		int 		dterr = ValidateDate(fmask, true, false, false, tm);

		if (dterr != 0)
		{
			/*
			 * Force the error to be DTERR_FIELD_OVERFLOW even if ValidateDate
			 * said DTERR_MD_FIELD_OVERFLOW, because we don't want to print an
			 * irrelevant hint about datestyle.
			 */
			DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
							   date_str, "timestamp", escontext);
			goto fail;
		}
	}

	/* Range-check time fields too */
	if (tm->tm_hour < 0 || tm->tm_hour >= HOURS_PER_DAY ||
		tm->tm_min < 0 || tm->tm_min >= MINS_PER_HOUR ||
		tm->tm_sec < 0 || tm->tm_sec >= SECS_PER_MINUTE ||
		*fsec < INT64CONST(0) || *fsec > USECS_PER_SEC)
	{
		DateTimeParseError(DTERR_FIELD_OVERFLOW, NULL,
						   date_str, "timestamp", escontext);
		goto fail;
	}

	/* Save parsed time-zone into tm->tm_zone if it was specified */
	if (tmfc.tzsign)
	{
		char	   *tz;

		if (tmfc.tzh < 0 || tmfc.tzh > MAX_TZDISP_HOUR ||
			tmfc.tzm < 0 || tmfc.tzm >= MINS_PER_HOUR)
		{
			DateTimeParseError(DTERR_TZDISP_OVERFLOW, NULL,
							   date_str, "timestamp", escontext);
			goto fail;
		}

		tz = psprintf("%c%02d:%02d",
					  tmfc.tzsign > 0 ? '+' : '-', tmfc.tzh, tmfc.tzm);

		tm->tm_zone = tz;
	}
	else if (tmfc.region)
		tm->tm_zone = tmfc.region_abbrev == NULL ? tmfc.region :
			psprintf("%s %s", tmfc.region, tmfc.region_abbrev);
	else if (tmfc.region_abbrev)
	{
		/* an abbreviation alone is for the time zone of the session */
		const char *zone = pg_get_timezone_name(session_timezone);

		if (ora_tz_find_region(zone) < 0)
			ereport(ERROR,
					(ora_errcode(1857),
					 errmsg("ORA-01857: not a valid time zone")));
		tm->tm_zone = psprintf("%s %s", zone, tmfc.region_abbrev);
	}

	DEBUG_TM(tm);

fail:

	if (format && !incache)
		pfree(format);

	pfree(date_str);
}

/**********************************************************************
 *	the NUMBER version part
 *********************************************************************/


static char *
fill_str(char *str, int c, int max)
{
	memset(str, c, max);
	str[max] = '\0';
	return str;
}

/*
 * Oracle's B format element prints blanks for the integer part of a fixed-point
 * number when that part is zero.  PostgreSQL has no such element, so the value
 * arrives here already rendered with a leading zero; replace the rendered field
 * with blanks when the whole value is zero, as Oracle does.  With FM the field
 * collapses to nothing, again matching Oracle.
 */
static void
ora_fix_blank_zero(char *result, NUMDesc *num, const char *numstr, bool overflow)
{
	const char *p;

	if (ORA_PARSER != compatible_db || num == NULL || !IS_BLANK(num))
		return;

	/*
	 * An overflowed field is filled with '#' markers by ora_fill_overflow(),
	 * which contain no digit either; masking it with blanks would hide the
	 * overflow.  Oracle keeps the markers in that case.
	 */
	if (overflow)
		return;

	/* only a value whose every digit is zero takes the blank form */
	for (p = numstr; *p; p++)
	{
		if (*p >= '1' && *p <= '9')
			return;
	}

	if (IS_FILLMODE(num))
		result[0] = '\0';
	else
		memset(result, ' ', strlen(result));
}

/* This works the same as DCH_prevent_counter_overflow */
static inline void
NUM_prevent_counter_overflow(void)
{
	if (NUMCounter >= (INT_MAX - 1))
	{
		for (int i = 0; i < n_NUMCache; i++)
			NUMCache[i]->age >>= 1;
		NUMCounter >>= 1;
	}
}

/* select a NUMCacheEntry to hold the given format picture */
static NUMCacheEntry *
NUM_cache_getnew(const char *str)
{
	NUMCacheEntry *ent;

	/* Ensure we can advance NUMCounter below */
	NUM_prevent_counter_overflow();

	/*
	 * If cache is full, remove oldest entry (or recycle first not-valid one)
	 */
	if (n_NUMCache >= NUM_CACHE_ENTRIES)
	{
		NUMCacheEntry *old = NUMCache[0];

#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "Cache is full (%d)", n_NUMCache);
#endif
		if (old->valid)
		{
			for (int i = 1; i < NUM_CACHE_ENTRIES; i++)
			{
				ent = NUMCache[i];
				if (!ent->valid)
				{
					old = ent;
					break;
				}
				if (ent->age < old->age)
					old = ent;
			}
		}
#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "OLD: \"%s\" AGE: %d", old->str, old->age);
#endif
		old->valid = false;
		strlcpy(old->str, str, NUM_CACHE_SIZE + 1);
		old->age = (++NUMCounter);
		/* caller is expected to fill format and Num, then set valid */
		return old;
	}
	else
	{
#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "NEW (%d)", n_NUMCache);
#endif
		Assert(NUMCache[n_NUMCache] == NULL);
		NUMCache[n_NUMCache] = ent = (NUMCacheEntry *)
			MemoryContextAllocZero(TopMemoryContext, sizeof(NUMCacheEntry));
		ent->valid = false;
		strlcpy(ent->str, str, NUM_CACHE_SIZE + 1);
		ent->age = (++NUMCounter);
		/* caller is expected to fill format and Num, then set valid */
		++n_NUMCache;
		return ent;
	}
}

/* look for an existing NUMCacheEntry matching the given format picture */
static NUMCacheEntry *
NUM_cache_search(const char *str)
{
	/* Ensure we can advance NUMCounter below */
	NUM_prevent_counter_overflow();

	for (int i = 0; i < n_NUMCache; i++)
	{
		NUMCacheEntry *ent = NUMCache[i];

		if (ent->valid && strcmp(ent->str, str) == 0)
		{
			ent->age = (++NUMCounter);
			return ent;
		}
	}

	return NULL;
}

/* Find or create a NUMCacheEntry for the given format picture */
static NUMCacheEntry *
NUM_cache_fetch(const char *str)
{
	NUMCacheEntry *ent;

	if ((ent = NUM_cache_search(str)) == NULL)
	{
		/*
		 * Not in the cache, must run parser and save a new format-picture to
		 * the cache.  Do not mark the cache entry valid until parsing
		 * succeeds.
		 */
		ent = NUM_cache_getnew(str);

		memset(&ent->Num, 0, sizeof ent->Num);

		parse_format(ent->format, str, NUM_keywords,
					 NULL, NUM_index, NUM_FLAG, &ent->Num);

		ent->valid = true;
	}
	return ent;
}

/*
 * Cache routine for NUM to_char version
 */
static FormatNode *
NUM_cache(int len, NUMDesc *Num, const text *pars_str, bool *shouldFree)
{
	FormatNode *format = NULL;
	char	   *str;

	str = text_to_cstring(pars_str);

	if (len > NUM_CACHE_SIZE)
	{
		/*
		 * Allocate new memory if format picture is bigger than static cache
		 * and do not use cache (call parser always)
		 */
		format = palloc_array(FormatNode, len + 1);

		*shouldFree = true;

		memset(Num, 0, sizeof *Num);

		parse_format(format, str, NUM_keywords,
					 NULL, NUM_index, NUM_FLAG, Num);
	}
	else
	{
		/*
		 * Use cache buffers
		 */
		NUMCacheEntry *ent = NUM_cache_fetch(str);

		*shouldFree = false;

		format = ent->format;

		/*
		 * Copy cache to used struct
		 */
		Num->flag = ent->Num.flag;
		Num->lsign = ent->Num.lsign;
		Num->pre = ent->Num.pre;
		Num->post = ent->Num.post;
		Num->pre_lsign_num = ent->Num.pre_lsign_num;
		Num->need_locale = ent->Num.need_locale;
		Num->multi = ent->Num.multi;
		Num->zero_start = ent->Num.zero_start;
		Num->zero_end = ent->Num.zero_end;
	}

#ifdef DEBUG_TO_FROM_CHAR
	/* dump_node(format, len); */
	dump_index(NUM_keywords, NUM_index);
#endif

	pfree(str);
	return format;
}


/*
 * Convert integer to Roman numerals
 * Result is upper-case and not blank-padded (NUM_processor converts as needed)
 * If input is out-of-range, produce '###############'
 */
static char *
int_to_roman(int number)
{
	int			len,
				num;
	char	   *result,
				numstr[12];

	result = (char *) palloc(MAX_ROMAN_LEN + 1);
	*result = '\0';

	/*
	 * This range limit is the same as in Oracle(TM).  The difficulty with
	 * handling 4000 or more is that we'd need to use more than 3 "M"'s, and
	 * more than 3 of the same digit isn't considered a valid Roman string.
	 */
	if (number > 3999 || number < 1)
	{
		fill_str(result, '#', MAX_ROMAN_LEN);
		return result;
	}

	/* Convert to decimal, then examine each digit */
	len = snprintf(numstr, sizeof(numstr), "%d", number);
	Assert(len > 0 && len <= 4);

	for (char *p = numstr; *p != '\0'; p++, --len)
	{
		num = *p - ('0' + 1);
		if (num < 0)
			continue;			/* ignore zeroes */
		/* switch on current column position */
		switch (len)
		{
			case 4:
				while (num-- >= 0)
					strcat(result, "M");
				break;
			case 3:
				strcat(result, rm100[num]);
				break;
			case 2:
				strcat(result, rm10[num]);
				break;
			case 1:
				strcat(result, rm1[num]);
				break;
		}
	}
	return result;
}

/*
 * Convert a roman numeral (standard form) to an integer.
 * Result is an integer between 1 and 3999.
 * Np->inout_p is advanced past the characters consumed.
 *
 * If input is invalid, return -1.
 */
static int
roman_to_int(NUMProc *Np, size_t input_len)
{
	int			result = 0;
	size_t		len;
	char		romanChars[MAX_ROMAN_LEN];
	int			romanValues[MAX_ROMAN_LEN];
	int			repeatCount = 1;
	int			vCount = 0,
				lCount = 0,
				dCount = 0;
	bool		subtractionEncountered = false;
	int			lastSubtractedValue = 0;

	/*
	 * Skip any leading whitespace.  Perhaps we should limit the amount of
	 * space skipped to MAX_ROMAN_LEN, but that seems unnecessarily picky.
	 */
	while (!OVERLOAD_TEST && isspace((unsigned char) *Np->inout_p))
		Np->inout_p++;

	/*
	 * Collect and decode valid roman numerals, consuming at most
	 * MAX_ROMAN_LEN characters.  We do this in a separate loop to avoid
	 * repeated decoding and because the main loop needs to know when it's at
	 * the last numeral.
	 */
	for (len = 0; len < MAX_ROMAN_LEN && !OVERLOAD_TEST; len++)
	{
		char		currChar = pg_ascii_toupper(*Np->inout_p);
		int			currValue = ROMAN_VAL(currChar);

		if (currValue == 0)
			break;				/* Not a valid roman numeral. */
		romanChars[len] = currChar;
		romanValues[len] = currValue;
		Np->inout_p++;
	}

	if (len == 0)
		return -1;				/* No valid roman numerals. */

	/* Check for valid combinations and compute the represented value. */
	for (size_t i = 0; i < len; i++)
	{
		char		currChar = romanChars[i];
		int			currValue = romanValues[i];

		/*
		 * Ensure no numeral greater than or equal to the subtracted numeral
		 * appears after a subtraction.
		 */
		if (subtractionEncountered && currValue >= lastSubtractedValue)
			return -1;

		/*
		 * V, L, and D should not appear before a larger numeral, nor should
		 * they be repeated.
		 */
		if ((vCount && currValue >= ROMAN_VAL('V')) ||
			(lCount && currValue >= ROMAN_VAL('L')) ||
			(dCount && currValue >= ROMAN_VAL('D')))
			return -1;
		if (currChar == 'V')
			vCount++;
		else if (currChar == 'L')
			lCount++;
		else if (currChar == 'D')
			dCount++;

		if (i < len - 1)
		{
			/* Compare current numeral to next numeral. */
			char		nextChar = romanChars[i + 1];
			int			nextValue = romanValues[i + 1];

			/*
			 * If the current value is less than the next value, handle
			 * subtraction. Verify valid subtractive combinations and update
			 * the result accordingly.
			 */
			if (currValue < nextValue)
			{
				if (!IS_VALID_SUB_COMB(currChar, nextChar))
					return -1;

				/*
				 * Reject cases where same numeral is repeated with
				 * subtraction (e.g. 'MCCM' or 'DCCCD').
				 */
				if (repeatCount > 1)
					return -1;

				/*
				 * We are going to skip nextChar, so first make checks needed
				 * for V, L, and D.  These are the same as we'd have applied
				 * if we reached nextChar without a subtraction.
				 */
				if ((vCount && nextValue >= ROMAN_VAL('V')) ||
					(lCount && nextValue >= ROMAN_VAL('L')) ||
					(dCount && nextValue >= ROMAN_VAL('D')))
					return -1;
				if (nextChar == 'V')
					vCount++;
				else if (nextChar == 'L')
					lCount++;
				else if (nextChar == 'D')
					dCount++;

				/*
				 * Skip the next numeral as it is part of the subtractive
				 * combination.
				 */
				i++;

				/* Update state. */
				repeatCount = 1;
				subtractionEncountered = true;
				lastSubtractedValue = currValue;
				result += (nextValue - currValue);
			}
			else
			{
				/* For same numerals, check for repetition. */
				if (currChar == nextChar)
				{
					repeatCount++;
					if (repeatCount > 3)
						return -1;
				}
				else
					repeatCount = 1;
				result += currValue;
			}
		}
		else
		{
			/* This is the last numeral; just add it to the result. */
			result += currValue;
		}
	}

	return result;
}


/*
 * Locale
 */
static void
NUM_prepare_locale(NUMProc *Np)
{
	if (Np->Num->need_locale)
	{
		struct lconv *lconv;

		/*
		 * Get locales
		 */
		lconv = PGLC_localeconv();

		/*
		 * Positive / Negative number sign
		 */
		if (lconv->negative_sign && *lconv->negative_sign)
			Np->L_negative_sign = lconv->negative_sign;
		else
			Np->L_negative_sign = "-";

		if (lconv->positive_sign && *lconv->positive_sign)
			Np->L_positive_sign = lconv->positive_sign;
		else
			Np->L_positive_sign = "+";

		/*
		 * Number decimal point
		 */
		if (lconv->decimal_point && *lconv->decimal_point)
			Np->decimal = lconv->decimal_point;

		else
			Np->decimal = ".";

		if (!IS_LDECIMAL(Np->Num))
			Np->decimal = ".";

		/*
		 * Number thousands separator
		 *
		 * Some locales (e.g. broken glibc pt_BR), have a comma for decimal,
		 * but "" for thousands_sep, so we set the thousands_sep too.
		 * http://archives.postgresql.org/pgsql-hackers/2007-11/msg00772.php
		 */
		if (lconv->thousands_sep && *lconv->thousands_sep)
			Np->L_thousands_sep = lconv->thousands_sep;
		/* Make sure thousands separator doesn't match decimal point symbol. */
		else if (strcmp(Np->decimal, ",") != 0)
			Np->L_thousands_sep = ",";
		else
			Np->L_thousands_sep = ".";

		/*
		 * Currency symbol
		 */
		if (lconv->currency_symbol && *lconv->currency_symbol)
			Np->L_currency_symbol = lconv->currency_symbol;
		else
			Np->L_currency_symbol = " ";
	}
	else
	{
		/*
		 * Default values
		 */
		Np->L_negative_sign = "-";
		Np->L_positive_sign = "+";
		Np->decimal = ".";

		Np->L_thousands_sep = ",";
		Np->L_currency_symbol = " ";
	}
}

/*
 * Return pointer of last relevant number after decimal point
 *	12.0500 --> last relevant is '5'
 *	12.0000 --> last relevant is '.'
 * If there is no decimal point, return NULL (which will result in same
 * behavior as if FM hadn't been specified).
 */
static const char *
get_last_relevant_decnum(const char *num)
{
	const char *result,
			   *p = strchr(num, '.');

#ifdef DEBUG_TO_FROM_CHAR
	elog(DEBUG_elog_output, "get_last_relevant_decnum()");
#endif

	if (!p)
		return NULL;

	result = p;

	while (*(++p))
	{
		if (*p != '0')
			result = p;
	}

	return result;
}

/*
 * Number extraction for TO_NUMBER()
 */
static void
NUM_numpart_from_char(NUMProc *Np, int id, size_t input_len)
{
	bool		isread = false;

#ifdef DEBUG_TO_FROM_CHAR
	elog(DEBUG_elog_output, " --- scan start --- id=%s",
		 (id == NUM_0 || id == NUM_9) ? "NUM_0/9" : id == NUM_DEC ? "NUM_DEC" : "???");
#endif

	if (OVERLOAD_TEST)
		return;

	/*
	 * Skip leading blanks in the input.  Oracle ignores leading blanks
	 * before the numeric content, so they must not consume 9 positions.
	 * Otherwise a digit can be pushed onto the decimal-node position and
	 * the fractional part (e.g. TO_BINARY_DOUBLE('  1234.5', '9999.9'))
	 * would be lost.  Only skip before any content has been read, so that
	 * blanks belonging to literal spaces inside the format are preserved.
	 */
	while (*Np->inout_p == ' ' && Np->read_pre == 0 && Np->read_post == 0 &&
		   *Np->number == ' ' && !OVERLOAD_TEST)
		Np->inout_p++;

	if (OVERLOAD_TEST)
		return;

	/*
	 * read sign before number
	 */
	if (*Np->number == ' ' && (id == NUM_0 || id == NUM_9) &&
		(Np->read_pre + Np->read_post) == 0)
	{
#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "Try read sign (%c), locale positive: %s, negative: %s",
			 *Np->inout_p, Np->L_positive_sign, Np->L_negative_sign);
#endif

		/*
		 * locale sign
		 */
		if (IS_LSIGN(Np->Num) && Np->Num->lsign == NUM_LSIGN_PRE)
		{
			size_t		x = 0;

#ifdef DEBUG_TO_FROM_CHAR
			elog(DEBUG_elog_output, "Try read locale pre-sign (%c)", *Np->inout_p);
#endif
			if ((x = strlen(Np->L_negative_sign)) &&
				AMOUNT_TEST(x) &&
				strncmp(Np->inout_p, Np->L_negative_sign, x) == 0)
			{
				Np->inout_p += x;
				*Np->number = '-';
			}
			else if ((x = strlen(Np->L_positive_sign)) &&
					 AMOUNT_TEST(x) &&
					 strncmp(Np->inout_p, Np->L_positive_sign, x) == 0)
			{
				Np->inout_p += x;
				*Np->number = '+';
			}
		}
		else
		{
#ifdef DEBUG_TO_FROM_CHAR
			elog(DEBUG_elog_output, "Try read simple sign (%c)", *Np->inout_p);
#endif

			/*
			 * simple + - < >
			 */
			if (*Np->inout_p == '-' || (IS_BRACKET(Np->Num) &&
										*Np->inout_p == '<'))
			{
				*Np->number = '-';	/* set - */
				Np->inout_p++;
			}
			else if (*Np->inout_p == '+')
			{
				*Np->number = '+';	/* set + */
				Np->inout_p++;
			}
		}
	}

	if (OVERLOAD_TEST)
		return;

#ifdef DEBUG_TO_FROM_CHAR
	elog(DEBUG_elog_output, "Scan for numbers (%c), current number: '%s'", *Np->inout_p, Np->number);
#endif

	/*
	 * read digit or decimal point
	 */
	if (isdigit((unsigned char) *Np->inout_p))
	{
		if (Np->read_dec && Np->read_post == Np->Num->post)
			return;

		*Np->number_p = *Np->inout_p;
		Np->number_p++;

		if (Np->read_dec)
			Np->read_post++;
		else
			Np->read_pre++;

		isread = true;

#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "Read digit (%c)", *Np->inout_p);
#endif
	}
	else if (IS_DECIMAL(Np->Num) && Np->read_dec == false)
	{
		/*
		 * We need not test IS_LDECIMAL(Np->Num) explicitly here, because
		 * Np->decimal is always just "." if we don't have a D format token.
		 * So we just unconditionally match to Np->decimal.
		 */
		size_t		x = strlen(Np->decimal);

#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "Try read decimal point (%c)",
			 *Np->inout_p);
#endif
		if (x && AMOUNT_TEST(x) && strncmp(Np->inout_p, Np->decimal, x) == 0)
		{
			Np->inout_p += x - 1;
			*Np->number_p = '.';
			Np->number_p++;
			Np->read_dec = true;
			isread = true;
		}
	}

	if (OVERLOAD_TEST)
		return;

	/*
	 * Read sign behind "last" number
	 *
	 * We need sign detection because determine exact position of post-sign is
	 * difficult:
	 *
	 * FM9999.9999999S	   -> 123.001- 9.9S			   -> .5- FM9.999999MI ->
	 * 5.01-
	 */
	if (*Np->number == ' ' && Np->read_pre + Np->read_post > 0)
	{
		/*
		 * locale sign (NUM_S) is always anchored behind a last number, if: -
		 * locale sign expected - last read char was NUM_0/9 or NUM_DEC - and
		 * next char is not digit
		 */
		if (IS_LSIGN(Np->Num) && isread &&
			(Np->inout_p + 1) < Np->inout + input_len &&
			!isdigit((unsigned char) *(Np->inout_p + 1)))
		{
			size_t		x;
			char	   *tmp = Np->inout_p++;

#ifdef DEBUG_TO_FROM_CHAR
			elog(DEBUG_elog_output, "Try read locale post-sign (%c)", *Np->inout_p);
#endif
			if ((x = strlen(Np->L_negative_sign)) &&
				AMOUNT_TEST(x) &&
				strncmp(Np->inout_p, Np->L_negative_sign, x) == 0)
			{
				Np->inout_p += x - 1;	/* -1 .. NUM_processor() do inout_p++ */
				*Np->number = '-';
			}
			else if ((x = strlen(Np->L_positive_sign)) &&
					 AMOUNT_TEST(x) &&
					 strncmp(Np->inout_p, Np->L_positive_sign, x) == 0)
			{
				Np->inout_p += x - 1;	/* -1 .. NUM_processor() do inout_p++ */
				*Np->number = '+';
			}
			if (*Np->number == ' ')
				/* no sign read */
				Np->inout_p = tmp;
		}

		/*
		 * try read non-locale sign, which happens only if format is not exact
		 * and we cannot determine sign position of MI/PL/SG, an example:
		 *
		 * FM9.999999MI			   -> 5.01-
		 *
		 * if (.... && IS_LSIGN(Np->Num)==false) prevents read wrong formats
		 * like to_number('1 -', '9S') where sign is not anchored to last
		 * number.
		 */
		else if (isread == false && IS_LSIGN(Np->Num) == false &&
				 (IS_PLUS(Np->Num) || IS_MINUS(Np->Num)))
		{
#ifdef DEBUG_TO_FROM_CHAR
			elog(DEBUG_elog_output, "Try read simple post-sign (%c)", *Np->inout_p);
#endif

			/*
			 * simple + -
			 */
			if (*Np->inout_p == '-' || *Np->inout_p == '+')
				/* NUM_processor() do inout_p++ */
				*Np->number = *Np->inout_p;
		}
	}
}

#define IS_PREDEC_SPACE(_n) \
		(IS_ZERO((_n)->Num)==false && \
		 (_n)->number == (_n)->number_p && \
		 *(_n)->number == '0' && \
				 (_n)->Num->post != 0)

/*
 * Add digit or sign to number-string
 */
static void
NUM_numpart_to_char(NUMProc *Np, int id)
{
	int			end;

	if (IS_ROMAN(Np->Num))
		return;

	/* Note: in this elog() output not set '\0' in 'inout' */

#ifdef DEBUG_TO_FROM_CHAR

	/*
	 * Np->num_curr is number of current item in format-picture, it is not
	 * current position in inout!
	 */
	elog(DEBUG_elog_output,
		 "SIGN_WROTE: %d, CURRENT: %d, NUMBER_P: \"%s\", INOUT: \"%s\"",
		 Np->sign_wrote,
		 Np->num_curr,
		 Np->number_p,
		 Np->inout);
#endif
	Np->num_in = false;

	/*
	 * Write sign if real number will write to output Note: IS_PREDEC_SPACE()
	 * handle "9.9" --> " .1"
	 */
	if (Np->sign_wrote == false &&
		(Np->num_curr >= Np->out_pre_spaces || (IS_ZERO(Np->Num) && Np->Num->zero_start == Np->num_curr)) &&
		(IS_PREDEC_SPACE(Np) == false || (Np->last_relevant && *Np->last_relevant == '.')))
	{
		if (IS_LSIGN(Np->Num))
		{
			if (Np->Num->lsign == NUM_LSIGN_PRE)
			{
				NUM_add_locale_symbol(Np, (Np->sign == '-') ?
									  Np->L_negative_sign :
									  Np->L_positive_sign);
				Np->sign_wrote = true;
			}
		}
		else if (IS_BRACKET(Np->Num))
		{
			*Np->inout_p = Np->sign == '+' ? ' ' : '<';
			++Np->inout_p;
			Np->sign_wrote = true;
		}
		else if (Np->sign == '+')
		{
			if (!IS_FILLMODE(Np->Num))
			{
				*Np->inout_p = ' '; /* Write + */
				++Np->inout_p;
			}
			Np->sign_wrote = true;
		}
		else if (Np->sign == '-')
		{						/* Write - */
			*Np->inout_p = '-';
			++Np->inout_p;
			Np->sign_wrote = true;
		}
	}


	/*
	 * digits / FM / Zero / Dec. point
	 */
	if (id == NUM_9 || id == NUM_0 || id == NUM_D || id == NUM_DEC)
	{
		if (Np->num_curr < Np->out_pre_spaces &&
			(Np->Num->zero_start > Np->num_curr || !IS_ZERO(Np->Num)))
		{
			/*
			 * Write blank space
			 */
			if (!IS_FILLMODE(Np->Num))
			{
				*Np->inout_p = ' '; /* Write ' ' */
				++Np->inout_p;
			}
		}
		else if (IS_ZERO(Np->Num) &&
				 Np->num_curr < Np->out_pre_spaces &&
				 Np->Num->zero_start <= Np->num_curr)
		{
			/*
			 * Write ZERO
			 */
			*Np->inout_p = '0'; /* Write '0' */
			++Np->inout_p;
			Np->num_in = true;
		}
		else
		{
			/*
			 * Write Decimal point
			 */
			if (*Np->number_p == '.')
			{
				if (!Np->last_relevant || *Np->last_relevant != '.')
				{
					NUM_add_locale_symbol(Np, Np->decimal); /* Write DEC/D */
				}

				/*
				 * Ora 'n' -- FM9.9 --> 'n.'
				 */
				else if (IS_FILLMODE(Np->Num) &&
						 Np->last_relevant && *Np->last_relevant == '.')
				{
					NUM_add_locale_symbol(Np, Np->decimal); /* Write DEC/D */
				}
			}
			else
			{
				/*
				 * Write Digits
				 */
				if (Np->last_relevant && Np->number_p > Np->last_relevant &&
					id != NUM_0)
					;

				/*
				 * '0.1' -- 9.9 --> '  .1'
				 */
				else if (IS_PREDEC_SPACE(Np))
				{
					if (!IS_FILLMODE(Np->Num))
					{
						*Np->inout_p = ' ';
						++Np->inout_p;
					}

					/*
					 * '0' -- FM9.9 --> '0.'
					 */
					else if (Np->last_relevant && *Np->last_relevant == '.')
					{
						*Np->inout_p = '0';
						++Np->inout_p;
					}
				}
				else if (*Np->number_p)
				{
					*Np->inout_p = *Np->number_p;	/* Write DIGIT */
					++Np->inout_p;
					Np->num_in = true;
				}
			}
			/* do not advance past end of string */
			if (*Np->number_p)
				++Np->number_p;
		}

		end = Np->num_count + (Np->out_pre_spaces ? 1 : 0) + (IS_DECIMAL(Np->Num) ? 1 : 0);

		if (Np->last_relevant && Np->last_relevant == Np->number_p)
			end = Np->num_curr;

		if (Np->num_curr + 1 == end)
		{
			if (Np->sign_wrote == true && IS_BRACKET(Np->Num))
			{
				*Np->inout_p = Np->sign == '+' ? ' ' : '>';
				++Np->inout_p;
			}
			else if (IS_LSIGN(Np->Num) && Np->Num->lsign == NUM_LSIGN_POST)
			{
				NUM_add_locale_symbol(Np, (Np->sign == '-') ?
									  Np->L_negative_sign :
									  Np->L_positive_sign);
			}
		}
	}

	++Np->num_curr;
}

/*
 * Append locale-specific symbol to Np->inout.
 * Note we don't null-terminate the output
 */
static void
NUM_add_locale_symbol(NUMProc *Np, const char *pattern)
{
	size_t		pattern_len = strlen(pattern);

	/* Truncate symbol if it's potentially too long */
	if (unlikely(pattern_len > NUM_MAX_ITEM_SIZ))
		pattern_len = pg_mbcliplen(pattern, pattern_len,
								   NUM_MAX_ITEM_SIZ);
	memcpy(Np->inout_p, pattern, pattern_len);
	Np->inout_p += pattern_len;
}

/*
 * Skip over "n" input characters, but only if they aren't numeric data
 */
static void
NUM_eat_non_data_chars(NUMProc *Np, int n, size_t input_len)
{
	const char *end = Np->inout + input_len;

	while (n-- > 0)
	{
		if (OVERLOAD_TEST)
			break;				/* end of input */
		if (strchr("0123456789.,+-", *Np->inout_p) != NULL)
			break;				/* it's a data character */
		Np->inout_p += pg_mblen_range(Np->inout_p, end);
	}
}

static char *
ora_NUM_processor(FormatNode *node, NUMDesc *Num, char *inout,
		   char *number, int from_char_input_len, int to_char_out_pre_spaces,
			  int sign, bool is_to_char, Oid collid)
{
	FormatNode *n, *ntem;
	NUMProc		_Np,
			   *Np = &_Np;
	char *input_tem;
	bool isrigth;

	MemSet(Np, 0, sizeof(NUMProc));

	Np->Num = Num;
	Np->is_to_char = is_to_char;
	Np->number = number;
	Np->inout = inout;
	Np->last_relevant = NULL;
	Np->read_post = 0;
	Np->read_pre = 0;
	Np->read_dec = false;

	if (Np->Num->zero_start)
		--Np->Num->zero_start;

	if (IS_EEEE(Np->Num))
	{
		if (!Np->is_to_char)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("\"EEEE\" not supported for input")));
		return strcpy(inout, number);
	}

	/*
	 * Roman correction
	 */
	if (IS_ROMAN(Np->Num))
	{
		if (!Np->is_to_char)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("\"RN\" not supported for input")));

		Np->Num->lsign = Np->Num->pre_lsign_num = Np->Num->post =
			Np->Num->pre = Np->out_pre_spaces = Np->sign = 0;

		if (IS_FILLMODE(Np->Num))
		{
			Np->Num->flag = 0;
			Np->Num->flag |= NUM_F_FILLMODE;
		}
		else
			Np->Num->flag = 0;
		Np->Num->flag |= NUM_F_ROMAN;
	}

	/*
	 * Sign
	 */
	if (is_to_char)
	{
		Np->sign = sign;

		/* MI/PL/SG - write sign itself and not in number */
		if (IS_PLUS(Np->Num) || IS_MINUS(Np->Num))
		{
			if (IS_PLUS(Np->Num) && IS_MINUS(Np->Num) == false)
				Np->sign_wrote = false; /* need sign */
			else
				Np->sign_wrote = true;	/* needn't sign */
		}
		else
		{
			if (Np->sign != '-')
			{
				if (IS_BRACKET(Np->Num) && IS_FILLMODE(Np->Num))
					Np->Num->flag &= ~NUM_F_BRACKET;
				if (IS_MINUS(Np->Num))
					Np->Num->flag &= ~NUM_F_MINUS;
			}
			else if (Np->sign != '+' && IS_PLUS(Np->Num))
				Np->Num->flag &= ~NUM_F_PLUS;

			if (Np->sign == '+' && IS_FILLMODE(Np->Num) && IS_LSIGN(Np->Num) == false)
				Np->sign_wrote = true;	/* needn't sign */
			else
				Np->sign_wrote = false; /* need sign */

			if (Np->Num->lsign == NUM_LSIGN_PRE && Np->Num->pre == Np->Num->pre_lsign_num)
				Np->Num->lsign = NUM_LSIGN_POST;
		}
	}
	else
		Np->sign = false;

	/*
	 * Count
	 */
	Np->num_count = Np->Num->post + Np->Num->pre - 1;

	if (is_to_char)
	{
		Np->out_pre_spaces = to_char_out_pre_spaces;

		if (IS_FILLMODE(Np->Num) && IS_DECIMAL(Np->Num))
		{
			Np->last_relevant = get_last_relevant_decnum(Np->number);

			/*
			 * If any '0' specifiers are present, make sure we don't strip
			 * those digits.
			 */
			if (Np->last_relevant && Np->Num->zero_end > Np->out_pre_spaces)
			{
				char	   *last_zero;

				last_zero = Np->number + (Np->Num->zero_end - Np->out_pre_spaces);
				if (Np->last_relevant < last_zero)
					Np->last_relevant = last_zero;
			}
		}

		if (Np->sign_wrote == false && Np->out_pre_spaces == 0)
			++Np->num_count;
	}
	else
	{
		Np->out_pre_spaces = 0;
		*Np->number = ' ';		/* sign space */
		*(Np->number + 1) = '\0';
	}

	Np->num_in = 0;
	Np->num_curr = 0;

#ifdef DEBUG_TO_FROM_CHAR
	elog(DEBUG_elog_output,
		 "\n\tSIGN: '%c'\n\tNUM: '%s'\n\tPRE: %d\n\tPOST: %d\n\tNUM_COUNT: %d\n\tNUM_PRE: %d\n\tSIGN_WROTE: %s\n\tZERO: %s\n\tZERO_START: %d\n\tZERO_END: %d\n\tLAST_RELEVANT: %s\n\tBRACKET: %s\n\tPLUS: %s\n\tMINUS: %s\n\tFILLMODE: %s\n\tROMAN: %s\n\tEEEE: %s",
		 Np->sign,
		 Np->number,
		 Np->Num->pre,
		 Np->Num->post,
		 Np->num_count,
		 Np->out_pre_spaces,
		 Np->sign_wrote ? "Yes" : "No",
		 IS_ZERO(Np->Num) ? "Yes" : "No",
		 Np->Num->zero_start,
		 Np->Num->zero_end,
		 Np->last_relevant ? Np->last_relevant : "<not set>",
		 IS_BRACKET(Np->Num) ? "Yes" : "No",
		 IS_PLUS(Np->Num) ? "Yes" : "No",
		 IS_MINUS(Np->Num) ? "Yes" : "No",
		 IS_FILLMODE(Np->Num) ? "Yes" : "No",
		 IS_ROMAN(Np->Num) ? "Yes" : "No",
		 IS_EEEE(Np->Num) ? "Yes" : "No"
		);
#endif

	/*
	 * Locale
	 */
	NUM_prepare_locale(Np);

	/*
	 * Processor direct cycle
	 */
	if (Np->is_to_char)
		Np->number_p = Np->number;
	else
		Np->number_p = Np->number + 1;	/* first char is space for sign */
	/**
	 *Reverse matching, if the match does not match, an error is reported
	 */
	ntem = node;
	input_tem = Np->inout + from_char_input_len;
	/** isrigth  if  marking to the right of the decimal point */
	isrigth = true;

	for (; ntem->type != NODE_TYPE_END; ntem++)
		;

	do
	{
		ntem--;
		input_tem--;
		if (ntem->type != NODE_TYPE_ACTION)
		{
			ora_invalid_number_format();
		}

		/*
		 * A sign at the start doesn't need a place of its own in the format.
		 * It is read together with the first digit, so reading has to start
		 * at the format of that digit.  Otherwise the formats of the digits
		 * and separators would be off by one.
		 */
		if ((*input_tem == '-' || *input_tem == '+') && input_tem == Np->inout &&
			(ntem->key->id == NUM_9 || ntem->key->id == NUM_0 ||
			 ntem->key->id == NUM_COMMA || ntem->key->id == NUM_G) &&
			(ntem + 1)->type == NODE_TYPE_ACTION &&
			((ntem + 1)->key->id == NUM_9 || (ntem + 1)->key->id == NUM_0))
		{
			ntem++;
			break;
		}

		switch (ntem->key->id)
		{
			/**
			 * The type is 9 case,
			 * and the special case is when the number of 9 in the fractional part of the type is ignored
			 */
			case NUM_9:
				if (!isdigit((unsigned char) *input_tem))
				{
					if (*input_tem == '.' && isrigth == true)
					{
						/* skip the digits that the input does not have */
						while (ntem != node &&
							   (ntem - 1)->type == NODE_TYPE_ACTION &&
							   (ntem - 1)->key->id == NUM_9)
							ntem--;
						if (ntem != node)
						{
							input_tem++;
							break;
						}
					}

					if ((*input_tem == '-' || *input_tem == '+') && input_tem == Np->inout)
						break;

					ora_invalid_number();
				}
				break;

			case NUM_DEC:
			case NUM_D:
				if (*input_tem != '.' || isrigth == false)
				{
					ora_invalid_number();
				}
				isrigth = false;
				break;

			/**
			 *G  Can only appear in integer parts,
			 * can't put it at the head or the tail
			 */
			case NUM_COMMA:
			case NUM_G:
				/* This must not match a digit, which would be lost. */
				if (*input_tem != ',')
				{
					ora_invalid_number();
				}
				if (isrigth == true)
					isrigth = false;

				if (ntem == node || (ntem+1)->type == NODE_TYPE_END)
				{
					ora_invalid_number_format();
				}
				break;

			case NUM_PR:
				if ( (ntem+1)->type != NODE_TYPE_END)
					ora_invalid_number_format();
				if (isdigit((unsigned char) *input_tem))
					input_tem++;
				else if (*input_tem != '>')
					ora_invalid_number();
				break;

			case NUM_MI:
				if (*input_tem != '-' && *input_tem != '+' && *input_tem != ' ')
				{
					ora_invalid_number();
				}
				if ((ntem+1)->type != NODE_TYPE_END)
				{
					ora_invalid_number_format();
				}
				break;

			case NUM_FM:
				if (ntem != node)
				{
					ora_invalid_number_format();
				}
				input_tem++;
				break;

				/**
				 *S  Can only appear at the head or the tail
				 * matching '+' or '-'
				 */
			case NUM_S:
				if (*input_tem != '-' && *input_tem != '+')
					ora_invalid_number();

				if (ntem != node && (ntem+1)->type != NODE_TYPE_END)
					ora_invalid_number_format();
				break;
		}
	}while(ntem != node && input_tem > Np->inout);

	/**
	 * Error if there are more data types than Numbers
	 */
	if (ntem == node && input_tem > Np->inout)
	{
		if ( isdigit((unsigned char) *(input_tem - 1)) || *(input_tem - 1) == '.' || *(input_tem - 1) == ',' )
			ora_invalid_number();
	}

	n = ntem;

	for (Np->inout_p = Np->inout; n->type != NODE_TYPE_END; n++)
	{
		if (!Np->is_to_char)
		{
			/*
			 * Check non-string inout end
			 */
			if (Np->inout_p >= Np->inout + from_char_input_len)
				break;
		}

		/*
		 * Format pictures actions
		 */
		if (n->type == NODE_TYPE_ACTION)
		{
			/*
			 * Create/reading digit/zero/blank/sing
			 *
			 * 'NUM_S' note: The locale sign is anchored to number and we
			 * read/write it when we work with first or last number
			 * (NUM_0/NUM_9). This is reason why NUM_S missing in follow
			 * switch().
			 */
			switch (n->key->id)
			{
				case NUM_9:
				case NUM_0:
				case NUM_DEC:
				case NUM_D:
					if (Np->is_to_char)
					{
						NUM_numpart_to_char(Np, n->key->id);
						continue;		/* for() */
					}
					else
					{
						NUM_numpart_from_char(Np, n->key->id, from_char_input_len);
						break;	/* switch() case: */
					}

				case NUM_COMMA:
					if (Np->is_to_char)
					{
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
							else
								*Np->inout_p = ' ';
						}
						else
							*Np->inout_p = ',';
					}
					else
					{
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
						}
					}
					break;

				case NUM_G:
					if (Np->is_to_char)
					{
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
							else
							{
								int			x = strlen(Np->L_thousands_sep);

								memset(Np->inout_p, ' ', x);
								Np->inout_p += x - 1;
							}
						}
						else
						{
							strcpy(Np->inout_p, Np->L_thousands_sep);
							Np->inout_p += strlen(Np->inout_p) - 1;
						}
					}
					else
					{
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
						}
						Np->inout_p += strlen(Np->L_thousands_sep) - 1;
					}
					break;

				case NUM_L:
					if (Np->is_to_char)
					{
						strcpy(Np->inout_p, Np->L_currency_symbol);
						Np->inout_p += strlen(Np->inout_p) - 1;
					}
					else
						Np->inout_p += strlen(Np->L_currency_symbol) - 1;
					break;

				case NUM_RN:
					if (IS_FILLMODE(Np->Num))
					{
						strcpy(Np->inout_p, Np->number_p);
						Np->inout_p += strlen(Np->inout_p) - 1;
					}
					else
					{
						sprintf(Np->inout_p, "%15s", Np->number_p);
						Np->inout_p += strlen(Np->inout_p) - 1;
					}
					break;

				case NUM_rn:
					if (IS_FILLMODE(Np->Num))
					{
						strcpy(Np->inout_p, asc_tolower_z(Np->number_p));
						Np->inout_p += strlen(Np->inout_p) - 1;
					}
					else
					{
						sprintf(Np->inout_p, "%15s", asc_tolower_z(Np->number_p));
						Np->inout_p += strlen(Np->inout_p) - 1;
					}
					break;

				case NUM_th:
					if (IS_ROMAN(Np->Num) || *Np->number == '#' ||
						Np->sign == '-' || IS_DECIMAL(Np->Num))
						continue;

					if (Np->is_to_char)
						strcpy(Np->inout_p, get_th(Np->number, TH_LOWER));
					Np->inout_p += 1;
					break;

				case NUM_TH:
					if (IS_ROMAN(Np->Num) || *Np->number == '#' ||
						Np->sign == '-' || IS_DECIMAL(Np->Num))
						continue;

					if (Np->is_to_char)
						strcpy(Np->inout_p, get_th(Np->number, TH_UPPER));
					Np->inout_p += 1;
					break;

				case NUM_MI:
					if (Np->is_to_char)
					{
						if (Np->sign == '-')
							*Np->inout_p = '-';
						else if (IS_FILLMODE(Np->Num))
							continue;
						else
							*Np->inout_p = ' ';
					}
					else
					{
						if (*Np->inout_p == '-')
							*Np->number = '-';
					}
					break;

				case NUM_PL:
					if (Np->is_to_char)
					{
						if (Np->sign == '+')
							*Np->inout_p = '+';
						else if (IS_FILLMODE(Np->Num))
							continue;
						else
							*Np->inout_p = ' ';
					}
					else
					{
						if (*Np->inout_p == '+')
							*Np->number = '+';
					}
					break;

				case NUM_SG:
					if (Np->is_to_char)
						*Np->inout_p = Np->sign;

					else
					{
						if (*Np->inout_p == '-')
							*Np->number = '-';
						else if (*Np->inout_p == '+')
							*Np->number = '+';
					}
					break;


				default:
					continue;
					break;
			}
		}
		else
		{
			/*
			 * Remove to output char from input in TO_CHAR
			 */
			if (Np->is_to_char)
			{
				strcpy(Np->inout_p, n->character);
				Np->inout_p += strlen(Np->inout_p);
			}
		}
		Np->inout_p++;
	}

	if (Np->is_to_char)
	{
		*Np->inout_p = '\0';
		return Np->inout;
	}
	else
	{
		if (*(Np->number_p - 1) == '.')
			*(Np->number_p - 1) = '\0';
		else
			*Np->number_p = '\0';

		/*
		 * Correction - precision of dec. number
		 */
		Np->Num->post = Np->read_post;

#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "TO_NUMBER (number): '%s'", Np->number);
#endif
		return Np->number;
	}
}

Numeric ora_to_number_internal(text *value, text *fmt)
{
	NUMDesc		Num;
	FormatNode *format;
	char	   *numstr;
	bool		shouldFree;
	int			len = 0;
	Datum		result;
	int			scale = 0,
				precision = 0;

	if(fmt)
	{
		len = VARSIZE(fmt) - VARHDRSZ;
		if (len <= 0 || len >= INT_MAX / NUM_MAX_ITEM_SIZ)
			return NULL;

		format = NUM_cache(len, &Num, fmt, &shouldFree);
		numstr = (char *) palloc((len * NUM_MAX_ITEM_SIZ) + 1);

		ora_NUM_processor(format, &Num, VARDATA(value), numstr,
			VARSIZE(value) - VARHDRSZ, 0, 0, false, 0);

		scale = Num.post;
		precision = Max(0, Num.pre) + scale;

		if (shouldFree)
			pfree(format);
	}
	else
	{
		const char *p;
		int			int_digits = 0;
		int			frac_digits = 0;
		int64		exponent = 0;
		bool		has_exp_digit = false;
		bool		exp_overflow = false;
		bool		underflow_to_zero = false;
		bool		has_dot = false;
		bool		has_digit = false;
		bool		has_nonzero_digit = false;

		numstr = text_to_cstring(value);
		p = numstr;

		/* Skip leading blanks (Oracle ignores them) */
		while (*p == ' ')
			p++;

		/* Optional sign */
		if (*p == '-' || *p == '+')
			p++;

		/*
		 * Mantissa: digits with an optional decimal point.  Integer and
		 * fractional digits are counted separately so that the numeric
		 * typmod can be derived after the exponent is applied.
		 */
		while (*p != '\0')
		{
			if (isdigit((unsigned char) *p))
			{
				has_digit = true;
				if (*p != '0')
					has_nonzero_digit = true;
				if (!has_dot)
					int_digits++;
				else
					frac_digits++;
				p++;
			}
			else if (*p == '.' && !has_dot)
			{
				has_dot = true;
				p++;
			}
			else
				break;
		}

		/*
		 * Optional exponent (scientific notation), e.g. '1e3' or '-1.5E-2'.
		 * Oracle's TO_NUMBER accepts these.
		 */
		if (*p == 'e' || *p == 'E')
		{
			int			exp_sign = 1;

			p++;

			if (*p == '-')
			{
				exp_sign = -1;
				p++;
			}
			else if (*p == '+')
				p++;

			while (isdigit((unsigned char) *p))
			{
				/*
				 * Consume every exponent digit rather than stopping after a
				 * fixed number of them, so that '1e0000000010' is not misread
				 * as '1e1'.  Accumulate the magnitude in int64 and apply the
				 * same bound as numeric_in() (PG_INT32_MAX / 2) to spot
				 * exponents that can no longer be represented.  Past that
				 * bound the outcome is already fixed: a positive exponent
				 * overflows numeric, while a negative one underflows to zero
				 * (matching Oracle's TO_NUMBER).  Keep scanning so the rest of
				 * the input is still validated, but stop accumulating.
				 */
				has_exp_digit = true;
				if (!exp_overflow)
				{
					if (exponent > PG_INT32_MAX / 2)
						exp_overflow = true;
					else
					{
						exponent = exponent * 10 + (*p - '0');
						if (exponent > PG_INT32_MAX / 2)
							exp_overflow = true;
					}
				}
				p++;
			}

			/* An exponent must have at least one digit */
			if (!has_exp_digit)
				ora_invalid_number();

			if (exp_overflow)
			{
				if (exp_sign > 0 && has_nonzero_digit)
					ereport(ERROR,
							(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
							 errmsg("value overflows numeric format")));

				/*
				 * An oversized exponent times an all-zero mantissa is still
				 * zero, and a negative exponent that large underflows to
				 * zero as well -- both match Oracle's TO_NUMBER.  numeric_in()
				 * would instead raise an out-of-range error, so parse a
				 * plain "0" below.
				 */
				underflow_to_zero = true;
				exponent = 0;
			}
			else
				exponent *= exp_sign;
		}

		/* Skip trailing blanks (Oracle ignores them) */
		while (*p == ' ')
			p++;

		if (*p != '\0')
			ora_invalid_number();

		if (!has_digit)
			ora_invalid_number();

		/*
		 * Derive the numeric typmod from the mantissa digits and the
		 * exponent: scale = max(0, frac_digits - exponent), precision =
		 * mantissa digits shifted by the exponent (never less than the
		 * scale).  Values beyond numeric's limits are rejected by
		 * numeric_in() with an overflow error.
		 */
		scale = Max(0, frac_digits - (int) exponent);
		precision = Max(int_digits + frac_digits +
						Max(0, (int) exponent - frac_digits), scale);

		/* Keep the typmod within numeric's valid range */
		if (precision > NUMERIC_MAX_PRECISION)
			precision = NUMERIC_MAX_PRECISION;
		if (scale > precision)
			scale = precision;

		/*
		 * A negative exponent that underflows numeric's range yields zero
		 * (as Oracle's TO_NUMBER does), so hand numeric_in() a plain "0"
		 * instead of the original string, which would overflow.
		 */
		if (underflow_to_zero)
		{
			pfree(numstr);
			numstr = pstrdup("0");
		}
	}

	result = DirectFunctionCall3(numeric_in,
								 CStringGetDatum(numstr),
								 ObjectIdGetDatum(InvalidOid),
					  Int32GetDatum(((precision << 16) | scale) + VARHDRSZ));
	pfree(numstr);

	return DatumGetNumeric(result);
}

static char *
NUM_processor(FormatNode *node, NUMDesc *Num, char *inout,
			  char *number, size_t input_len, int to_char_out_pre_spaces,
			  int sign, bool is_to_char, Oid collid)
{
	FormatNode *n;
	NUMProc		_Np,
			   *Np = &_Np;
	const char *pattern;
	size_t		pattern_len;

	MemSet(Np, 0, sizeof(NUMProc));

	Np->Num = Num;
	Np->is_to_char = is_to_char;
	Np->number = number;
	Np->inout = inout;
	Np->last_relevant = NULL;
	Np->read_post = 0;
	Np->read_pre = 0;
	Np->read_dec = false;

	if (Np->Num->zero_start)
		--Np->Num->zero_start;

	if (IS_EEEE(Np->Num))
	{
		if (!Np->is_to_char)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("\"EEEE\" not supported for input")));
		return strcpy(inout, number);
	}

	/*
	 * Sign
	 */
	if (is_to_char)
	{
		Np->sign = sign;

		/* MI/PL/SG - write sign itself and not in number */
		if (IS_PLUS(Np->Num) || IS_MINUS(Np->Num))
		{
			if (IS_PLUS(Np->Num) && IS_MINUS(Np->Num) == false)
				Np->sign_wrote = false; /* need sign */
			else
				Np->sign_wrote = true;	/* needn't sign */
		}
		else
		{
			if (Np->sign != '-')
			{
				if (IS_FILLMODE(Np->Num))
					Np->Num->flag &= ~NUM_F_BRACKET;
			}

			if (Np->sign == '+' && IS_FILLMODE(Np->Num) && IS_LSIGN(Np->Num) == false)
				Np->sign_wrote = true;	/* needn't sign */
			else
				Np->sign_wrote = false; /* need sign */

			if (Np->Num->lsign == NUM_LSIGN_PRE && Np->Num->pre == Np->Num->pre_lsign_num)
				Np->Num->lsign = NUM_LSIGN_POST;
		}
	}
	else
		Np->sign = false;

	/*
	 * Count
	 */
	Np->num_count = Np->Num->post + Np->Num->pre - 1;

	if (is_to_char)
	{
		Np->out_pre_spaces = to_char_out_pre_spaces;

		if (IS_FILLMODE(Np->Num) && IS_DECIMAL(Np->Num))
		{
			Np->last_relevant = get_last_relevant_decnum(Np->number);

			/*
			 * If any '0' specifiers are present, make sure we don't strip
			 * those digits.  But don't advance last_relevant beyond the last
			 * character of the Np->number string, which is a hazard if the
			 * number got shortened due to precision limitations.
			 */
			if (Np->last_relevant && Np->Num->zero_end > Np->out_pre_spaces)
			{
				size_t		last_zero_pos;
				char	   *last_zero;

				/* note that Np->number cannot be zero-length here */
				last_zero_pos = strlen(Np->number) - 1;
				last_zero_pos = Min(last_zero_pos,
									Np->Num->zero_end - Np->out_pre_spaces);
				last_zero = Np->number + last_zero_pos;
				if (Np->last_relevant < last_zero)
					Np->last_relevant = last_zero;
			}
		}

		if (Np->sign_wrote == false && Np->out_pre_spaces == 0)
			++Np->num_count;
	}
	else
	{
		Np->out_pre_spaces = 0;
		*Np->number = ' ';		/* sign space */
		*(Np->number + 1) = '\0';
	}

	Np->num_in = 0;
	Np->num_curr = 0;

#ifdef DEBUG_TO_FROM_CHAR
	elog(DEBUG_elog_output,
		 "\n\tSIGN: '%c'\n\tNUM: '%s'\n\tPRE: %d\n\tPOST: %d\n\tNUM_COUNT: %d\n\tNUM_PRE: %d\n\tSIGN_WROTE: %s\n\tZERO: %s\n\tZERO_START: %d\n\tZERO_END: %d\n\tLAST_RELEVANT: %s\n\tBRACKET: %s\n\tPLUS: %s\n\tMINUS: %s\n\tFILLMODE: %s\n\tROMAN: %s\n\tEEEE: %s",
		 Np->sign,
		 Np->number,
		 Np->Num->pre,
		 Np->Num->post,
		 Np->num_count,
		 Np->out_pre_spaces,
		 Np->sign_wrote ? "Yes" : "No",
		 IS_ZERO(Np->Num) ? "Yes" : "No",
		 Np->Num->zero_start,
		 Np->Num->zero_end,
		 Np->last_relevant ? Np->last_relevant : "<not set>",
		 IS_BRACKET(Np->Num) ? "Yes" : "No",
		 IS_PLUS(Np->Num) ? "Yes" : "No",
		 IS_MINUS(Np->Num) ? "Yes" : "No",
		 IS_FILLMODE(Np->Num) ? "Yes" : "No",
		 IS_ROMAN(Np->Num) ? "Yes" : "No",
		 IS_EEEE(Np->Num) ? "Yes" : "No"
		);
#endif

	/*
	 * Locale
	 */
	NUM_prepare_locale(Np);

	/*
	 * Processor direct cycle
	 */
	if (Np->is_to_char)
		Np->number_p = Np->number;
	else
		Np->number_p = Np->number + 1;	/* first char is space for sign */

	for (n = node, Np->inout_p = Np->inout; n->type != NODE_TYPE_END; n++)
	{
		if (!Np->is_to_char)
		{
			/*
			 * Check at least one byte remains to be scanned.  (In actions
			 * below, must use AMOUNT_TEST if we want to read more bytes than
			 * that.)
			 */
			if (OVERLOAD_TEST)
				break;
		}

		/*
		 * Format pictures actions
		 */
		if (n->type == NODE_TYPE_ACTION)
		{
			/*
			 * Create/read digit/zero/blank/sign/special-case
			 *
			 * 'NUM_S' note: The locale sign is anchored to number and we
			 * read/write it when we work with first or last number
			 * (NUM_0/NUM_9).  This is why NUM_S is missing in switch().
			 *
			 * Notice the "Np->inout_p++" at the bottom of the loop.  This is
			 * why most of the actions advance inout_p one less than you might
			 * expect.  In cases where we don't want that increment to happen,
			 * a switch case ends with "continue" not "break".
			 */
			switch (n->key->id)
			{
				case NUM_9:
				case NUM_0:
				case NUM_DEC:
				case NUM_D:
					if (Np->is_to_char)
					{
						NUM_numpart_to_char(Np, n->key->id);
						continue;	/* for() */
					}
					else
					{
						NUM_numpart_from_char(Np, n->key->id, input_len);
						break;	/* switch() case: */
					}

				case NUM_COMMA:
					if (Np->is_to_char)
					{
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
							else
								*Np->inout_p = ' ';
						}
						else
							*Np->inout_p = ',';
					}
					else
					{
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
						}
						if (*Np->inout_p != ',')
							continue;
					}
					break;

				case NUM_G:
					pattern = Np->L_thousands_sep;
					pattern_len = strlen(pattern);
					if (Np->is_to_char)
					{
						/* Truncate symbol if it's potentially too long */
						if (unlikely(pattern_len > NUM_MAX_ITEM_SIZ))
							pattern_len = pg_mbcliplen(pattern, pattern_len,
													   NUM_MAX_ITEM_SIZ);
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
							else
							{
								/* just in case there are MB chars */
								pattern_len = pg_mbstrlen_with_len(pattern,
																   pattern_len);
								memset(Np->inout_p, ' ', pattern_len);
								Np->inout_p += pattern_len - 1;
							}
						}
						else
						{
							memcpy(Np->inout_p, pattern, pattern_len);
							Np->inout_p += pattern_len - 1;
						}
					}
					else
					{
						/* Here we do not truncate the symbol ... */
						if (!Np->num_in)
						{
							if (IS_FILLMODE(Np->Num))
								continue;
						}

						/*
						 * Because L_thousands_sep typically contains data
						 * characters (either '.' or ','), we can't use
						 * NUM_eat_non_data_chars here.  Instead skip only if
						 * the input matches L_thousands_sep.
						 */
						if (AMOUNT_TEST(pattern_len) &&
							strncmp(Np->inout_p, pattern, pattern_len) == 0)
							Np->inout_p += pattern_len - 1;
						else
							continue;
					}
					break;

				case NUM_L:
					pattern = Np->L_currency_symbol;
					if (Np->is_to_char)
					{
						/* Truncate symbol if it's potentially too long */
						pattern_len = strlen(pattern);
						if (unlikely(pattern_len > NUM_MAX_ITEM_SIZ))
							pattern_len = pg_mbcliplen(pattern, pattern_len,
													   NUM_MAX_ITEM_SIZ);

						memcpy(Np->inout_p, pattern, pattern_len);
						Np->inout_p += pattern_len - 1;
					}
					else
					{
						/* Here we do not truncate the symbol ... */
						NUM_eat_non_data_chars(Np, pg_mbstrlen(pattern), input_len);
						continue;
					}
					break;

				case NUM_RN:
				case NUM_rn:
					if (Np->is_to_char)
					{
						const char *number_p;

						if (n->key->id == NUM_rn)
							number_p = asc_tolower_z(Np->number_p);
						else
							number_p = Np->number_p;
						if (IS_FILLMODE(Np->Num))
							strcpy(Np->inout_p, number_p);
						else
							sprintf(Np->inout_p, "%15s", number_p);
						Np->inout_p += strlen(Np->inout_p) - 1;
					}
					else
					{
						int			roman_result = roman_to_int(Np, input_len);
						int			numlen;

						if (roman_result < 0)
							ereport(ERROR,
									(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
									 errmsg("invalid Roman numeral")));
						numlen = sprintf(Np->number_p, "%d", roman_result);
						Np->number_p += numlen;
						Np->Num->pre = numlen;
						Np->Num->post = 0;
						continue;	/* roman_to_int ate all the chars */
					}
					break;

				case NUM_th:
					if (IS_ROMAN(Np->Num) || *Np->number == '#' ||
						Np->sign == '-' || IS_DECIMAL(Np->Num))
						continue;

					if (Np->is_to_char)
					{
						strcpy(Np->inout_p, get_th(Np->number, TH_LOWER));
						Np->inout_p += 1;
					}
					else
					{
						/* All variants of 'th' occupy 2 characters */
						NUM_eat_non_data_chars(Np, 2, input_len);
						continue;
					}
					break;

				case NUM_TH:
					if (IS_ROMAN(Np->Num) || *Np->number == '#' ||
						Np->sign == '-' || IS_DECIMAL(Np->Num))
						continue;

					if (Np->is_to_char)
					{
						strcpy(Np->inout_p, get_th(Np->number, TH_UPPER));
						Np->inout_p += 1;
					}
					else
					{
						/* All variants of 'TH' occupy 2 characters */
						NUM_eat_non_data_chars(Np, 2, input_len);
						continue;
					}
					break;

				case NUM_MI:
					if (Np->is_to_char)
					{
						if (Np->sign == '-')
							*Np->inout_p = '-';
						else if (IS_FILLMODE(Np->Num))
							continue;
						else
							*Np->inout_p = ' ';
					}
					else
					{
						if (*Np->inout_p == '-')
							*Np->number = '-';
						else
						{
							NUM_eat_non_data_chars(Np, 1, input_len);
							continue;
						}
					}
					break;

				case NUM_PL:
					if (Np->is_to_char)
					{
						if (Np->sign == '+')
							*Np->inout_p = '+';
						else if (IS_FILLMODE(Np->Num))
							continue;
						else
							*Np->inout_p = ' ';
					}
					else
					{
						if (*Np->inout_p == '+')
							*Np->number = '+';
						else
						{
							NUM_eat_non_data_chars(Np, 1, input_len);
							continue;
						}
					}
					break;

				case NUM_SG:
					if (Np->is_to_char)
						*Np->inout_p = Np->sign;
					else
					{
						if (*Np->inout_p == '-')
							*Np->number = '-';
						else if (*Np->inout_p == '+')
							*Np->number = '+';
						else
						{
							NUM_eat_non_data_chars(Np, 1, input_len);
							continue;
						}
					}
					break;

				default:
					continue;
					break;
			}
		}
		else
		{
			/*
			 * In TO_CHAR, non-pattern characters in the format are copied to
			 * the output.  In TO_NUMBER, we skip one input character for each
			 * non-pattern format character, whether or not it matches the
			 * format character.
			 */
			if (Np->is_to_char)
			{
				strcpy(Np->inout_p, n->character);
				Np->inout_p += strlen(Np->inout_p);
			}
			else
			{
				Np->inout_p += pg_mblen_range(Np->inout_p, Np->inout + input_len);
			}
			continue;
		}
		Np->inout_p++;
	}

	if (Np->is_to_char)
	{
		*Np->inout_p = '\0';
		return Np->inout;
	}
	else
	{
		if (*(Np->number_p - 1) == '.')
			*(Np->number_p - 1) = '\0';
		else
			*Np->number_p = '\0';

		/*
		 * Correction - precision of dec. number
		 */
		Np->Num->post = Np->read_post;

#ifdef DEBUG_TO_FROM_CHAR
		elog(DEBUG_elog_output, "TO_NUMBER (number): '%s'", Np->number);
#endif
		return Np->number;
	}
}

/*
 * MACRO: Start part of NUM - for all NUM's to_char variants
 *	(sorry, but I hate copy same code - macro is better..)
 */
#define NUM_TOCHAR_prepare \
do { \
	int len = VARSIZE_ANY_EXHDR(fmt); \
	if (len <= 0 || len >= (INT_MAX-VARHDRSZ)/NUM_MAX_ITEM_SIZ)		\
		PG_RETURN_TEXT_P(cstring_to_text("")); \
	result	= (text *) palloc0((len * NUM_MAX_ITEM_SIZ) + 1 + VARHDRSZ);	\
	format	= NUM_cache(len, &Num, fmt, &shouldFree);		\
} while (0)

/*
 * Oracle replaces a value that does not fit the format model with a string of
 * '#', including the positions of the sign and of the decimal character.
 *
 * The number of '#' is the width of the field described by the format model,
 * with fill mode (FM) disabled: FM only suppresses the padding, while Oracle
 * still reserves the sign position when a value overflows.  Rendering the
 * field once more without FM therefore yields the number of characters to
 * fill.  The number string is extended to the length of the format model
 * first, because for float4/float8 the fractional positions may have been
 * clamped to the precision of the C double.
 *
 * "overflow" is set by the callers when the value did not fit the format
 * model; the number string itself cannot be used for that, since the overflow
 * fill is overwritten by the decimal character when the format model has no
 * digit position before it (e.g. '.99').
 *
 * "num" must be the number descriptor as parsed from the format model, i.e.
 * its state before NUM_processor() has run, because that routine modifies it.
 */
static void
ora_fill_overflow(char *result, NUMDesc *num, FormatNode *format, char *numstr,
				  int out_pre_spaces, int sign, Oid collid, int fmt_len,
				  bool overflow)
{
	NUMDesc		num_no_fm;
	char	   *padded;
	char	   *numerals;
	size_t		numstr_len;
	int			width;

	/* Only Oracle mode replaces the whole field. */
	if (ORA_PARSER != compatible_db)
		return;

	if (!overflow)
		return;

	/*
	 * Scientific notation is handled separately by NUM_processor(): the '#'
	 * it produces there stand for non-finite input rather than for an
	 * overflowed prefix, so leave that rendering alone.
	 */
	if (IS_EEEE(num))
		return;

	num_no_fm = *num;
	num_no_fm.flag &= ~NUM_F_FILLMODE;

	/* Give every position of the format model a digit to consume. */
	numstr_len = strlen(numstr);
	if (numstr_len >= (size_t) fmt_len)
		numerals = numstr;
	else
	{
		numerals = (char *) palloc(fmt_len + 1);
		memcpy(numerals, numstr, numstr_len);
		memset(numerals + numstr_len, '#', fmt_len - numstr_len);
		numerals[fmt_len] = '\0';
	}

	padded = (char *) palloc(fmt_len * NUM_MAX_ITEM_SIZ + 1);
	NUM_processor(format, &num_no_fm, padded, numerals, 0,
				  out_pre_spaces, sign, true, collid);
	/* Count characters, not bytes: the format model may contain multibyte text. */
	width = pg_mbstrlen(padded);
	pfree(padded);
	if (numerals != numstr)
		pfree(numerals);

	memset(result, '#', width);
	result[width] = '\0';
}

/*
 * MACRO: Finish part of NUM
 */
#define NUM_TOCHAR_finish \
do { \
	size_t	len; \
	NUMDesc	num_before_processing; \
									\
	num_before_processing = Num; \
	NUM_processor(format, &Num, VARDATA(result), numstr, 0, out_pre_spaces, sign, true, PG_GET_COLLATION()); \
	ora_fill_overflow(VARDATA(result), &num_before_processing, format, numstr, out_pre_spaces, sign, PG_GET_COLLATION(), VARSIZE_ANY_EXHDR(fmt), overflow); \
									\
	/* Oracle's B element prints blanks when the whole value is zero */ \
	ora_fix_blank_zero(VARDATA(result), &Num, numstr, overflow); \
									\
	if (shouldFree)					\
		pfree(format);				\
									\
	/*								\
	 * Convert null-terminated representation of result to standard text. \
	 * The result is usually much bigger than it needs to be, but there \
	 * seems little point in realloc'ing it smaller. \
	 */								\
	len = strlen(VARDATA(result));	\
	SET_VARSIZE(result, len + VARHDRSZ); \
} while (0)

/*
 * NUMERIC to_number() (convert string to numeric)
 */
Datum
numeric_to_number(PG_FUNCTION_ARGS)
{
	text	   *value = PG_GETARG_TEXT_PP(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	NUMDesc		Num;
	Datum		result;
	FormatNode *format;
	char	   *numstr;
	bool		shouldFree;
	int			len = 0;
	int			scale,
				precision;

	len = VARSIZE_ANY_EXHDR(fmt);

	if (len <= 0 || len >= INT_MAX / NUM_MAX_ITEM_SIZ)
		PG_RETURN_NULL();

	format = NUM_cache(len, &Num, fmt, &shouldFree);

	numstr = (char *) palloc((len * NUM_MAX_ITEM_SIZ) + 1);

	NUM_processor(format, &Num, VARDATA_ANY(value), numstr,
				  VARSIZE_ANY_EXHDR(value), 0, 0, false, PG_GET_COLLATION());

	scale = Num.post;
	precision = Num.pre + Num.multi + scale;

	if (shouldFree)
		pfree(format);

	result = DirectFunctionCall3(numeric_in,
								 CStringGetDatum(numstr),
								 ObjectIdGetDatum(InvalidOid),
								 Int32GetDatum(((precision << 16) | scale) + VARHDRSZ));

	if (IS_MULTI(&Num))
	{
		Numeric		x;
		Numeric		a = int64_to_numeric(10);
		Numeric		b = int64_to_numeric(-Num.multi);

		x = DatumGetNumeric(DirectFunctionCall2(numeric_power,
												NumericGetDatum(a),
												NumericGetDatum(b)));
		result = DirectFunctionCall2(numeric_mul,
									 result,
									 NumericGetDatum(x));
	}

	pfree(numstr);
	return result;
}

/*
 * NUMERIC to_char()
 */
Datum
numeric_to_char(PG_FUNCTION_ARGS)
{
	Numeric		value = PG_GETARG_NUMERIC(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	NUMDesc		Num;
	FormatNode *format;
	text	   *result;
	bool		shouldFree;
	int			out_pre_spaces = 0,
				sign = 0;
	bool		overflow = false;
	char	   *numstr,
			   *orgnum,
			   *p;

	NUM_TOCHAR_prepare;

	/*
	 * On DateType depend part (numeric)
	 */
	if (IS_ROMAN(&Num))
	{
		int32		intvalue;
		ErrorSaveContext escontext = {T_ErrorSaveContext};

		/* Round and convert to int */
		intvalue = numeric_int4_safe(value, (Node *) &escontext);
		/* On overflow, just use PG_INT32_MAX; int_to_roman will cope */
		if (escontext.error_occurred)
			intvalue = PG_INT32_MAX;
		numstr = int_to_roman(intvalue);
	}
	else if (IS_EEEE(&Num))
	{
		orgnum = numeric_out_sci(value, Num.post);

		/*
		 * numeric_out_sci() does not emit a sign for positive numbers.  We
		 * need to add a space in this case so that positive and negative
		 * numbers are aligned.  Also must check for NaN/infinity cases, which
		 * we handle the same way as in float8_to_char.
		 */
		if (strcmp(orgnum, "NaN") == 0 ||
			strcmp(orgnum, "Infinity") == 0 ||
			strcmp(orgnum, "-Infinity") == 0)
		{
			/*
			 * Allow 6 characters for the leading sign, the decimal point,
			 * "e", the exponent's sign and two exponent digits.
			 */
			numstr = (char *) palloc(Num.pre + Num.post + 7);
			fill_str(numstr, '#', Num.pre + Num.post + 6);
			*numstr = ' ';
			*(numstr + Num.pre + 1) = '.';
		}
		else if (*orgnum != '-')
		{
			numstr = (char *) palloc(strlen(orgnum) + 2);
			*numstr = ' ';
			strcpy(numstr + 1, orgnum);
		}
		else
		{
			numstr = orgnum;
		}
	}
	else
	{
		size_t		numstr_pre_len;
		Numeric		val = value;
		Numeric		x;

		if (IS_MULTI(&Num))
		{
			Numeric		a = int64_to_numeric(10);
			Numeric		b = int64_to_numeric(Num.multi);

			x = DatumGetNumeric(DirectFunctionCall2(numeric_power,
													NumericGetDatum(a),
													NumericGetDatum(b)));
			val = DatumGetNumeric(DirectFunctionCall2(numeric_mul,
													  NumericGetDatum(value),
													  NumericGetDatum(x)));
			Num.pre += Num.multi;
		}

		x = DatumGetNumeric(DirectFunctionCall2(numeric_round,
												NumericGetDatum(val),
												Int32GetDatum(Num.post)));
		orgnum = DatumGetCString(DirectFunctionCall1(numeric_out,
													 NumericGetDatum(x)));

		if (*orgnum == '-')
		{
			sign = '-';
			numstr = orgnum + 1;
		}
		else
		{
			sign = '+';
			numstr = orgnum;
		}

		if ((p = strchr(numstr, '.')))
			numstr_pre_len = p - numstr;
		else
			numstr_pre_len = strlen(numstr);

		/* needs padding? */
		if (numstr_pre_len < Num.pre)
			out_pre_spaces = Num.pre - numstr_pre_len;
		/* overflowed prefix digit format? */
		else if (numstr_pre_len > Num.pre)
		{
			overflow = true;
			numstr = (char *) palloc(Num.pre + Num.post + 2);
			fill_str(numstr, '#', Num.pre + Num.post + 1);
			*(numstr + Num.pre) = '.';
		}
	}

	NUM_TOCHAR_finish;
	PG_RETURN_TEXT_P(result);
}

/*
 * INT4 to_char()
 */
Datum
int4_to_char(PG_FUNCTION_ARGS)
{
	int32		value = PG_GETARG_INT32(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	NUMDesc		Num;
	FormatNode *format;
	text	   *result;
	bool		shouldFree;
	int			out_pre_spaces = 0,
				sign = 0;
	bool		overflow = false;
	char	   *numstr,
			   *orgnum;

	NUM_TOCHAR_prepare;

	/*
	 * On DateType depend part (int32)
	 */
	if (IS_ROMAN(&Num))
		numstr = int_to_roman(value);
	else if (IS_EEEE(&Num))
	{
		/* we can do it easily because float8 won't lose any precision */
		float8		val = (float8) value;

		orgnum = (char *) psprintf("%+.*e", Num.post, val);

		/*
		 * Swap a leading positive sign for a space.
		 */
		if (*orgnum == '+')
			*orgnum = ' ';

		numstr = orgnum;
	}
	else
	{
		size_t		numstr_pre_len;

		if (IS_MULTI(&Num))
		{
			double		multi = pow((double) 10, (double) Num.multi);

			value = DatumGetInt32(DirectFunctionCall2(int4mul,
													  Int32GetDatum(value),
													  DirectFunctionCall1(dtoi4,
																		  Float8GetDatum(multi))));
			Num.pre += Num.multi;
		}

		orgnum = DatumGetCString(DirectFunctionCall1(int4out,
													 Int32GetDatum(value)));

		if (*orgnum == '-')
		{
			sign = '-';
			orgnum++;
		}
		else
			sign = '+';

		numstr_pre_len = strlen(orgnum);

		/* post-decimal digits?  Pad out with zeros. */
		if (Num.post)
		{
			numstr = (char *) palloc(numstr_pre_len + Num.post + 2);
			strcpy(numstr, orgnum);
			*(numstr + numstr_pre_len) = '.';
			memset(numstr + numstr_pre_len + 1, '0', Num.post);
			*(numstr + numstr_pre_len + Num.post + 1) = '\0';
		}
		else
			numstr = orgnum;

		/* needs padding? */
		if (numstr_pre_len < Num.pre)
			out_pre_spaces = Num.pre - numstr_pre_len;
		/* overflowed prefix digit format? */
		else if (numstr_pre_len > Num.pre)
		{
			overflow = true;
			numstr = (char *) palloc(Num.pre + Num.post + 2);
			fill_str(numstr, '#', Num.pre + Num.post + 1);
			*(numstr + Num.pre) = '.';
		}
	}

	NUM_TOCHAR_finish;
	PG_RETURN_TEXT_P(result);
}

/*
 * INT8 to_char()
 */
Datum
int8_to_char(PG_FUNCTION_ARGS)
{
	int64		value = PG_GETARG_INT64(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	NUMDesc		Num;
	FormatNode *format;
	text	   *result;
	bool		shouldFree;
	int			out_pre_spaces = 0,
				sign = 0;
	bool		overflow = false;
	char	   *numstr,
			   *orgnum;

	NUM_TOCHAR_prepare;

	/*
	 * On DateType depend part (int64)
	 */
	if (IS_ROMAN(&Num))
	{
		int32		intvalue;

		/* On overflow, just use PG_INT32_MAX; int_to_roman will cope */
		if (value <= PG_INT32_MAX && value >= PG_INT32_MIN)
			intvalue = (int32) value;
		else
			intvalue = PG_INT32_MAX;
		numstr = int_to_roman(intvalue);
	}
	else if (IS_EEEE(&Num))
	{
		/* to avoid loss of precision, must go via numeric not float8 */
		orgnum = numeric_out_sci(int64_to_numeric(value),
								 Num.post);

		/*
		 * numeric_out_sci() does not emit a sign for positive numbers.  We
		 * need to add a space in this case so that positive and negative
		 * numbers are aligned.  We don't have to worry about NaN/inf here.
		 */
		if (*orgnum != '-')
		{
			numstr = (char *) palloc(strlen(orgnum) + 2);
			*numstr = ' ';
			strcpy(numstr + 1, orgnum);
		}
		else
		{
			numstr = orgnum;
		}
	}
	else
	{
		size_t		numstr_pre_len;

		if (IS_MULTI(&Num))
		{
			double		multi = pow((double) 10, (double) Num.multi);

			value = DatumGetInt64(DirectFunctionCall2(int8mul,
													  Int64GetDatum(value),
													  DirectFunctionCall1(dtoi8,
																		  Float8GetDatum(multi))));
			Num.pre += Num.multi;
		}

		orgnum = DatumGetCString(DirectFunctionCall1(int8out,
													 Int64GetDatum(value)));

		if (*orgnum == '-')
		{
			sign = '-';
			orgnum++;
		}
		else
			sign = '+';

		numstr_pre_len = strlen(orgnum);

		/* post-decimal digits?  Pad out with zeros. */
		if (Num.post)
		{
			numstr = (char *) palloc(numstr_pre_len + Num.post + 2);
			strcpy(numstr, orgnum);
			*(numstr + numstr_pre_len) = '.';
			memset(numstr + numstr_pre_len + 1, '0', Num.post);
			*(numstr + numstr_pre_len + Num.post + 1) = '\0';
		}
		else
			numstr = orgnum;

		/* needs padding? */
		if (numstr_pre_len < Num.pre)
			out_pre_spaces = Num.pre - numstr_pre_len;
		/* overflowed prefix digit format? */
		else if (numstr_pre_len > Num.pre)
		{
			overflow = true;
			numstr = (char *) palloc(Num.pre + Num.post + 2);
			fill_str(numstr, '#', Num.pre + Num.post + 1);
			*(numstr + Num.pre) = '.';
		}
	}

	NUM_TOCHAR_finish;
	PG_RETURN_TEXT_P(result);
}

/*
 * FLOAT4 to_char()
 */
Datum
float4_to_char(PG_FUNCTION_ARGS)
{
	float4		value = PG_GETARG_FLOAT4(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	NUMDesc		Num;
	FormatNode *format;
	text	   *result;
	bool		shouldFree;
	int			out_pre_spaces = 0,
				sign = 0;
	bool		overflow = false;
	char	   *numstr,
			   *p;

	NUM_TOCHAR_prepare;

	if (IS_ROMAN(&Num))
	{
		int32		intvalue;

		/* See notes in ftoi4() */
		value = rint(value);
		/* On overflow, just use PG_INT32_MAX; int_to_roman will cope */
		if (!isnan(value) && FLOAT4_FITS_IN_INT32(value))
			intvalue = (int32) value;
		else
			intvalue = PG_INT32_MAX;
		numstr = int_to_roman(intvalue);
	}
	else if (IS_EEEE(&Num))
	{
		if (isnan(value) || isinf(value))
		{
			/*
			 * Allow 6 characters for the leading sign, the decimal point,
			 * "e", the exponent's sign and two exponent digits.
			 */
			numstr = (char *) palloc(Num.pre + Num.post + 7);
			fill_str(numstr, '#', Num.pre + Num.post + 6);
			*numstr = ' ';
			*(numstr + Num.pre + 1) = '.';
		}
		else
		{
			numstr = psprintf("%+.*e", Num.post, value);

			/*
			 * Swap a leading positive sign for a space.
			 */
			if (*numstr == '+')
				*numstr = ' ';
		}
	}
	else
	{
		float4		val = value;
		char	   *orgnum;
		size_t		numstr_pre_len;

		if (IS_MULTI(&Num))
		{
			float		multi = pow((double) 10, (double) Num.multi);

			val = value * multi;
			Num.pre += Num.multi;
		}

		orgnum = psprintf("%.0f", fabs(val));
		numstr_pre_len = strlen(orgnum);

		/* adjust post digits to fit max float digits */
		if (numstr_pre_len >= FLT_DIG)
			Num.post = 0;
		else if (numstr_pre_len + Num.post > FLT_DIG)
			Num.post = FLT_DIG - numstr_pre_len;
		orgnum = psprintf("%.*f", Num.post, val);

		if (*orgnum == '-')
		{						/* < 0 */
			sign = '-';
			numstr = orgnum + 1;
		}
		else
		{
			sign = '+';
			numstr = orgnum;
		}

		if ((p = strchr(numstr, '.')))
			numstr_pre_len = p - numstr;
		else
			numstr_pre_len = strlen(numstr);

		/* needs padding? */
		if (numstr_pre_len < Num.pre)
			out_pre_spaces = Num.pre - numstr_pre_len;
		/* overflowed prefix digit format? */
		else if (numstr_pre_len > Num.pre)
		{
			overflow = true;
			numstr = (char *) palloc(Num.pre + Num.post + 2);
			fill_str(numstr, '#', Num.pre + Num.post + 1);
			*(numstr + Num.pre) = '.';
		}
	}

	NUM_TOCHAR_finish;
	PG_RETURN_TEXT_P(result);
}

/*
 * FLOAT8 to_char()
 */
Datum
float8_to_char(PG_FUNCTION_ARGS)
{
	float8		value = PG_GETARG_FLOAT8(0);
	text	   *fmt = PG_GETARG_TEXT_PP(1);
	NUMDesc		Num;
	FormatNode *format;
	text	   *result;
	bool		shouldFree;
	int			out_pre_spaces = 0,
				sign = 0;
	bool		overflow = false;
	char	   *numstr,
			   *p;

	NUM_TOCHAR_prepare;

	if (IS_ROMAN(&Num))
	{
		int32		intvalue;

		/* See notes in dtoi4() */
		value = rint(value);
		/* On overflow, just use PG_INT32_MAX; int_to_roman will cope */
		if (!isnan(value) && FLOAT8_FITS_IN_INT32(value))
			intvalue = (int32) value;
		else
			intvalue = PG_INT32_MAX;
		numstr = int_to_roman(intvalue);
	}
	else if (IS_EEEE(&Num))
	{
		if (isnan(value) || isinf(value))
		{
			/*
			 * Allow 6 characters for the leading sign, the decimal point,
			 * "e", the exponent's sign and two exponent digits.
			 */
			numstr = (char *) palloc(Num.pre + Num.post + 7);
			fill_str(numstr, '#', Num.pre + Num.post + 6);
			*numstr = ' ';
			*(numstr + Num.pre + 1) = '.';
		}
		else
		{
			numstr = psprintf("%+.*e", Num.post, value);

			/*
			 * Swap a leading positive sign for a space.
			 */
			if (*numstr == '+')
				*numstr = ' ';
		}
	}
	else
	{
		float8		val = value;
		char	   *orgnum;
		size_t		numstr_pre_len;

		if (IS_MULTI(&Num))
		{
			double		multi = pow((double) 10, (double) Num.multi);

			val = value * multi;
			Num.pre += Num.multi;
		}

		orgnum = psprintf("%.0f", fabs(val));
		numstr_pre_len = strlen(orgnum);

		/* adjust post digits to fit max double digits */
		if (numstr_pre_len >= DBL_DIG)
			Num.post = 0;
		else if (numstr_pre_len + Num.post > DBL_DIG)
			Num.post = DBL_DIG - numstr_pre_len;
		orgnum = psprintf("%.*f", Num.post, val);

		if (*orgnum == '-')
		{						/* < 0 */
			sign = '-';
			numstr = orgnum + 1;
		}
		else
		{
			sign = '+';
			numstr = orgnum;
		}

		if ((p = strchr(numstr, '.')))
			numstr_pre_len = p - numstr;
		else
			numstr_pre_len = strlen(numstr);

		/* needs padding? */
		if (numstr_pre_len < Num.pre)
			out_pre_spaces = Num.pre - numstr_pre_len;
		/* overflowed prefix digit format? */
		else if (numstr_pre_len > Num.pre)
		{
			overflow = true;
			numstr = (char *) palloc(Num.pre + Num.post + 2);
			fill_str(numstr, '#', Num.pre + Num.post + 1);
			*(numstr + Num.pre) = '.';
		}
	}

	NUM_TOCHAR_finish;
	PG_RETURN_TEXT_P(result);
}
