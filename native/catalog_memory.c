/* Immutable planner metadata, built with the corresponding release's tuple layout. */
#include "postgres.h"
#include "pgwhatif.h"
#include "catalog_memory.h"
#include "catalog/pg_type_d.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_collation_d.h"
#include "utils/lsyscache.h"
#include "utils/builtins.h"
#include "utils/datetime.h"
#include "catalog/pg_type.h"
#include "access/heaptoast.h"
#include "utils/varlena.h"
#include "utils/hsearch.h"
#include "common/hashfn.h"
#include "utils/memutils.h"
#include "catalog_image.inc"

typedef struct RowIndex {
    int nkeys;
    int columns[4];
    HTAB *buckets;
} RowIndex;

typedef struct IndexBucket {
    uint32 key;
    List *tuples;
} IndexBucket;

typedef struct CatalogTable {
    Oid oid;
    TupleDesc desc;
    List *rows;
    List *indexes;
    MemoryContext context;
} CatalogTable;

static List *builtins;
static List *overlays;

static uint32 read_word(const unsigned char **p)
{
    uint32 value;
    memcpy(&value, *p, sizeof(value));
    *p += sizeof(value);
    return value;
}

void pgwhatif_set_abbreviations(const char *name)
{
    for (size_t i = 0; i < lengthof(abbreviation_sets); i++) {
        if (!strcmp(name, abbreviation_sets[i].name)) {
            /* PostgreSQL caches resolved pg_tz pointers inside the table. */
            TimeZoneAbbrevTable *table = palloc(abbreviation_sets[i].size);
            memcpy(table, abbreviation_sets[i].data, abbreviation_sets[i].size);
            InstallTimeZoneAbbrevs(table);
            return;
        }
    }
    elog(ERROR, "timezone_abbreviations set %s is not included in this PostgreSQL build", name);
}

void pgwhatif_catalog_init(void)
{
    const unsigned char *p = builtin_catalog;
    MemoryContext old;
    if (builtins)
        return;
    old = MemoryContextSwitchTo(TopMemoryContext);
    pgwhatif_set_abbreviations("Default");
    while (p < builtin_catalog + sizeof(builtin_catalog) - 1) {
        CatalogTable *table = palloc0(sizeof(*table));
        int i;
        uint32 size;
        table->context = TopMemoryContext;
        table->oid = read_word(&p);
        table->desc = CreateTemplateTupleDesc(read_word(&p));
        for (i = 0; i < table->desc->natts; i++) {
            Form_pg_attribute attr = TupleDescAttr(table->desc, i);
            memcpy(attr, p, ATTRIBUTE_FIXED_PART_SIZE);
            p += ATTRIBUTE_FIXED_PART_SIZE;
#if PG_VERSION_NUM >= 180000
            populate_compact_attribute(table->desc, i);
#endif
        }
#if PG_VERSION_NUM >= 190000
        TupleDescFinalize(table->desc);
#endif
        while ((size = read_word(&p)) != 0) {
            HeapTuple tuple = palloc0(HEAPTUPLESIZE + size);
            tuple->t_len = size;
            tuple->t_tableOid = table->oid;
            tuple->t_data = (HeapTupleHeader)((char *)tuple + HEAPTUPLESIZE);
            memcpy(tuple->t_data, p, size);
            p += size;
            table->rows = lappend(table->rows, tuple);
        }
        builtins = lappend(builtins, table);
    }
    MemoryContextSwitchTo(old);
}

static CatalogTable *find_table(Oid oid)
{
    ListCell *lc;
    foreach (lc, builtins) {
        CatalogTable *table = lfirst(lc);
        if (table->oid == oid)
            return table;
    }
    return NULL;
}

TupleDesc pgwhatif_catalog_desc(Oid oid)
{
    CatalogTable *table = find_table(oid);
    if (!table)
        elog(ERROR, "catalog %u is unavailable in the planner", oid);
    return table->desc;
}

static bool matches(CatalogTable *table, HeapTuple tuple, const int *columns, int nkeys,
                    const Datum *keys)
{
    int i;
    for (i = 0; i < nkeys; i++) {
        Form_pg_attribute attr = TupleDescAttr(table->desc, columns[i] - 1);
        bool isnull;
        Datum value = heap_getattr(tuple, columns[i], table->desc, &isnull);
        if (isnull)
            return false;
        if (attr->atttypid == NAMEOID) {
            if (strcmp(DatumGetCString(value), DatumGetCString(keys[i])) != 0)
                return false;
        } else if (attr->attbyval) {
            if (value != keys[i])
                return false;
        } else if (attr->attlen == -1) {
            struct varlena *a = (struct varlena *)DatumGetPointer(value);
            struct varlena *b = (struct varlena *)DatumGetPointer(keys[i]);
            if (VARSIZE_ANY_EXHDR(a) != VARSIZE_ANY_EXHDR(b) ||
                memcmp(VARDATA_ANY(a), VARDATA_ANY(b), VARSIZE_ANY_EXHDR(a)) != 0)
                return false;
        } else if (attr->attlen <= 0 ||
                   memcmp(DatumGetPointer(value), DatumGetPointer(keys[i]), attr->attlen) != 0)
            return false;
    }
    return true;
}

static uint32 datum_hash(Form_pg_attribute attr, Datum value)
{
    if (attr->attbyval)
        return hash_bytes((unsigned char *)&value, sizeof(value));
    if (attr->atttypid == NAMEOID)
        return hash_bytes((unsigned char *)DatumGetCString(value), strlen(DatumGetCString(value)));
    if (attr->attlen == -1) {
        struct varlena *v = (struct varlena *)DatumGetPointer(value);
        return hash_bytes((unsigned char *)VARDATA_ANY(v), VARSIZE_ANY_EXHDR(v));
    }
    if (attr->attlen <= 0)
        elog(ERROR, "unsupported catalog key type %u", attr->atttypid);
    return hash_bytes((unsigned char *)DatumGetPointer(value), attr->attlen);
}

static uint32 key_hash(TupleDesc desc, const int *columns, int nkeys, const Datum *keys)
{
    uint32 hash = 0;
    int i;
    for (i = 0; i < nkeys; i++)
        hash = hash_combine(hash, datum_hash(TupleDescAttr(desc, columns[i] - 1), keys[i]));
    return hash;
}

uint32 pgwhatif_cache_hash(Oid oid, const int *columns, int nkeys, const Datum *keys)
{
    return key_hash(pgwhatif_catalog_desc(oid), columns, nkeys, keys);
}

static void index_tuple(CatalogTable *table, RowIndex *index, HeapTuple tuple)
{
    Datum keys[4];
    uint32 hash;
    IndexBucket *bucket;
    bool found;
    int i;
    for (i = 0; i < index->nkeys; i++) {
        bool isnull;
        keys[i] = heap_getattr(tuple, index->columns[i], table->desc, &isnull);
        if (isnull)
            return;
    }
    hash = key_hash(table->desc, index->columns, index->nkeys, keys);
    bucket = hash_search(index->buckets, &hash, HASH_ENTER, &found);
    bucket->tuples = lappend(found ? bucket->tuples : NIL, tuple);
}

static List *candidates(CatalogTable *table, const int *columns, int nkeys, const Datum *keys)
{
    ListCell *lc;
    RowIndex *index = NULL;
    uint32 hash;
    IndexBucket *bucket;
    for (int i = 0; i < nkeys; i++)
        if (columns[i] <= 0 || columns[i] > table->desc->natts)
            elog(ERROR, "invalid catalog key attribute");
    foreach (lc, table->indexes) {
        RowIndex *entry = lfirst(lc);
        if (entry->nkeys == nkeys && memcmp(entry->columns, columns, sizeof(int) * nkeys) == 0) {
            index = entry;
            break;
        }
    }
    if (!index) {
        HASHCTL ctl;
        MemoryContext old = MemoryContextSwitchTo(table->context);
        memset(&ctl, 0, sizeof(ctl));
        ctl.keysize = sizeof(uint32);
        ctl.entrysize = sizeof(IndexBucket);
        ctl.hcxt = table->context;
        index = palloc0(sizeof(*index));
        index->nkeys = nkeys;
        memcpy(index->columns, columns, sizeof(int) * nkeys);
        index->buckets =
            hash_create("planner catalog keys", 64, &ctl, HASH_BLOBS | HASH_ELEM | HASH_CONTEXT);
        foreach (lc, table->rows)
            index_tuple(table, index, lfirst(lc));
        table->indexes = lappend(table->indexes, index);
        MemoryContextSwitchTo(old);
    }
    hash = key_hash(table->desc, columns, nkeys, keys);
    bucket = hash_search(index->buckets, &hash, HASH_FIND, NULL);
    return bucket ? bucket->tuples : NIL;
}

static void collect_rows(CatalogTable *table, const int *columns, int nkeys, const Datum *keys,
                         HeapTuple *one, List **all)
{
    ListCell *lc;
    if (!table)
        return;
    foreach (lc, candidates(table, columns, nkeys, keys)) {
        HeapTuple tuple = lfirst(lc);
        if (!matches(table, tuple, columns, nkeys, keys))
            continue;
        if (one) {
            *one = tuple;
            return;
        }
        *all = lappend(*all, tuple);
    }
}

static CatalogTable *overlay_table(Oid oid)
{
    ListCell *lc;
    foreach (lc, overlays) {
        CatalogTable *table = lfirst(lc);
        if (table->oid == oid)
            return table;
    }
    return NULL;
}

HeapTuple pgwhatif_cache_find(Oid oid, const int *columns, int nkeys, const Datum *keys)
{
    HeapTuple row = NULL;
    collect_rows(overlay_table(oid), columns, nkeys, keys, &row, NULL);
    if (!row)
        collect_rows(find_table(oid), columns, nkeys, keys, &row, NULL);
    return row;
}

CatCList *pgwhatif_cache_list(Oid oid, const int *columns, int nkeys, const Datum *keys)
{
    List *rows = NIL;
    ListCell *lc;
    CatCList *list;
    int i = 0;
    collect_rows(overlay_table(oid), columns, nkeys, keys, NULL, &rows);
    collect_rows(find_table(oid), columns, nkeys, keys, NULL, &rows);
    list = palloc0(offsetof(CatCList, members) + sizeof(CatCTup *) * list_length(rows));
    list->cl_magic = CL_MAGIC;
    list->n_members = list_length(rows);
    foreach (lc, rows) {
        CatCTup *member = palloc0(sizeof(*member));
        member->tuple = *(HeapTuple)lfirst(lc);
        list->members[i++] = member;
    }
    return list;
}

static List *namespace_path;

void pgwhatif_set_namespace_path(List *path)
{
    namespace_path = path;
}

List *pgwhatif_namespace_path(void)
{
    if (!namespace_path)
        namespace_path = list_make2_oid(PG_CATALOG_NAMESPACE, PG_PUBLIC_NAMESPACE);
    return namespace_path;
}

/* Snapshot rows have request lifetime. Never append them to the built-in lists. */

void pgwhatif_rename_array_type(Oid oid, const char *name)
{
    CatalogTable *types = overlay_table(TypeRelationId);
    int key = Anum_pg_type_oid;
    Datum value = ObjectIdGetDatum(oid);
    HeapTuple tuple = NULL;
    collect_rows(types, &key, 1, &value, &tuple, NULL);
    if (!tuple)
        elog(ERROR, "cannot rename a built-in type in the snapshot");
    namestrcpy(&((Form_pg_type)GETSTRUCT(tuple))->typname, name);
    /* Only overlay lookup indexes are affected. Rebuild on next lookup. */
    ListCell *lc;
    foreach (lc, types->indexes)
        hash_destroy(((RowIndex *)lfirst(lc))->buckets);
    types->indexes = NIL;
}

void pgwhatif_overlay_reset(void)
{
    overlays = NIL;
    namespace_path = NIL;
}

static HeapTuple add_tuple(Oid oid, HeapTuple tuple)
{
    CatalogTable *target = overlay_table(oid);
    ListCell *lc;
    if (!target) {
        target = palloc0(sizeof(*target));
        target->oid = oid;
        target->desc = pgwhatif_catalog_desc(oid);
        target->context = CurrentMemoryContext;
        overlays = lappend(overlays, target);
    }
    tuple->t_tableOid = oid;
    target->rows = lappend(target->rows, tuple);
    foreach (lc, target->indexes)
        index_tuple(target, lfirst(lc), tuple);
    return tuple;
}

HeapTuple pgwhatif_catalog_insert(Oid oid, Datum *values, bool *nulls)
{
    return add_tuple(oid, heap_form_tuple(pgwhatif_catalog_desc(oid), values, nulls));
}

HeapTuple pgwhatif_catalog_fixed(Oid oid, int natts, const void *data, size_t length)
{
    return pgwhatif_catalog_fixed_option(oid, natts, data, length, 0, 0);
}

HeapTuple pgwhatif_catalog_fixed_option(Oid oid, int natts, const void *data, size_t length,
                                        int column, Datum value)
{
    size_t header = MAXALIGN(SizeofHeapTupleHeader);
    HeapTuple tuple = palloc0(HEAPTUPLESIZE + header + length);
    tuple->t_len = header + length;
    tuple->t_data = (HeapTupleHeader)((char *)tuple + HEAPTUPLESIZE);
    tuple->t_data->t_hoff = header;
    HeapTupleHeaderSetNatts(tuple->t_data, natts);
    memcpy(GETSTRUCT(tuple), data, length);
    if (value) {
        bool isnull = false;
        tuple = heap_modify_tuple_by_cols(tuple, pgwhatif_catalog_desc(oid), 1, &column, &value,
                                          &isnull);
    }
    return add_tuple(oid, tuple);
}

bool pgwhatif_has_catalog(Oid oid)
{
    return find_table(oid) != NULL;
}

typedef struct CatalogScan {
    List *rows;
    int next;
} CatalogScan;

SysScanDesc pgwhatif_catalog_scan(Oid oid, int nkeys, ScanKey keys)
{
    CatalogScan *scan = palloc0(sizeof(*scan));
    CatalogTable *tables[] = {overlay_table(oid), find_table(oid)};
    int columns[4];
    Datum values[4];
    int i;
    if (nkeys < 0 || nkeys > lengthof(columns))
        elog(ERROR, "unsupported catalog scan key count");
    for (i = 0; i < nkeys; i++) {
        if (keys[i].sk_strategy != BTEqualStrategyNumber || keys[i].sk_flags)
            elog(ERROR, "unsupported catalog scan strategy");
        columns[i] = keys[i].sk_attno;
        values[i] = keys[i].sk_argument;
    }
    for (i = 0; i < lengthof(tables); i++) {
        if (!tables[i])
            continue;
        if (nkeys)
            collect_rows(tables[i], columns, nkeys, values, NULL, &scan->rows);
        else
            scan->rows = list_concat_copy(scan->rows, tables[i]->rows);
    }
    return (SysScanDesc)scan;
}

HeapTuple pgwhatif_catalog_next(SysScanDesc descriptor)
{
    CatalogScan *scan = (CatalogScan *)descriptor;
    return scan->next < list_length(scan->rows) ? list_nth(scan->rows, scan->next++) : NULL;
}

static bool non_c_database;

void pgwhatif_database_collation(const char *locale)
{
    non_c_database = strcmp(locale, "C") && strcmp(locale, "POSIX");
}

bool pgwhatif_c_collation(Oid oid)
{
    const char *name;
    if (oid == DEFAULT_COLLATION_OID)
        return !non_c_database;
    if (oid == C_COLLATION_OID)
        return true;
    name = get_collation_name(oid);
    return name && strcmp(name, "POSIX") == 0;
}

void pgwhatif_store_tuple(Oid catalog, HeapTuple tuple)
{
    add_tuple(catalog, heap_copytuple(tuple));
}
