/* Included in indexcmds.c to reuse the release's private index-key analysis. */
#include "pgwhatif.h"

void pgwhatif_index_attributes(IndexInfo *info, IndexStmt *stmt, Relation heap, Oid am,
                               bool can_order, Oid *types, Oid *collations, Oid *opclasses,
                               Datum *options, int16 *flags)
{
    if (stmt->whereClause)
        CheckPredicate((Expr *)stmt->whereClause);
    ComputeIndexAttrs(
#if PG_VERSION_NUM >= 190000
        NULL,
#endif
        info, types, collations, opclasses,
#if PG_VERSION_NUM >= 170000
        options,
#endif
        flags, list_concat_copy(stmt->indexParams, stmt->indexIncludingParams), NIL,
        RelationGetRelid(heap), stmt->accessMethod, am, can_order, false,
#if PG_VERSION_NUM >= 180000
        false,
#endif
        InvalidOid, 0, NULL);
}

char *pgwhatif_child_index_name(IndexStmt *stmt, Oid nsp)
{
    List *columns = list_concat_copy(stmt->indexParams, stmt->indexIncludingParams);
    return ChooseIndexName(stmt->relation->relname, nsp, ChooseIndexColumnNames(columns), NIL,
                           false, false);
}
