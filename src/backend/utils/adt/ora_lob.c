/*-------------------------------------------------------------------------
 *
 * ora_lob.c
 *	  Writing to LOBs that are in a table, through references to them
 *
 * In Oracle a program gets the locator of a LOB with SELECT ... FOR UPDATE or
 * INSERT ... RETURNING, and what it writes through the locator changes the
 * table.  Here CLOB and BLOB are domains over text and bytea, and a query
 * returns values.  To write to the table, a program also needs a reference,
 * which says where the value comes from: a column of a certain version of a
 * row.  The server makes it along with the result of the query, see
 * transformTopLevelStmt().  PL/iSQL keeps references with its variables, and a
 * client can ask for them and pass them to the functions in this file.
 *
 * Writes don't change the table at once, as this would store the whole value
 * again each time.  They go to a copy in memory, one for each LOB, whichever
 * reference they come through.  The copies are written before the next
 * statement that could see the difference takes its snapshot, and before the
 * transaction commits.
 *
 * A LOB is written with an ordinary UPDATE that goes through the rewriter, the
 * planner and the executor.  So everything that applies to an UPDATE of this
 * column by this user does so here: privileges, row-level security,
 * constraints, generated columns, indexes, and logical replication.  The
 * exception are triggers, which don't fire in Oracle either.
 *
 * Security: a reference doesn't give any right.  Before the first write to a
 * LOB we check as the current user that the user may read and update it, and
 * the UPDATE checks it again.  To read through a reference, one has to be the
 * user that got it, and with it the value.  If another user has written to the
 * LOB since, we check again.  The signature keeps others from
 * making references to versions that they haven't seen.  As the UPDATE can run
 * functions of the table's owner or others, it must not run as anybody but the
 * user who wrote, or with settings that somebody else made.  So the copies are
 * written out whenever the user changes, see fmgr_security_definer().
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/backend/utils/adt/ora_lob.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/autonomous.h"
#include "access/detoast.h"
#include "access/heapam.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_trigger.h"
#include "catalog/pg_type.h"
#include "commands/trigger.h"
#include "common/cryptohash.h"
#include "common/hashfn.h"
#include "common/hmac.h"
#include "common/sha2.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "funcapi.h"
#include "lib/ilist.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/prs2lock.h"
#include "rewrite/rewriteHandler.h"
#include "rewrite/rewriteManip.h"
#include "storage/proc.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/ora_errnum.h"
#include "utils/ora_lob.h"
#include "utils/rel.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "varatt.h"

/* error numbers of Oracle */
#define ORAERR_SNAPSHOT_TOO_OLD	(-1555)
#define ORAERR_INVALID_ARGVAL	(-21560)
#define ORAERR_INVALID_LOCATOR	(-22275)
#define ORAERR_CUT_PAIR			(-22831)
#define ORAERR_NOT_LOCKED		(-22920)
#define ORAERR_LOB_REPLACED		(-22922)
#define ORAERR_ACCESS_ERROR		(-22925)
#define ORAERR_OLD_TRANSACTION	(-22990)
#define ORAERR_TRIM_LENGTH		(-22926)

#define LOB_MAX_SIZE	((int64) (MaxAllocSize - VARHDRSZ))

/*
 * The content of a LOB in memory.  It is a list of chunks, so that a write
 * doesn't move the rest, and that it's cheap to keep an old state for the case
 * that a subtransaction is rolled back: the chunks are shared.  A character is
 * never split between two chunks.
 *
 * A chunk is filled up to LOB_CHUNK_FILL.  The rest is for characters that are
 * replaced by longer ones.
 */
#define LOB_CHUNK_SIZE	(8192 - 16)
#define LOB_CHUNK_FILL	8000

typedef struct LobChunk
{
	int			refs;
	int			len;
	int			nchars;
	int			nunits;			/* of UTF-16 */
	char		data[LOB_CHUNK_SIZE];
} LobChunk;

typedef struct LobContent
{
	bool		is_clob;
	LobChunk  **chunks;
	int			nchunks;
	int			maxchunks;
	int64		len;
	int64		nchars;
	int64		nunits;
} LobContent;

/*
 * The state of a LOB as of a level of subtransactions.  The states of the
 * outer levels are linked, as long as they can be different.
 */
typedef struct LobState
{
	int			nestlevel;
	Oid			queryrel;		/* as in OraLobRef */
	Oid			relid;
	AttrNumber	queryattno;
	AttrNumber	attno;
	Oid			userid;			/* whose rights were checked */
	ItemPointerData tid;		/* version of the row that has the LOB */
	TransactionId xmin;
	uint64		version;		/* changes with each write */
	uint64		stored_version; /* the one that is in the table */
	bool		loaded;			/* do we have the content? */
	bool		pending;		/* has it been changed since it was stored? */
	LobContent	content;
	struct LobState *outer;
} LobState;

typedef struct LobEntry
{
	dlist_node	node;			/* in lob_entries, last written is last */
	Oid			typid;
	int			storing;		/* nesting level of the UPDATE, or 0 */
	LobState	state;
} LobEntry;

/*
 * All versions of rows that LOBs were written to, or that we stored.  This is
 * how we find the copy of a LOB, and how we tell our own changes of the column
 * from others.
 */
typedef struct LobVersionKey
{
	Oid			relid;
	TransactionId xmin;
	ItemPointerData tid;
	AttrNumber	attno;
} LobVersionKey;

typedef struct LobVersion
{
	LobVersionKey key;
	uint64		version;
	LobEntry   *entry;			/* if it's the version of entry->state */
} LobVersion;

/* References of clients that wrote, by their number */
typedef struct LobWriter
{
	uint64		id;
	uint64		version;		/* after its last write */
	uint64		first_version;	/* after its first write */
	ItemPointerData tid;
	TransactionId xmin;
	Oid			userid;
} LobWriter;

/* GUCs */
bool		ora_lob_references = false;
int			ora_lob_write_buffers = 65536;

int			ora_lob_pending = 0;
OraLobRollback ora_lob_rollback = {0};
OraLobBuffer *ora_lob_buffer = NULL;

/* All of these are for the current transaction */
static MemoryContext lob_context = NULL;
static dlist_head lob_entries;
static HTAB *lob_versions = NULL;
static HTAB *lob_writers = NULL;
static uint64 lob_last_version = 0;
static uint64 *lob_start_versions = NULL;	/* lob_last_version at the start of
											 * each subtransaction */
static int	lob_start_levels = 0;
static LocalTransactionId lob_lxid = InvalidLocalTransactionId;

/* Number of the last reference in this session */
static uint64 lob_last_id = 0;
static int64 lob_memory = 0;	/* of the chunks */

static void lob_xact_callback(XactEvent event, void *arg);
static void lob_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
								 SubTransactionId parentSubid, void *arg);
static void store_lob(LobEntry *entry);

static pg_noreturn void
invalid_argument(const char *name)
{
	ereport(ERROR,
			(ora_errcode(-(ORAERR_INVALID_ARGVAL)),
			 errmsg("argument \"%s\" is null, invalid, or out of range", name)));
}

static pg_noreturn void
lob_replaced(const char *detail)
{
	ereport(ERROR,
			(ora_errcode(-(ORAERR_LOB_REPLACED)),
			 errmsg("the LOB of this reference no longer exists"),
			 errdetail_internal("%s", detail)));
}

/* ----------------------------------------------------------------
 *		Content
 * ----------------------------------------------------------------
 */

static void
count_characters(const char *data, int len, bool is_clob, int *nchars, int *nunits)
{
	if (!is_clob || pg_database_encoding_max_length() == 1)
		*nchars = *nunits = len;
	else if (GetDatabaseEncoding() == PG_UTF8)
	{
		int			chars = 0;
		int			pairs = 0;

		for (int i = 0; i < len; i++)
		{
			unsigned char c = data[i];

			chars += (c & 0xC0) != 0x80;
			pairs += c >= 0xF0;
		}
		*nchars = chars;
		*nunits = chars + pairs;
	}
	else
		*nchars = *nunits = pg_mbstrlen_with_len(data, len);
}

static int64
content_length(const LobContent *content, OraLobUnit unit)
{
	return unit == ORA_LOB_BYTES ? content->len :
		unit == ORA_LOB_CHARS ? content->nchars : content->nunits;
}

static int
chunk_length(const LobChunk *chunk, OraLobUnit unit)
{
	return unit == ORA_LOB_BYTES ? chunk->len :
		unit == ORA_LOB_CHARS ? chunk->nchars : chunk->nunits;
}

static void
release_chunk(LobChunk *chunk)
{
	if (--chunk->refs == 0)
	{
		lob_memory -= sizeof(LobChunk);
		pfree(chunk);
	}
}

static void
content_init(LobContent *content, bool is_clob)
{
	memset(content, 0, sizeof(LobContent));
	content->is_clob = is_clob;
}

static void
content_free(LobContent *content)
{
	for (int i = 0; i < content->nchunks; i++)
		release_chunk(content->chunks[i]);
	if (content->chunks != NULL)
		pfree(content->chunks);
	content_init(content, content->is_clob);
}

static void
content_copy(LobContent *dst, const LobContent *src)
{
	*dst = *src;
	dst->maxchunks = src->nchunks;
	dst->chunks = NULL;
	if (src->nchunks > 0)
	{
		dst->chunks = MemoryContextAllocHuge(lob_context, src->nchunks * sizeof(LobChunk *));
		memcpy(dst->chunks, src->chunks, src->nchunks * sizeof(LobChunk *));
		for (int i = 0; i < src->nchunks; i++)
			src->chunks[i]->refs++;
	}
}

static LobChunk *
add_chunk(LobContent *content)
{
	LobChunk   *chunk;

	if (content->nchunks == content->maxchunks)
	{
		int			n = Max(8, content->maxchunks * 2);

		if (content->chunks == NULL)
			content->chunks = MemoryContextAllocHuge(lob_context, n * sizeof(LobChunk *));
		else
			content->chunks = repalloc_huge(content->chunks, n * sizeof(LobChunk *));
		content->maxchunks = n;
	}
	chunk = MemoryContextAlloc(lob_context, sizeof(LobChunk));
	chunk->refs = 1;
	chunk->len = chunk->nchars = chunk->nunits = 0;
	lob_memory += sizeof(LobChunk);
	content->chunks[content->nchunks++] = chunk;
	return chunk;
}

static void
content_append(LobContent *content, const char *data, int64 len)
{
	if (content->len + len > LOB_MAX_SIZE)
		ereport(ERROR,
				(ora_errcode(-(ORAERR_ACCESS_ERROR)),
				 errmsg("operation would exceed maximum size allowed for a LOB"),
				 errdetail("The maximum is %" PRId64 " bytes.", LOB_MAX_SIZE)));

	while (len > 0)
	{
		LobChunk   *chunk = content->nchunks > 0 ? content->chunks[content->nchunks - 1] : NULL;
		int			n;
		int			nchars;
		int			nunits;

		CHECK_FOR_INTERRUPTS();

		if (chunk == NULL || chunk->len > LOB_CHUNK_FILL - MAX_MULTIBYTE_CHAR_LEN)
			chunk = add_chunk(content);
		else if (chunk->refs > 1)
		{
			/* others have it too, so get our own */
			LobChunk   *copy;

			content->nchunks--;
			copy = add_chunk(content);
			memcpy(copy->data, chunk->data, chunk->len);
			copy->len = chunk->len;
			copy->nchars = chunk->nchars;
			copy->nunits = chunk->nunits;
			release_chunk(chunk);
			chunk = copy;
		}

		n = Min(len, LOB_CHUNK_FILL - chunk->len);
		if (n < len && content->is_clob)
			n = pg_mbcliplen(data, n + 1, n);
		if (n == 0)
			elog(ERROR, "invalid character in LOB");
		memcpy(chunk->data + chunk->len, data, n);
		count_characters(data, n, content->is_clob, &nchars, &nunits);
		chunk->len += n;
		chunk->nchars += nchars;
		chunk->nunits += nunits;
		content->len += n;
		content->nchars += nchars;
		content->nunits += nunits;
		data += n;
		len -= n;
	}
}

/* Append blanks to a CLOB or zeros to a BLOB */
/* Change the whole content, but keep the chunks at the start that are the same */
static void
content_set(LobContent *content, const char *data, int64 len)
{
	int64		pos = 0;
	int			same = 0;

	while (same < content->nchunks &&
		   content->chunks[same]->len <= len - pos &&
		   memcmp(content->chunks[same]->data, data + pos, content->chunks[same]->len) == 0)
		pos += content->chunks[same++]->len;

	while (content->nchunks > same)
	{
		LobChunk   *chunk = content->chunks[--content->nchunks];

		content->len -= chunk->len;
		content->nchars -= chunk->nchars;
		content->nunits -= chunk->nunits;
		release_chunk(chunk);
	}
	content_append(content, data + pos, len - pos);
}

static void
content_pad(LobContent *content, int64 amount)
{
	char		buf[1024];

	if (content->len + amount > LOB_MAX_SIZE)
		amount = LOB_MAX_SIZE + 1 - content->len;	/* fails soon */
	memset(buf, content->is_clob ? ' ' : 0, sizeof(buf));
	while (amount > 0)
	{
		int			n = Min(amount, sizeof(buf));

		content_append(content, buf, n);
		amount -= n;
	}
}

/*
 * Find the chunk and the byte in it where a position is.  The end of the
 * content is the end of the last chunk.
 */
static void
content_locate(const LobContent *content, int64 pos, OraLobUnit unit,
			   int *chunkno, int *offset)
{
	LobChunk   *chunk;
	int64		total = content_length(content, unit);
	int			i;
	int			off;

	Assert(pos >= 0 && pos <= total);
	if (content->nchunks == 0)
	{
		*chunkno = *offset = 0;
		return;
	}

	/* most writes are near the end */
	if (pos > total / 2)
	{
		for (i = content->nchunks - 1; i > 0; i--)
		{
			total -= chunk_length(content->chunks[i], unit);
			if (pos >= total)
				break;
		}
		if (i == 0)
			total = 0;
		pos -= total;
	}
	else
	{
		for (i = 0; i < content->nchunks - 1; i++)
		{
			int			n = chunk_length(content->chunks[i], unit);

			if (pos < n)
				break;
			pos -= n;
		}
	}

	chunk = content->chunks[i];
	if (chunk_length(chunk, unit) == chunk->len)
		off = pos;
	else
	{
		for (off = 0; pos > 0; pos--)
		{
			int			n = pg_mblen_range(chunk->data + off, chunk->data + chunk->len);

			/* a character of four bytes is two units of UTF-16 */
			if (unit == ORA_LOB_UTF16 && n == 4 && GetDatabaseEncoding() == PG_UTF8 &&
				--pos == 0)
				ereport(ERROR,
						(ora_errcode(-(ORAERR_CUT_PAIR)),
						 errmsg("offset or amount is in the middle of a character"),
						 errdetail("The character is a surrogate pair in UTF-16.")));
			off += n;
		}
	}
	*chunkno = i;
	*offset = off;
}

/*
 * Replace "amount" units at a position, which both have to be inside the
 * content, by the data.
 */
static void
content_replace(LobContent *content, int64 pos, int64 amount, OraLobUnit unit,
				const char *data, int64 len)
{
	LobContent	part;
	int			first;
	int			first_offset;
	int			last;
	int			last_offset;
	int			nold;
	int			nmore;

	if (pos == content_length(content, unit))
	{
		content_append(content, data, len);
		return;
	}

	content_locate(content, pos, unit, &first, &first_offset);
	content_locate(content, pos + amount, unit, &last, &last_offset);

	content_init(&part, content->is_clob);
	content_append(&part, content->chunks[first]->data, first_offset);
	if (part.nchunks == 1 && first == last &&
		content->chunks[first]->len - (last_offset - first_offset) + len <= LOB_CHUNK_SIZE)
	{
		/* it fits into one chunk */
		LobChunk   *chunk = part.chunks[0];
		int			rest = content->chunks[last]->len - last_offset;

		if (len > 0)
			memcpy(chunk->data + chunk->len, data, len);
		memcpy(chunk->data + chunk->len + len, content->chunks[last]->data + last_offset, rest);
		chunk->len += len + rest;
		count_characters(chunk->data, chunk->len, content->is_clob,
						 &chunk->nchars, &chunk->nunits);
		part.len = chunk->len;
		part.nchars = chunk->nchars;
		part.nunits = chunk->nunits;
	}
	else
	{
		content_append(&part, data, len);
		content_append(&part, content->chunks[last]->data + last_offset,
					   content->chunks[last]->len - last_offset);
	}

	/* now put the new chunks in the place of the old ones */
	nold = last - first + 1;
	nmore = part.nchunks - nold;
	for (int i = first; i <= last; i++)
	{
		content->len -= content->chunks[i]->len;
		content->nchars -= content->chunks[i]->nchars;
		content->nunits -= content->chunks[i]->nunits;
	}
	if (content->len + part.len > LOB_MAX_SIZE)
		ereport(ERROR,
				(ora_errcode(-(ORAERR_ACCESS_ERROR)),
				 errmsg("operation would exceed maximum size allowed for a LOB"),
				 errdetail("The maximum is %" PRId64 " bytes.", LOB_MAX_SIZE)));
	if (content->nchunks + nmore > content->maxchunks)
	{
		content->maxchunks = Max(content->nchunks + nmore, content->maxchunks * 2);
		content->chunks = repalloc_huge(content->chunks,
										content->maxchunks * sizeof(LobChunk *));
	}
	for (int i = first; i <= last; i++)
		release_chunk(content->chunks[i]);
	memmove(content->chunks + last + 1 + nmore, content->chunks + last + 1,
			(content->nchunks - last - 1) * sizeof(LobChunk *));
	if (part.nchunks > 0)
		memcpy(content->chunks + first, part.chunks, part.nchunks * sizeof(LobChunk *));
	content->nchunks += nmore;
	content->len += part.len;
	content->nchars += part.nchars;
	content->nunits += part.nunits;
	if (part.chunks != NULL)
		pfree(part.chunks);
}

/* Get a part of the content, both values have to be inside */
static varlena *
content_get(const LobContent *content, int64 pos, int64 amount, OraLobUnit unit)
{
	varlena    *result;
	int			first;
	int			first_offset;
	int			last;
	int			last_offset;
	int64		len;
	char	   *p;

	if (amount == 0 || content->nchunks == 0)
	{
		result = palloc(VARHDRSZ);
		SET_VARSIZE(result, VARHDRSZ);
		return result;
	}
	content_locate(content, pos, unit, &first, &first_offset);
	content_locate(content, pos + amount, unit, &last, &last_offset);

	len = last_offset - first_offset;
	for (int i = first; i < last; i++)
		len += content->chunks[i]->len;
	result = palloc(len + VARHDRSZ);
	SET_VARSIZE(result, len + VARHDRSZ);
	p = VARDATA(result);
	for (int i = first; i <= last; i++)
	{
		int			from = i == first ? first_offset : 0;
		int			to = i == last ? last_offset : content->chunks[i]->len;

		memcpy(p, content->chunks[i]->data + from, to - from);
		p += to - from;
	}
	return result;
}

static varlena *
content_get_all(const LobContent *content)
{
	return content_get(content, 0, content->len, ORA_LOB_BYTES);
}

/* ----------------------------------------------------------------
 *		References
 * ----------------------------------------------------------------
 */

bool
OraTypeIsLob(Oid typid, bool *is_clob)
{
	if (is_clob != NULL)
		*is_clob = typid != BLOBOID;
	return typid == CLOBOID || typid == BLOBOID || typid == NCLOBOID;
}

/*
 * Is this a LOB, or an object or a collection that can contain one?
 */
bool
OraTypeHasLob(Oid typid)
{
	Oid			basetype;
	Oid			elemtype;
	bool		result = false;

	check_stack_depth();
	if (OraTypeIsLob(typid, NULL))
		return true;
	basetype = getBaseType(typid);
	elemtype = get_element_type(basetype);
	if (OidIsValid(elemtype))
		return OraTypeHasLob(elemtype);
	if (basetype != RECORDOID && type_is_rowtype(basetype))
	{
		TupleDesc	tupdesc = lookup_rowtype_tupdesc_noerror(basetype, -1, true);

		for (int i = 0; tupdesc != NULL && i < tupdesc->natts && !result; i++)
		{
			if (!TupleDescAttr(tupdesc, i)->attisdropped)
				result = OraTypeHasLob(TupleDescAttr(tupdesc, i)->atttypid);
		}
		if (tupdesc != NULL)
			ReleaseTupleDesc(tupdesc);
	}
	return result;
}

static void
compute_signature(const OraLobRef *ref, uint8 *signature)
{
	static bool have_key = false;
	static uint8 key[32];
	uint8		digest[PG_SHA256_DIGEST_LENGTH];
	pg_hmac_ctx *ctx;

	if (!have_key)
	{
		if (!pg_strong_random(key, sizeof(key)))
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("could not generate random values")));
		have_key = true;
	}

	ctx = pg_hmac_create(PG_SHA256);
	if (ctx == NULL ||
		pg_hmac_init(ctx, key, sizeof(key)) < 0 ||
		pg_hmac_update(ctx, (const uint8 *) ref, offsetof(OraLobRef, signature)) < 0 ||
		pg_hmac_final(ctx, digest, sizeof(digest)) < 0)
		elog(ERROR, "could not sign LOB reference: %s", pg_hmac_error(ctx));
	pg_hmac_free(ctx);
	StaticAssertStmt(sizeof(digest) >= ORA_LOB_SIGNATURE_LEN, "digest is too short");
	memcpy(signature, digest, ORA_LOB_SIGNATURE_LEN);
}

static bool
is_signed(const OraLobRef *ref)
{
	uint8		signature[ORA_LOB_SIGNATURE_LEN];

	if (ref->format != ORA_LOB_REF_FORMAT)
		return false;
	compute_signature(ref, signature);
	return timingsafe_bcmp(signature, ref->signature, ORA_LOB_SIGNATURE_LEN) == 0;
}

typedef struct MakeRefState
{
	Oid			queryrel;
	AttrNumber	queryattno;
	bool		is_clob;
	Oid			relid;
	AttrNumber	attno;
	uint32		relfilenumber;
} MakeRefState;

/*
 * ora_lob_make_ref(queryrel, queryattno, value, tableoid, ctid, xmin)
 *
 * The parser puts calls of this function into queries.  Nobody else may call
 * it, because whoever has a reference can read this version of the row.
 */
Datum
ora_lob_make_ref(PG_FUNCTION_ARGS)
{
	Oid			queryrel = PG_GETARG_OID(0);
	AttrNumber	queryattno = PG_GETARG_INT16(1);
	Oid			relid = PG_GETARG_OID(3);
	MakeRefState *state = fcinfo->flinfo->fn_extra;
	OraLobRef  *ref;

	if (fcinfo->flinfo->fn_expr == NULL || !IsA(fcinfo->flinfo->fn_expr, FuncExpr) ||
		((FuncExpr *) fcinfo->flinfo->fn_expr)->funcformat != COERCE_IMPLICIT_CAST)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("function %s cannot be called directly", "ora_lob_make_ref")));

	if (state == NULL)
	{
		state = MemoryContextAllocZero(fcinfo->flinfo->fn_mcxt, sizeof(MakeRefState));
		state->queryrel = queryrel;
		state->queryattno = queryattno;
		if (!OraTypeIsLob(get_atttype(queryrel, queryattno), &state->is_clob))
			elog(ERROR, "column %d of relation %u is not a LOB", queryattno, queryrel);
		fcinfo->flinfo->fn_extra = state;
	}
	if (state->relid != relid)
	{
		Relation	rel = relation_open(relid, NoLock);

		/* in a partition the column can have another number */
		state->attno = relid == queryrel ? queryattno :
			get_attnum(relid, get_attname(queryrel, queryattno, false));
		state->relfilenumber = rel->rd_locator.relNumber;
		state->relid = relid;
		relation_close(rel, NoLock);
	}

	ref = palloc0(sizeof(OraLobRef));
	ref->id = ++lob_last_id;
	ref->lxid = MyLocalTransactionId;
	ref->queryrel = queryrel;
	ref->relid = relid;
	ref->relfilenumber = state->relfilenumber;
	ref->xmin = PG_GETARG_TRANSACTIONID(5);

	/*
	 * Whoever reads the result.  A cursor that was opened in a routine with
	 * owner's rights runs as the owner of that, but the rows go to its caller.
	 */
	ref->userid = GetOuterUserId();
	ref->tid = *(ItemPointer) PG_GETARG_POINTER(4);
	ref->queryattno = queryattno;
	ref->attno = state->attno;
	ref->is_clob = state->is_clob;
	ref->format = ORA_LOB_REF_FORMAT;
	compute_signature(ref, ref->signature);
	PG_RETURN_POINTER(ref);
}

Datum
ora_lob_ref_in(PG_FUNCTION_ARGS)
{
	char	   *str = PG_GETARG_CSTRING(0);
	OraLobRef  *ref = palloc(sizeof(OraLobRef));

	if (strlen(str) != 2 * sizeof(OraLobRef))
		ereturn(fcinfo->context, (Datum) 0,
				(errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
				 errmsg("invalid input syntax for type %s: \"%s\"", "ora_lob_ref", str)));
	if (hex_decode_safe(str, strlen(str), (char *) ref, fcinfo->context) != sizeof(OraLobRef))
		PG_RETURN_NULL();
	PG_RETURN_POINTER(ref);
}

Datum
ora_lob_ref_out(PG_FUNCTION_ARGS)
{
	char	   *result = palloc(2 * sizeof(OraLobRef) + 1);

	hex_encode(PG_GETARG_POINTER(0), sizeof(OraLobRef), result);
	result[2 * sizeof(OraLobRef)] = '\0';
	PG_RETURN_CSTRING(result);
}

Datum
ora_lob_ref_recv(PG_FUNCTION_ARGS)
{
	StringInfo	buf = (StringInfo) PG_GETARG_POINTER(0);
	OraLobRef  *ref = palloc(sizeof(OraLobRef));

	pq_copymsgbytes(buf, ref, sizeof(OraLobRef));
	PG_RETURN_POINTER(ref);
}

Datum
ora_lob_ref_send(PG_FUNCTION_ARGS)
{
	StringInfoData buf;

	pq_begintypsend(&buf);
	pq_sendbytes(&buf, PG_GETARG_POINTER(0), sizeof(OraLobRef));
	PG_RETURN_BYTEA_P(pq_endtypsend(&buf));
}

/* ----------------------------------------------------------------
 *		LOBs of the transaction
 * ----------------------------------------------------------------
 */

static void
lob_init(void)
{
	static bool registered = false;
	HASHCTL		ctl;

	if (lob_context != NULL)
		return;

	if (!registered)
	{
		RegisterXactCallback(lob_xact_callback, NULL);
		RegisterSubXactCallback(lob_subxact_callback, NULL);
		registered = true;
	}

	dlist_init(&lob_entries);
	lob_memory = 0;
	lob_last_version = 0;
	lob_lxid = MyLocalTransactionId;
	ora_lob_pending = 0;
	lob_versions = lob_writers = NULL;
	lob_context = AllocSetContextCreate(TopTransactionContext, "LOB writes",
										ALLOCSET_DEFAULT_SIZES);
	lob_start_levels = GetCurrentTransactionNestLevel() + 8;
	lob_start_versions = MemoryContextAllocZero(lob_context,
												lob_start_levels * sizeof(uint64));
	ctl.keysize = sizeof(LobVersionKey);
	ctl.entrysize = sizeof(LobVersion);
	ctl.hcxt = lob_context;
	lob_versions = hash_create("LOB versions", 64, &ctl,
							   HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	ctl.keysize = sizeof(uint64);
	ctl.entrysize = sizeof(LobWriter);
	lob_writers = hash_create("LOB references that wrote", 64, &ctl,
							  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

static LobVersion *
lookup_version(Oid relid, AttrNumber attno, const ItemPointerData *tid,
			   TransactionId xmin, bool create)
{
	LobVersionKey key;
	LobVersion *result;
	bool		found;

	if (lob_versions == NULL)
		return NULL;
	memset(&key, 0, sizeof(key));
	key.relid = relid;
	key.attno = attno;
	key.tid = *tid;
	key.xmin = xmin;
	result = hash_search(lob_versions, &key, create ? HASH_ENTER : HASH_FIND, &found);
	if (create && !found)
	{
		result->version = 0;
		result->entry = NULL;
	}
	return result;
}

/* Say that the entry has the LOB of this version of the row, or none has */
static void
set_version_entry(LobEntry *entry, bool set)
{
	LobVersion *version = lookup_version(entry->state.relid, entry->state.attno, &entry->state.tid,
										 entry->state.xmin, set);

	if (set)
	{
		version->entry = entry;
		version->version = entry->state.stored_version;
	}
	else if (version != NULL && version->entry == entry)
		version->entry = NULL;
}

/*
 * Before the state of an entry changes: keep the old one if it's from an outer
 * transaction.
 */
static void
save_state(LobEntry *entry)
{
	int			nestlevel = GetCurrentTransactionNestLevel();
	LobState   *outer;

	if (entry->state.nestlevel == nestlevel)
		return;
	Assert(entry->state.nestlevel < nestlevel);
	outer = MemoryContextAlloc(lob_context, sizeof(LobState));
	*outer = entry->state;
	content_copy(&outer->content, &entry->state.content);
	entry->state.outer = outer;
	entry->state.nestlevel = nestlevel;
}

static void
free_state(LobState *state)
{
	content_free(&state->content);
	if (state->pending)
		ora_lob_pending--;
}

static void
delete_entry(LobEntry *entry)
{
	set_version_entry(entry, false);
	free_state(&entry->state);
	while (entry->state.outer != NULL)
	{
		LobState   *outer = entry->state.outer;

		entry->state.outer = outer->outer;
		content_free(&outer->content);
		pfree(outer);
	}
	dlist_delete(&entry->node);
	pfree(entry);
}

/* Note that all writes after the given one were rolled back */
static void
note_rollback(uint64 version)
{
	if (lob_last_version == version)
		return;
	if (ora_lob_rollback.from == 0)
	{
		ora_lob_rollback.from = version + 1;
		ora_lob_rollback.lxid = lob_lxid;
	}
	else if (ora_lob_rollback.lxid == lob_lxid)
		ora_lob_rollback.from = Min(ora_lob_rollback.from, version + 1);
}

static void
lob_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_ABORT:
			if (lob_context != NULL)
				note_rollback(0);
			pg_fallthrough;
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PARALLEL_ABORT:
		case XACT_EVENT_PREPARE:
			/* the memory goes away with TopTransactionContext */
			lob_context = NULL;
			lob_versions = lob_writers = NULL;
			ora_lob_pending = 0;
			lob_memory = 0;
			break;
		default:
			break;
	}
}

static void
lob_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
					 SubTransactionId parentSubid, void *arg)
{
	int			nestlevel = GetCurrentTransactionNestLevel();
	dlist_mutable_iter iter;

	if (lob_context == NULL)
		return;
	if (event == SUBXACT_EVENT_START_SUB)
	{
		if (nestlevel >= lob_start_levels)
		{
			lob_start_versions = repalloc0_array(lob_start_versions, uint64,
												 lob_start_levels, nestlevel * 2);
			lob_start_levels = nestlevel * 2;
		}
		lob_start_versions[nestlevel] = lob_last_version;
		return;
	}
	if (event == SUBXACT_EVENT_ABORT_SUB)
		note_rollback(lob_start_versions[nestlevel]);
	else if (event != SUBXACT_EVENT_COMMIT_SUB)
		return;

	dlist_foreach_modify(iter, &lob_entries)
	{
		LobEntry   *entry = dlist_container(LobEntry, node, iter.cur);
		LobState   *outer = entry->state.outer;

		if (event == SUBXACT_EVENT_ABORT_SUB && entry->storing >= nestlevel)
			entry->storing = 0;
		if (entry->state.nestlevel < nestlevel)
			continue;

		if (event == SUBXACT_EVENT_COMMIT_SUB)
		{
			entry->state.nestlevel = nestlevel - 1;
			if (outer != NULL && outer->nestlevel == nestlevel - 1)
			{
				entry->state.outer = outer->outer;
				content_free(&outer->content);
				pfree(outer);
			}
		}
		else if (outer == NULL)
			delete_entry(entry);
		else
		{
			set_version_entry(entry, false);
			free_state(&entry->state);
			entry->state = *outer;
			pfree(outer);
			if (entry->state.pending)
				ora_lob_pending++;
			set_version_entry(entry, true);
		}
	}
}

/*
 * Has a LOB been written to since the current subtransaction started?
 */
bool
OraLobChangedInSubXact(void)
{
	return lob_context != NULL &&
		lob_last_version != lob_start_versions[GetCurrentTransactionNestLevel()];
}

/*
 * Keep the memory in the limit.  "keep" is the LOB in use.
 */
static void
limit_memory(LobEntry *keep)
{
	int64		limit = (int64) ora_lob_write_buffers * 1024;
	dlist_mutable_iter iter;

	if (lob_memory <= limit)
		return;

	/* first those that are stored already, then store others */
	for (int pass = 0; pass < 2; pass++)
	{
		dlist_foreach_modify(iter, &lob_entries)
		{
			LobEntry   *entry = dlist_container(LobEntry, node, iter.cur);

			if (lob_memory <= limit)
				return;
			if (entry == keep || entry->storing != 0 || entry->state.content.nchunks == 0)
				continue;
			if (entry->state.pending)
			{
				if (pass == 0)
					continue;
				store_lob(entry);

				/*
				 * Functions that this ran could have changed the list, so
				 * start again.  This ends, as there is one less to store.
				 */
				if (entry->state.outer == NULL)
					delete_entry(entry);
				else
				{
					content_free(&entry->state.content);
					entry->state.loaded = false;
				}
				limit_memory(keep);
				return;
			}
			if (entry->state.outer == NULL)
				delete_entry(entry);
			else
			{
				content_free(&entry->state.content);
				entry->state.loaded = false;
			}
		}
	}
}

/* ----------------------------------------------------------------
 *		Access to the table
 * ----------------------------------------------------------------
 */

/* Receives the only row of a query: a value, or the new place of the row */
typedef struct LobReceiver
{
	DestReceiver pub;
	bool		is_update;
	uint64		nrows;
	MemoryContext context;		/* for the value */
	varlena    *value;
	Oid			relid;
	ItemPointerData tid;
	TransactionId xmin;
} LobReceiver;

static bool
lob_receive(TupleTableSlot *slot, DestReceiver *self)
{
	LobReceiver *receiver = (LobReceiver *) self;
	bool		isnull;
	Datum		value;

	receiver->nrows++;
	value = slot_getattr(slot, 1, &isnull);
	if (receiver->is_update)
	{
		receiver->relid = DatumGetObjectId(value);
		receiver->tid = *(ItemPointer) DatumGetPointer(slot_getattr(slot, 2, &isnull));
		receiver->xmin = DatumGetTransactionId(slot_getattr(slot, 3, &isnull));
	}
	else if (!isnull)
	{
		MemoryContext oldcontext = MemoryContextSwitchTo(receiver->context);

		receiver->value = PG_DETOAST_DATUM_COPY(value);
		MemoryContextSwitchTo(oldcontext);
	}
	return true;
}

static void
lob_startup(DestReceiver *self, int operation, TupleDesc typeinfo)
{
}

static void
lob_noop(DestReceiver *self)
{
}

static Node *
column_ref(const char *name)
{
	ColumnRef  *ref = makeNode(ColumnRef);

	ref->fields = list_make1(makeString(pstrdup(name)));
	ref->location = -1;
	return (Node *) ref;
}

static Node *
equals_param(const char *column, int number)
{
	ParamRef   *param = makeNode(ParamRef);

	param->number = number;
	param->location = -1;
	return (Node *) makeA_Expr(AEXPR_OP,
							   list_make2(makeString("pg_catalog"), makeString("=")),
							   column_ref(column), (Node *) param, -1);
}

static ResTarget *
res_target(Node *value)
{
	ResTarget  *target = makeNode(ResTarget);

	target->val = value;
	target->location = -1;
	return target;
}

static void
lob_error_callback(void *arg)
{
	LobEntry   *entry = arg;

	errcontext("LOB in column \"%s\" of table \"%s\"",
			   get_attname(entry->state.queryrel, entry->state.queryattno, true),
			   get_rel_name(entry->state.queryrel));
}

/*
 * Run a statement for the version of the row that the entry has:
 *
 * LOB_SELECT: SELECT lob FROM table WHERE ctid = $1
 * LOB_LOCK:   SELECT lob FROM table WHERE ctid = $1 FOR NO KEY UPDATE
 * LOB_UPDATE: UPDATE table SET lob = $3 WHERE ctid = $1 RETURNING tableoid, ctid, xmin
 *
 * LOB_LOCK is to get the value and to find out whether the user has the rights
 * for both.  LOB_FIND and LOB_TRY_LOCK are the same as LOB_SELECT and LOB_LOCK,
 * but it's no error if there is no such row for the user.
 */
typedef enum LobStatement
{
	LOB_SELECT,
	LOB_FIND,
	LOB_LOCK,
	LOB_TRY_LOCK,
	LOB_UPDATE,
} LobStatement;

static void
run_statement(LobEntry *entry, LobStatement kind, varlena *newvalue, LobReceiver *receiver)
{
	bool		is_update = kind == LOB_UPDATE;
	bool		only_reads = kind == LOB_SELECT || kind == LOB_FIND;
	bool		one_table = entry->state.queryrel == entry->state.relid;
	char	   *attname = get_attname(entry->state.queryrel, entry->state.queryattno, false);
	const char *source = is_update ? "UPDATE of a LOB" : "SELECT of a LOB";
	RangeVar   *table;
	Node	   *where;
	RawStmt    *raw;
	Query	   *query;
	List	   *queries;
	RTEPermissionInfo *perminfo;
	PlannedStmt *plan;
	QueryDesc  *desc;
	ParamListInfo params;
	Oid			types[3] = {TIDOID, OIDOID, entry->typid};
	ErrorContextCallback errcallback;
	MemoryContext oldcontext;
	MemoryContext context;

	errcallback.callback = lob_error_callback;
	errcallback.arg = entry;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	memset(receiver, 0, sizeof(LobReceiver));
	receiver->pub.receiveSlot = lob_receive;
	receiver->pub.rStartup = lob_startup;
	receiver->pub.rShutdown = lob_noop;
	receiver->pub.rDestroy = lob_noop;
	receiver->pub.mydest = DestNone;
	receiver->is_update = is_update;
	receiver->context = CurrentMemoryContext;

	context = AllocSetContextCreate(CurrentMemoryContext, "LOB statement",
									ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(context);

	table = makeRangeVar(get_namespace_name(get_rel_namespace(entry->state.queryrel)),
						 get_rel_name(entry->state.queryrel), -1);
	table->inh = !one_table;
	where = equals_param("ctid", 1);
	if (!one_table)
		where = (Node *) makeBoolExpr(AND_EXPR,
									  list_make2(where, equals_param("tableoid", 2)), -1);

	raw = makeNode(RawStmt);
	raw->stmt_location = 0;
	if (is_update)
	{
		UpdateStmt *stmt = makeNode(UpdateStmt);
		ResTarget  *target;
		ParamRef   *param = makeNode(ParamRef);

		param->number = 3;
		param->location = -1;
		target = res_target((Node *) param);
		target->name = attname;
		stmt->relation = table;
		stmt->targetList = list_make1(target);
		stmt->whereClause = where;
		stmt->returningClause = makeNode(ReturningClause);
		stmt->returningClause->exprs =
			list_make3(res_target(column_ref("tableoid")),
					   res_target(column_ref("ctid")),
					   res_target(column_ref("xmin")));
		raw->stmt = (Node *) stmt;
	}
	else
	{
		SelectStmt *stmt = makeNode(SelectStmt);
		LockingClause *lock = makeNode(LockingClause);

		lock->strength = LCS_FORNOKEYUPDATE;
		lock->waitPolicy = LockWaitBlock;
		stmt->targetList = list_make1(res_target(column_ref(attname)));
		stmt->fromClause = list_make1(table);
		stmt->whereClause = where;
		if (!only_reads)
			stmt->lockingClause = list_make1(lock);
		raw->stmt = (Node *) stmt;
	}

	CommandCounterIncrement();
	PushActiveSnapshot(GetTransactionSnapshot());

	query = parse_analyze_fixedparams(raw, source, types, 3, NULL);
	if (linitial_node(RangeTblEntry, query->rtable)->relid != entry->state.queryrel)
		elog(ERROR, "table of LOB not found");

	/*
	 * The user didn't ask for the system columns, and needn't have the right
	 * to read them.  On the other hand, a lock needs the right to update any
	 * column, and we want it for this one.
	 */
	perminfo = linitial_node(RTEPermissionInfo, query->rteperminfos);
	perminfo->requiredPerms = only_reads ? ACL_SELECT : ACL_SELECT | ACL_UPDATE;
	perminfo->selectedCols =
		bms_make_singleton(entry->state.queryattno - FirstLowInvalidHeapAttributeNumber);
	if (!only_reads)
		perminfo->updatedCols = bms_copy(perminfo->selectedCols);

	queries = QueryRewrite(query);
	if (list_length(queries) != 1)
		elog(ERROR, "unexpected result of rewriting a statement for a LOB");
	plan = pg_plan_query(linitial_node(Query, queries), source,
						 0, NULL, NULL);

	params = makeParamList(3);
	params->params[0].value = ItemPointerGetDatum(&entry->state.tid);
	params->params[1].value = ObjectIdGetDatum(entry->state.relid);
	params->params[2].value = PointerGetDatum(newvalue);
	for (int i = 0; i < 3; i++)
	{
		params->params[i].isnull = (i == 2 && !is_update);
		params->params[i].pflags = PARAM_FLAG_CONST;
		params->params[i].ptype = types[i];
	}

	desc = CreateQueryDesc(plan, source, GetActiveSnapshot(), InvalidSnapshot,
						   &receiver->pub, params, NULL, 0);
	ExecutorStart(desc, 0);

	/*
	 * Triggers don't fire, except those that are or implement a constraint.
	 * This is our own copy of their descriptions.
	 */
	foreach_node(ResultRelInfo, rri, desc->estate->es_opened_result_relations)
	{
		TriggerDesc *triggers = rri->ri_TrigDesc;

		for (int i = 0; triggers != NULL && i < triggers->numtriggers; i++)
		{
			if (!triggers->triggers[i].tgisinternal &&
				!OidIsValid(triggers->triggers[i].tgconstraint))
				triggers->triggers[i].tgenabled = TRIGGER_DISABLED;
		}
	}

	ExecutorRun(desc, ForwardScanDirection, 0);
	ExecutorFinish(desc);
	ExecutorEnd(desc);
	FreeQueryDesc(desc);
	PopActiveSnapshot();
	CommandCounterIncrement();

	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(context);

	if (receiver->nrows != 1 && kind != LOB_FIND && kind != LOB_TRY_LOCK)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 kind == LOB_SELECT ? errmsg("cannot read the LOB") :
				 errmsg("cannot write to the LOB"),
				 kind == LOB_SELECT ?
				 errdetail("The row is not visible to user \"%s\".",
						   GetUserNameFromId(GetUserId(), false)) :
				 errdetail("The row is not visible to user \"%s\", or may not be updated by it.",
						   GetUserNameFromId(GetUserId(), false)),
				 errhint("Check the policies for row-level security.")));
	error_context_stack = errcallback.previous;
}

/* Get the value of the column in a version of a row, NULL if it is null */
static varlena *
tuple_value(Relation rel, HeapTuple tuple, AttrNumber attno)
{
	bool		isnull;
	Datum		value = heap_getattr(tuple, attno, RelationGetDescr(rel), &isnull);

	return isnull ? NULL : (varlena *) DatumGetPointer(value);
}

static bool
same_value(varlena *a, varlena *b)
{
	if (a == NULL || b == NULL)
		return a == b;
	if (VARSIZE_ANY(a) == VARSIZE_ANY(b) && memcmp(a, b, VARSIZE_ANY(a)) == 0)
		return true;
	/* an update of another column can change how this one is stored */
	return datum_image_eq(PointerGetDatum(a), PointerGetDatum(b), false, -1);
}

/*
 * Go to the newest version of the row that has a LOB, and check that our
 * transaction has it locked.  Our own updates of other columns don't matter,
 * and neither do those that stored this LOB.
 *
 * Returns the entry of the LOB, if there is one.
 */
static LobEntry *
newest_version(Relation rel, AttrNumber attno, ItemPointerData *tid, TransactionId *xmin)
{
	LobEntry   *entry = NULL;
	ItemPointerData entry_tid;
	HeapTuple	tuple = NULL;
	bool		locked;

	for (;;)
	{
		HeapOwnVersion status;
		HeapTuple	next;
		ItemPointerData next_tid;
		TransactionId next_xmin;
		LobVersion *version;

		CHECK_FOR_INTERRUPTS();
		status = heap_own_version(rel, tid, *xmin, &next, &locked, &next_tid, &next_xmin);
		if (status == HEAP_OWN_NONE)
			ereport(ERROR,
					(ora_errcode(-(ORAERR_NOT_LOCKED)),
					 errmsg("row containing the LOB value is not locked"),
					 errdetail("The version of the row that the LOB was selected from no longer exists.")));

		version = lookup_version(RelationGetRelid(rel), attno, tid, *xmin, false);
		if (tuple != NULL)
		{
			if (version == NULL &&
				!same_value(tuple_value(rel, tuple, attno), tuple_value(rel, next, attno)))
				lob_replaced("The column has been updated since the LOB was selected.");
			heap_freetuple(tuple);
		}
		tuple = next;
		if (version != NULL && version->entry != NULL)
		{
			entry = version->entry;
			entry_tid = *tid;
		}

		if (status == HEAP_OWN_DELETED)
			ereport(ERROR,
					(ora_errcode(-(ORAERR_INVALID_LOCATOR)),
					 errmsg("invalid LOB locator specified"),
					 errdetail("The row has been deleted.")));
		if (status == HEAP_OWN_MOVED)
			lob_replaced("The row has been moved to another partition.");
		if (status == HEAP_OWN_OTHER || (status == HEAP_OWN_NEWEST && !locked))
			ereport(ERROR,
					(ora_errcode(-(ORAERR_NOT_LOCKED)),
					 errmsg("row containing the LOB value is not locked"),
					 errhint("Use SELECT ... FOR UPDATE before writing to a LOB.")));
		if (status == HEAP_OWN_NEWEST)
			break;
		*tid = next_tid;
		*xmin = next_xmin;
	}

	if (tuple_value(rel, tuple, attno) == NULL)
		lob_replaced("The column is null.");
	heap_freetuple(tuple);

	if (entry != NULL && !ItemPointerEquals(&entry_tid, tid))
	{
		save_state(entry);
		set_version_entry(entry, false);
		entry->state.tid = *tid;
		entry->state.xmin = *xmin;
		set_version_entry(entry, true);
	}
	return entry;
}

/* Write a LOB to its table */
static void
store_lob(LobEntry *entry)
{
	LobReceiver receiver;
	Oid			save_userid;
	int			save_sec_context;
	int			save_nestlevel = 0;
	varlena    *value;
	Relation	rel;
	ItemPointerData tid;
	TransactionId xmin;

	Assert(entry->state.pending && entry->storing == 0);
	check_stack_depth();

	/*
	 * LOBs are stored before the user changes.  If this was missed, do it with
	 * the rights of the user that wrote, but don't trust the settings.
	 */
	GetUserIdAndSecContext(&save_userid, &save_sec_context);
	if (save_userid != entry->state.userid)
	{
		SetUserIdAndSecContext(entry->state.userid,
							   save_sec_context | SECURITY_LOCAL_USERID_CHANGE |
							   SECURITY_RESTRICTED_OPERATION);
		save_nestlevel = NewGUCNestLevel();
		RestrictSearchPath();
	}

	entry->storing = GetCurrentTransactionNestLevel();

	/* storing another LOB of the row has replaced the row */
	tid = entry->state.tid;
	xmin = entry->state.xmin;
	rel = table_open(entry->state.relid, RowExclusiveLock);
	if (newest_version(rel, entry->state.attno, &tid, &xmin) != entry)
		elog(ERROR, "row of a LOB not found");
	table_close(rel, NoLock);

	value = content_get_all(&entry->state.content);
	run_statement(entry, LOB_UPDATE, value, &receiver);
	pfree(value);
	entry->storing = 0;

	if (save_userid != entry->state.userid)
	{
		AtEOXact_GUC(false, save_nestlevel);
		SetUserIdAndSecContext(save_userid, save_sec_context);
	}

	save_state(entry);
	set_version_entry(entry, false);
	if (entry->state.relid != receiver.relid)
	{
		/* the new value belongs to another partition */
		entry->state.relid = receiver.relid;
		entry->state.attno = get_attnum(receiver.relid,
										get_attname(entry->state.queryrel,
													entry->state.queryattno, false));
	}
	entry->state.tid = receiver.tid;
	entry->state.xmin = receiver.xmin;
	entry->state.stored_version = entry->state.version;
	entry->state.pending = false;
	ora_lob_pending--;
	set_version_entry(entry, true);
}

void
OraLobFlushAll(void)
{
	bool		found;

	/* Functions that run now can write to others, or store them */
	do
	{
		dlist_iter	iter;

		found = false;
		dlist_foreach(iter, &lob_entries)
		{
			LobEntry   *entry = dlist_container(LobEntry, node, iter.cur);

			if (entry->state.pending && entry->storing == 0)
			{
				store_lob(entry);
				found = true;
				break;
			}
		}
	} while (found && ora_lob_pending > 0);
}

/*
 * Check that the user has this right on the column of the reference.  This comes
 * before errors that tell something about the row.
 */
static void
check_table_right(const OraLobRef *ref, Oid userid, AclMode right)
{
	bool		missing = false;

	if (pg_class_aclcheck_ext(ref->queryrel, userid, right, &missing) != ACLCHECK_OK &&
		!missing &&
		pg_attribute_aclcheck_ext(ref->queryrel, ref->queryattno, userid,
								  right, &missing) != ACLCHECK_OK &&
		!missing)
		aclcheck_error(ACLCHECK_NO_PRIV, OBJECT_TABLE, get_rel_name(ref->queryrel));
}

/*
 * Open the table of a reference and check that it still has the column.  If
 * "for_restore", return NULL if it hasn't, and don't care whether we could
 * write to it.
 */
static Relation
open_lob_table(const OraLobRef *ref, LOCKMODE lockmode, bool for_restore)
{
	Relation	rel = NULL;
	Relation	queryrel;
	const char *problem = NULL;
	bool		is_clob;

	if (!OidIsValid(ref->relid))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot write to a LOB that was not selected from a table directly"),
				 errdetail("It comes from a deleted row, a view, a subquery, a query with UNION, DISTINCT or GROUP BY, a record in a record, a collection that was passed between routines, or an element or a function result in a constructor."),
				 errhint("Select the column from the table itself.")));
	if (ref->lxid != MyLocalTransactionId && !for_restore)
		ereport(ERROR,
				(ora_errcode(-(ORAERR_OLD_TRANSACTION)),
				 errmsg("LOB locators cannot span transactions"),
				 MyProc->hasSuspendedXact ?
				 errdetail("The LOB was not selected in this autonomous transaction.") :
				 errdetail("The transaction in which the LOB was selected has ended.")));

	/* the same order as the executor uses */
	queryrel = try_relation_open(ref->queryrel, lockmode);
	if (queryrel == NULL)
		problem = "The table has been dropped.";
	else
	{
		rel = ref->queryrel == ref->relid ? queryrel : try_relation_open(ref->relid, lockmode);
		if (rel == NULL)
			problem = "The partition has been dropped.";
		else if (rel->rd_locator.relNumber != ref->relfilenumber)
			problem = "The table has been rewritten or truncated.";
		else if (ref->queryattno > RelationGetDescr(queryrel)->natts ||
				 TupleDescAttr(RelationGetDescr(queryrel), ref->queryattno - 1)->attisdropped ||
				 ref->attno > RelationGetDescr(rel)->natts ||
				 TupleDescAttr(RelationGetDescr(rel), ref->attno - 1)->attisdropped)
			problem = "The column has been dropped.";
		else if (!OraTypeIsLob(TupleDescAttr(RelationGetDescr(rel), ref->attno - 1)->atttypid,
							   &is_clob) ||
				 is_clob != (bool) ref->is_clob)
			problem = "The type of the column has been changed.";
	}
	if (problem != NULL)
	{
		if (!for_restore)
			lob_replaced(problem);
		if (rel != NULL)
			relation_close(rel, lockmode);
		if (queryrel != NULL && queryrel != rel)
			relation_close(queryrel, lockmode);
		return NULL;
	}

	if (rel->rd_rel->relkind != RELKIND_RELATION ||
		rel->rd_tableam != GetHeapamTableAmRoutine())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot write to a LOB in \"%s\"", RelationGetRelationName(rel)),
				 errdetail("It is not an ordinary table.")));
	if (queryrel->rd_rules != NULL && !for_restore)
	{
		for (int i = 0; i < queryrel->rd_rules->numLocks; i++)
		{
			if (queryrel->rd_rules->rules[i]->event == CMD_UPDATE)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("cannot write to a LOB in \"%s\"",
								RelationGetRelationName(queryrel)),
						 errdetail("The table has a rule for UPDATE.")));
		}
	}
	if (queryrel != rel)
		relation_close(queryrel, NoLock);
	return rel;
}

/*
 * If a table has policies for the user, all that can be wrong with a row is the
 * same error, as the user needn't know anything about rows that are hidden.
 */
static pg_noreturn void
row_not_usable(Oid userid)
{
	ereport(ERROR,
			(ora_errcode(-(ORAERR_NOT_LOCKED)),
			 errmsg("cannot use the LOB of this row"),
			 errdetail("The row is not visible to user \"%s\", may not be updated by it, has changed, or is not locked.",
					   GetUserNameFromId(userid, false))));
}

/*
 * Before the first write of a client: check that its user has the rights to read
 * and to update the row.  "tid" and "xmin" is the version to start with.
 */
static void
check_write_rights(const OraLobRef *ref, ItemPointerData tid, TransactionId xmin, Oid userid)
{
	Relation	rel;
	HeapOwnVersion status;
	bool		locked;
	bool		usable = false;

	check_table_right(ref, userid, ACL_SELECT);
	check_table_right(ref, userid, ACL_UPDATE);

	/* without policies, the other errors can tell more */
	if (ref->lxid != MyLocalTransactionId ||
		check_enable_rls(ref->queryrel, userid, true) != RLS_ENABLED)
		return;
	rel = open_lob_table(ref, RowExclusiveLock, true);
	if (rel == NULL)
		return;

	for (;;)
	{
		ItemPointerData next_tid;
		TransactionId next_xmin;

		CHECK_FOR_INTERRUPTS();
		status = heap_own_version(rel, &tid, xmin, NULL, &locked, &next_tid, &next_xmin);
		if (status != HEAP_OWN_UPDATED)
			break;
		tid = next_tid;
		xmin = next_xmin;
	}

	if (status == HEAP_OWN_NEWEST && locked)
	{
		LobEntry	entry = {0};
		LobReceiver receiver;
		Oid			save_userid;
		int			save_sec_context;
		int			save_nestlevel;

		entry.state.queryrel = ref->queryrel;
		entry.state.queryattno = ref->queryattno;
		entry.state.relid = ref->relid;
		entry.state.tid = tid;
		entry.typid = TupleDescAttr(RelationGetDescr(rel), ref->attno - 1)->atttypid;

		GetUserIdAndSecContext(&save_userid, &save_sec_context);
		SetUserIdAndSecContext(userid,
							   save_sec_context | SECURITY_LOCAL_USERID_CHANGE |
							   SECURITY_RESTRICTED_OPERATION);
		save_nestlevel = NewGUCNestLevel();
		RestrictSearchPath();
		run_statement(&entry, LOB_TRY_LOCK, NULL, &receiver);
		AtEOXact_GUC(false, save_nestlevel);
		SetUserIdAndSecContext(save_userid, save_sec_context);

		usable = receiver.nrows == 1;
		if (receiver.value != NULL)
			pfree(receiver.value);
	}
	relation_close(rel, NoLock);
	if (!usable)
		row_not_usable(userid);
}

/*
 * Find the LOB of a reference and get ready to write to it.  "tid" and "xmin"
 * is the version of the row to start with.  *shown is set to the version of the
 * LOB in it.
 */
static LobEntry *
open_lob(const OraLobRef *ref, ItemPointerData tid, TransactionId xmin, uint64 *shown)
{
	Relation	rel;
	LobEntry   *entry;
	LobVersion *version;

	lob_init();
	rel = open_lob_table(ref, RowExclusiveLock, false);

	version = lookup_version(ref->relid, ref->attno, &tid, xmin, false);
	*shown = version ? version->version : 0;

	entry = newest_version(rel, ref->attno, &tid, &xmin);

	if (entry != NULL && entry->storing != 0)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_IN_USE),
				 errmsg("cannot write to a LOB while it is being stored")));

	if (entry == NULL)
	{
		LobVersion *ver = lookup_version(ref->relid, ref->attno, &tid, xmin, true);

		entry = MemoryContextAllocZero(lob_context, sizeof(LobEntry));
		entry->state.queryrel = ref->queryrel;
		entry->state.queryattno = ref->queryattno;
		entry->state.relid = ref->relid;
		entry->state.attno = ref->attno;
		entry->typid = TupleDescAttr(RelationGetDescr(rel), ref->attno - 1)->atttypid;
		entry->state.nestlevel = GetCurrentTransactionNestLevel();
		entry->state.tid = tid;
		entry->state.xmin = xmin;
		entry->state.version = entry->state.stored_version = ver->version;
		content_init(&entry->state.content, ref->is_clob);
		dlist_push_tail(&lob_entries, &entry->node);
		set_version_entry(entry, true);
	}
	else
	{
		dlist_delete(&entry->node);
		dlist_push_tail(&lob_entries, &entry->node);
	}

	/* the lock stays */
	relation_close(rel, NoLock);

	if (!entry->state.loaded || entry->state.userid != GetUserId() ||
		entry->state.queryrel != ref->queryrel)
	{
		LobReceiver receiver;

		if (entry->state.pending)
			store_lob(entry);
		save_state(entry);
		entry->state.queryrel = ref->queryrel;
		entry->state.queryattno = ref->queryattno;
		entry->state.userid = GetUserId();
		entry->storing = GetCurrentTransactionNestLevel();
		run_statement(entry, LOB_LOCK, NULL, &receiver);
		entry->storing = 0;
		if (receiver.value == NULL)
			elog(ERROR, "LOB is null");
		content_free(&entry->state.content);
		content_append(&entry->state.content, VARDATA_ANY(receiver.value),
					   VARSIZE_ANY_EXHDR(receiver.value));
		entry->state.loaded = true;
		pfree(receiver.value);
	}
	return entry;
}

/* Before a change of the content */
static void
begin_change(LobEntry *entry)
{
	save_state(entry);
	if (!entry->state.pending)
	{
		entry->state.pending = true;
		ora_lob_pending++;
	}
	entry->state.version = ++lob_last_version;
}

/* The reference of a column of a table in the query */
static Expr *
make_column_reference(Var *var, RangeTblEntry *rte)
{
	static const struct
	{
		AttrNumber	attno;
		Oid			type;
	}			columns[] = {
		{TableOidAttributeNumber, OIDOID},
		{SelfItemPointerAttributeNumber, TIDOID},
		{MinTransactionIdAttributeNumber, XIDOID},
	};
	List	   *args;

	args = list_make3(makeConst(OIDOID, -1, InvalidOid, sizeof(Oid),
								ObjectIdGetDatum(rte->relid), false, true),
					  makeConst(INT2OID, -1, InvalidOid, sizeof(int16),
								Int16GetDatum(var->varattno), false, true),
					  copyObject(var));
	for (int i = 0; i < lengthof(columns); i++)
	{
		Var		   *sys = copyObject(var);

		sys->varattno = sys->varattnosyn = columns[i].attno;
		sys->vartype = columns[i].type;
		sys->vartypmod = -1;
		sys->varcollid = InvalidOid;
		args = lappend(args, sys);
	}
	return (Expr *) makeFuncExpr(F_ORA_LOB_MAKE_REF, ORA_LOB_REFOID, args,
								InvalidOid, InvalidOid,
								COERCE_IMPLICIT_CAST);
}

/* Where can a LOB come from?  In this order, the higher ones matter more. */
typedef enum
{
	LOB_IS_NEW,
	LOB_OF_FUNCTION,			/* a function knows */
	LOB_OF_TABLE,				/* or it isn't clear */
} LobOrigin;

/*
 * Does a column of this type get a reference?  A client only knows LOBs, while
 * PL/iSQL has to know that an attribute of an object is the LOB of a table.
 */
static bool
needs_reference(Oid typid, int how)
{
	return how == ORA_LOB_REFERENCES_CLIENT ? OraTypeIsLob(typid, NULL) : OraTypeHasLob(typid);
}

static LobOrigin lob_origin(Query *query, Node *node);

/*
 * What does a function return?  Those of the server make their results
 * themselves, except for the ones that work with any type, such as LAG: they
 * return what they got.  The functions of users can return a LOB that they have
 * read from a table.
 */
static LobOrigin
function_origin(Query *query, Oid funcid, List *args)
{
	Oid			nspid = get_func_namespace(funcid);
	LobOrigin	result = LOB_IS_NEW;

	if (nspid != PG_CATALOG_NAMESPACE && nspid != PG_SYS_NAMESPACE)
		return LOB_OF_FUNCTION;
	if (!IsPolymorphicType(get_func_rettype(funcid)))
		return LOB_IS_NEW;
	foreach_ptr(Node, arg, args)
	{
		if (IsA(arg, TargetEntry))
			arg = (Node *) ((TargetEntry *) arg)->expr;
		if (OraTypeHasLob(exprType(arg)))
			result = Max(result, lob_origin(query, arg));
	}
	return result;
}

/*
 * Find out where the value of an expression can come from.  This looks into
 * subqueries.  A LOB only counts as new if that is certain.
 */
static LobOrigin
lob_origin(Query *query, Node *node)
{
	List	   *branches = NIL;
	LobOrigin	result = LOB_IS_NEW;

	check_stack_depth();
	if (node == NULL)
		return LOB_IS_NEW;
	node = strip_implicit_coercions(node);

	if (IsA(node, Param))
		return LOB_OF_TABLE;
	if (IsA(node, FuncExpr))
		return FUNC_EXPR_FROM_PG_PROC(((FuncExpr *) node)->function_from) ?
			function_origin(query, ((FuncExpr *) node)->funcid, ((FuncExpr *) node)->args) :
			LOB_OF_FUNCTION;
	if (IsA(node, WindowFunc))
		return function_origin(query, ((WindowFunc *) node)->winfnoid, ((WindowFunc *) node)->args);
	if (IsA(node, Aggref))
		return function_origin(query, ((Aggref *) node)->aggfnoid, ((Aggref *) node)->args);
	if (IsA(node, OpExpr))
		return function_origin(query, get_opcode(((OpExpr *) node)->opno), ((OpExpr *) node)->args);
	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;
		RangeTblEntry *rte;
		Query	   *subquery = NULL;
		TargetEntry *tle;

		if (var->varlevelsup > 0 || var->varattno <= 0)
			return LOB_OF_TABLE;
		rte = rt_fetch(var->varno, query->rtable);
		switch (rte->rtekind)
		{
			case RTE_JOIN:
				return lob_origin(query, list_nth(rte->joinaliasvars, var->varattno - 1));
			case RTE_FUNCTION:
				return LOB_OF_FUNCTION;
			case RTE_GROUP:
				return lob_origin(query, list_nth(rte->groupexprs, var->varattno - 1));
			case RTE_VALUES:
				foreach_node(List, row, rte->values_lists)
					result = Max(result, lob_origin(query, list_nth(row, var->varattno - 1)));
				return result;
			case RTE_TABLEFUNC:
				return LOB_IS_NEW;
			case RTE_SUBQUERY:
				subquery = rte->subquery;
				break;
			case RTE_CTE:
				foreach_node(CommonTableExpr, cte, query->cteList)
				{
					if (rte->ctelevelsup == 0 && !cte->cterecursive &&
						strcmp(cte->ctename, rte->ctename) == 0)
						subquery = (Query *) cte->ctequery;
				}
				break;
			default:
				break;
		}
		if (subquery == NULL || !IsA(subquery, Query) ||
			subquery->commandType != CMD_SELECT || subquery->setOperations != NULL)
			return LOB_OF_TABLE;
		tle = get_tle_by_resno(subquery->targetList, var->varattno);
		return tle ? lob_origin(subquery, (Node *) tle->expr) : LOB_OF_TABLE;
	}
	if (IsA(node, SubLink) && ((SubLink *) node)->subLinkType == EXPR_SUBLINK)
	{
		Query	   *subquery = castNode(Query, ((SubLink *) node)->subselect);

		return subquery->setOperations != NULL ? LOB_OF_TABLE :
			lob_origin(subquery, (Node *) linitial_node(TargetEntry, subquery->targetList)->expr);
	}

	if (IsA(node, CaseExpr))
	{
		foreach_node(CaseWhen, when, ((CaseExpr *) node)->args)
			branches = lappend(branches, when->result);
		branches = lappend(branches, ((CaseExpr *) node)->defresult);
	}
	else if (IsA(node, CoalesceExpr))
	{
		/* NVL makes a new LOB */
		if (!((CoalesceExpr *) node)->isnvl)
			branches = ((CoalesceExpr *) node)->args;
	}
	else if (IsA(node, NullIfExpr))
		branches = list_make1(linitial(((NullIfExpr *) node)->args));
	else if (IsA(node, CollateExpr))
		branches = list_make1(((CollateExpr *) node)->arg);
	else if (IsA(node, RowExpr))
		branches = ((RowExpr *) node)->args;
	else if (IsA(node, ArrayExpr))
		branches = ((ArrayExpr *) node)->elements;
	else if (IsA(node, RelabelType) || IsA(node, CoerceToDomain))
	{
		Node	   *arg = IsA(node, RelabelType) ? (Node *) ((RelabelType *) node)->arg :
			(Node *) ((CoerceToDomain *) node)->arg;

		/* CAST(... AS CLOB) makes a new LOB from another type */
		if (OraTypeHasLob(exprType(arg)))
			branches = list_make1(arg);
	}
	else if (OraTypeHasLob(exprType(node)))
	{
		switch (nodeTag(node))
		{
			case T_Const:
			case T_CoerceViaIO:
			case T_JsonConstructorExpr:
			case T_JsonExpr:
			case T_JsonValueExpr:
			case T_XmlExpr:
				/* constants, and conversions from other types */
				break;
			default:
				/* an attribute of an object, an element of an array, ... */
				return LOB_OF_TABLE;
		}
	}
	foreach_ptr(Node, branch, branches)
	{
		if (branch != NULL && OraTypeHasLob(exprType(branch)))
			result = Max(result, lob_origin(query, branch));
	}
	return result;
}

/* The same for a column of a query, also of one with UNION and the like */
static LobOrigin
column_origin(Query *query, Node *setop, int resno)
{
	TargetEntry *tle;

	check_stack_depth();
	if (setop != NULL && IsA(setop, SetOperationStmt))
		return Max(column_origin(query, ((SetOperationStmt *) setop)->larg, resno),
				   column_origin(query, ((SetOperationStmt *) setop)->rarg, resno));
	if (setop != NULL)
	{
		query = rt_fetch(castNode(RangeTblRef, setop)->rtindex, query->rtable)->subquery;
		if (query->setOperations != NULL)
			return column_origin(query, query->setOperations, resno);
	}
	tle = get_tle_by_resno(query->targetList, resno);
	if (tle == NULL)
		return LOB_OF_TABLE;
	/* a new one may have been converted to the type of the other branches */
	return lob_origin(query, (Node *) tle->expr);
}

/*
 * Can the expression be evaluated a second time, with the same result?
 */
static bool
is_repeatable(Node *expr)
{
	return expr == NULL ||
		(!contain_volatile_functions(expr) && !checkExprHasSubLink(expr));
}

/*
 * The reference of a LOB that comes from a table or a variable, but we don't
 * know which one.  All of it is zero, except that PL/iSQL gets "format" and "id"
 * to find out more.
 */
static Expr *
unknown_reference(int how, int format, int id)
{
	OraLobRef  *value = palloc0_object(OraLobRef);

	if (how == ORA_LOB_REFERENCES_PLISQL)
	{
		value->format = format;
		value->id = id;
	}
	return (Expr *) makeConst(ORA_LOB_REFOID, -1, InvalidOid, sizeof(OraLobRef),
							  PointerGetDatum(value), false, false);
}

/* The same if we only know this about it, or NULL for a new LOB */
static Expr *
make_origin_reference(LobOrigin origin, int how)
{
	switch (origin)
	{
		case LOB_IS_NEW:
			break;
		case LOB_OF_FUNCTION:
			return unknown_reference(how, ORA_LOB_REF_FUNCTION, 0);
		case LOB_OF_TABLE:
			return unknown_reference(how, 0, 0);
	}
	return NULL;
}

/*
 * Make the expression for the reference of a LOB, or return NULL if the LOB is
 * a new one that belongs to nobody.
 *
 * CASE, which is what DECODE is, too, and COALESCE return the LOB of one of
 * their branches, so the reference is a CASE with the same conditions.  NVL is
 * different: in Oracle it returns a copy.
 */
static Expr *
make_reference(Query *query, Node *node, int how)
{
	Oid			type = exprType(node);

	check_stack_depth();
	node = strip_implicit_coercions(node);

	if (IsA(node, Param))
		return unknown_reference(how, ORA_LOB_REF_PARAM, ((Param *) node)->paramid);

	/* of an object or a collection, we only say that it has some */
	if (!OraTypeIsLob(type, NULL))
		return make_origin_reference(lob_origin(query, node), how);

	if (IsA(node, Var) && ((Var *) node)->varlevelsup == 0 &&
		((Var *) node)->varattno > 0 && query->commandType != CMD_DELETE)
	{
		Var		   *var = (Var *) node;
		RangeTblEntry *rte = rt_fetch(var->varno, query->rtable);

		if (rte->rtekind == RTE_RELATION &&
			(rte->relkind == RELKIND_RELATION ||
			 rte->relkind == RELKIND_PARTITIONED_TABLE))
			return make_column_reference(var, rte);
	}

	if (IsA(node, CaseExpr) ||
		(IsA(node, CoalesceExpr) && !((CoalesceExpr *) node)->isnvl))
	{
		CaseExpr   *result = makeNode(CaseExpr);
		bool		repeatable = true;
		bool		found = false;

		result->casetype = ORA_LOB_REFOID;
		result->location = -1;
		if (IsA(node, CaseExpr))
		{
			CaseExpr   *expr = (CaseExpr *) node;

			repeatable = is_repeatable((Node *) expr->arg);
			result->arg = copyObject(expr->arg);
			foreach_node(CaseWhen, when, expr->args)
			{
				CaseWhen   *newwhen = makeNode(CaseWhen);

				repeatable &= is_repeatable((Node *) when->expr);
				newwhen->expr = copyObject(when->expr);
				newwhen->result = make_reference(query, (Node *) when->result, how);
				newwhen->location = -1;
				result->args = lappend(result->args, newwhen);
			}
			if (expr->defresult != NULL)
				result->defresult = make_reference(query, (Node *) expr->defresult, how);
		}
		else
		{
			foreach_ptr(Node, arg, ((CoalesceExpr *) node)->args)
			{
				CaseWhen   *newwhen = makeNode(CaseWhen);
				NullTest   *test = makeNode(NullTest);

				repeatable &= is_repeatable(arg);
				test->arg = copyObject((Expr *) arg);
				test->nulltesttype = IS_NOT_NULL;
				test->location = -1;
				newwhen->expr = (Expr *) test;
				newwhen->result = make_reference(query, arg, how);
				newwhen->location = -1;
				result->args = lappend(result->args, newwhen);
			}
		}

		foreach_node(CaseWhen, when, result->args)
		{
			if (when->result != NULL)
				found = true;
			else
				when->result = (Expr *) makeNullConst(ORA_LOB_REFOID, -1, InvalidOid);
		}
		if (result->defresult != NULL)
			found = true;
		else
			result->defresult = (Expr *) makeNullConst(ORA_LOB_REFOID, -1, InvalidOid);
		if (!found)
			return NULL;
		return repeatable ? (Expr *) result : unknown_reference(how, 0, 0);
	}

	return make_origin_reference(lob_origin(query, node), how);
}

/* Change the references to the WITH queries of a query that becomes a subquery */
static bool
move_cte_references(Node *node, int *depth)
{
	if (node == NULL)
		return false;
	if (IsA(node, RangeTblEntry))
	{
		RangeTblEntry *rte = (RangeTblEntry *) node;

		if (rte->rtekind == RTE_CTE && rte->ctelevelsup >= *depth)
			rte->ctelevelsup++;
		return false;
	}
	if (IsA(node, Query))
	{
		bool		result;

		(*depth)++;
		result = query_tree_walker((Query *) node, move_cte_references, depth,
								   QTW_EXAMINE_RTES_BEFORE);
		(*depth)--;
		return result;
	}
	return expression_tree_walker(node, move_cte_references, depth);
}

/*
 * For a query whose rows don't come from a row each, tell which columns are LOBs
 * of tables all the same, so that they aren't taken for new ones:
 * "SELECT columns, references FROM (query)".
 */
static void
add_empty_references(Query *query, int how)
{
	List	   *targets = NIL;
	List	   *refs = NIL;
	bool		found = false;
	Query	   *subquery;
	ParseState *pstate;
	ParseNamespaceItem *nsitem;

	foreach_node(TargetEntry, tle, query->targetList)
	{
		TargetEntry *target;
		Expr	   *ref;
		Var		   *var;

		if (tle->resjunk)
			continue;
		var = makeVar(1, tle->resno, exprType((Node *) tle->expr),
					  exprTypmod((Node *) tle->expr), exprCollation((Node *) tle->expr), 0);
		target = makeTargetEntry((Expr *) var, tle->resno, tle->resname, false);
		target->resorigtbl = tle->resorigtbl;
		target->resorigcol = tle->resorigcol;
		targets = lappend(targets, target);
		if (!needs_reference(var->vartype, how))
			continue;
		ref = make_origin_reference(column_origin(query, query->setOperations, tle->resno), how);
		if (ref != NULL)
			found = true;
		else
			ref = (Expr *) makeNullConst(ORA_LOB_REFOID, -1, InvalidOid);
		refs = lappend(refs, makeTargetEntry(ref, 0, psprintf("lob_ref_%d", tle->resno), false));
	}
	/* PL/iSQL has no use for columns without references */
	if (refs == NIL || (!found && how != ORA_LOB_REFERENCES_CLIENT))
		return;

	subquery = makeNode(Query);
	*subquery = *query;
	pstate = make_parsestate(NULL);
	nsitem = addRangeTableEntryForSubquery(pstate, subquery, makeAlias("lobs", NIL), false, false);

	memset(query, 0, sizeof(Query));
	query->type = T_Query;
	query->commandType = CMD_SELECT;
	query->querySource = subquery->querySource;
	query->canSetTag = true;
	query->rtable = pstate->p_rtable;
	query->jointree = makeFromExpr(list_make1(makeNode(RangeTblRef)), NULL);
	linitial_node(RangeTblRef, query->jointree->fromlist)->rtindex = nsitem->p_rtindex;
	query->targetList = list_concat(targets, refs);

	/* A WITH query that changes data has to stay at the top. */
	if (subquery->hasModifyingCTE)
	{
		int			depth = -1;

		query->cteList = subquery->cteList;
		query->hasModifyingCTE = true;
		query->hasRecursive = subquery->hasRecursive;
		subquery->cteList = NIL;
		subquery->hasModifyingCTE = false;
		subquery->hasRecursive = false;
		move_cte_references((Node *) subquery, &depth);
	}
	for (int i = 0; i < list_length(query->targetList); i++)
		list_nth_node(TargetEntry, query->targetList, i)->resno = i + 1;
	free_parsestate(pstate);
}

/*
 * Add references to the result of a query: one column for each that is a LOB,
 * in the same order.  It is NULL if the LOB is a new one, and all of it is zero
 * if it is one of a table, or could be one, but we can't tell which.
 *
 * "how" is RawStmt.lob_references.
 */
void
OraLobAddReferences(Query *query, int how)
{
	List	  **list;
	List	   *visible = NIL;
	List	   *junk = NIL;
	List	   *refs = NIL;
	bool		found = false;

	if (query->commandType == CMD_SELECT)
	{
		if (query->setOperations != NULL || query->distinctClause != NIL ||
			query->groupClause != NIL || query->groupingSets != NIL ||
			query->hasAggs || query->havingQual != NULL)
		{
			add_empty_references(query, how);
			return;
		}
		list = &query->targetList;
	}
	else if (query->commandType == CMD_INSERT || query->commandType == CMD_UPDATE ||
			 query->commandType == CMD_MERGE || query->commandType == CMD_DELETE)
		list = &query->returningList;
	else
		return;

	foreach_node(TargetEntry, tle, *list)
	{
		if (tle->resjunk)
			junk = lappend(junk, tle);
		else
			visible = lappend(visible, tle);
	}

	/*
	 * Each column that is a LOB gets a reference, in the same order.  One
	 * without a table stands for a LOB from a view or the like, as that must not
	 * be taken for a new LOB.  This is also what a deleted row has.
	 */
	foreach_node(TargetEntry, tle, visible)
	{
		Expr	   *ref;

		if (!needs_reference(exprType((Node *) tle->expr), how))
			continue;

		ref = make_reference(query, (Node *) tle->expr, how);
		if (ref != NULL)
			found = true;
		else
			ref = (Expr *) makeNullConst(ORA_LOB_REFOID, -1, InvalidOid);
		refs = lappend(refs, makeTargetEntry(ref, 0,
											 psprintf("lob_ref_%d", tle->resno),
											 false));
	}

	/* PL/iSQL has no use for columns without references */
	if (refs == NIL || (!found && how != ORA_LOB_REFERENCES_CLIENT))
		return;

	*list = list_concat(list_concat(visible, refs), junk);
	for (int i = 0; i < list_length(*list); i++)
		list_nth_node(TargetEntry, *list, i)->resno = i + 1;
}

/*
 * How many columns did the last function add?  As the rows could be passed to
 * others that don't expect them, they are recognized by name and type.
 */
int
OraLobCountReferences(TupleDesc tupdesc)
{
	int			natts = tupdesc->natts;
	int			nlobs = 0;
	int			pos;

	while (natts > 0 && TupleDescAttr(tupdesc, natts - 1)->atttypid == ORA_LOB_REFOID &&
		   OraLobReferencedColumn(tupdesc, natts - 1) > 0)
		natts--;
	pos = natts;
	for (int i = 0; i < natts; i++)
	{
		if (pos < tupdesc->natts && OraLobReferencedColumn(tupdesc, pos) == i + 1)
		{
			pos++;
			nlobs++;
		}
		else if (OraTypeIsLob(TupleDescAttr(tupdesc, i)->atttypid, NULL))
			return 0;
	}
	return pos == tupdesc->natts ? nlobs : 0;
}

/*
 * The number of the column that a column with a reference is for, or 0
 */
int
OraLobReferencedColumn(TupleDesc tupdesc, int pos)
{
	const char *name = NameStr(TupleDescAttr(tupdesc, pos)->attname);

	return strncmp(name, "lob_ref_", 8) == 0 ? atoi(name + 8) : 0;
}

static void
filter_startup(DestReceiver *self, int operation, TupleDesc typeinfo)
{
	OraLobFilter *filter = (OraLobFilter *) self;
	TupleDesc	tupdesc = CreateTupleDescTruncatedCopy(typeinfo,
													   typeinfo->natts - filter->nhidden);

	filter->slot = MakeSingleTupleTableSlot(tupdesc, &TTSOpsVirtual);
	filter->dest->rStartup(filter->dest, operation, tupdesc);
}

static bool
filter_receive(TupleTableSlot *slot, DestReceiver *self)
{
	OraLobFilter *filter = (OraLobFilter *) self;
	int			natts = filter->slot->tts_tupleDescriptor->natts;

	slot_getsomeattrs(slot, natts);
	ExecClearTuple(filter->slot);
	memcpy(filter->slot->tts_values, slot->tts_values, natts * sizeof(Datum));
	memcpy(filter->slot->tts_isnull, slot->tts_isnull, natts * sizeof(bool));
	ExecStoreVirtualTuple(filter->slot);
	return filter->dest->receiveSlot(filter->slot, filter->dest);
}

static void
filter_shutdown(DestReceiver *self)
{
	OraLobFilter *filter = (OraLobFilter *) self;

	filter->dest->rShutdown(filter->dest);
	ExecDropSingleTupleTableSlot(filter->slot);
}

static void
filter_destroy(DestReceiver *self)
{
}

/* A receiver that doesn't pass on the last columns; "filter" has to exist as long */
DestReceiver *
OraLobInitFilter(OraLobFilter *filter, DestReceiver *dest, int nhidden)
{
	filter->pub.receiveSlot = filter_receive;
	filter->pub.rStartup = filter_startup;
	filter->pub.rShutdown = filter_shutdown;
	filter->pub.rDestroy = filter_destroy;
	filter->pub.mydest = dest->mydest;
	filter->dest = dest;
	filter->nhidden = nhidden;
	filter->slot = NULL;
	return &filter->pub;
}

/* ----------------------------------------------------------------
 *		Functions for PL/iSQL
 * ----------------------------------------------------------------
 */

/* Where is the value stored, if it is not in the row?  Else set both to 0. */
static void
get_toast_id(varlena *value, Oid *toastrelid, Oid *toastid)
{
	*toastrelid = *toastid = InvalidOid;
	if (value != NULL && VARATT_IS_EXTERNAL_ONDISK(value))
	{
		varatt_external pointer;

		VARATT_EXTERNAL_GET_POINTER(pointer, value);
		*toastrelid = pointer.va_toastrelid;
		*toastid = pointer.va_valueid;
	}
}

/*
 * Start with the reference and the value that a query returned.  The result of a
 * query can have a column that only looks like ours, so this has to be checked.
 */
void
OraLobInitVar(OraLobVar *var, const OraLobRef *ref, Datum value)
{
	memset(var, 0, sizeof(OraLobVar));
	if (OidIsValid(ref->relid) && !is_signed(ref))
		ereport(ERROR,
				(ora_errcode(-(ORAERR_INVALID_LOCATOR)),
				 errmsg("invalid LOB locator specified"),
				 errdetail("The reference was not made by this session.")));
	var->ref = *ref;
	get_toast_id((varlena *) DatumGetPointer(value), &var->toastrelid, &var->toastid);
}

static LobEntry *
open_var(OraLobVar *var, uint64 *shown)
{
	LobEntry   *entry;
	ItemPointerData tid = var->ref.tid;
	TransactionId xmin = var->ref.xmin;

	PreventCommandIfParallelMode("writing to a LOB");

	/* the version can be gone if a subtransaction was rolled back */
	if (var->version != 0 && TransactionIdIsCurrentTransactionId(var->xmin))
	{
		tid = var->tid;
		xmin = var->xmin;
	}

	/*
	 * A client has passed the reference to a block.  Whichever routine writes
	 * now, the user of the client needs the rights for that, too.
	 */
	if (OidIsValid(var->client) && OidIsValid(var->ref.relid))
		check_write_rights(&var->ref, tid, xmin, var->client);
	var->client = InvalidOid;
	entry = open_lob(&var->ref, tid, xmin, shown);
	if (var->version != 0)
		*shown = var->version;
	return entry;
}

/*
 * Before a write through a variable.  Gets the value if it isn't the one that
 * the variable has.
 */
bool
OraLobGetCurrent(OraLobVar *var, varlena **value)
{
	uint64		shown;
	LobEntry   *entry = open_var(var, &shown);

	if (entry->state.version == shown)
		return false;
	*value = content_get_all(&entry->state.content);
	return true;
}

/*
 * The program has written, and this is the new value of the variable.  If it was
 * changed in place, "buffer" tells where, else it is NULL.
 */
void
OraLobSetCurrent(OraLobVar *var, varlena *value, const OraLobBuffer *buffer)
{
	uint64		shown;
	LobEntry   *entry = open_var(var, &shown);

	begin_change(entry);
	if (buffer != NULL && buffer->changed &&
		entry->state.content.len == (int64) VARSIZE_ANY_EXHDR(value) -
		buffer->new_len + buffer->old_len)
		content_replace(&entry->state.content, buffer->start, buffer->old_len,
						ORA_LOB_BYTES, VARDATA_ANY(value) + buffer->start,
						buffer->new_len);
	else
	{
		value = detoast_attr(value);
		content_set(&entry->state.content, VARDATA_ANY(value), VARSIZE_ANY_EXHDR(value));
	}
	var->toastrelid = var->toastid = InvalidOid;
	var->version = entry->state.version;
	if (var->first_version == 0)
		var->first_version = var->version;
	var->tid = entry->state.tid;
	var->xmin = entry->state.xmin;
	limit_memory(entry);
}

/* Let a variable have a value that can grow */
OraLobBuffer *
OraLobMakeBuffer(MemoryContext context, Datum *variable)
{
	OraLobBuffer *buffer = MemoryContextAllocZero(context, sizeof(OraLobBuffer));
	varlena    *value = detoast_attr((varlena *) DatumGetPointer(*variable));
	Size		len = VARSIZE_ANY_EXHDR(value);

	buffer->capacity = Min(len + len / 4 + 1024, LOB_MAX_SIZE);
	buffer->value = MemoryContextAlloc(context, buffer->capacity + VARHDRSZ);
	SET_VARSIZE(buffer->value, len + VARHDRSZ);
	memcpy(VARDATA(buffer->value), VARDATA_ANY(value), len);
	buffer->variable = variable;
	return buffer;
}

/*
 * Replace a part of the value by something of another length, which the caller
 * has to copy to the address that is returned.
 */
char *
OraLobBufferReplace(OraLobBuffer *buffer, int64 start, int64 old_len, int64 new_len)
{
	int64		len = VARSIZE(buffer->value) - VARHDRSZ;
	int64		total = len - old_len + new_len;
	char	   *data;

	Assert(start + old_len <= len && total <= LOB_MAX_SIZE);

	if (total > (int64) buffer->capacity)
	{
		buffer->capacity = Min(Max(total, (int64) buffer->capacity * 2), LOB_MAX_SIZE);
		buffer->value = repalloc(buffer->value, buffer->capacity + VARHDRSZ);
		*buffer->variable = PointerGetDatum(buffer->value);
	}
	data = VARDATA(buffer->value);
	if (old_len != new_len)
		memmove(data + start + new_len, data + start + old_len, len - start - old_len);
	SET_VARSIZE(buffer->value, total + VARHDRSZ);

	if (buffer->known_bytes > start)
		buffer->known_chars = buffer->known_bytes = 0;
	buffer->changed = true;
	buffer->start = start;
	buffer->old_len = old_len;
	buffer->new_len = new_len;
	return data + start;
}

/*
 * The last write through the variable was rolled back.  Gets the value that it
 * should have now, or NULL if that no longer exists.
 */
varlena *
OraLobRestore(OraLobVar *var, const OraLobRollback *rollback)
{
	ItemPointerData tid = var->ref.tid;
	TransactionId xmin = var->ref.xmin;
	varlena    *value = NULL;
	Relation	rel;
	HeapTupleData tuple;
	Buffer		buffer;
	bool		written = var->first_version < rollback->from &&
		var->ref.lxid == MyLocalTransactionId;

	var->version = 0;
	if (!written)
		var->first_version = 0;

	rel = open_lob_table(&var->ref, AccessShareLock, true);
	if (rel == NULL)
		return NULL;

	if (written && heap_get_own_latest_tid(rel, &tid, &xmin))
	{
		/* it still has the writes before those that were rolled back */
		LobVersion *version = lookup_version(var->ref.relid, var->ref.attno, &tid, xmin, false);

		if (version != NULL)
		{
			var->version = version->version;
			if (version->entry != NULL && version->entry->state.loaded)
			{
				var->version = version->entry->state.version;
				value = content_get_all(&version->entry->state.content);
			}
		}
		var->tid = tid;
		var->xmin = xmin;
	}

	tuple.t_self = tid;
	if (value == NULL && heap_fetch(rel, SnapshotAny, &tuple, &buffer, false))
	{
		if (HeapTupleHeaderGetXmin(tuple.t_data) == xmin)
		{
			value = tuple_value(rel, &tuple, var->ref.attno);
			if (value != NULL)
				value = (varlena *) PG_DETOAST_DATUM_COPY(PointerGetDatum(value));
		}
		ReleaseBuffer(buffer);
	}
	relation_close(rel, NoLock);
	return value;
}

/* ----------------------------------------------------------------
 *		Functions for clients
 * ----------------------------------------------------------------
 */

static void
check_reference_value(const OraLobRef *ref)
{
	static const OraLobRef unknown = {0};

	if (memcmp(ref, &unknown, sizeof(unknown)) == 0)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot use the reference of a LOB that was not selected from a table directly"),
				 errdetail("It comes from a deleted row, a view, a subquery, a function, or a query with UNION, DISTINCT or GROUP BY."),
				 errhint("Select the column from the table itself.")));
	if (!is_signed(ref))
		ereport(ERROR,
				(ora_errcode(-(ORAERR_INVALID_LOCATOR)),
				 errmsg("invalid LOB locator specified"),
				 errdetail("The reference was not made by this session.")));
}

static const OraLobRef *
check_reference(FunctionCallInfo fcinfo)
{
	const OraLobRef *ref;

	if (PG_ARGISNULL(0))
		ereport(ERROR,
				(ora_errcode(-(ORAERR_INVALID_LOCATOR)),
				 errmsg("invalid LOB locator specified"),
				 errdetail("The reference is null.")));
	ref = (const OraLobRef *) PG_GETARG_POINTER(0);
	check_reference_value(ref);
	return ref;
}

/* Position or length, which has to be at least "min" */
static int64
get_position(FunctionCallInfo fcinfo, int argno, int64 min, const char *name)
{
	int64		result;

	if (PG_ARGISNULL(argno))
		invalid_argument(name);
	result = PG_GETARG_INT64(argno);
	if (result < min)
		invalid_argument(name);
	return Min(result, LOB_MAX_SIZE * 2);
}

static OraLobUnit
get_unit(FunctionCallInfo fcinfo, int argno, const OraLobRef *ref)
{
	if (!ref->is_clob)
		return ORA_LOB_BYTES;
	return !PG_ARGISNULL(argno) && PG_GETARG_BOOL(argno) ? ORA_LOB_UTF16 : ORA_LOB_CHARS;
}

static LobEntry *
open_reference(const OraLobRef *ref, bool *is_current)
{
	LobWriter  *writer = NULL;
	ItemPointerData tid = ref->tid;
	TransactionId xmin = ref->xmin;
	uint64		shown;
	LobEntry   *entry;

	PreventCommandIfParallelMode("writing to a LOB");
	if (lob_writers != NULL)
		writer = hash_search(lob_writers, &ref->id, HASH_FIND, NULL);

	/* the version can be gone if a subtransaction was rolled back */
	if (writer != NULL && TransactionIdIsCurrentTransactionId(writer->xmin))
	{
		tid = writer->tid;
		xmin = writer->xmin;
	}
	if (writer == NULL)
		check_write_rights(ref, tid, xmin, GetUserId());
	entry = open_lob(ref, tid, xmin, &shown);
	if (writer != NULL)
		shown = writer->version;
	*is_current = entry->state.version == shown;
	return entry;
}

/* Finish a write, and make the result of the function */
static Datum
return_written(FunctionCallInfo fcinfo, const OraLobRef *ref, LobEntry *entry,
		OraLobUnit unit, bool is_current, int64 erased)
{
	LobWriter  *writer;
	TupleDesc	tupdesc;
	Datum		values[4];
	bool		nulls[4] = {0};
	bool		found;

	writer = hash_search(lob_writers, &ref->id, HASH_ENTER, &found);
	if (!found)
		writer->first_version = entry->state.version;
	writer->version = entry->state.version;
	writer->tid = entry->state.tid;
	writer->xmin = entry->state.xmin;
	writer->userid = GetUserId();

	values[0] = Int64GetDatum(content_length(&entry->state.content, unit));
	values[1] = Int64GetDatum((int64) entry->state.version);
	values[2] = BoolGetDatum(is_current);
	values[3] = Int64GetDatum(erased);

	limit_memory(entry);

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	return HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(tupdesc), values, nulls));
}

static varlena *
get_data(FunctionCallInfo fcinfo, int argno, const OraLobRef *ref)
{
	bool		is_clob = get_fn_expr_argtype(fcinfo->flinfo, argno) != BYTEAOID;

	if (is_clob != (bool) ref->is_clob)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("the LOB is a %s", ref->is_clob ? "CLOB" : "BLOB")));
	if (PG_ARGISNULL(argno))
		invalid_argument("data");
	return PG_GETARG_VARLENA_PP(argno);
}

/* ora_lob_write(ref, offset, data, utf16) */
static Datum
ora_lob_ref_write(FunctionCallInfo fcinfo)
{
	const OraLobRef *ref = check_reference(fcinfo);
	int64		pos = get_position(fcinfo, 1, 1, "offset") - 1;
	varlena    *data = get_data(fcinfo, 2, ref);
	OraLobUnit	unit = get_unit(fcinfo, 3, ref);
	bool		is_current;
	LobEntry   *entry = open_reference(ref, &is_current);
	LobContent *content = &entry->state.content;
	int64		length = content_length(content, unit);
	int			nchars;
	int			nunits;
	int64		amount;

	count_characters(VARDATA_ANY(data), VARSIZE_ANY_EXHDR(data), ref->is_clob,
					 &nchars, &nunits);
	amount = unit == ORA_LOB_UTF16 ? nunits : nchars;
	if (amount == 0)
		invalid_argument("data");

	begin_change(entry);
	if (pos > length)
	{
		content_pad(content, pos - length);
		length = pos;
	}
	content_replace(content, pos, Min(amount, length - pos), unit,
					VARDATA_ANY(data), VARSIZE_ANY_EXHDR(data));
	return return_written(fcinfo, ref, entry, unit, is_current, 0);
}

Datum
ora_lob_ref_write_clob(PG_FUNCTION_ARGS)
{
	return ora_lob_ref_write(fcinfo);
}

Datum
ora_lob_ref_write_blob(PG_FUNCTION_ARGS)
{
	return ora_lob_ref_write(fcinfo);
}

/* ora_lob_append(ref, data, utf16) */
static Datum
ora_lob_ref_append(FunctionCallInfo fcinfo)
{
	const OraLobRef *ref = check_reference(fcinfo);
	varlena    *data = get_data(fcinfo, 1, ref);
	OraLobUnit	unit = get_unit(fcinfo, 2, ref);
	bool		is_current;
	LobEntry   *entry = open_reference(ref, &is_current);

	begin_change(entry);
	content_append(&entry->state.content, VARDATA_ANY(data), VARSIZE_ANY_EXHDR(data));
	return return_written(fcinfo, ref, entry, unit, is_current, 0);
}

Datum
ora_lob_ref_append_clob(PG_FUNCTION_ARGS)
{
	return ora_lob_ref_append(fcinfo);
}

Datum
ora_lob_ref_append_blob(PG_FUNCTION_ARGS)
{
	return ora_lob_ref_append(fcinfo);
}

/* ora_lob_trim(ref, newlen, utf16) */
Datum
ora_lob_ref_trim(PG_FUNCTION_ARGS)
{
	const OraLobRef *ref = check_reference(fcinfo);
	int64		newlen = get_position(fcinfo, 1, 0, "newlen");
	OraLobUnit	unit = get_unit(fcinfo, 2, ref);
	bool		is_current;
	LobEntry   *entry = open_reference(ref, &is_current);
	int64		length = content_length(&entry->state.content, unit);

	if (newlen > length)
		ereport(ERROR,
				(ora_errcode(-(ORAERR_TRIM_LENGTH)),
				 errmsg("specified trim length is greater than current LOB value's length"),
				 errdetail("The length is %" PRId64 ".", length)));
	begin_change(entry);
	if (newlen == 0)
		content_free(&entry->state.content);
	else
		content_replace(&entry->state.content, newlen, length - newlen, unit, NULL, 0);
	return return_written(fcinfo, ref, entry, unit, is_current, 0);
}

/* ora_lob_erase(ref, offset, amount, utf16) */
Datum
ora_lob_ref_erase(PG_FUNCTION_ARGS)
{
	const OraLobRef *ref = check_reference(fcinfo);
	int64		pos = get_position(fcinfo, 1, 1, "offset") - 1;
	int64		amount = get_position(fcinfo, 2, 1, "amount");
	OraLobUnit	unit = get_unit(fcinfo, 3, ref);
	bool		is_current;
	LobEntry   *entry = open_reference(ref, &is_current);
	int64		length = content_length(&entry->state.content, unit);

	amount = Min(amount, Max(length - pos, 0));
	begin_change(entry);
	if (amount > 0)
	{
		char	   *data = palloc(amount);

		memset(data, ref->is_clob ? ' ' : 0, amount);
		content_replace(&entry->state.content, pos, amount, unit, data, amount);
		pfree(data);
	}
	return return_written(fcinfo, ref, entry, unit, is_current, amount);
}

/*
 * The user must be the one that got the reference, since this one got the value
 * in the same result.
 */
static void
check_reference_user(const OraLobRef *ref)
{
	if (ref->userid != GetUserId())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("permission denied for LOB reference"),
				 errdetail("It was made for another user.")));
}

/*
 * Get the content to read: what is in the version of the row that the reference
 * is for or, if the reference has written, the LOB as it is now.
 *
 * As the user of the reference got the value with it, rights have to be checked
 * again only if others could have written in the meantime.
 */
static uint64
read_content(const OraLobRef *ref, LobContent *content)
{
	LobWriter  *writer = NULL;
	LobVersion *version = NULL;
	ItemPointerData tid = ref->tid;
	TransactionId xmin = ref->xmin;
	Relation	rel;
	HeapTuple	tuple;
	varlena    *value;
	uint64		result;

	check_reference_user(ref);
	lob_init();
	rel = open_lob_table(ref, AccessShareLock, false);
	writer = hash_search(lob_writers, &ref->id, HASH_FIND, NULL);
	if (writer != NULL)
	{
		ItemPointerData last_tid = writer->tid;
		TransactionId last_xmin = writer->xmin;

		if (heap_get_own_latest_tid(rel, &last_tid, &last_xmin))
		{
			tid = last_tid;
			xmin = last_xmin;
			version = lookup_version(ref->relid, ref->attno, &tid, xmin, false);
		}
	}
	else
		version = lookup_version(ref->relid, ref->attno, &tid, xmin, false);

	if (writer != NULL && version != NULL)
	{
		LobEntry   *entry = version->entry;

		if (entry != NULL ? entry->state.userid != ref->userid :
			(version->version != writer->version || writer->userid != ref->userid))
		{
			LobEntry	copy = {0};
			LobReceiver receiver;

			if (entry != NULL && entry->state.pending)
			{
				store_lob(entry);
				tid = entry->state.tid;
			}
			copy.state.queryrel = ref->queryrel;
			copy.state.queryattno = ref->queryattno;
			copy.state.relid = ref->relid;
			copy.state.tid = tid;
			copy.typid = TupleDescAttr(RelationGetDescr(rel), ref->attno - 1)->atttypid;
			run_statement(&copy, LOB_SELECT, NULL, &receiver);
			if (receiver.value == NULL)
				lob_replaced("The column is null.");
			result = entry != NULL ? entry->state.version : version->version;
			content_init(content, ref->is_clob);
			content_append(content, VARDATA_ANY(receiver.value),
						   VARSIZE_ANY_EXHDR(receiver.value));
			pfree(receiver.value);
			relation_close(rel, NoLock);
			return result;
		}
	}

	if (writer != NULL && version != NULL && version->entry != NULL &&
		version->entry->state.loaded)
	{
		content_copy(content, &version->entry->state.content);
		relation_close(rel, NoLock);
		return version->entry->state.version;
	}

	if (heap_own_version(rel, &tid, xmin, &tuple, NULL, NULL, NULL) == HEAP_OWN_NONE)
	{
		check_table_right(ref, GetUserId(), ACL_SELECT);
		if (check_enable_rls(ref->queryrel, GetUserId(), true) == RLS_ENABLED)
			row_not_usable(GetUserId());
		ereport(ERROR,
				(ora_errcode(-(ORAERR_SNAPSHOT_TOO_OLD)),
				 errmsg("snapshot too old"),
				 errdetail("The version of the row that the LOB was selected from no longer exists.")));
	}
	value = tuple_value(rel, tuple, ref->attno);
	if (value == NULL)
		lob_replaced("The column is null.");
	value = detoast_attr(value);
	result = version != NULL ? version->version : 0;
	content_init(content, ref->is_clob);
	content_append(content, VARDATA_ANY(value), VARSIZE_ANY_EXHDR(value));
	relation_close(rel, NoLock);
	return result;
}

static Datum
return_read(FunctionCallInfo fcinfo, Datum value, uint64 version)
{
	TupleDesc	tupdesc;
	Datum		values[2];
	bool		nulls[2] = {0};

	values[0] = value;
	values[1] = Int64GetDatum((int64) version);
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	return HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(tupdesc), values, nulls));
}

/* ora_lob_length(ref, utf16) */
Datum
ora_lob_ref_length(PG_FUNCTION_ARGS)
{
	const OraLobRef *ref = check_reference(fcinfo);
	OraLobUnit	unit = get_unit(fcinfo, 1, ref);
	LobContent	content;
	uint64		version = read_content(ref, &content);
	int64		length = content_length(&content, unit);

	content_free(&content);
	return return_read(fcinfo, Int64GetDatum(length), version);
}

/* ora_lob_read_clob(ref, offset, amount, utf16), and the same for BLOB */
static Datum
read_lob(FunctionCallInfo fcinfo, bool is_clob)
{
	const OraLobRef *ref = check_reference(fcinfo);
	int64		pos = get_position(fcinfo, 1, 1, "offset") - 1;
	int64		amount = get_position(fcinfo, 2, 0, "amount");
	OraLobUnit	unit = get_unit(fcinfo, 3, ref);
	LobContent	content;
	uint64		version;
	varlena    *result;

	if (is_clob != (bool) ref->is_clob)
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("the LOB is a %s", ref->is_clob ? "CLOB" : "BLOB")));
	version = read_content(ref, &content);
	pos = Min(pos, content_length(&content, unit));
	amount = Min(amount, content_length(&content, unit) - pos);
	result = content_get(&content, pos, amount, unit);
	content_free(&content);
	return return_read(fcinfo, PointerGetDatum(result), version);
}

Datum
ora_lob_ref_read_clob(PG_FUNCTION_ARGS)
{
	return read_lob(fcinfo, true);
}

Datum
ora_lob_ref_read_blob(PG_FUNCTION_ARGS)
{
	return read_lob(fcinfo, false);
}

/* ----------------------------------------------------------------
 *		Parameters of anonymous blocks
 * ----------------------------------------------------------------
 */

/*
 * Get the value of a reference from an earlier transaction.  This needs the
 * rights to read the row now, and it works only if the row hasn't changed since
 * then.  The user doesn't get to know which of the two is missing for a row.
 */
static varlena *
read_old_content(const OraLobRef *ref)
{
	Relation	rel;
	HeapTupleData tuple;
	Buffer		buffer;
	bool		same_row = false;
	LobReceiver receiver = {0};

	check_reference_user(ref);
	check_table_right(ref, GetUserId(), ACL_SELECT);

	/* as long as this snapshot sees the row, nothing else gets its place */
	PushActiveSnapshot(GetTransactionSnapshot());
	rel = open_lob_table(ref, AccessShareLock, true);
	if (rel != NULL)
	{
		tuple.t_self = ref->tid;
		if (heap_fetch(rel, GetActiveSnapshot(), &tuple, &buffer, false))
		{
			same_row = HeapTupleHeaderGetXmin(tuple.t_data) == ref->xmin;
			ReleaseBuffer(buffer);
		}
		if (same_row)
		{
			LobEntry	entry = {0};

			entry.state.queryrel = ref->queryrel;
			entry.state.queryattno = ref->queryattno;
			entry.state.relid = ref->relid;
			entry.state.tid = ref->tid;
			entry.typid = TupleDescAttr(RelationGetDescr(rel), ref->attno - 1)->atttypid;
			run_statement(&entry, LOB_FIND, NULL, &receiver);
		}
		relation_close(rel, NoLock);
	}
	PopActiveSnapshot();
	if (receiver.value == NULL)
		ereport(ERROR,
				(ora_errcode(-(ORAERR_SNAPSHOT_TOO_OLD)),
				 errmsg("snapshot too old"),
				 errdetail("The LOB was selected in an earlier transaction, and its row is not visible anymore.")));
	return receiver.value;
}

/*
 * A client passes a reference that it got.  Returns the value of the LOB and its
 * type, and sets "var" as if a query had assigned it to the variable.  The
 * conditions are the same as for reading through the reference, but it can also
 * be from an earlier transaction.  Then the block can only read the LOB.
 */
varlena *
OraLobFromClient(OraLobVar *var, const OraLobRef *ref, Oid *type)
{
	LobWriter  *writer;
	LobContent	content;
	varlena    *value;
	uint64		version;

	check_reference_value(ref);
	OraLobInitVar(var, ref, (Datum) 0);
	var->client = ref->userid;
	*type = get_atttype(ref->queryrel, ref->queryattno);
	if (ref->lxid != MyLocalTransactionId)
		return read_old_content(ref);

	version = read_content(ref, &content);
	value = content_get_all(&content);
	content_free(&content);

	/* after writes through the reference, it's as if the variable had written */
	writer = hash_search(lob_writers, &ref->id, HASH_FIND, NULL);
	if (writer != NULL && version != 0)
	{
		var->version = version;
		var->first_version = writer->first_version;
		var->tid = writer->tid;
		var->xmin = writer->xmin;
	}
	return value;
}

/*
 * Get the reference that a client may have for the LOB in a variable, which has
 * this value.  All of it is zero if we don't know where the LOB is, or if the
 * table has another value, as the client must not see more than the variable has.
 * All changes must have been stored.
 */
void
OraLobForClient(const OraLobVar *var, Datum value, OraLobRef *ref)
{
	ItemPointerData tid = var->ref.tid;
	TransactionId xmin = var->ref.xmin;
	Relation	rel;
	HeapTupleData tuple;
	Buffer		buffer;
	bool		equal = false;

	memset(ref, 0, sizeof(OraLobRef));
	if (!OidIsValid(var->ref.relid))
		return;
	if (var->ref.lxid != MyLocalTransactionId)
	{
		/* it can't be used anymore, and this tells the client why */
		*ref = var->ref;
		return;
	}

	rel = open_lob_table(&var->ref, AccessShareLock, true);
	if (rel == NULL)
		return;
	if (var->version != 0)
	{
		if (TransactionIdIsCurrentTransactionId(var->xmin))
		{
			tid = var->tid;
			xmin = var->xmin;
		}
		if (!heap_get_own_latest_tid(rel, &tid, &xmin))
		{
			relation_close(rel, NoLock);
			return;
		}
	}

	PushActiveSnapshot(GetTransactionSnapshot());
	tuple.t_self = tid;
	if (heap_fetch(rel, SnapshotAny, &tuple, &buffer, false))
	{
		if (HeapTupleHeaderGetXmin(tuple.t_data) == xmin)
		{
			varlena    *stored = tuple_value(rel, &tuple, var->ref.attno);
			Oid			toastrelid;
			Oid			toastid;

			/* for a large LOB, avoid to read it again */
			get_toast_id(stored, &toastrelid, &toastid);
			if (OidIsValid(toastid) && toastid == var->toastid &&
				toastrelid == var->toastrelid)
				equal = toast_raw_datum_size(PointerGetDatum(stored)) ==
					toast_raw_datum_size(value);
			else
				equal = same_value(stored, (varlena *) DatumGetPointer(value));
		}
		ReleaseBuffer(buffer);
	}
	PopActiveSnapshot();
	relation_close(rel, NoLock);
	if (!equal)
		return;

	*ref = var->ref;
	if (var->version != 0)
	{
		/* the client starts with what the variable has now */
		ref->id = ++lob_last_id;
		ref->userid = GetOuterUserId();
		ref->tid = tid;
		ref->xmin = xmin;
		compute_signature(ref, ref->signature);
	}
}

/* ----------------------------------------------------------------
 *		Statements that don't need the LOBs to be stored
 * ----------------------------------------------------------------
 */

/*
 * Could the function see the difference if LOBs are not stored?
 *
 * Statements that run inside of a volatile function store them, and take a new
 * snapshot.  In other functions, they use the snapshot of the calling query,
 * which was taken before.  Most functions in C don't look at tables.  Those in
 * pg_catalog that run a query are volatile and not parallel safe, as are some
 * that don't.
 */
static bool
function_sees_tables(Oid funcid, void *context)
{
	HeapTuple	tuple;
	Form_pg_proc proc;
	bool		result;

	switch (funcid)
	{
		case F_ORA_LOB_WRITE_ORA_LOB_REF_INT8_TEXT_BOOL:
		case F_ORA_LOB_WRITE_ORA_LOB_REF_INT8_BYTEA_BOOL:
		case F_ORA_LOB_APPEND_ORA_LOB_REF_TEXT_BOOL:
		case F_ORA_LOB_APPEND_ORA_LOB_REF_BYTEA_BOOL:
		case F_ORA_LOB_TRIM:
		case F_ORA_LOB_ERASE:
		case F_ORA_LOB_LENGTH:
		case F_ORA_LOB_READ_CLOB:
		case F_ORA_LOB_READ_BLOB:
			return false;
	}

	tuple = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	if (!HeapTupleIsValid(tuple))
		return true;
	proc = (Form_pg_proc) GETSTRUCT(tuple);
	if (proc->prolang == INTERNALlanguageId || proc->prolang == ClanguageId)
		result = proc->pronamespace == PG_CATALOG_NAMESPACE &&
			proc->provolatile == PROVOLATILE_VOLATILE &&
			proc->proparallel == PROPARALLEL_UNSAFE;
	else
		result = proc->provolatile != PROVOLATILE_VOLATILE;
	ReleaseSysCache(tuple);
	return result;
}

static bool
needs_flush_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, SubPlan) || IsA(node, AlternativeSubPlan) || IsA(node, SubLink) ||
		IsA(node, Query))
		return true;

	/* functions of packages and of routines are volatile */
	if (!(IsA(node, FuncExpr) &&
		  !FUNC_EXPR_FROM_PG_PROC(((FuncExpr *) node)->function_from)) &&
		check_functions_in_node(node, function_sees_tables, context))
		return true;
	return expression_tree_walker(node, needs_flush_walker, context);
}

bool
OraLobExprNeedsFlush(Node *expr)
{
	return needs_flush_walker(expr, NULL);
}

bool
OraLobStmtNeedsFlush(PlannedStmt *stmt)
{
	Plan	   *plan = stmt->planTree;

	if (stmt->commandType == CMD_UTILITY)
	{
		switch (nodeTag(stmt->utilityStmt))
		{
			case T_CallStmt:
				{
					FuncExpr   *func = ((CallStmt *) stmt->utilityStmt)->funcexpr;

					return func == NULL || needs_flush_walker((Node *) func, NULL);
				}
			case T_TransactionStmt: /* COMMIT does it itself */
			case T_DoStmt:
			case T_FetchStmt:
			case T_ClosePortalStmt:
				return false;
			default:
				return true;
		}
	}

	if (stmt->commandType != CMD_SELECT || stmt->subplans != NIL ||
		stmt->rowMarks != NIL || plan->lefttree != NULL || plan->righttree != NULL)
		return true;
	if (IsA(plan, Result))
	{
		if (needs_flush_walker(((Result *) plan)->resconstantqual, NULL))
			return true;
	}
	else if (IsA(plan, FunctionScan))
	{
		if (needs_flush_walker((Node *) ((FunctionScan *) plan)->functions, NULL))
			return true;
	}
	else
		return true;
	return needs_flush_walker((Node *) plan->targetlist, NULL) ||
		needs_flush_walker((Node *) plan->qual, NULL);
}

void
AtSuspend_OraLob(void)
{
	SET_ASIDE(lob_context);
	SET_ASIDE(lob_entries);
	SET_ASIDE(lob_versions);
	SET_ASIDE(lob_writers);
	SET_ASIDE(lob_last_version);
	SET_ASIDE(lob_start_versions);
	SET_ASIDE(lob_start_levels);
	SET_ASIDE(lob_lxid);
	SET_ASIDE(lob_memory);
	SET_ASIDE(ora_lob_pending);
	SET_ASIDE(ora_lob_rollback);
}
