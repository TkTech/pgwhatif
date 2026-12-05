/* Snapshot implementation of PostgreSQL's access/common/relation.c interface. */
#include "postgres.h"

#include "access/relation.h"
#include "catalog/namespace.h"

#include "catalog_memory.h"

Relation relation_open(Oid relationId, LOCKMODE lockmode)
{
    return pgwhatif_model_open(relationId, false);
}

Relation try_relation_open(Oid relationId, LOCKMODE lockmode)
{
    return pgwhatif_model_open(relationId, true);
}

Relation relation_openrv_extended(const RangeVar *relation, LOCKMODE lockmode, bool missing_ok)
{
    Oid oid = RangeVarGetRelid(relation, NoLock, missing_ok);
    return pgwhatif_model_open(oid, missing_ok);
}

Relation relation_openrv(const RangeVar *relation, LOCKMODE lockmode)
{
    return relation_openrv_extended(relation, lockmode, false);
}

void relation_close(Relation relation, LOCKMODE lockmode)
{
    /* The request owns the descriptor and releases it with the snapshot. */
}
