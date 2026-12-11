#ifndef PGWHATIF_CATALOG_MEMORY_H
#define PGWHATIF_CATALOG_MEMORY_H
#include "runtime.h"
#include "access/htup_details.h"
#include "utils/catcache.h"
#include "access/genam.h"
#include "utils/relcache.h"

extern int64 pgwhatif_snapshot_time(void);
extern void pgwhatif_database_collation(const char *locale);
extern bool pgwhatif_c_collation(Oid oid);
extern MemoryContext pgwhatif_request_context(void);
extern void pgwhatif_catalog_init(void);
extern void pgwhatif_set_abbreviations(const char *name);
extern void pgwhatif_set_namespace_path(List *path);
extern List *pgwhatif_namespace_path(void);
extern TupleDesc pgwhatif_catalog_desc(Oid oid);
extern HeapTuple pgwhatif_cache_find(Oid oid, const int *columns, int nkeys, const Datum *keys);
extern CatCList *pgwhatif_cache_list(Oid oid, const int *columns, int nkeys, const Datum *keys);

extern void pgwhatif_rename_array_type(Oid oid, const char *name);
extern void pgwhatif_overlay_reset(void);
extern HeapTuple pgwhatif_catalog_insert(Oid oid, Datum *values, bool *nulls);
extern HeapTuple pgwhatif_catalog_fixed(Oid oid, int natts, const void *data, size_t length);
extern HeapTuple pgwhatif_catalog_fixed_option(Oid oid, int natts, const void *data, size_t length,
                                               int column, Datum value);
extern uint32 pgwhatif_cache_hash(Oid oid, const int *columns, int nkeys, const Datum *keys);
extern Relation pgwhatif_model_open(Oid oid, bool missing_ok);
extern bool pgwhatif_has_catalog(Oid oid);
extern SysScanDesc pgwhatif_catalog_scan(Oid oid, int nkeys, ScanKey keys);
extern HeapTuple pgwhatif_catalog_next(SysScanDesc scan);
#endif
