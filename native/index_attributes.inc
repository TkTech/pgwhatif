#include "catalog/pg_authid_d.h"
#include "catalog_memory.h"
#include "catalog/pg_namespace_d.h"
#include "pgwhatif.h"
static PgwhatifIndexDefinition standalone_index;
static List *saved_paths;
/* Namespace lookup in a snapshot reads the overlay path, independent of GUCs.
 * DefineIndex restores the caller path for opclass and operator resolution. */
#define RestrictSearchPath() pgwhatif_set_namespace_path(list_make1_oid(PG_CATALOG_NAMESPACE))
static int save_ddl_path(void)
{
    saved_paths = lcons(pgwhatif_namespace_path(), saved_paths);
    return NewGUCNestLevel();
}
#define NewGUCNestLevel() save_ddl_path()
static void restore_ddl_path(bool commit, int level)
{
    AtEOXact_GUC(commit, level);
    pgwhatif_set_namespace_path(linitial(saved_paths));
    saved_paths = list_delete_first(saved_paths);
}
#define AtEOXact_GUC(commit, level) restore_ddl_path(commit, level)

void pgwhatif_set_index_descriptor(TupleDesc attrs)
{
    standalone_index.attrs = attrs;
}

/* DefineIndex resolves the name, opclasses, expressions, partition rules and creation flags.
 * index_create supplies its tuple descriptor before allocating physical storage. */
Oid pgwhatif_define_index(Oid table_id, IndexStmt *stmt)
{
    Oid saved_user;
    int saved_context;
    GetUserIdAndSecContext(&saved_user, &saved_context);
    SetUserIdAndSecContext(BOOTSTRAP_SUPERUSERID, saved_context);
    standalone_index = (PgwhatifIndexDefinition){0};
    ObjectAddress address = DefineIndex(
#if PG_VERSION_NUM >= 190000
        NULL,
#endif
        table_id, stmt, InvalidOid, InvalidOid, InvalidOid,
#if PG_VERSION_NUM >= 160000
        0, /* no progress counters */
#endif
        false, false, false, true, true);
    SetUserIdAndSecContext(saved_user, saved_context);
    return address.objectId;
}
