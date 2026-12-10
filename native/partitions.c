/* Build partition metadata using the pinned parser, bound checker and ordering. */
#include "postgres.h"
#include "miscadmin.h"
#include "utils/hsearch.h"
#include "catalog/partition.h"
#include "access/htup_details.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_partitioned_table.h"
#include "commands/defrem.h"
#include "parser/parser.h"
#include "parser/parse_utilcmd.h"
#include "partitioning/partbounds.h"
#include "partitioning/partdesc.h"
#include "utils/lsyscache.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/partcache.h"
#include "catalog_memory.h"
#include "snapshot.h"
#include "pgwhatif.h"

typedef struct ChildBound {
    Relation relation;
    PartitionBoundSpec *spec;
} ChildBound;

typedef struct Family {
    Oid oid;
    Relation parent;
    List *children;
} Family;

static HTAB *families;

void pgwhatif_partitions_reset(void)
{
    families = NULL;
}

static Family *family(Relation rel, HASHACTION action)
{
    if (!families) {
        HASHCTL ctl = {0};
        ctl.keysize = sizeof(Oid);
        ctl.entrysize = sizeof(Family);
        ctl.hcxt = pgwhatif_request_context();
        families =
            hash_create("partition families", 16, &ctl, HASH_BLOBS | HASH_ELEM | HASH_CONTEXT);
    }
    return hash_search(families, &rel->rd_id, action, NULL);
}

void pgwhatif_partition_key(Relation rel, JsonbContainer *spec)
{
    const char *strategy = pgwhatif_string_field(spec, "strategy", NULL);
    const char *definition = pgwhatif_string_field(spec, "definition", "");
    List *keys = pgwhatif_items(spec, "columns");
    if (!strategy ||
        (strcmp(strategy, "range") && strcmp(strategy, "list") && strcmp(strategy, "hash")))
        elog(ERROR, "unknown partition strategy");
    if (pgwhatif_items(spec, "expressions") || pgwhatif_items(spec, "opclasses"))
        elog(
            ERROR,
            "partition expressions and operator classes require the complete partition definition");
    StringInfoData sql;
    initStringInfo(&sql);
    appendStringInfoString(&sql, "CREATE TABLE p () PARTITION BY ");
    if (*definition) {
        if (keys)
            elog(ERROR, "supply partition columns or a complete definition");
        appendStringInfoString(&sql, definition);
    } else {
        ListCell *lc;
        appendStringInfo(&sql, "%s (", strategy);
        foreach (lc, keys)
            appendStringInfo(&sql, "%s%s", lc == list_head(keys) ? "" : ", ",
                             quote_identifier(pgwhatif_string_value(lfirst(lc))));
        appendStringInfoChar(&sql, ')');
    }
    List *raw = raw_parser(sql.data, RAW_PARSE_DEFAULT);
    if (list_length(raw) != 1 || !IsA(linitial_node(RawStmt, raw)->stmt, CreateStmt))
        elog(ERROR, "expected one partition definition");
    CreateStmt *stmt = (CreateStmt *)linitial_node(RawStmt, raw)->stmt;
    if (!stmt->partspec || stmt->options || stmt->tablespacename || stmt->accessMethod)
        elog(ERROR, "expected only a partition key");
#if PG_VERSION_NUM >= 160000
    if (stmt->partspec->strategy != strategy[0])
#else
    if (pg_strcasecmp(stmt->partspec->strategy, strategy))
#endif
        elog(ERROR, "inconsistent partition strategy");
    pgwhatif_define_partition_key(rel, stmt->partspec, sql.data);
}

void pgwhatif_partition_family(Relation rel)
{
    rel->rd_partdesc = palloc0(sizeof(PartitionDescData));
    Family *f = family(rel, HASH_ENTER);
    f->parent = rel;
    f->children = NIL;
}

void pgwhatif_attach(Relation child, JsonbContainer *spec)
{
    Relation parent = pgwhatif_snapshot_lookup(spec, "schema", "name");
    List *parsed;
    CreateStmt *statement;
    ParseState *pstate = make_parsestate(NULL);
    char *sql =
        psprintf("CREATE TABLE a PARTITION OF b %s", pgwhatif_string_field(spec, "bounds", NULL));
    parsed = raw_parser(sql, RAW_PARSE_DEFAULT);
    if (list_length(parsed) != 1 || !IsA(linitial_node(RawStmt, parsed)->stmt, CreateStmt))
        elog(ERROR, "expected a single partition bound");
    statement = (CreateStmt *)linitial_node(RawStmt, parsed)->stmt;
    if (!statement->partbound || statement->partspec || statement->options ||
        statement->tablespacename || statement->accessMethod || statement->tableElts)
        elog(ERROR, "expected a partition bound");
    pstate->p_sourcetext = sql;
    if (parent->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
        elog(ERROR, "invalid partition parent for %s", RelationGetRelationName(child));
    pgwhatif_store_bound(child, parent,
                         transformPartitionBound(pstate, parent, statement->partbound));
    free_parsestate(pstate);
}

void pgwhatif_store_bound(Relation child, Relation parent, PartitionBoundSpec *spec)
{
    Family *f = family(parent, HASH_FIND);
    FormData_pg_inherits link = {0};
    ChildBound *bound = palloc(sizeof(*bound));
    HeapTuple tuple, modified;
    int key = Anum_pg_class_oid, col = Anum_pg_class_relpartbound;
    Datum oid = ObjectIdGetDatum(child->rd_id), value;
    bool isnull = false;
    int i;
    if (!f || parent == child)
        elog(ERROR, "invalid partition parent for %s", RelationGetRelationName(child));
    {
        Relation ancestor = parent;
        while (ancestor->rd_rel->relispartition) {
            ancestor = pgwhatif_model_open(get_partition_parent(ancestor->rd_id, false), false);
            if (ancestor == child)
                elog(ERROR, "cycle in partition hierarchy");
        }
    }
    if (parent->rd_att->natts != child->rd_att->natts)
        elog(ERROR, "partition columns differ from parent");
    for (i = 0; i < parent->rd_att->natts; i++) {
        Form_pg_attribute a = TupleDescAttr(parent->rd_att, i);
        AttrNumber pos = get_attnum(child->rd_id, NameStr(a->attname));
        if (pos <= 0 || TupleDescAttr(child->rd_att, pos - 1)->atttypid != a->atttypid ||
            TupleDescAttr(child->rd_att, pos - 1)->atttypmod != a->atttypmod)
            elog(ERROR, "partition column differs from parent: %s", NameStr(a->attname));
    }
    bound->relation = child;
    bound->spec = spec;
    f->children = lappend(f->children, bound);

    /* Replace the variable-length bound while preserving the indexed tuple handle. */
    tuple = pgwhatif_cache_find(RelationRelationId, &key, 1, &oid);
    value = CStringGetTextDatum(nodeToString(bound->spec));
    modified = heap_modify_tuple_by_cols(tuple, pgwhatif_catalog_desc(RelationRelationId), 1, &col,
                                         &value, &isnull);
    *tuple = *modified;
    child->rd_rel = (Form_pg_class)GETSTRUCT(tuple);
    child->rd_rel->relispartition = true;
    parent->rd_rel->relhassubclass = true;
    link.inhparent = parent->rd_id;
    link.inhrelid = child->rd_id;
    link.inhseqno = 1;
    pgwhatif_catalog_fixed(InheritsRelationId, Natts_pg_inherits, &link, sizeof(link));
}

static PartitionDesc descriptor(Relation parent, PartitionBoundSpec **specs, Relation *children,
                                int n)
{
    PartitionDesc desc = palloc0(sizeof(*desc));
    int *order;
    int i;
    desc->nparts = n;
    desc->boundinfo = partition_bounds_create(specs, n, RelationGetPartitionKey(parent), &order);
    desc->oids = palloc(n * sizeof(Oid));
    desc->is_leaf = palloc(n * sizeof(bool));
    for (i = 0; i < n; i++) {
        if (order[i] < 0 || order[i] >= n)
            elog(ERROR, "invalid partition bound ordering");
        desc->oids[order[i]] = children[i]->rd_id;
        desc->is_leaf[order[i]] = children[i]->rd_rel->relkind != RELKIND_PARTITIONED_TABLE;
    }
    return desc;
}

/* Validate disjoint groups before combining them. Rebuilding a descriptor for
 * every child would repeatedly sort the entire partition set. */
static void validate(Relation parent, PartitionBoundSpec **specs, Relation *children, int n)
{
    int left = n / 2, i;
    PartitionDesc saved = parent->rd_partdesc;
    MemoryContext temporary, old;
    check_stack_depth();
    if (n == 1) {
        check_new_partition_bound(RelationGetRelationName(children[0]), parent, specs[0], NULL);
        return;
    }
    validate(parent, specs, children, left);
    validate(parent, specs + left, children + left, n - left);
    temporary =
        AllocSetContextCreate(CurrentMemoryContext, "partition validation", ALLOCSET_SMALL_SIZES);
    old = MemoryContextSwitchTo(temporary);
    parent->rd_partdesc = descriptor(parent, specs, children, left);
    for (i = left; i < n; i++)
        check_new_partition_bound(RelationGetRelationName(children[i]), parent, specs[i], NULL);
    parent->rd_partdesc = saved;
    MemoryContextSwitchTo(old);
    MemoryContextDelete(temporary);
}

static void finish_family(Family *f, bool validate_bounds)
{
    int n = list_length(f->children), i = 0;
    PartitionBoundSpec **specs;
    Relation *children;
    ListCell *lc;
    if (!n)
        return;
    specs = palloc(n * sizeof(*specs));
    children = palloc(n * sizeof(*children));
    foreach (lc, f->children) {
        ChildBound *b = lfirst(lc);
        specs[i] = b->spec;
        children[i++] = b->relation;
    }
    if (validate_bounds)
        validate(f->parent, specs, children, n);
    f->parent->rd_partdesc = descriptor(f->parent, specs, children, n);
    if (f->parent->rd_partdesc->boundinfo->default_index >= 0) {
        int key = Anum_pg_partitioned_table_partrelid;
        Datum oid = ObjectIdGetDatum(f->oid);
        HeapTuple tup = pgwhatif_cache_find(PartitionedRelationId, &key, 1, &oid);
        ((Form_pg_partitioned_table)GETSTRUCT(tup))->partdefid =
            f->parent->rd_partdesc->oids[f->parent->rd_partdesc->boundinfo->default_index];
    }
}

void pgwhatif_refresh_partitions(Oid parent)
{
    Family *f = hash_search(families, &parent, HASH_FIND, NULL);
    /* DefineRelation already checked the new bound against this parent. */
    finish_family(f, false);
}

void pgwhatif_finish_partitions(void)
{
    HASH_SEQ_STATUS cursor;
    Family *f;
    if (!families)
        return;
    hash_seq_init(&cursor, families);
    while ((f = hash_seq_search(&cursor)) != NULL)
        finish_family(f, true);
}
