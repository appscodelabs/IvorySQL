/*-------------------------------------------------------------------------
 *
 * ora_json.h
 *	  Oracle's types for dates and intervals in JSON
 *
 * Portions Copyright (c) 2027, IvorySQL Global Development Team
 *
 * src/include/utils/ora_json.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef ORA_JSON_H
#define ORA_JSON_H

#include "fmgr.h"

extern bool ora_json_is_date(Oid type);
extern char *ora_json_date_out(Datum value, Oid type);
extern bool ora_json_date_in(FmgrInfo *input, const char *str, Oid type,
							 Oid ioparam, int32 typmod, Node *escontext,
							 Datum *result, bool *failed);
extern Datum ora_json_truncate_date(Datum value);
extern void ora_json_date_error(const char *str, Oid type, Node *escontext);

#endif							/* ORA_JSON_H */
