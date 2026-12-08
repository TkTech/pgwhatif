/* Snapshot objects are catalog tuples and planner relation descriptors.
 * Each request owns its overlay and discards it in one context reset. */
#include "postgres.h"
#include <math.h>
#include "access/tableam.h"
#include "access/attmap.h"
#include "partitioning/partdesc.h"
#include "rewrite/rewriteManip.h"
#include "utils/partcache.h"
#include "miscadmin.h"
#include "access/amapi.h"
#include "access/reloptions.h"
#include "catalog/pg_index.h"
#include "catalog/index.h"
#include "catalog/pg_constraint.h"
#include "catalog/heap.h"
#include "commands/defrem.h"
#include "nodes/execnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_utilcmd.h"
#include "parser/parse_coerce.h"
#include "access/sysattr.h"
#include "access/htup_details.h"
#include "catalog/namespace.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_class.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_type.h"
#include "utils/syscache.h"
#include "access/brin.h"
#include "catalog_memory.h"
#include "parser/parse_type.h"
#include "pgwhatif.h"
#include "snapshot.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/typcache.h"

typedef struct SnapshotRelation {
    Oid oid;
    Relation relation;
    double rows;
    BlockNumber pages;
    double visible;
    IndexInfo *index_info;
    const char **defaults;
    JsonbContainer *check_spec;
    bool referenced_by_fk;
    bool attached_index;
    bool use_catalog_density;
    int height;
} SnapshotRelation;

#define FIRST_SNAPSHOT_OID 0x40000000

static HTAB *relations;
static Oid next_oid;
static void estimate_heap(Relation rel, int32 *widths, BlockNumber *pages, double *rows,
                          double *visible)
{
    table_block_relation_estimate_size(rel, widths, pages, rows, visible,
                                       MAXALIGN(SizeofHeapTupleHeader) + sizeof(ItemIdData),
                                       BLCKSZ - SizeOfPageHeaderData);
}

static const TableAmRoutine planner_heap = {
    .relation_estimate_size = estimate_heap,
    .type = T_TableAmRoutine,
};

/* OIDs above FirstNormalObjectId in the snapshot are private to this call. */
void pgwhatif_snapshot_reset(void)
{
    pgwhatif_partitions_reset();
    relations = NULL;
    if (!next_oid)
        next_oid = FIRST_SNAPSHOT_OID;
    pgwhatif_overlay_reset();
}

Oid pgwhatif_type(const char *spec, int32 *mod)
{
    Oid oid;
#if PG_VERSION_NUM >= 160000
    parseTypeString(spec, &oid, mod, NULL);
#else
    parseTypeString(spec, &oid, mod, false);
#endif
    return oid;
}

static const char *identifier(JsonbContainer *obj, const char *key, const char *fallback)
{
    char *name = pgwhatif_string_field(obj, key, fallback);
    if (!*name || strlen(name) >= NAMEDATALEN)
        elog(ERROR, "invalid snapshot identifier for %s", key);
    return name;
}

static Oid namespace_for(const char *name)
{
    FormData_pg_namespace row = {0};
    Oid existing;
    if (!strncmp(name, "pg_", 3) || !strcmp(name, "information_schema"))
        elog(ERROR, "system schemas are reserved");
    existing = get_namespace_oid(name, true);
    if (OidIsValid(existing))
        return existing;
    row.oid = next_oid++;
    namestrcpy(&row.nspname, name);
    row.nspowner = BOOTSTRAP_SUPERUSERID;
    pgwhatif_catalog_fixed(NamespaceRelationId, Anum_pg_namespace_nspowner, &row,
                           offsetof(FormData_pg_namespace, nspowner) + sizeof(row.nspowner));
    return row.oid;
}

static SnapshotRelation *relation_entry(Oid oid, HASHACTION action)
{
    if (!relations) {
        HASHCTL ctl = {0};
        ctl.keysize = sizeof(Oid);
        ctl.entrysize = sizeof(SnapshotRelation);
        ctl.hcxt = CurrentMemoryContext;
        relations =
            hash_create("snapshot relations", 64, &ctl, HASH_BLOBS | HASH_ELEM | HASH_CONTEXT);
    }
    return hash_search(relations, &oid, action, NULL);
}

static Relation descriptor(Oid oid, Form_pg_class row, TupleDesc attrs)
{
    SnapshotRelation *entry = relation_entry(oid, HASH_ENTER);
    Relation relation = palloc0(sizeof(*relation));
    relation->rd_id = oid;
    relation->rd_rel = row;
    relation->rd_att = attrs;
    relation->rd_tableam = &planner_heap;
    relation->rd_isvalid = relation->rd_indexvalid = relation->rd_statvalid =
        relation->rd_fkeyvalid = true;
    /* dynahash initializes only the key of a new entry. */
    *entry = (SnapshotRelation){.oid = oid,
                                .relation = relation,
                                .rows = Max(row->reltuples, 0),
                                .pages = Max(row->relpages, 0),
                                .visible = row->relallvisible,
                                .height = -1};
    return relation;
}

Relation pgwhatif_model_open(Oid oid, bool missing_ok)
{
    SnapshotRelation *entry = relation_entry(oid, HASH_FIND);
    if (entry)
        return entry->relation;
    if (pgwhatif_has_catalog(oid)) {
        int column = Anum_pg_class_oid;
        Datum key = ObjectIdGetDatum(oid);
        HeapTuple tuple = pgwhatif_cache_find(RelationRelationId, &column, 1, &key);
        if (tuple)
            return descriptor(oid, (Form_pg_class)GETSTRUCT(tuple), pgwhatif_catalog_desc(oid));
    }
    if (!missing_ok)
        elog(ERROR, "relation %u is unavailable in the snapshot", oid);
    return NULL;
}

static void column_stats(JsonbContainer *col, Form_pg_attribute attr, bool inherited)
{
    Datum values[Natts_pg_statistic] = {0};
    bool nulls[Natts_pg_statistic] = {0};
    Oid type = attr->atttypid;
    if (!(pgwhatif_field(col, "n_distinct") || pgwhatif_field(col, "avg_width") ||
          pgwhatif_field(col, "null_frac") || pgwhatif_field(col, "correlation")))
        return;
    memset(nulls + Anum_pg_statistic_stanumbers1 - 1, true,
           Natts_pg_statistic - Anum_pg_statistic_stanumbers1 + 1);
    values[Anum_pg_statistic_starelid - 1] = ObjectIdGetDatum(attr->attrelid);
    values[Anum_pg_statistic_staattnum - 1] = Int16GetDatum(attr->attnum);
    values[Anum_pg_statistic_stainherit - 1] = BoolGetDatum(inherited);
    values[Anum_pg_statistic_stawidth - 1] = Int32GetDatum((int32)pgwhatif_number(
        col, "avg_width", get_typavgwidth(type, attr->atttypmod), 0, INT_MAX));
    values[Anum_pg_statistic_stanullfrac - 1] =
        Float4GetDatum(pgwhatif_number(col, "null_frac", 0, 0, 1));
    values[Anum_pg_statistic_stadistinct - 1] =
        Float4GetDatum(pgwhatif_number(col, "n_distinct", 0, -1, 1e18));
    if (pgwhatif_field(col, "correlation")) {
        Oid op = lookup_type_cache(type, TYPECACHE_LT_OPR)->lt_opr;
        if (OidIsValid(op)) {
            Datum value = Float4GetDatum(pgwhatif_number(col, "correlation", 0, -1, 1));
            values[Anum_pg_statistic_stakind1 - 1] = Int16GetDatum(STATISTIC_KIND_CORRELATION);
            values[Anum_pg_statistic_staop1 - 1] = ObjectIdGetDatum(op);
            values[Anum_pg_statistic_stacoll1 - 1] = ObjectIdGetDatum(attr->attcollation);
            values[Anum_pg_statistic_stanumbers1 - 1] =
                PointerGetDatum(construct_array(&value, 1, FLOAT4OID, 4, true, TYPALIGN_INT));
            nulls[Anum_pg_statistic_stanumbers1 - 1] = false;
        }
    }
    pgwhatif_catalog_insert(StatisticRelationId, values, nulls);
}

void pgwhatif_snapshot_table(JsonbContainer *spec)
{
    const char *name = identifier(spec, "name", NULL);
    Oid nsp = namespace_for(identifier(spec, "schema", "public"));
    List *columns = pgwhatif_items(spec, "columns");
    int natts = list_length(columns);
    TupleDesc attrs;
    FormData_pg_class row = {0};
    HeapTuple tuple;
    Relation rel;
    SnapshotRelation *entry;
    ListCell *lc;
    double width = MAXALIGN(SizeofHeapTupleHeader);
    double rows = pgwhatif_number(spec, "rows", -1, 0, 1e18);
    double pages = pgwhatif_number(spec, "pages", -1, 0, MaxBlockNumber);
    int i = 0;
    if (pgwhatif_flag(spec, "row_security", false))
        elog(ERROR, "row-level security requires policy and role context for table %s", name);
    if (pgwhatif_items(spec, "inherits"))
        elog(ERROR, "ordinary inheritance is unsupported for table %s", name);
    if (natts < 1 || natts > MaxHeapAttributeNumber)
        elog(ERROR, "invalid number of columns in %s", name);
    if (OidIsValid(get_relname_relid(name, nsp)))
        elog(ERROR, "duplicate relation %s", name);
    row.oid = next_oid++;
    namestrcpy(&row.relname, name);
    row.relnamespace = nsp;
    row.relowner = BOOTSTRAP_SUPERUSERID;
    row.relkind = RELKIND_RELATION;
    row.relpersistence = RELPERSISTENCE_PERMANENT;
    row.relam = HEAP_TABLE_AM_OID;
    row.relnatts = natts;
    attrs = CreateTemplateTupleDesc(natts);
    /* PostgreSQL exposes ctid and the other system attributes via pg_attribute.
     * They are addressable by name and negative attnum, outside the tuple descriptor. */
    for (AttrNumber n = -1; n > FirstLowInvalidHeapAttributeNumber; n--) {
        FormData_pg_attribute attr = *SystemAttributeDefinition(n);
        attr.attrelid = row.oid;
        pgwhatif_catalog_fixed(AttributeRelationId, Anum_pg_attribute_attcollation, &attr,
                               ATTRIBUTE_FIXED_PART_SIZE);
    }
    foreach (lc, columns) {
        JsonbContainer *column = pgwhatif_object(lfirst(lc));
        int32 mod;
        Oid type = pgwhatif_type(pgwhatif_string_field(column, "type", NULL), &mod);
        const char *colname = identifier(column, "name", NULL);
        Form_pg_attribute attr;
        if (get_attnum(row.oid, colname) != InvalidAttrNumber)
            elog(ERROR, "duplicate column %s", colname);
        TupleDescInitEntry(attrs, i + 1, colname, type, mod, 0);
        attr = TupleDescAttr(attrs, i);
        attr->attrelid = row.oid;
        attr->attnotnull = !pgwhatif_flag(column, "nullable", true);
        if (pgwhatif_field(column, "collation")) {
            char *coll = pgwhatif_string_field(column, "collation", NULL);
            if (strcmp(coll, "C") && strcmp(coll, "POSIX"))
                elog(ERROR, "unsupported column collation %s", coll);
            if (!OidIsValid(attr->attcollation))
                elog(ERROR, "type of column %s is not collatable", colname);
            attr->attcollation =
                get_collation_oid(list_make2(makeString("pg_catalog"), makeString(coll)), false);
        }
        char *identity = pgwhatif_string_field(column, "identity", "");
        char *gen = pgwhatif_string_field(column, "generated", "");
        if (*identity) {
            if (strcmp(identity, "always") && strcmp(identity, "by default"))
                elog(ERROR, "invalid identity kind on %s", colname);
            attr->attidentity = !strcmp(identity, "always") ? 'a' : 'd';
        }
        if (*gen) {
            if (!strcmp(gen, "stored"))
                attr->attgenerated = 's';
#if PG_VERSION_NUM >= 180000
            else if (!strcmp(gen, "virtual"))
                attr->attgenerated = 'v';
#endif
            else
                elog(ERROR, "unsupported generated column kind %s on %s", gen, colname);
        }
        attr->atthasdef = pgwhatif_field(column, "default_expr") || attr->attgenerated;
        if (attr->attnotnull || attr->attgenerated || attr->atthasdef) {
            if (!attrs->constr)
                attrs->constr = palloc0(sizeof(TupleConstr));
            attrs->constr->has_not_null |= attr->attnotnull;
            attrs->constr->has_generated_stored |= (attr->attgenerated == 's');
#if PG_VERSION_NUM >= 180000
            attrs->constr->has_generated_virtual |= (attr->attgenerated == 'v');
#endif
        }
#if PG_VERSION_NUM >= 180000
        populate_compact_attribute(attrs, i);
        if (attr->attnotnull)
            TupleDescCompactAttr(attrs, i)->attnullability = ATTNULLABLE_VALID;
#endif
        pgwhatif_catalog_fixed(AttributeRelationId, Anum_pg_attribute_attcollation, attr,
                               ATTRIBUTE_FIXED_PART_SIZE);
        column_stats(column, attr, false);
        if (pgwhatif_field(column, "inherited_stats"))
            column_stats(pgwhatif_object(pgwhatif_field(column, "inherited_stats")), attr, true);
        width += pgwhatif_number(column, "avg_width", get_typavgwidth(type, mod), 0, INT_MAX);
        i++;
    }
#if PG_VERSION_NUM >= 190000
    TupleDescFinalize(attrs);
#endif
    if (rows < 0) {
        rows = pages < 0 ? 1000 : floor(pages * BLCKSZ / width);
        pgwhatif_warning(
            psprintf("%s: row count estimated from available size information.", name));
    }
    if (pages < 0) {
        pages = Min(MaxBlockNumber, ceil(rows * width / BLCKSZ));
        pgwhatif_warning(psprintf("%s: estimated heap pages from row count and width.", name));
    }
    {
        HeapTuple prototype = SearchSysCache1(TYPEOID, ObjectIdGetDatum(RECORDOID));
        FormData_pg_type type = *((Form_pg_type)GETSTRUCT(prototype));
        type.oid = next_oid++;
        namestrcpy(&type.typname, name);
        type.typnamespace = nsp;
        type.typowner = BOOTSTRAP_SUPERUSERID;
        type.typtype = TYPTYPE_COMPOSITE;
        type.typcategory = TYPCATEGORY_COMPOSITE;
        type.typrelid = row.oid;
        type.typarray = InvalidOid;
        pgwhatif_catalog_fixed(TypeRelationId, Anum_pg_type_typcollation, &type, sizeof(type));
        row.reltype = attrs->tdtypeid = type.oid;
        ReleaseSysCache(prototype);
    }
    row.relpages = pgwhatif_number(spec, "catalog_pages", Min(pages, INT_MAX), 0, INT_MAX);
    row.reltuples = pgwhatif_number(spec, "catalog_tuples", rows, -1, 1e18);
    row.relallvisible = pgwhatif_number(spec, "all_visible_pages", 0, 0, INT_MAX);
    tuple = pgwhatif_catalog_fixed(RelationRelationId, Anum_pg_class_relminmxid, &row, sizeof(row));
    rel = descriptor(row.oid, (Form_pg_class)GETSTRUCT(tuple), attrs);
    entry = relation_entry(row.oid, HASH_FIND);
    entry->rows = rows;
    entry->pages = pages;
    entry->visible = Min(row.relallvisible, pages);
    entry->use_catalog_density =
        pgwhatif_field(spec, "catalog_tuples") && pgwhatif_field(spec, "catalog_pages");
    pgwhatif_constraints(rel, spec);
    if (pgwhatif_field(spec, "checks") || pgwhatif_flag(spec, "checks_incomplete", false))
        entry->check_spec = spec;
    if (pgwhatif_field(spec, "partition_by"))
        pgwhatif_partition_key(rel, pgwhatif_object(pgwhatif_field(spec, "partition_by")));
    foreach (lc, pgwhatif_items(spec, "extended_statistics"))
        pgwhatif_extended_stats(rel, pgwhatif_object(lfirst(lc)), next_oid++);
}

/* Captures need not contain a serial sequence or user function to plan a
 * read. PostgreSQL requests a default only for a write that actually uses it. */
void pgwhatif_remember_default(Relation rel, int attno, const char *sql)
{
    SnapshotRelation *entry = relation_entry(rel->rd_id, HASH_FIND);
    if (!entry->defaults)
        entry->defaults = palloc0(sizeof(char *) * rel->rd_att->natts);
    entry->defaults[attno - 1] = sql;
}

void pgwhatif_prepare_default(Relation rel, int attno)
{
    SnapshotRelation *entry = relation_entry(rel->rd_id, HASH_FIND);
    if (entry && entry->defaults && entry->defaults[attno - 1]) {
        pgwhatif_cook_default(rel, attno, entry->defaults[attno - 1]);
        entry->defaults[attno - 1] = NULL;
    }
}

void pgwhatif_prepare_checks(Relation rel)
{
    SnapshotRelation *entry = relation_entry(rel->rd_id, HASH_FIND);
    if (!entry || !entry->check_spec)
        return;
    if (pgwhatif_flag(entry->check_spec, "checks_incomplete", false))
        elog(ERROR, "constraint exclusion requires uncaptured CHECK constraints on %s",
             RelationGetRelationName(rel));
    pgwhatif_cook_checks(rel, entry->check_spec);
    entry->check_spec = NULL;
}

bool pgwhatif_index_referenced(const char *schema, const char *name)
{
    Oid oid = get_relname_relid(name, get_namespace_oid(schema, false));
    SnapshotRelation *entry = relation_entry(oid, HASH_FIND);
    return entry && entry->referenced_by_fk;
}

BlockNumber pgwhatif_physical_pages(Relation rel)
{
    SnapshotRelation *entry = relation_entry(RelationGetRelid(rel), HASH_FIND);
    if (!entry)
        elog(ERROR, "no size for snapshot relation %u", RelationGetRelid(rel));
    return entry->pages;
}

BlockNumber pgwhatif_index_pages(Relation rel)
{
    return pgwhatif_physical_pages(rel);
}

bool pgwhatif_size(Relation rel, BlockNumber *pages, double *rows, double *visible)
{
    SnapshotRelation *entry = relation_entry(RelationGetRelid(rel), HASH_FIND);
    if (!entry)
        elog(ERROR, "missing relation size");
    if (entry->use_catalog_density)
        return false;
    *pages = entry->pages;
    *rows = entry->rows;
    *visible = *pages ? entry->visible / *pages : 0;
    return true;
}

void pgwhatif_index_height(IndexOptInfo *index)
{
    SnapshotRelation *entry = relation_entry(index->indexoid, HASH_FIND);
    if (entry && index->tree_height >= 0)
        index->tree_height = entry->height;
}

int pgwhatif_tree_height(Relation rel)
{
    SnapshotRelation *entry = relation_entry(RelationGetRelid(rel), HASH_FIND);
    return entry ? entry->height : -1;
}

static void child_indexes(Relation parent, Relation parent_index, IndexInfo *info,
                          IndexStmt *source, const char *sql)
{
    PartitionDesc desc = parent->rd_partdesc;
    for (int i = 0; i < desc->nparts; i++) {
        Relation child = pgwhatif_model_open(desc->oids[i], false);
        IndexStmt *stmt = copyObject(source);
        ListCell *lc;
        bool whole = false;
#if PG_VERSION_NUM >= 160000
        AttrMap *map = build_attrmap_by_name(child->rd_att, parent->rd_att, false);
#else
        AttrMap *map = build_attrmap_by_name(child->rd_att, parent->rd_att);
#endif
        CHECK_FOR_INTERRUPTS();
        bool attached = false;
        foreach (lc, child->rd_indexlist) {
            SnapshotRelation *entry = relation_entry(lfirst_oid(lc), HASH_FIND);
            Relation existing = entry->relation;
            if (!entry->attached_index &&
                CompareIndexInfo(entry->index_info, info, existing->rd_indcollation,
                                 parent_index->rd_indcollation, existing->rd_opfamily,
                                 parent_index->rd_opfamily, map)) {
                pgwhatif_attach_index(child, existing, parent_index);
                entry->attached_index = true;
                attached = true;
                break;
            }
        }
        if (attached)
            continue;
        stmt->relation = makeRangeVar(get_namespace_name(child->rd_rel->relnamespace),
                                      pstrdup(RelationGetRelationName(child)), -1);
        stmt->relation->inh = true;
        stmt->idxname = pgwhatif_child_index_name(stmt, child->rd_rel->relnamespace);
        foreach (lc, stmt->indexParams) {
            IndexElem *key = lfirst_node(IndexElem, lc);
            key->expr = map_variable_attnos(key->expr, 1, 0, map, InvalidOid, &whole);
            if (whole)
                elog(ERROR, "cannot map a whole-row index expression to a partition");
        }
        stmt->whereClause = map_variable_attnos(stmt->whereClause, 1, 0, map, InvalidOid, &whole);
        if (whole)
            elog(ERROR, "cannot map a whole-row index predicate to a partition");
        pgwhatif_record_index(stmt, sql, get_namespace_name(parent->rd_rel->relnamespace),
                              source->idxname);
        pgwhatif_snapshot_index(stmt, NULL, sql, true);
        Oid child_idx = get_relname_relid(stmt->idxname, child->rd_rel->relnamespace);
        relation_entry(child_idx, HASH_FIND)->attached_index = true;
    }
}

/* Let the upstream parser prove functional dependencies from a real conkey.
 * INCLUDE attributes belong only to the index, never to the constraint. */
static void primary_constraint(Relation heap, Relation index, IndexInfo *info, bool immediate)
{
    Datum values[Natts_pg_constraint] = {0}, keys[INDEX_MAX_KEYS];
    bool nulls[Natts_pg_constraint] = {0};
    Oid existing;
    int nkeys = info->ii_NumIndexKeyAttrs;
    if (get_primary_key_attnos(heap->rd_id, true, &existing))
        elog(ERROR, "multiple primary keys for %s", RelationGetRelationName(heap));
    for (int i = 0; i < nkeys; i++) {
        AttrNumber attno = info->ii_IndexAttrNumbers[i];
        if (attno <= 0 || !TupleDescAttr(heap->rd_att, attno - 1)->attnotnull)
            elog(ERROR, "primary keys require non-null table columns");
        keys[i] = Int16GetDatum(attno);
    }
    memset(nulls + Anum_pg_constraint_conkey - 1, true,
           Natts_pg_constraint - Anum_pg_constraint_conkey + 1);
    nulls[Anum_pg_constraint_conkey - 1] = false;
    values[Anum_pg_constraint_oid - 1] = ObjectIdGetDatum(next_oid++);
    values[Anum_pg_constraint_conname - 1] = NameGetDatum(&index->rd_rel->relname);
    values[Anum_pg_constraint_connamespace - 1] = ObjectIdGetDatum(heap->rd_rel->relnamespace);
    values[Anum_pg_constraint_contype - 1] = CharGetDatum(CONSTRAINT_PRIMARY);
    values[Anum_pg_constraint_conrelid - 1] = ObjectIdGetDatum(heap->rd_id);
    values[Anum_pg_constraint_conindid - 1] = ObjectIdGetDatum(index->rd_id);
    values[Anum_pg_constraint_condeferrable - 1] = BoolGetDatum(!immediate);
    values[Anum_pg_constraint_convalidated - 1] = BoolGetDatum(true);
    values[Anum_pg_constraint_conislocal - 1] = BoolGetDatum(true);
#if PG_VERSION_NUM >= 180000
    values[Anum_pg_constraint_conenforced - 1] = BoolGetDatum(true);
#endif
    values[Anum_pg_constraint_conkey - 1] =
        PointerGetDatum(construct_array(keys, nkeys, INT2OID, 2, true, TYPALIGN_SHORT));
    pgwhatif_catalog_insert(ConstraintRelationId, values, nulls);
#if PG_VERSION_NUM >= 170000
    heap->rd_ispkdeferrable = !immediate;
    heap->rd_pkindex = index->rd_id;
#else
    if (immediate)
        heap->rd_pkindex = index->rd_id;
#endif
}

void pgwhatif_snapshot_index(IndexStmt *stmt, JsonbContainer *spec, const char *sql, bool cascade)
{
    Oid nsp = get_namespace_oid(stmt->relation->schemaname, false);
    Oid heap_oid = get_relname_relid(stmt->relation->relname, nsp);
    Oid am = get_index_am_oid(stmt->accessMethod, false);
    const IndexAmRoutine *routine = GetIndexAmRoutineByAmId(am, false);
    Relation heap, index;
    IndexInfo *info = makeNode(IndexInfo);
    FormData_pg_class row = {0};
    Oid types[INDEX_MAX_KEYS] = {0}, classes[INDEX_MAX_KEYS] = {0};
    Datum options[INDEX_MAX_KEYS] = {0}, values[Natts_pg_index] = {0};
    bool nulls[Natts_pg_index] = {0};
    bool primary = pgwhatif_flag(spec, "primary", false);
    bool immediate = pgwhatif_flag(spec, "immediate", true);
    int nkeys = list_length(stmt->indexParams);
    int natts = nkeys + list_length(stmt->indexIncludingParams);
    List *elems;
    ListCell *lc;
    HeapTuple tuple;
    TupleDesc attrs;
    SnapshotRelation *entry;
    double rows, pages;
    int i = 0;
    check_stack_depth();
    if (!OidIsValid(heap_oid) || !relation_entry(heap_oid, HASH_FIND))
        elog(ERROR, "index %s targets a table outside the supplied snapshot", stmt->idxname);
    if (OidIsValid(get_relname_relid(stmt->idxname, nsp)))
        elog(ERROR, "duplicate relation or index %s", stmt->idxname);
    if (nkeys < 1 || natts > INDEX_MAX_KEYS || (nkeys > 1 && !routine->amcanmulticol) ||
        (natts != nkeys && !routine->amcaninclude) || (stmt->unique && !routine->amcanunique))
        elog(ERROR, "unsupported index key definition for %s", stmt->accessMethod);
    if ((primary || !immediate || pgwhatif_flag(spec, "constraint", false)) &&
        (cascade || !stmt->unique || stmt->whereClause))
        elog(ERROR, "constraint metadata requires an existing, unconditional unique index");
    heap = pgwhatif_model_open(heap_oid, false);
    if (heap->rd_rel->relkind != RELKIND_RELATION &&
        heap->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
        elog(ERROR, "index target must be a snapshot table");
    stmt = transformIndexStmt(heap_oid, stmt, sql);
    row.oid = next_oid++;
    namestrcpy(&row.relname, stmt->idxname);
    row.relam = am;
    row.relkind = heap->rd_rel->relkind == RELKIND_PARTITIONED_TABLE ? RELKIND_PARTITIONED_INDEX
                                                                     : RELKIND_INDEX;
    row.relpersistence = RELPERSISTENCE_PERMANENT;
    row.relnamespace = nsp;
    row.relowner = BOOTSTRAP_SUPERUSERID;
    row.relnatts = natts;
    rows = pgwhatif_number(spec, "rows", relation_entry(heap_oid, HASH_FIND)->rows, 0, 1e18);
    pages = pgwhatif_number(spec, "pages", -1, 0, MaxBlockNumber);
    if (pages < 0) {
        pages = Min(MaxBlockNumber, Max(1, ceil(rows / 256.0)));
        pgwhatif_warning(
            psprintf("%s: index size estimated at 256 entries per page.", stmt->idxname));
    }
    if (stmt->whereClause && !pgwhatif_field(spec, "rows"))
        pgwhatif_warning(
            psprintf("%s: partial index size uses the full table row estimate.", stmt->idxname));
    row.relpages = Min(INT_MAX, pages);
    row.reltuples = rows;
    tuple = pgwhatif_catalog_fixed(RelationRelationId, Anum_pg_class_relminmxid, &row, sizeof(row));
    attrs = CreateTemplateTupleDesc(natts);
    index = descriptor(row.oid, (Form_pg_class)GETSTRUCT(tuple), attrs);
    entry = relation_entry(row.oid, HASH_FIND);
    entry->rows = rows;
    entry->pages = pages;
    entry->referenced_by_fk = pgwhatif_flag(spec, "referenced_by_fk", false);
    entry->height = pgwhatif_number(spec, "tree_height",
                                    pages <= 2 ? 0 : ceil(log(pages - 1) / log(256)), 0, 64);
    index->rd_indexcxt = CurrentMemoryContext;
#if PG_VERSION_NUM >= 190000
    index->rd_indam = routine;
#else
    index->rd_indam = (IndexAmRoutine *)routine;
#endif
    index->rd_opfamily = palloc0(nkeys * sizeof(Oid));
    index->rd_opcintype = palloc0(nkeys * sizeof(Oid));
    index->rd_indcollation = palloc0(natts * sizeof(Oid));
    index->rd_indoption = palloc0(natts * sizeof(int16));
    index->rd_opcoptions = palloc0(natts * sizeof(bytea *));
    index->rd_support = palloc0(natts * routine->amsupport * sizeof(RegProcedure));
    index->rd_supportinfo = palloc0(natts * routine->amsupport * sizeof(FmgrInfo));
    info->ii_NumIndexAttrs = natts;
    info->ii_NumIndexKeyAttrs = nkeys;
    info->ii_Unique = stmt->unique;
    info->ii_Am = am;
#if PG_VERSION_NUM >= 150000
    info->ii_NullsNotDistinct = stmt->nulls_not_distinct;
#endif
    pgwhatif_index_attributes(info, stmt, heap, am, routine->amcanorder, types,
                              index->rd_indcollation, classes, options, index->rd_indoption);
    List *constraint_keys = pgwhatif_items(spec, "constraint_keys");
    if (constraint_keys) {
        if (list_length(constraint_keys) != nkeys)
            elog(ERROR, "index %s must preserve its constraint keys", stmt->idxname);
        int k = 0;
        foreach (lc, constraint_keys) {
            AttrNumber att = get_attnum(heap_oid, pgwhatif_string_value(lfirst(lc)));
            if (att <= 0 || info->ii_IndexAttrNumbers[k++] != att)
                elog(ERROR, "index %s must preserve its constraint keys", stmt->idxname);
        }
    }
    if (cascade && heap->rd_rel->relkind == RELKIND_PARTITIONED_TABLE && stmt->unique) {
        PartitionKey key = RelationGetPartitionKey(heap);
        for (int k = 0; k < key->partnatts; k++) {
            int j;
            for (j = 0; j < nkeys; j++)
                if (info->ii_IndexAttrNumbers[j] == key->partattrs[k] &&
                    index->rd_indcollation[j] == key->partcollation[k])
                    break;
            if (j == nkeys)
                elog(ERROR, "a unique index on a partitioned table must include the partition key");
        }
    }
    elems = list_concat_copy(stmt->indexParams, stmt->indexIncludingParams);
    foreach (lc, elems) {
        IndexElem *elem = lfirst_node(IndexElem, lc);
        Form_pg_attribute attr;
        const char *name = elem->indexcolname ? elem->indexcolname : elem->name;
        if (info->ii_IndexAttrNumbers[i] < 0)
            elog(ERROR, "system columns cannot be indexed");
        TupleDescInitEntry(attrs, i + 1, name ? name : "expr", types[i], -1, 0);
        attr = TupleDescAttr(attrs, i);
        attr->attrelid = row.oid;
        attr->attcollation = index->rd_indcollation[i];
        pgwhatif_catalog_fixed(AttributeRelationId, Anum_pg_attribute_attcollation, attr,
                               ATTRIBUTE_FIXED_PART_SIZE);
        if (i < nkeys) {
            Oid family = index->rd_opfamily[i] = get_opclass_family(classes[i]);
            Oid type = index->rd_opcintype[i] = get_opclass_input_type(classes[i]);
            int k;
            for (k = 0; k < routine->amsupport; k++)
                index->rd_support[i * routine->amsupport + k] =
                    get_opfamily_proc(family, type, type, k + 1);
        }
        i++;
    }
#if PG_VERSION_NUM >= 190000
    TupleDescFinalize(attrs);
#endif
    values[Anum_pg_index_indexrelid - 1] = row.oid;
    values[Anum_pg_index_indrelid - 1] = heap_oid;
    values[Anum_pg_index_indnatts - 1] = natts;
    values[Anum_pg_index_indnkeyatts - 1] = nkeys;
    values[Anum_pg_index_indisunique - 1] = stmt->unique;
#if PG_VERSION_NUM >= 150000
    values[Anum_pg_index_indnullsnotdistinct - 1] = stmt->nulls_not_distinct;
#endif
    values[Anum_pg_index_indisprimary - 1] = BoolGetDatum(primary);
    values[Anum_pg_index_indimmediate - 1] = BoolGetDatum(immediate);
    values[Anum_pg_index_indisvalid - 1] = true;
    values[Anum_pg_index_indisready - 1] = true;
    values[Anum_pg_index_indislive - 1] = true;
    values[Anum_pg_index_indkey - 1] =
        PointerGetDatum(buildint2vector(info->ii_IndexAttrNumbers, natts));
    values[Anum_pg_index_indcollation - 1] =
        PointerGetDatum(buildoidvector(index->rd_indcollation, nkeys));
    values[Anum_pg_index_indclass - 1] = PointerGetDatum(buildoidvector(classes, nkeys));
    values[Anum_pg_index_indoption - 1] =
        PointerGetDatum(buildint2vector(index->rd_indoption, nkeys));
    nulls[Anum_pg_index_indexprs - 1] = nulls[Anum_pg_index_indpred - 1] = true;
    index->rd_indextuple = pgwhatif_catalog_insert(IndexRelationId, values, nulls);
    index->rd_index = (Form_pg_index)GETSTRUCT(index->rd_indextuple);
    i = 0;
    foreach (lc, stmt->indexParams) {
        IndexElem *elem = lfirst_node(IndexElem, lc);
        if (elem->opclassopts) {
            Datum opts = transformRelOptions(0, elem->opclassopts, NULL, NULL, false, false);
            index->rd_opcoptions[i] = index_opclass_options(index, i + 1, opts, true);
        }
        i++;
    }
    if (stmt->options) {
        Datum opts = transformRelOptions(0, stmt->options, NULL, NULL, false, false);
        index->rd_options = index_reloptions(routine->amoptions, opts, true);
    }
    index->rd_indexprs = (List *)eval_const_expressions(NULL, (Node *)info->ii_Expressions);
    if (stmt->whereClause)
        index->rd_indpred = make_ands_implicit(
            canonicalize_qual((Expr *)eval_const_expressions(NULL, stmt->whereClause), false));
    info->ii_Expressions = index->rd_indexprs;
    info->ii_Predicate = index->rd_indpred;
    entry->index_info = info;
    entry->attached_index = pgwhatif_field(spec, "parent_index") != NULL;
    if (primary)
        primary_constraint(heap, index, info, immediate);
    heap->rd_indexlist = lappend_oid(heap->rd_indexlist, row.oid);
    heap->rd_rel->relhasindex = true;
    if (heap->rd_rel->relkind == RELKIND_PARTITIONED_TABLE) {
        if (pgwhatif_field(spec, "pages") || pgwhatif_field(spec, "rows") ||
            pgwhatif_field(spec, "tree_height"))
            elog(ERROR, "specify hypothetical index sizes on individual partitions");
        if (cascade && stmt->relation->inh)
            child_indexes(heap, index, info, stmt, sql);
    }
}

Relation pgwhatif_snapshot_lookup(JsonbContainer *spec, const char *schema, const char *name)
{
    Oid nsp = get_namespace_oid(identifier(spec, schema, "public"), false);
    Oid oid = get_relname_relid(identifier(spec, name, NULL), nsp);
    if (!OidIsValid(oid) || oid < FIRST_SNAPSHOT_OID)
        elog(ERROR, "referenced table is unavailable in the snapshot");
    return pgwhatif_model_open(oid, false);
}

void pgwhatif_foreign_keys(JsonbContainer *spec, bool required)
{
    ListCell *lc;
    Relation from = pgwhatif_snapshot_lookup(spec, "schema", "name");
    from->rd_fkeylist = NIL;
    foreach (lc, pgwhatif_items(spec, "foreign_keys")) {
        JsonbContainer *fk = pgwhatif_object(lfirst(lc));
        Relation to = pgwhatif_snapshot_lookup(fk, "ref_schema", "ref_relation");
        List *src = pgwhatif_items(fk, "columns"), *dst = pgwhatif_items(fk, "ref_columns");
        ForeignKeyCacheInfo *info = makeNode(ForeignKeyCacheInfo);
        const char *ref_index = pgwhatif_string_field(fk, "ref_index", "");
        ListCell *idx;
        bool matched = false;
        int i;
        if (!src || list_length(src) != list_length(dst) || list_length(src) > INDEX_MAX_KEYS)
            elog(ERROR, "invalid foreign key column list");
        info->conoid = next_oid++;
        info->conrelid = from->rd_id;
        info->confrelid = to->rd_id;
        info->nkeys = list_length(src);
#if PG_VERSION_NUM >= 180000
        info->conenforced = true;
#endif
        for (i = 0; i < info->nkeys; i++) {
            info->conkey[i] = get_attnum(from->rd_id, pgwhatif_string_value(list_nth(src, i)));
            info->confkey[i] = get_attnum(to->rd_id, pgwhatif_string_value(list_nth(dst, i)));
            if (info->conkey[i] <= 0 || info->confkey[i] <= 0)
                elog(ERROR, "unknown foreign key column");
        }
        foreach (idx, to->rd_indexlist) {
            Relation index = pgwhatif_model_open(lfirst_oid(idx), false);
            Form_pg_index form = index->rd_index;
            Oid operators[INDEX_MAX_KEYS];
            if (*ref_index && strcmp(ref_index, RelationGetRelationName(index)))
                continue;
            if (!form->indisunique || !form->indimmediate || index->rd_indpred ||
                form->indnkeyatts != info->nkeys)
                continue;
            for (i = 0; i < info->nkeys; i++) {
                int j;
                Oid fk_type = TupleDescAttr(from->rd_att, info->conkey[i] - 1)->atttypid;
                for (j = 0; j < info->nkeys && form->indkey.values[j] != info->confkey[i]; j++)
                    ;
                if (j == info->nkeys)
                    break;
                Oid family = index->rd_opfamily[j], input = index->rd_opcintype[j];
                Oid base_fk = getBaseType(fk_type);
                Oid equality = get_opfamily_member(family, input, base_fk, BTEqualStrategyNumber);
                if (!OidIsValid(equality) ||
                    !OidIsValid(
                        get_opfamily_member(family, base_fk, base_fk, BTEqualStrategyNumber))) {
                    /* Like ATAddForeignKeyConstraint, coerce both columns together for
                     * opclasses shared by types such as varchar or polymorphic arrays. */
                    Oid types[] = {TupleDescAttr(to->rd_att, info->confkey[i] - 1)->atttypid,
                                   fk_type};
                    Oid targets[] = {input, input};
                    if (!can_coerce_type(2, types, targets, COERCION_IMPLICIT))
                        break;
                    equality = get_opfamily_member(family, input, input, BTEqualStrategyNumber);
                }
                if (!OidIsValid(equality))
                    break;
                operators[i] = equality;
            }
            if (i == info->nkeys) {
                size_t bytes = sizeof(Oid) * info->nkeys;
                if (matched && memcmp(info->conpfeqop, operators, bytes))
                    elog(ERROR,
                         "foreign key on %s requires ref_index to resolve its equality operators",
                         RelationGetRelationName(from));
                memcpy(info->conpfeqop, operators, bytes);
                /* A capture can omit the FK's conindid. Protect every index it
                 * could depend on until an exact dependency is available. */
                relation_entry(index->rd_id, HASH_FIND)->referenced_by_fk = true;
                matched = true;
            }
        }
        if (!matched) {
            if (required)
                elog(ERROR, "foreign key from %s to %s has no matching immediate unique index",
                     RelationGetRelationName(from), RelationGetRelationName(to));
            pgwhatif_warning(
                psprintf("Foreign key from %s to %s omitted: no matching immediate unique index.",
                         RelationGetRelationName(from), RelationGetRelationName(to)));
            continue;
        }
        from->rd_fkeylist = lappend(from->rd_fkeylist, info);
    }
}

double pgwhatif_brin_pages_per_range(Oid oid)
{
    Relation rel = pgwhatif_model_open(oid, false);
    return BrinGetPagesPerRange(rel);
}
