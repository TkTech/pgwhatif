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
    char *strategy = pgwhatif_string_field(spec, "strategy", NULL);
    List *keys = pgwhatif_items(spec, "columns");
    int n = list_length(keys), i = 0;
    char code;
    AttrNumber atts[INDEX_MAX_KEYS];
    Oid classes[INDEX_MAX_KEYS], collations[INDEX_MAX_KEYS];
    Datum values[Natts_pg_partitioned_table] = {0};
    bool nulls[Natts_pg_partitioned_table] = {0};
    ListCell *lc;
    Family *f;
    if (pgwhatif_items(spec, "expressions") || pgwhatif_items(spec, "opclasses"))
        elog(ERROR, "unsupported partition key expression or operator class");
    if (!strcmp(strategy, "range"))
        code = PARTITION_STRATEGY_RANGE;
    else if (!strcmp(strategy, "list"))
        code = PARTITION_STRATEGY_LIST;
    else if (!strcmp(strategy, "hash"))
        code = PARTITION_STRATEGY_HASH;
    else
        elog(ERROR, "unknown partition strategy %s", strategy);
    if (n < 1 || n > INDEX_MAX_KEYS || (code == PARTITION_STRATEGY_LIST && n != 1))
        elog(ERROR, "invalid partition key column count");
    foreach (lc, keys) {
        Form_pg_attribute a;
        atts[i] = get_attnum(rel->rd_id, pgwhatif_string_value(lfirst(lc)));
        if (atts[i] <= 0)
            elog(ERROR, "unknown partition key column");
        a = TupleDescAttr(rel->rd_att, atts[i] - 1);
        classes[i] = GetDefaultOpClass(a->atttypid, code == PARTITION_STRATEGY_HASH ? HASH_AM_OID
                                                                                    : BTREE_AM_OID);
        if (!OidIsValid(classes[i]))
            elog(ERROR, "no default partition operator class for type %u", a->atttypid);
        collations[i++] = a->attcollation;
    }
    values[Anum_pg_partitioned_table_partrelid - 1] = rel->rd_id;
    values[Anum_pg_partitioned_table_partstrat - 1] = code;
    values[Anum_pg_partitioned_table_partnatts - 1] = n;
    values[Anum_pg_partitioned_table_partattrs - 1] = PointerGetDatum(buildint2vector(atts, n));
    values[Anum_pg_partitioned_table_partclass - 1] = PointerGetDatum(buildoidvector(classes, n));
    values[Anum_pg_partitioned_table_partcollation - 1] =
        PointerGetDatum(buildoidvector(collations, n));
    nulls[Anum_pg_partitioned_table_partexprs - 1] = true;
    pgwhatif_catalog_insert(PartitionedRelationId, values, nulls);
    rel->rd_rel->relkind = RELKIND_PARTITIONED_TABLE;
    rel->rd_rel->relam = InvalidOid;
    rel->rd_partdesc = palloc0(sizeof(PartitionDescData));
    f = family(rel, HASH_ENTER);
    f->parent = rel;
    f->children = NIL;
}

void pgwhatif_attach(Relation child, JsonbContainer *spec)
{
    Relation parent = pgwhatif_snapshot_lookup(spec, "schema", "name");
    Family *f = family(parent, HASH_FIND);
    FormData_pg_inherits link = {0};
    List *parsed;
    CreateStmt *statement;
    ParseState *pstate = make_parsestate(NULL);
    ChildBound *bound = palloc(sizeof(*bound));
    char *sql =
        psprintf("CREATE TABLE a PARTITION OF b %s", pgwhatif_string_field(spec, "bounds", NULL));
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
    parsed = raw_parser(sql, RAW_PARSE_DEFAULT);
    if (list_length(parsed) != 1 || !IsA(linitial_node(RawStmt, parsed)->stmt, CreateStmt))
        elog(ERROR, "expected a single partition bound");
    statement = (CreateStmt *)linitial_node(RawStmt, parsed)->stmt;
    if (!statement->partbound || statement->partspec || statement->options ||
        statement->tablespacename || statement->accessMethod || statement->tableElts)
        elog(ERROR, "expected a partition bound");
    pstate->p_sourcetext = sql;
    bound->relation = child;
    bound->spec = transformPartitionBound(pstate, parent, statement->partbound);
    free_parsestate(pstate);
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

void pgwhatif_finish_partitions(void)
{
    HASH_SEQ_STATUS cursor;
    Family *f;
    if (!families)
        return;
    hash_freeze(families);
    hash_seq_init(&cursor, families);
    while ((f = hash_seq_search(&cursor)) != NULL) {
        int n = list_length(f->children), i = 0;
        PartitionBoundSpec **specs;
        Relation *children;
        ListCell *lc;
        if (!n)
            continue;
        specs = palloc(n * sizeof(*specs));
        children = palloc(n * sizeof(*children));
        foreach (lc, f->children) {
            ChildBound *b = lfirst(lc);
            specs[i] = b->spec;
            children[i++] = b->relation;
        }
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
}
