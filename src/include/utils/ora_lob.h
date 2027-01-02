/*-------------------------------------------------------------------------
 *
 * ora_lob.h
 *	  Writing to LOBs that are in a table, through references to them
 *
 * Portions Copyright (c) 2026, IvorySQL Global Development Team
 *
 * src/include/utils/ora_lob.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef ORA_LOB_H
#define ORA_LOB_H

#include "access/attnum.h"
#include "access/tupdesc.h"
#include "executor/tuptable.h"
#include "nodes/plannodes.h"
#include "storage/itemptr.h"
#include "tcop/dest.h"

#define ORA_LOB_SIGNATURE_LEN	20
#define ORA_LOB_REF_FORMAT		1
/* not a reference: the value is that of the parameter "id" of the query */
#define ORA_LOB_REF_PARAM		255
/* not a reference: a function has returned the value */
#define ORA_LOB_REF_FUNCTION	254

/*
 * Reference to a LOB: one column of one version of a row.  This is also the
 * format of the type ora_lob_ref.  It has no padding, as all of it in front of
 * the signature is signed.
 */
typedef struct OraLobRef
{
	uint64		id;				/* each reference has its own */
	uint32		lxid;			/* local transaction */
	Oid			queryrel;		/* table as named in the query, ... */
	Oid			relid;			/* ... and the one with the row */
	uint32		relfilenumber;	/* changes if the table is rewritten */
	TransactionId xmin;			/* tells a reused tid from the original */
	Oid			userid;			/* the user that got the reference */
	ItemPointerData tid;
	int16		queryattno;
	int16		attno;
	uint8		is_clob;
	uint8		format;			/* ORA_LOB_REF_FORMAT */
	uint8		signature[ORA_LOB_SIGNATURE_LEN];
} OraLobRef;

StaticAssertDecl(sizeof(OraLobRef) == 64, "OraLobRef has padding");

/*
 * The LOB of a table that a variable of PL/iSQL has.  If ref.relid is 0, we
 * don't know where it is, and can't write to it.
 */
typedef struct OraLobVar
{
	OraLobRef	ref;			/* as in the result of the query */
	uint64		version;		/* of the last write, 0 if there was none */
	uint64		first_version;	/* of the first write */
	ItemPointerData tid;		/* of the row at the last write */
	TransactionId xmin;
	Oid			toastrelid;		/* If the value is what the query returned, and
								 * this was a TOAST pointer: its table ... */
	Oid			toastid;		/* ... and value, else 0 */
	Oid			client;			/* If a client has passed the reference, its
								 * user, who also needs the rights to write.
								 * 0 if these were checked. */
} OraLobVar;

/*
 * Writes that were rolled back: those with this version or a later one in this
 * transaction.  PL/iSQL resets "from" when its variables are right again.
 */
typedef struct OraLobRollback
{
	uint64		from;			/* 0 if there were none */
	uint32		lxid;
} OraLobRollback;

/*
 * The value of a variable of PL/iSQL that a procedure of DBMS_LOB changes in
 * place.  It is an ordinary value with some space after it, so that appending
 * doesn't copy the whole LOB each time.
 */
typedef struct OraLobBuffer
{
	struct varlena *value;
	Size		capacity;		/* bytes that the value can have */
	Datum	   *variable;		/* gets the new pointer if the value moves */
	int64		known_chars;	/* so many characters ... */
	int64		known_bytes;	/* ... are at the start in so many bytes */
	bool		changed;		/* the last change, in bytes: */
	int64		start;
	int64		old_len;
	int64		new_len;
} OraLobBuffer;

/* Passes rows on without their last columns */
typedef struct OraLobFilter
{
	DestReceiver pub;
	DestReceiver *dest;
	int			nhidden;
	TupleTableSlot *slot;
} OraLobFilter;

/* What the offsets and lengths count */
typedef enum OraLobUnit
{
	ORA_LOB_BYTES,
	ORA_LOB_CHARS,
	ORA_LOB_UTF16,
} OraLobUnit;

/* number of LOBs with changes that are not in the table yet */
extern PGDLLIMPORT int ora_lob_pending;

/* GUCs */
extern PGDLLIMPORT bool ora_lob_references;
extern PGDLLIMPORT int ora_lob_write_buffers;

extern void OraLobAddReferences(struct Query *query, int how);
extern int	OraLobCountReferences(TupleDesc tupdesc);
extern int	OraLobReferencedColumn(TupleDesc tupdesc, int pos);
extern DestReceiver *OraLobInitFilter(OraLobFilter *filter, DestReceiver *dest, int nhidden);

extern void OraLobFlushAll(void);
extern bool OraLobChangedInSubXact(void);
extern bool OraLobExprNeedsFlush(Node *expr);
extern bool OraLobStmtNeedsFlush(PlannedStmt *stmt);

/* Write all changes to the tables */
static inline void
OraLobFlush(void)
{
	if (unlikely(ora_lob_pending > 0))
		OraLobFlushAll();
}

/* The same before a statement, unless it cannot see the difference */
static inline void
OraLobFlushForStmt(PlannedStmt *stmt)
{
	if (unlikely(ora_lob_pending > 0) && OraLobStmtNeedsFlush(stmt))
		OraLobFlushAll();
}

/* ... and before an expression is evaluated without a statement */
static inline void
OraLobFlushForExpr(Node *expr)
{
	if (unlikely(ora_lob_pending > 0) && OraLobExprNeedsFlush(expr))
		OraLobFlushAll();
}

/* For PL/iSQL: a variable has a reference and a value */
extern PGDLLIMPORT OraLobRollback ora_lob_rollback;

extern void OraLobInitVar(OraLobVar *var, const OraLobRef *ref, Datum value);
extern bool OraLobGetCurrent(OraLobVar *var, struct varlena **value);
extern void OraLobSetCurrent(OraLobVar *var, struct varlena *value,
							 const OraLobBuffer *buffer);
extern struct varlena *OraLobRestore(OraLobVar *var, const OraLobRollback *rollback);

/* The parameters of a block that a client runs */
extern struct varlena *OraLobFromClient(OraLobVar *var, const OraLobRef *ref, Oid *type);
extern void OraLobForClient(const OraLobVar *var, Datum value, OraLobRef *ref);

/* The buffer for the procedure of DBMS_LOB that is running, or NULL */
extern PGDLLIMPORT OraLobBuffer *ora_lob_buffer;

extern OraLobBuffer *OraLobMakeBuffer(MemoryContext context, Datum *variable);
extern char *OraLobBufferReplace(OraLobBuffer *buffer, int64 start, int64 old_len,
								 int64 new_len);

extern bool OraTypeIsLob(Oid typid, bool *is_clob);
extern bool OraTypeHasLob(Oid typid);

#endif							/* ORA_LOB_H */
