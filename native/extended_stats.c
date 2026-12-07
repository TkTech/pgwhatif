/* Materialize value-free, multicolumn ANALYZE results in the request catalog. */
#include "postgres.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_statistic_ext_data.h"
#include "catalog/pg_type.h"
#include "statistics/extended_stats_internal.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "catalog_memory.h"
#include "snapshot.h"

typedef struct StatKeys {
    int count;
    AttrNumber attributes[STATS_MAX_DIMENSIONS];
} StatKeys;

static int read_keys(Relation rel, List *names, StatKeys *keys, const StatKeys *allowed)
{
    int mask = 0;
    ListCell *lc;
    if (list_length(names) < 2 || list_length(names) > STATS_MAX_DIMENSIONS)
        elog(ERROR, "extended statistics require between 2 and %d columns", STATS_MAX_DIMENSIONS);
    foreach (lc, names) {
        const char *name = pgwhatif_string_value(lfirst(lc));
        AttrNumber att = get_attnum(rel->rd_id, name);
        if (att <= 0)
            elog(ERROR, "unknown extended statistics column: %s", name);
        for (int i = 0; i < keys->count; i++)
            if (keys->attributes[i] == att)
                elog(ERROR, "duplicate extended statistics column: %s", name);
        if (allowed) {
            int i;
            for (i = 0; i < allowed->count && allowed->attributes[i] != att; i++)
                ;
            if (i == allowed->count)
                elog(ERROR, "column %s is outside the statistics object", name);
            mask |= 1 << i;
        }
        keys->attributes[keys->count++] = att;
    }
    return mask;
}

static bytea *distinct_counts(Relation rel, const StatKeys *allowed, List *items)
{
    int count = list_length(items);
    bool seen[1 << STATS_MAX_DIMENSIONS] = {false};
    MVNDistinct *stats;
    ListCell *lc;
    int i = 0;
    /* PostgreSQL's estimator expects every subset of two or more keys. */
    if (count != (1 << allowed->count) - allowed->count - 1)
        elog(ERROR, "incomplete extended distinct counts");
    stats = palloc0(offsetof(MVNDistinct, items) + count * sizeof(MVNDistinctItem));
    stats->magic = STATS_NDISTINCT_MAGIC;
    stats->type = STATS_NDISTINCT_TYPE_BASIC;
    stats->nitems = count;
    foreach (lc, items) {
        JsonbContainer *obj = pgwhatif_object(lfirst(lc));
        StatKeys keys = {0};
        int mask = read_keys(rel, pgwhatif_items(obj, "columns"), &keys, allowed);
        MVNDistinctItem *item = &stats->items[i++];
        if (seen[mask])
            elog(ERROR, "duplicate extended distinct count");
        seen[mask] = true;
        item->ndistinct = pgwhatif_number(obj, "count", -1, 1, 1e18);
        if (item->ndistinct < 1)
            elog(ERROR, "missing extended distinct count");
        item->nattributes = keys.count;
        item->attributes = palloc(keys.count * sizeof(AttrNumber));
        memcpy(item->attributes, keys.attributes, keys.count * sizeof(AttrNumber));
    }
    return statext_ndistinct_serialize(stats);
}

static bytea *functional_dependencies(Relation rel, const StatKeys *allowed, List *items)
{
    int count = list_length(items);
    unsigned seen[1 << STATS_MAX_DIMENSIONS] = {0};
    MVDependencies *stats;
    ListCell *lc;
    int i = 0;
    if (count > allowed->count * ((1 << (allowed->count - 1)) - 1))
        elog(ERROR, "too many functional dependencies");
    stats = palloc0(offsetof(MVDependencies, deps) + count * sizeof(MVDependency *));
    stats->magic = STATS_DEPS_MAGIC;
    stats->type = STATS_DEPS_TYPE_BASIC;
    stats->ndeps = count;
    foreach (lc, items) {
        JsonbContainer *obj = pgwhatif_object(lfirst(lc));
        StatKeys keys = {0};
        List *names = pgwhatif_items(obj, "determinants");
        JsonbValue *dependent = pgwhatif_field(obj, "dependent");
        MVDependency *dep;
        if (!dependent)
            elog(ERROR, "missing dependent column");
        int mask = read_keys(rel, lappend(names, dependent), &keys, allowed);
        int dependent_index = 0;
        while (allowed->attributes[dependent_index] != keys.attributes[keys.count - 1])
            dependent_index++;
        if (seen[mask] & (1U << dependent_index))
            elog(ERROR, "duplicate functional dependency");
        seen[mask] |= 1U << dependent_index;
        dep = palloc(offsetof(MVDependency, attributes) + keys.count * sizeof(AttrNumber));
        dep->degree = pgwhatif_number(obj, "degree", -1, 0, 1);
        if (dep->degree < 0)
            elog(ERROR, "missing dependency degree");
        dep->nattributes = keys.count;
        memcpy(dep->attributes, keys.attributes, keys.count * sizeof(AttrNumber));
        stats->deps[i++] = dep;
    }
    return statext_dependencies_serialize(stats);
}

void pgwhatif_extended_stats(Relation rel, JsonbContainer *obj, Oid oid)
{
    Datum def[Natts_pg_statistic_ext] = {0}, data[Natts_pg_statistic_ext_data] = {0}, kinds[2];
    bool defnull[Natts_pg_statistic_ext] = {0}, datanull[Natts_pg_statistic_ext_data];
    NameData name;
    StatKeys keys = {0};
    List *counts = pgwhatif_items(obj, "ndistinct");
    List *deps = pgwhatif_items(obj, "dependencies");
    int nkinds = 0;
    bool inherited = pgwhatif_flag(obj, "inherited", false);
    read_keys(rel, pgwhatif_items(obj, "columns"), &keys, NULL);
    if (!counts && !deps)
        elog(ERROR, "extended statistics object contains no estimates");

    memset(datanull, true, sizeof(datanull));
    data[Anum_pg_statistic_ext_data_stxoid - 1] = ObjectIdGetDatum(oid);
    datanull[Anum_pg_statistic_ext_data_stxoid - 1] = false;
#ifdef Anum_pg_statistic_ext_data_stxdinherit
    data[Anum_pg_statistic_ext_data_stxdinherit - 1] = BoolGetDatum(inherited);
    datanull[Anum_pg_statistic_ext_data_stxdinherit - 1] = false;
#else
    /* PG14 ANALYZE stores the tree sample for partitioned tables and the
     * table-only sample for every other relation. */
    if (inherited != (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE))
        return;
#endif
    if (counts) {
        kinds[nkinds++] = CharGetDatum(STATS_EXT_NDISTINCT);
        data[Anum_pg_statistic_ext_data_stxdndistinct - 1] =
            PointerGetDatum(distinct_counts(rel, &keys, counts));
        datanull[Anum_pg_statistic_ext_data_stxdndistinct - 1] = false;
    }
    if (deps) {
        kinds[nkinds++] = CharGetDatum(STATS_EXT_DEPENDENCIES);
        data[Anum_pg_statistic_ext_data_stxddependencies - 1] =
            PointerGetDatum(functional_dependencies(rel, &keys, deps));
        datanull[Anum_pg_statistic_ext_data_stxddependencies - 1] = false;
    }
    namestrcpy(&name, psprintf("pgwhatif_statistics_%u", oid));
    def[Anum_pg_statistic_ext_oid - 1] = ObjectIdGetDatum(oid);
    def[Anum_pg_statistic_ext_stxrelid - 1] = ObjectIdGetDatum(rel->rd_id);
    def[Anum_pg_statistic_ext_stxname - 1] = NameGetDatum(&name);
    def[Anum_pg_statistic_ext_stxnamespace - 1] = ObjectIdGetDatum(rel->rd_rel->relnamespace);
    def[Anum_pg_statistic_ext_stxowner - 1] = ObjectIdGetDatum(rel->rd_rel->relowner);
    def[Anum_pg_statistic_ext_stxkeys - 1] =
        PointerGetDatum(buildint2vector(keys.attributes, keys.count));
    def[Anum_pg_statistic_ext_stxkind - 1] =
        PointerGetDatum(construct_array(kinds, nkinds, CHAROID, 1, true, TYPALIGN_CHAR));
#if PG_VERSION_NUM >= 170000
    defnull[Anum_pg_statistic_ext_stxstattarget - 1] = true;
#else
    def[Anum_pg_statistic_ext_stxstattarget - 1] = Int32GetDatum(-1);
#endif
    defnull[Anum_pg_statistic_ext_stxexprs - 1] = true;
    pgwhatif_catalog_insert(StatisticExtRelationId, def, defnull);
    pgwhatif_catalog_insert(StatisticExtDataRelationId, data, datanull);
    rel->rd_statlist = lappend_oid(rel->rd_statlist, oid);
}
