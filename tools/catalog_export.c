/* Build tool. Only the unmodified reference backend loads this module. */
#include "postgres.h"
#include "fmgr.h"
#include "utils/builtins.h"
#include "utils/datetime.h"
#include "utils/tzparser.h"
#include "access/heapam.h"
#include "access/heaptoast.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_depend_d.h"
#include "lib/stringinfo.h"
#include "utils/rel.h"

PG_MODULE_MAGIC;
PG_FUNCTION_INFO_V1(pgwhatif_export_catalog);

PG_FUNCTION_INFO_V1(pgwhatif_export_abbrevs);
Datum pgwhatif_export_abbrevs(PG_FUNCTION_ARGS)
{
    TimeZoneAbbrevTable *table = load_tzoffsets(text_to_cstring(PG_GETARG_TEXT_PP(0)));
    if (!table)
        elog(ERROR, "cannot load stock timezone abbreviations");
    /* The stock table is malloc'd. Export only defined fields, leaving padding
     * and process-local zone cache pointers zero in the distributed image. */
    TimeZoneAbbrevTable *image = palloc0(table->tblsize);
    image->tblsize = table->tblsize;
    image->numabbrevs = table->numabbrevs;
    for (int i = 0; i < table->numabbrevs; i++) {
        const datetkn *src = &table->abbrevs[i];
        datetkn *dest = &image->abbrevs[i];
        strlcpy(dest->token, src->token, sizeof(dest->token));
        dest->type = src->type;
        dest->value = src->value;
        if (src->type == DYNTZ) {
            const DynamicZoneAbbrev *zone =
                (const DynamicZoneAbbrev *)((const char *)table + src->value);
            DynamicZoneAbbrev *copy = (DynamicZoneAbbrev *)((char *)image + src->value);
            memcpy(copy->zone, zone->zone, strlen(zone->zone) + 1);
        }
    }
    bytea *result = palloc(VARHDRSZ + table->tblsize);
    SET_VARSIZE(result, VARHDRSZ + table->tblsize);
    memcpy(VARDATA(result), image, table->tblsize);
    PG_RETURN_BYTEA_P(result);
}

static void append_word(StringInfo out, uint32 value)
{
    appendBinaryStringInfo(out, (const char *)&value, sizeof(value));
}

Datum pgwhatif_export_catalog(PG_FUNCTION_ARGS)
{
    Oid oid = PG_GETARG_OID(0);
    Relation rel = table_open(oid, AccessShareLock);
    TupleDesc desc = RelationGetDescr(rel);
    TableScanDesc scan;
    HeapTuple tuple;
    StringInfoData out;
    bytea *result;
    int i;

    initStringInfo(&out);
    append_word(&out, oid);
    append_word(&out, desc->natts);
    for (i = 0; i < desc->natts; i++)
        appendBinaryStringInfo(&out, (const char *)TupleDescAttr(desc, i),
                               ATTRIBUTE_FIXED_PART_SIZE);
    scan = table_beginscan_catalog(rel, 0, NULL);
    /* Dependencies belong to the supplied snapshot. Only the layout of
     * pg_depend comes from the build-time reference database. */
    while (oid != DependRelationId && (tuple = heap_getnext(scan, ForwardScanDirection)) != NULL) {
        HeapTuple flat;
        /* Omit the exporter itself, including its temporary module pathname. */
        if (oid == ProcedureRelationId &&
            !strcmp(NameStr(((Form_pg_proc)GETSTRUCT(tuple))->proname), "pgwhatif_export_catalog"))
            continue;
        flat = toast_flatten_tuple(tuple, desc);
        append_word(&out, flat->t_len);
        appendBinaryStringInfo(&out, (const char *)flat->t_data, flat->t_len);
        heap_freetuple(flat);
    }
    append_word(&out, 0);
    table_endscan(scan);
    table_close(rel, AccessShareLock);
    result = palloc(VARHDRSZ + out.len);
    SET_VARSIZE(result, VARHDRSZ + out.len);
    memcpy(VARDATA(result), out.data, out.len);
    PG_RETURN_BYTEA_P(result);
}
