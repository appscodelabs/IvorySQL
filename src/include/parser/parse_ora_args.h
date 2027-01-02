/*-------------------------------------------------------------------------
 *
 * parse_ora_args.h
 *	  Oracle's implicit conversions of routine arguments
 *
 * Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
 *
 * src/include/parser/parse_ora_args.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PARSE_ORA_ARGS_H
#define PARSE_ORA_ARGS_H

#include "catalog/namespace.h"
#include "nodes/primnodes.h"
#include "parser/parse_node.h"

/* Results of OraChooseCandidate other than the index of a candidate */
#define ORA_CANDIDATE_NONE			(-1)
#define ORA_CANDIDATE_AMBIGUOUS		(-2)

extern int	OraChooseCandidate(int nargs, const Oid *argtypes,
							   int ncandidates, Oid **declared,
							   const int *pathpos);
extern int	OraCountClassChanges(int nargs, const Oid *argtypes,
								 const Oid *declared);
extern bool OraIsNumberType(Oid type);
extern FuncCandidateList OraSelectUnknownCandidate(int nargs,
												   const Oid *argtypes,
												   FuncCandidateList candidates);
extern FuncCandidateList OraSelectNumericCandidate(int nargs,
												   const Oid *argtypes,
												   FuncCandidateList candidates);
extern Node *OraTruncateToInt8(ParseState *pstate, Node *node);
extern bool OraIsComparison(List *opname);
extern void OraCheckOperandTypes(ParseState *pstate, List *opname,
								 Oid ltype, Oid rtype, int location);
extern bool OraIsUntypedParam(Node *node);
extern bool OraIsNumberLiteral(Node *node, Oid integer_type);
extern Node *OraParamToNumber(ParseState *pstate, Node *node);
extern void OraIntegersToNumbers(ParseState *pstate, Node **ltree, Node **rtree);
extern Node *OraNumberToInteger(Node *node);
extern Oid	OraIntegerArithmeticType(Node *node);
extern void OraResolveOperandParams(ParseState *pstate, List *opname,
									Node **ltree, Node **rtree);
extern void OraConvertTextOperands(ParseState *pstate, List *opname,
								   Node **ltree, Node **rtree);
extern void OraResolveInParams(ParseState *pstate, Node **lexpr, List *rexprs);
extern void OraConvertArguments(ParseState *pstate, List *fargs,
								Oid *actual_arg_types,
								const Oid *declared_arg_types,
								bool builtin, CoercionForm cformat);

#endif							/* PARSE_ORA_ARGS_H */
