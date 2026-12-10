#include "catalog/pg_authid_d.h"

/* Run the selected major's FK validation and operator resolution. A captured
 * constraint already owns its name. An authored one must choose or validate it. */
Oid pgwhatif_define_fk(Relation rel, Constraint *fk, bool authored)
{
    ObjectAddress result;
    Oid caller;
    int context;
    GetUserIdAndSecContext(&caller, &context);
    SetUserIdAndSecContext(BOOTSTRAP_SUPERUSERID, context);
    if (authored)
        result = ATExecAddConstraint(NULL, NULL, rel, fk, true, false, NoLock);
    else
        result = ATAddForeignKeyConstraint(NULL, NULL, rel, fk, true, false, NoLock);
    SetUserIdAndSecContext(caller, context);
    return result.objectId;
}

/* Restore a captured partition key through the same analysis as DefineRelation. */
void pgwhatif_define_partition_key(Relation rel, PartitionSpec *part, const char *sql)
{
    int count = list_length(part->partParams);
    AttrNumber attrs[PARTITION_MAX_KEYS];
    Oid classes[PARTITION_MAX_KEYS], collations[PARTITION_MAX_KEYS];
    List *expressions = NIL;
    ParseState *state = make_parsestate(NULL);
    state->p_sourcetext = sql;
    if (count < 1 || count > PARTITION_MAX_KEYS)
        elog(ERROR, "invalid partition key column count");
#if PG_VERSION_NUM >= 160000
    part = transformPartitionSpec(rel, part);
    char strategy = part->strategy;
#else
    char strategy;
    part = transformPartitionSpec(rel, part, &strategy);
#endif
    ComputePartitionAttrs(state, rel, part->partParams, attrs, &expressions, classes, collations,
                          strategy);
    StorePartitionKey(rel, strategy, count, attrs, expressions, classes, collations);
    free_parsestate(state);
}
