/* Snapshot objects are catalog tuples and planner relation descriptors.
 * Each request owns its overlay and discards it in one context reset. */
#include "postgres.h"
#include "parser/parsetree.h"
#include "catalog/pg_depend.h"
#include <math.h>
#include "access/tableam.h"
#include "utils/ruleutils.h"
#include "partitioning/partdesc.h"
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
    const char **defaults;
    JsonbContainer *check_spec;
    List *rewrite_rules;
    bytea *tablespace_options;
    bool referenced_by_fk;
    bool attached_index;
    bool use_catalog_density;
    int height;
} SnapshotRelation;

#define FIRST_SNAPSHOT_OID 0x40000000

static HTAB *relations;
static Oid next_oid;

/* CHECK and FK names participate in PostgreSQL's constraint name selection even
 * when the snapshot lacks the referenced table or the complete expression. */
typedef struct {
    Oid schema;
    Oid relation;
    NameData name;
} ConstraintNameKey;
static HTAB *declared_constraints;

static bool constraint_name(Oid schema, Oid relation, const char *name, HASHACTION action)
{
    if (!declared_constraints) {
        if (action == HASH_FIND)
            return false;
        HASHCTL ctl = {.keysize = sizeof(ConstraintNameKey),
                       .entrysize = sizeof(ConstraintNameKey)};
        declared_constraints =
            hash_create("declared constraint names", 32, &ctl, HASH_ELEM | HASH_BLOBS);
    }
    ConstraintNameKey key = {.schema = schema, .relation = relation};
    bool found;
    namestrcpy(&key.name, name);
    hash_search(declared_constraints, &key, action, &found);
    return found;
}

bool pgwhatif_declared_constraint(Oid schema, Oid relation, const char *name)
{
    return constraint_name(schema, relation, name, HASH_FIND);
}

void pgwhatif_reserve_constraint(Relation rel, const char *name)
{
    if (constraint_name(InvalidOid, rel->rd_id, name, HASH_ENTER))
        elog(ERROR, "constraint \"%s\" for relation \"%s\" already exists", name,
             RelationGetRelationName(rel));
    constraint_name(rel->rd_rel->relnamespace, InvalidOid, name, HASH_ENTER);
}

Oid pgwhatif_next_oid(void)
{
    return next_oid++;
}

static void estimate_heap(Relation rel, int32 *widths, BlockNumber *pages, double *rows,
                          double *visible)
{
    table_block_relation_estimate_size(rel, widths, pages, rows, visible,
                                       MAXALIGN(SizeofHeapTupleHeader) + sizeof(ItemIdData),
                                       BLCKSZ - SizeOfPageHeaderData);
}

/* Match heapam_slot_callbacks when upstream initializes an EXPLAIN scan slot. */
static const TupleTableSlotOps *heap_slot_callbacks(Relation relation)
{
    return &TTSOpsBufferHeapTuple;
}

static const TableAmRoutine planner_heap = {
    .slot_callbacks = heap_slot_callbacks,
    .relation_estimate_size = estimate_heap,
    .type = T_TableAmRoutine,
};

/* OIDs above FirstNormalObjectId in the snapshot are private to this call. */
void pgwhatif_snapshot_reset(void)
{
    pgwhatif_partitions_reset();
    relations = NULL;
    declared_constraints = NULL;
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

Oid pgwhatif_table_namespace(const char *name)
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

static bytea *default_tablespace_options;

static Datum option_array(JsonbContainer *spec, const char *key)
{
    List *options = pgwhatif_items(spec, key);
    if (!options)
        return (Datum)0;
    Datum *values = palloc(sizeof(Datum) * list_length(options));
    ListCell *lc;
    int i = 0;
    foreach (lc, options)
        values[i++] = CStringGetTextDatum(pgwhatif_string_value(lfirst(lc)));
    return PointerGetDatum(construct_array(values, i, TEXTOID, -1, false, TYPALIGN_INT));
}

static bytea *tablespace_options(JsonbContainer *spec)
{
    Datum options = option_array(spec, "tablespace_options");
    return options ? tablespace_reloptions(options, true) : NULL;
}

void pgwhatif_default_tablespace(JsonbContainer *spec)
{
    default_tablespace_options = tablespace_options(spec);
}

void *pgwhatif_tablespace_options(Oid oid)
{
    SnapshotRelation *entry = OidIsValid(oid) ? relation_entry(oid, HASH_FIND) : NULL;
    return entry ? entry->tablespace_options : default_tablespace_options;
}

bool pgwhatif_check_rewrite_rules(Node *node, void *context)
{
    if (!node)
        return false;
    if (IsA(node, Query)) {
        Query *query = (Query *)node;
        if (query->resultRelation) {
            RangeTblEntry *rte = rt_fetch(query->resultRelation, query->rtable);
            SnapshotRelation *entry = relation_entry(rte->relid, HASH_FIND);
            const char *command = query->commandType == CMD_INSERT   ? "INSERT"
                                  : query->commandType == CMD_UPDATE ? "UPDATE"
                                  : query->commandType == CMD_DELETE ? "DELETE"
                                                                     : "MERGE";
            ListCell *lc;
            foreach (lc, entry ? entry->rewrite_rules : NIL) {
                const char *rule = pgwhatif_string_value(lfirst(lc));
                if (!strcmp(rule, command) || !strcmp(command, "MERGE") ||
                    (query->onConflict && !strcmp(rule, "UPDATE")))
                    elog(ERROR, "cannot replay %s on %s with a %s rewrite rule", command,
                         RelationGetRelationName(entry->relation), rule);
            }
        }
        return query_tree_walker(query, pgwhatif_check_rewrite_rules, context, 0);
    }
    return expression_tree_walker(node, pgwhatif_check_rewrite_rules, context);
}

static Relation descriptor(Oid oid, Form_pg_class row, TupleDesc attrs)
{
    SnapshotRelation *entry = relation_entry(oid, HASH_ENTER);
    Relation relation = palloc0(sizeof(*relation));
    relation->rd_id = oid;
    relation->rd_rel = row;
    relation->rd_att = attrs;
    if (RELKIND_HAS_STORAGE(row->relkind) && row->relkind != RELKIND_INDEX)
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

Relation pgwhatif_create_table(JsonbContainer *spec, bool defining)
{
    const char *name = identifier(spec, "name", NULL);
    Oid nsp = pgwhatif_table_namespace(identifier(spec, "schema", "public"));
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
    if (natts < 1 || natts > MaxHeapAttributeNumber)
        elog(ERROR, "invalid number of columns in %s", name);
    if (OidIsValid(get_relname_relid(name, nsp)))
        elog(ERROR, "duplicate relation %s", name);
    row.oid = next_oid++;
    namestrcpy(&row.relname, name);
    row.relnamespace = nsp;
    row.relowner = BOOTSTRAP_SUPERUSERID;
    bool partitioned = pgwhatif_field(spec, "partition_by") != NULL;
    JsonbValue *access_method = pgwhatif_field(spec, "access_method");
    const char *method = access_method ? pgwhatif_string_value(access_method) : NULL;
    if (method && strcmp(method, "heap"))
        elog(ERROR, "unsupported table access method: %s", method);
#if PG_VERSION_NUM < 170000
    if (partitioned && method)
        elog(ERROR, "specifying a table access method is not supported on a partitioned table");
#endif
    row.relkind = partitioned ? RELKIND_PARTITIONED_TABLE : RELKIND_RELATION;
    row.relpersistence = RELPERSISTENCE_PERMANENT;
    row.relam = partitioned && !method ? InvalidOid : HEAP_TABLE_AM_OID;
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
        if (pgwhatif_field(column, "owned_sequence")) {
            const char *seqname = identifier(column, "owned_sequence", NULL);
            if (OidIsValid(get_relname_relid(seqname, nsp)) || !strcmp(seqname, name))
                elog(ERROR, "relation \"%s\" already exists", seqname);
            FormData_pg_class seq = {.oid = next_oid++,
                                     .relnamespace = nsp,
                                     .relowner = row.relowner,
                                     .relkind = RELKIND_SEQUENCE,
                                     .relpersistence = row.relpersistence};
            namestrcpy(&seq.relname, seqname);
            pgwhatif_catalog_fixed(RelationRelationId, Anum_pg_class_relminmxid, &seq, sizeof(seq));
            FormData_pg_depend owner = {.classid = RelationRelationId,
                                        .objid = seq.oid,
                                        .refclassid = RelationRelationId,
                                        .refobjid = row.oid,
                                        .refobjsubid = i + 1,
                                        .deptype =
                                            *identity ? DEPENDENCY_INTERNAL : DEPENDENCY_AUTO};
            pgwhatif_catalog_fixed(DependRelationId, Natts_pg_depend, &owner, sizeof(owner));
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
        Oid existing = GetSysCacheOid2(TYPENAMENSP, Anum_pg_type_oid, CStringGetDatum(name),
                                       ObjectIdGetDatum(nsp));
        if (OidIsValid(existing) && !moveArrayTypeName(existing, name, nsp))
            elog(ERROR, "cannot assign composite type %s: the type name is already in use", name);
        type.oid = next_oid++;
        namestrcpy(&type.typname, name);
        type.typnamespace = nsp;
        type.typowner = BOOTSTRAP_SUPERUSERID;
        type.typtype = TYPTYPE_COMPOSITE;
        type.typcategory = TYPCATEGORY_COMPOSITE;
        type.typrelid = row.oid;
        type.typarray = next_oid++;
        pgwhatif_catalog_fixed(TypeRelationId, Anum_pg_type_typcollation, &type, sizeof(type));
        row.reltype = attrs->tdtypeid = type.oid;
        HeapTuple array_prototype = SearchSysCache1(TYPEOID, ObjectIdGetDatum(RECORDARRAYOID));
        FormData_pg_type array_type = *((Form_pg_type)GETSTRUCT(array_prototype));
        array_type.oid = type.typarray;
        namestrcpy(&array_type.typname, makeArrayTypeName(name, nsp));
        array_type.typnamespace = nsp;
        /* _record supplies array I/O, but is itself a pseudotype. */
        array_type.typtype = TYPTYPE_BASE;
        array_type.typcategory = TYPCATEGORY_ARRAY;
        array_type.typelem = type.oid;
        pgwhatif_catalog_fixed(TypeRelationId, Anum_pg_type_typcollation, &array_type,
                               sizeof(array_type));
        ReleaseSysCache(array_prototype);
        ReleaseSysCache(prototype);
    }
    row.reltablespace = pgwhatif_field(spec, "tablespace_options") ? row.oid : InvalidOid;
    row.relpages = pgwhatif_number(spec, "catalog_pages", Min(pages, INT_MAX), 0, INT_MAX);
    row.reltuples = pgwhatif_number(spec, "catalog_tuples", rows, -1, 1e18);
    row.relallvisible = pgwhatif_number(spec, "all_visible_pages", 0, 0, INT_MAX);
    Datum reloptions = option_array(spec, "reloptions");
    bytea *parsed = NULL;
    if (reloptions) {
        parsed = partitioned ? partitioned_table_reloptions(reloptions, true)
                             : heap_reloptions(RELKIND_RELATION, reloptions, true);
    }
    tuple = pgwhatif_catalog_fixed_option(RelationRelationId, Anum_pg_class_relminmxid, &row,
                                          sizeof(row), Anum_pg_class_reloptions, reloptions);
    rel = descriptor(row.oid, (Form_pg_class)GETSTRUCT(tuple), attrs);
    rel->rd_options = parsed;
    relation_entry(row.oid, HASH_FIND)->rewrite_rules = pgwhatif_items(spec, "rewrite_rules");
    entry = relation_entry(row.oid, HASH_FIND);
    entry->tablespace_options = tablespace_options(spec);
    entry->rows = rows;
    entry->pages = pages;
    entry->visible = Min(row.relallvisible, pages);
    entry->use_catalog_density =
        pgwhatif_field(spec, "catalog_tuples") && pgwhatif_field(spec, "catalog_pages");
#if PG_VERSION_NUM >= 180000
    if (!defining) {
        int attnum = 0;
        foreach (lc, columns) {
            JsonbContainer *column = pgwhatif_object(lfirst(lc));
            Form_pg_attribute attr = TupleDescAttr(attrs, attnum++);
            if (!attr->attnotnull)
                continue;
            const char *name = pgwhatif_string_field(column, "not_null_name", "");
            if (!*name)
                name = ChooseConstraintName(RelationGetRelationName(rel), NameStr(attr->attname),
                                            "not_null", RelationGetNamespace(rel), NIL);
            pgwhatif_store_not_null(rel, attnum, name,
                                    pgwhatif_flag(column, "not_null_no_inherit", false));
        }
    }
#endif
    List *constraints =
        list_concat(pgwhatif_items(spec, "checks"), pgwhatif_items(spec, "foreign_keys"));
    foreach (lc, constraints) {
        const char *name = pgwhatif_string_field(pgwhatif_object(lfirst(lc)), "name", "");
        if (*name)
            pgwhatif_reserve_constraint(rel, name);
    }
    if (!defining)
        pgwhatif_constraints(rel, spec);
    if (pgwhatif_field(spec, "checks") || pgwhatif_flag(spec, "checks_incomplete", false))
        entry->check_spec = spec;
    if (!defining && pgwhatif_field(spec, "partition_by"))
        pgwhatif_partition_key(rel, pgwhatif_object(pgwhatif_field(spec, "partition_by")));
    foreach (lc, pgwhatif_items(spec, "extended_statistics"))
        pgwhatif_extended_stats(rel, pgwhatif_object(lfirst(lc)), next_oid++);
    return rel;
}

void pgwhatif_snapshot_table(JsonbContainer *spec)
{
    pgwhatif_create_table(spec, false);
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

bool pgwhatif_deferred_default(Relation rel, int attno)
{
    SnapshotRelation *entry = relation_entry(rel->rd_id, HASH_FIND);
    return entry && entry->defaults && entry->defaults[attno - 1];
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

void pgwhatif_reference_index(Oid id)
{
    relation_entry(id, HASH_FIND)->referenced_by_fk = true;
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

bool pgwhatif_index_attached(Oid id)
{
    return relation_entry(id, HASH_FIND)->attached_index;
}

void pgwhatif_link_index(Relation index, Oid parent)
{
    Relation heap = pgwhatif_model_open(index->rd_index->indrelid, false);
    pgwhatif_attach_index(heap, index, pgwhatif_model_open(parent, false));
    relation_entry(index->rd_id, HASH_FIND)->attached_index = true;
}

static JsonbContainer *index_spec;

Oid pgwhatif_snapshot_index(IndexStmt *stmt, JsonbContainer *spec, const char *sql)
{
    Oid nsp = get_namespace_oid(stmt->relation->schemaname, false);
    Oid heap_oid = get_relname_relid(stmt->relation->relname, nsp);
    bool primary = pgwhatif_flag(spec, "primary", stmt->primary);
    bool exclusion = stmt->excludeOpNames != NIL;
    bool immediate = pgwhatif_flag(spec, "immediate", !stmt->deferrable);
    check_stack_depth();
    if (!OidIsValid(heap_oid) || !relation_entry(heap_oid, HASH_FIND))
        elog(ERROR, "index %s targets a table outside the supplied snapshot", stmt->idxname);
    if (exclusion &&
        (primary || immediate == stmt->deferrable || !pgwhatif_flag(spec, "constraint", true)))
        elog(ERROR, "invalid exclusion constraint metadata");
    if (!exclusion && (primary || !immediate || pgwhatif_flag(spec, "constraint", false)) &&
        (!stmt->unique || stmt->whereClause))
        elog(ERROR, "constraint metadata requires an existing, unconditional unique index");
    if (stmt->isconstraint && (primary != stmt->primary || immediate == stmt->deferrable ||
                               !pgwhatif_flag(spec, "constraint", true)))
        elog(ERROR, "constraint metadata conflicts with its definition");
    stmt = transformIndexStmt(heap_oid, stmt, sql);
    stmt->primary = primary;
    stmt->isconstraint |= primary || pgwhatif_flag(spec, "constraint", false);
    index_spec = spec;
    Oid oid = pgwhatif_define_index(heap_oid, stmt);
    index_spec = NULL;
    return oid;
}

Oid pgwhatif_store_index(Oid heap_oid, const IndexStmt *stmt, PgwhatifIndexDefinition def,
                         Oid parent, Oid parent_constraint, Oid *constraint)
{
    JsonbContainer *spec = OidIsValid(parent) || pgwhatif_altering_index() ? NULL : index_spec;
    Relation heap = pgwhatif_model_open(heap_oid, false), index;
    FormData_pg_class row = {0};
    bool primary = pgwhatif_flag(spec, "primary", stmt->primary);
    bool exclusion = stmt->excludeOpNames != NIL;
    bool immediate = pgwhatif_flag(spec, "immediate", !stmt->deferrable);
    int nkeys = list_length(stmt->indexParams);
    int natts = nkeys + list_length(stmt->indexIncludingParams);
    ListCell *lc;
    HeapTuple tuple;
    TupleDesc attrs;
    SnapshotRelation *entry;
    double rows, pages;
    int i = 0;
    Oid nsp = RelationGetNamespace(heap);
    IndexInfo *info = def.info;
    Oid am = info->ii_Am;
    const IndexAmRoutine *routine = GetIndexAmRoutineByAmId(am, false);
    row.oid = next_oid++;
    namestrcpy(&row.relname, def.name);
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
        pgwhatif_warning(psprintf("%s: index size estimated at 256 entries per page.", def.name));
    }
    if (stmt->whereClause && !pgwhatif_field(spec, "rows"))
        pgwhatif_warning(
            psprintf("%s: partial index size uses the full table row estimate.", def.name));
    row.reltablespace = pgwhatif_field(spec, "tablespace_options") ? row.oid : InvalidOid;
    row.relpages = Min(INT_MAX, pages);
    row.reltuples = rows;
    tuple = pgwhatif_catalog_fixed_option(RelationRelationId, Anum_pg_class_relminmxid, &row,
                                          sizeof(row), Anum_pg_class_reloptions, def.reloptions);
    attrs = def.attrs;
    index = descriptor(row.oid, (Form_pg_class)GETSTRUCT(tuple), attrs);
    entry = relation_entry(row.oid, HASH_FIND);
    entry->tablespace_options = tablespace_options(spec);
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
    index->rd_indcollation = def.collations;
    index->rd_indoption = def.options;
    index->rd_opcoptions = palloc0(natts * sizeof(bytea *));
    index->rd_support = palloc0(natts * routine->amsupport * sizeof(RegProcedure));
    index->rd_supportinfo = palloc0(natts * routine->amsupport * sizeof(FmgrInfo));
    List *constraint_keys = pgwhatif_items(spec, "constraint_keys");
    if (constraint_keys) {
        if (list_length(constraint_keys) != nkeys)
            elog(ERROR, "index %s must preserve its constraint keys", def.name);
        int k = 0;
        foreach (lc, constraint_keys) {
            AttrNumber att = get_attnum(heap_oid, pgwhatif_string_value(lfirst(lc)));
            if (att <= 0 || info->ii_IndexAttrNumbers[k++] != att)
                elog(ERROR, "index %s must preserve its constraint keys", def.name);
        }
    }
    for (i = 0; i < natts; i++) {
        Form_pg_attribute attr = TupleDescAttr(attrs, i);
        attr->attrelid = row.oid;
        Datum options = def.opclass_options ? def.opclass_options[i] : 0;
        pgwhatif_catalog_fixed_option(AttributeRelationId, Anum_pg_attribute_attcollation, attr,
                                      ATTRIBUTE_FIXED_PART_SIZE, Anum_pg_attribute_attoptions,
                                      options);
        if (i < nkeys) {
            Oid family = index->rd_opfamily[i] = get_opclass_family(def.opclasses[i]);
            Oid type = index->rd_opcintype[i] = get_opclass_input_type(def.opclasses[i]);
            int k;
            for (k = 0; k < routine->amsupport; k++)
                index->rd_support[i * routine->amsupport + k] =
                    get_opfamily_proc(family, type, type, k + 1);
        }
    }
    Bitmapset *seen = NULL;
    foreach (lc, pgwhatif_items(spec, "expression_stats")) {
        JsonbContainer *statistics = pgwhatif_object(lfirst(lc));
        double key = pgwhatif_number(statistics, "position", 0, 1, nkeys);
        int position = (int)key;
        if (position < 1 || position != key || info->ii_IndexAttrNumbers[position - 1] != 0 ||
            bms_is_member(position, seen))
            elog(ERROR, "invalid expression statistics position for index %s", def.name);
        seen = bms_add_member(seen, position);
        column_stats(statistics, TupleDescAttr(attrs, position - 1), false);
    }
    index->rd_exclops = info->ii_ExclusionOps;
    index->rd_exclprocs = info->ii_ExclusionProcs;
    index->rd_exclstrats = info->ii_ExclusionStrats;
    pgwhatif_write_index(row.oid, heap_oid, &def, primary, exclusion, immediate,
                         spec ? pgwhatif_flag(spec, "valid", true) : def.valid);
    index->rd_indextuple = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(row.oid));
    index->rd_index = (Form_pg_index)GETSTRUCT(index->rd_indextuple);
    for (i = 0; def.opclass_options && i < nkeys; i++) {
        if (def.opclass_options[i])
            index->rd_opcoptions[i] =
                index_opclass_options(index, i + 1, def.opclass_options[i], true);
    }
    if (def.reloptions)
        index->rd_options = index_reloptions(routine->amoptions, def.reloptions, true);
    index->rd_indexprs = (List *)eval_const_expressions(NULL, (Node *)info->ii_Expressions);
    if (stmt->whereClause)
        index->rd_indpred = make_ands_implicit(
            canonicalize_qual((Expr *)eval_const_expressions(NULL, stmt->whereClause), false));
    info->ii_Expressions = index->rd_indexprs;
    info->ii_Predicate = index->rd_indpred;
    entry->attached_index = pgwhatif_field(spec, "parent_index") != NULL;
    if (stmt->isconstraint) {
        char type = primary     ? CONSTRAINT_PRIMARY
                    : exclusion ? CONSTRAINT_EXCLUSION
                                : CONSTRAINT_UNIQUE;
        int flags = immediate ? 0 : INDEX_CONSTR_CREATE_DEFERRABLE;
        if (stmt->initdeferred)
            flags |= INDEX_CONSTR_CREATE_INIT_DEFERRED;
        if (primary) {
            Oid existing;
            if (get_primary_key_attnos(heap_oid, true, &existing))
                elog(ERROR, "multiple primary keys for %s", RelationGetRelationName(heap));
#if PG_VERSION_NUM >= 170000
            heap->rd_ispkdeferrable = !immediate;
            heap->rd_pkindex = row.oid;
#else
            if (immediate)
                heap->rd_pkindex = row.oid;
#endif
        }
        *constraint = index_constraint_create(heap, row.oid, parent_constraint, info, def.name,
                                              type, flags, false, false)
                          .objectId;
    }
    heap->rd_indexlist = lappend_oid(heap->rd_indexlist, row.oid);
    heap->rd_rel->relhasindex = true;
    if (heap->rd_rel->relkind == RELKIND_PARTITIONED_TABLE) {
        if (pgwhatif_field(spec, "pages") || pgwhatif_field(spec, "rows") ||
            pgwhatif_field(spec, "tree_height"))
            elog(ERROR, "specify hypothetical index sizes on individual partitions");
    }
    if (!OidIsValid(parent) && pgwhatif_altering_index())
        pgwhatif_record_index(stmt, row.oid, NULL, NULL);
    if (OidIsValid(parent)) {
        Relation parent_index = pgwhatif_model_open(parent, false);
        pgwhatif_record_index(stmt, row.oid, get_namespace_name(RelationGetNamespace(parent_index)),
                              RelationGetRelationName(parent_index));
        entry->attached_index = true;
    }
    return row.oid;
}

Relation pgwhatif_snapshot_lookup(JsonbContainer *spec, const char *schema, const char *name)
{
    Oid nsp = get_namespace_oid(identifier(spec, schema, "public"), false);
    Oid oid = get_relname_relid(identifier(spec, name, NULL), nsp);
    if (!OidIsValid(oid) || oid < FIRST_SNAPSHOT_OID)
        elog(ERROR, "referenced table is unavailable in the snapshot");
    return pgwhatif_model_open(oid, false);
}

void pgwhatif_resolved_fk(Relation rel, Relation parent, int count, int16 *keys, int16 *refkeys,
                          Oid *operators)
{
    ForeignKeyCacheInfo *info = makeNode(ForeignKeyCacheInfo);
    info->conoid = pgwhatif_next_oid();
    info->conrelid = rel->rd_id;
    info->confrelid = parent->rd_id;
    info->nkeys = count;
#if PG_VERSION_NUM >= 180000
    info->conenforced = true;
#endif
    memcpy(info->conkey, keys, sizeof(*keys) * count);
    memcpy(info->confkey, refkeys, sizeof(*refkeys) * count);
    memcpy(info->conpfeqop, operators, sizeof(*operators) * count);
    rel->rd_fkeylist = lappend(rel->rd_fkeylist, info);
}

static List *column_names(JsonbContainer *obj, const char *field)
{
    List *names = NIL;
    ListCell *lc;
    foreach (lc, pgwhatif_items(obj, field))
        names = lappend(names, makeString(pgwhatif_string_value(lfirst(lc))));
    return names;
}

void pgwhatif_foreign_keys(JsonbContainer *spec)
{
    ListCell *lc;
    Relation from = pgwhatif_snapshot_lookup(spec, "schema", "name");
    from->rd_fkeylist = NIL;
    foreach (lc, pgwhatif_items(spec, "foreign_keys")) {
        JsonbContainer *fk = pgwhatif_object(lfirst(lc));
        Relation to = pgwhatif_snapshot_lookup(fk, "ref_schema", "ref_relation");
        const char *ref_index = pgwhatif_string_field(fk, "ref_index", "");
        List *indexes = to->rd_indexlist;
        List *eligible = NIL;
        ListCell *idx;
        Constraint *constraint = makeNode(Constraint);
        constraint->contype = CONSTR_FOREIGN;
        constraint->pktable = makeRangeVar(get_namespace_name(RelationGetNamespace(to)),
                                           pstrdup(RelationGetRelationName(to)), -1);
        constraint->fk_attrs = column_names(fk, "columns");
        constraint->pk_attrs = column_names(fk, "ref_columns");
        if (!constraint->fk_attrs || !constraint->pk_attrs)
            elog(ERROR, "missing foreign key columns");
        Bitmapset *keys = NULL;
        ListCell *column;
        foreach (column, constraint->pk_attrs) {
            AttrNumber attnum = get_attnum(to->rd_id, strVal(lfirst(column)));
            if (attnum <= 0 || bms_is_member(attnum, keys))
                elog(ERROR, "invalid foreign key referenced column");
            keys = bms_add_member(keys, attnum);
        }
        foreach (idx, indexes) {
            Relation index = pgwhatif_model_open(lfirst_oid(idx), false);
            Form_pg_index form = index->rd_index;
            if ((*ref_index && strcmp(ref_index, RelationGetRelationName(index))) ||
                !form->indisunique || !form->indisvalid || !form->indimmediate ||
                index->rd_indpred || form->indnkeyatts != list_length(constraint->pk_attrs))
                continue;
            Bitmapset *columns = NULL;
            for (int i = 0; i < form->indnkeyatts; i++)
                if (form->indkey.values[i] > 0)
                    columns = bms_add_member(columns, form->indkey.values[i]);
            if (bms_equal(columns, keys))
                eligible = lappend_oid(eligible, index->rd_id);
        }
        if (!eligible) {
            pgwhatif_warning(
                psprintf("Foreign key from %s to %s omitted: no matching immediate unique index.",
                         RelationGetRelationName(from), RelationGetRelationName(to)));
            continue;
        }
        List *previous = from->rd_fkeylist;
        ForeignKeyCacheInfo *resolved = NULL;
        foreach (idx, eligible) {
            /* Without conindid, every matching unique index is a possible
             * dependency. PostgreSQL resolves the operators for each candidate. */
            Oid id = lfirst_oid(idx);
            to->rd_indexlist = list_make1_oid(id);
            from->rd_fkeylist = NIL;
            pgwhatif_define_fk(from, constraint, false);
            ForeignKeyCacheInfo *candidate = linitial(from->rd_fkeylist);
            if (resolved &&
                memcmp(candidate->conpfeqop, resolved->conpfeqop, sizeof(Oid) * candidate->nkeys))
                elog(ERROR,
                     "foreign key on %s requires ref_index to resolve its equality operators",
                     RelationGetRelationName(from));
            resolved = candidate;
            pgwhatif_reference_index(id);
        }
        to->rd_indexlist = indexes;
        from->rd_fkeylist = lappend(previous, resolved);
    }
}

double pgwhatif_brin_pages_per_range(Oid oid)
{
    Relation rel = pgwhatif_model_open(oid, false);
    return BrinGetPagesPerRange(rel);
}
