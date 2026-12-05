/* Included in syscache.c for the release's private cacheinfo table. */
#if PG_VERSION_NUM >= 190000
typedef SysCacheIdentifier SnapshotCacheId;
#else
typedef int SnapshotCacheId;
#endif

HeapTuple SearchSysCache(SnapshotCacheId cacheId, Datum key1, Datum key2, Datum key3, Datum key4)
{
    const struct cachedesc *cache = &cacheinfo[cacheId];
    Datum keys[] = {key1, key2, key3, key4};

    return pgwhatif_cache_find(cache->reloid, cache->key, cache->nkeys, keys);
}

HeapTuple SearchSysCache1(SnapshotCacheId cacheId, Datum key1)
{
    return SearchSysCache(cacheId, key1, 0, 0, 0);
}

HeapTuple SearchSysCache2(SnapshotCacheId cacheId, Datum key1, Datum key2)
{
    return SearchSysCache(cacheId, key1, key2, 0, 0);
}

HeapTuple SearchSysCache3(SnapshotCacheId cacheId, Datum key1, Datum key2, Datum key3)
{
    return SearchSysCache(cacheId, key1, key2, key3, 0);
}

HeapTuple SearchSysCache4(SnapshotCacheId cacheId, Datum key1, Datum key2, Datum key3, Datum key4)
{
    return SearchSysCache(cacheId, key1, key2, key3, key4);
}

void ReleaseSysCache(HeapTuple tuple)
{
    /* Tuples belong to the snapshot. */
}

Datum SysCacheGetAttr(SnapshotCacheId cacheId, HeapTuple tup, AttrNumber attributeNumber,
                      bool *isNull)
{
    return heap_getattr(tup, attributeNumber, pgwhatif_catalog_desc(cacheinfo[cacheId].reloid),
                        isNull);
}

uint32 GetSysCacheHashValue(SnapshotCacheId cacheId, Datum key1, Datum key2, Datum key3, Datum key4)
{
    const struct cachedesc *cache = &cacheinfo[cacheId];
    Datum keys[] = {key1, key2, key3, key4};

    return pgwhatif_cache_hash(cache->reloid, cache->key, cache->nkeys, keys);
}

CatCList *SearchSysCacheList(SnapshotCacheId cacheId, int nkeys, Datum key1, Datum key2, Datum key3)
{
    const struct cachedesc *cache = &cacheinfo[cacheId];
    Datum keys[] = {key1, key2, key3};

    return pgwhatif_cache_list(cache->reloid, cache->key, nkeys, keys);
}
