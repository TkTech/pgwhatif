#include "postgres.h"
#include <math.h>
#include "pgwhatif.h"
#include "runtime.h"
#include "catalog_memory.h"
#include "snapshot.h"
#include "access/session.h"
#include "mb/pg_wchar.h"
#include "timezone_input.h"
#include "utils/guc.h"
#if PG_VERSION_NUM >= 160000
#include "utils/guc_hooks.h"
#else
#include "commands/variable.h"
#endif
#include "rewrite/rewriteHandler.h"
#include "optimizer/planner.h"
#include "parser/analyze.h"
#include "nodes/params.h"
#include "catalog/namespace.h"
#include "catalog/pg_type_d.h"
#include "catalog/pg_am_d.h"
#include "access/stratnum.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "parser/parser.h"
#include "parser/parsetree.h"
#include "parser/parse_type.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/json.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/typcache.h"
#include "datatype/timestamp.h"

/* The runtime restores extracted globals to their initial values after every request. */
static bool have_snapshot_time;
static pg_tz *unknown_session_timezone;
static bool unknown_date_order;

void pgwhatif_require_date_order(void)
{
    if (unknown_date_order)
        elog(ERROR, "this date requires the executing session's DateStyle");
}

static bool unknown_abbreviations;

void pgwhatif_check_date_output(int style)
{
    if (style < 0 ||
        (unknown_date_order && (style == USE_SQL_DATES || style == USE_POSTGRES_DATES)))
        elog(ERROR, "this expression requires the executing session's DateStyle");
}

/* PostgreSQL tries abbreviation lookup before interpreting alphabetic date/time
 * tokens. Even a weekday (SAT) can be redefined in a stock abbreviation set. */
void pgwhatif_check_zone_token(const char *token, bool abbreviation_table)
{
    if (!*token || token[strspn(token, "abcdefghijklmnopqrstuvwxyz")] != '\0')
        return;
#if PG_VERSION_NUM >= 180000
    if (unknown_session_timezone)
        elog(ERROR, "the time zone token %s requires the executing session's TimeZone", token);
#endif
    if (abbreviation_table && unknown_abbreviations)
        elog(ERROR,
             "the time zone token %s requires the executing session's timezone_abbreviations",
             token);
}

/* Format resolved constants after planning. Persist DDL in ISO format so it
 * can be read back in another session. */
SnapshotDisplay pgwhatif_begin_display(bool canonical)
{
    SnapshotDisplay saved = {session_timezone, DateStyle, IntervalStyle};
    if (unknown_session_timezone && session_timezone == unknown_session_timezone)
        session_timezone = pg_tzset("UTC");
    if (canonical || DateStyle < 0 ||
        (unknown_date_order && (DateStyle == USE_SQL_DATES || DateStyle == USE_POSTGRES_DATES)))
        DateStyle = USE_ISO_DATES;
    if (canonical || IntervalStyle < 0)
        IntervalStyle = INTSTYLE_POSTGRES;
    return saved;
}

void pgwhatif_end_display(SnapshotDisplay saved)
{
    DateStyle = saved.date_style;
    IntervalStyle = saved.interval_style;
    session_timezone = saved.zone;
}

void pgwhatif_check_timezone(const pg_tz *tz)
{
    if (unknown_session_timezone && tz == unknown_session_timezone)
        elog(ERROR, "this expression requires the executing session's TimeZone");
}

static int64 snapshot_time;

int64 pgwhatif_snapshot_time(void)
{
    if (!have_snapshot_time)
        elog(ERROR, "this query requires snapshot.as_of_unix_ms for its planning timestamp");
    return snapshot_time;
}

static MemoryContext current_request;
MemoryContext pgwhatif_request_context(void)
{
    return current_request;
}

static List *decision_groups;
static StringInfo trace;
static int trace_count;
static bool trace_truncated;
static StringInfo warnings;

JsonbContainer *pgwhatif_object(JsonbValue *value)
{
    if (!value || value->type != jbvBinary || !JsonContainerIsObject(value->val.binary.data))
        elog(ERROR, "expected a JSON object");
    return value->val.binary.data;
}

JsonbValue *pgwhatif_field(JsonbContainer *obj, const char *key)
{
    JsonbValue *v;
    if (obj && !JsonContainerIsObject(obj))
        elog(ERROR, "expected a JSON object");
    v = obj ? getKeyJsonValueFromContainer(obj, key, strlen(key), NULL) : NULL;
    return v && v->type != jbvNull ? v : NULL;
}

char *pgwhatif_string_value(JsonbValue *value)
{
    if (!value || value->type != jbvString)
        elog(ERROR, "expected a JSON string");
    return pnstrdup(value->val.string.val, value->val.string.len);
}

char *pgwhatif_string_field(JsonbContainer *obj, const char *key, const char *fallback)
{
    JsonbValue *v = pgwhatif_field(obj, key);
    if (!v && fallback)
        return pstrdup(fallback);
    if (!v)
        elog(ERROR, "missing %s", key);
    return pgwhatif_string_value(v);
}

double pgwhatif_number(JsonbContainer *obj, const char *key, double fallback, double low,
                       double high)
{
    JsonbValue *v = pgwhatif_field(obj, key);
    double n;
    if (!v || v->type == jbvNull)
        return fallback;
    if (v->type != jbvNumeric)
        elog(ERROR, "%s must be numeric", key);
    n = DatumGetFloat8(DirectFunctionCall1(numeric_float8, NumericGetDatum(v->val.numeric)));
    if (!(n >= low && n <= high))
        elog(ERROR, "%s is out of range", key);
    return n;
}

bool pgwhatif_flag(JsonbContainer *obj, const char *key, bool fallback)
{
    JsonbValue *v = pgwhatif_field(obj, key);
    if (!v)
        return fallback;
    if (v->type != jbvBool)
        elog(ERROR, "%s must be boolean", key);
    return v->val.boolean;
}

List *pgwhatif_items(JsonbContainer *obj, const char *key)
{
    JsonbValue *v = pgwhatif_field(obj, key);
    List *out = NIL;
    uint32 i;
    if (!v)
        return NIL;
    if (v->type != jbvBinary || !JsonContainerIsArray(v->val.binary.data))
        elog(ERROR, "%s must be an array", key);
    for (i = 0; i < JsonContainerSize(v->val.binary.data); i++)
        out = lappend(out, getIthJsonbValueFromContainer(v->val.binary.data, i));
    return out;
}

void pgwhatif_warning(const char *message)
{
    if (warnings->len)
        appendStringInfoChar(warnings, ',');
    escape_json(warnings, message);
}

static Node *single_statement(const char *sql)
{
    List *tree = raw_parser(sql, RAW_PARSE_DEFAULT);
    if (list_length(tree) != 1)
        elog(ERROR, "expected exactly one SQL statement");
    return linitial_node(RawStmt, tree)->stmt;
}

Constraint *pgwhatif_index_constraint(AlterTableStmt *alter)
{
    if (alter->objtype != OBJECT_TABLE || alter->missing_ok || list_length(alter->cmds) != 1)
        elog(ERROR, "expected one ALTER TABLE ADD constraint");
    AlterTableCmd *cmd = linitial_node(AlterTableCmd, alter->cmds);
    if (cmd->subtype != AT_AddConstraint || !IsA(cmd->def, Constraint))
        elog(ERROR, "expected an index-backed constraint");
    Constraint *c = (Constraint *)cmd->def;
    if ((c->contype != CONSTR_EXCLUSION && c->contype != CONSTR_PRIMARY &&
         c->contype != CONSTR_UNIQUE) ||
        c->indexname || c->indexspace
#if PG_VERSION_NUM >= 180000
        || c->without_overlaps
#endif
    )
        elog(ERROR, "unsupported ALTER TABLE constraint");
    return c;
}

IndexStmt *pgwhatif_index_statement(const char *sql)
{
    Node *raw = single_statement(sql);
    IndexStmt *stmt;
    if (IsA(raw, AlterTableStmt)) {
        AlterTableStmt *alter = (AlterTableStmt *)raw;
        Constraint *c = pgwhatif_index_constraint(alter);
        stmt = pgwhatif_constraint_index(alter->relation, c, sql);
    } else if (IsA(raw, IndexStmt))
        stmt = (IndexStmt *)raw;
    else
        elog(ERROR, "expected CREATE INDEX or ALTER TABLE ADD with an index-backed constraint");
    if (!stmt->relation->schemaname || stmt->relation->catalogname)
        elog(ERROR, "provide an index name and a schema-qualified table");
    if (stmt->concurrent || stmt->tableSpace)
        elog(ERROR, "omit CONCURRENTLY and physical tablespaces for a private catalog index");
    return stmt;
}

void pgwhatif_snapshot_indexes(JsonbContainer *table)
{
    const char *schema = pgwhatif_string_field(table, "schema", "public");
    const char *name = pgwhatif_string_field(table, "name", NULL);
    ListCell *lc;
    foreach (lc, pgwhatif_items(table, "indexes")) {
        JsonbContainer *spec = pgwhatif_object(lfirst(lc));
        char *sql;
        IndexStmt *stmt;
        if (pgwhatif_field(spec, "definition"))
            sql = pgwhatif_string_field(spec, "definition", NULL);
        else {
            StringInfoData definition;
            List *columns = pgwhatif_items(spec, "columns");
            ListCell *col;
            initStringInfo(&definition);
            appendStringInfo(&definition, "CREATE %sINDEX %s ON %s USING %s (",
                             pgwhatif_flag(spec, "unique", pgwhatif_flag(spec, "primary", false))
                                 ? "UNIQUE "
                                 : "",
                             quote_identifier(pgwhatif_string_field(spec, "name", NULL)),
                             quote_qualified_identifier(schema, name),
                             quote_identifier(pgwhatif_string_field(spec, "method", "btree")));
            foreach (col, columns) {
                if (col != list_head(columns))
                    appendStringInfoChar(&definition, ',');
                appendStringInfoString(&definition,
                                       quote_identifier(pgwhatif_string_value(lfirst(col))));
            }
            appendStringInfoChar(&definition, ')');
            sql = definition.data;
        }
        stmt = pgwhatif_index_statement(sql);
        if (!stmt->idxname || strcmp(stmt->relation->schemaname, schema) ||
            strcmp(stmt->relation->relname, name) ||
            strcmp(pgwhatif_string_field(spec, "name", stmt->idxname), stmt->idxname))
            elog(ERROR, "index definition must name its snapshot table and index");
        pgwhatif_snapshot_index(stmt, spec, sql);
    }
}

static const char *path_name(NodeTag tag)
{
    switch (tag) {
#define PLAN_TAG(tag)                                                                              \
    case T_##tag:                                                                                  \
        return #tag
        PLAN_TAG(SeqScan);
        PLAN_TAG(IndexScan);
        PLAN_TAG(IndexOnlyScan);
        PLAN_TAG(BitmapHeapScan);
        PLAN_TAG(BitmapAnd);
        PLAN_TAG(BitmapOr);
        PLAN_TAG(NestLoop);
        PLAN_TAG(HashJoin);
        PLAN_TAG(MergeJoin);
        PLAN_TAG(Sort);
        PLAN_TAG(IncrementalSort);
        PLAN_TAG(Agg);
        PLAN_TAG(Gather);
        PLAN_TAG(GatherMerge);
        PLAN_TAG(Append);
        PLAN_TAG(Material);
        PLAN_TAG(Memoize);
        PLAN_TAG(Limit);
        PLAN_TAG(Result);
        PLAN_TAG(Unique);
        PLAN_TAG(SubqueryScan);
        PLAN_TAG(WindowAgg);
        PLAN_TAG(MergeAppend);
        PLAN_TAG(Group);
    default:
        return "Path";
#undef PLAN_TAG
    }
}

static int query_block;
static int next_query_block;

int pgwhatif_enter_query_block(void)
{
    int previous = query_block;
    query_block = ++next_query_block;
    return previous;
}

void pgwhatif_leave_query_block(int previous)
{
    query_block = previous;
}

static bool trace_event(void)
{
    if (!trace)
        return false;
    if (trace_count >= 4096) {
        trace_truncated = true;
        return false;
    }
    if (trace_count++)
        appendStringInfoChar(trace, ',');
    appendStringInfo(trace, "{\"query_block\":%d,", query_block);
    return true;
}

/* Keep group identifiers alive across nested planning contexts for this request. */
static int decision_group(RelOptInfo *rel)
{
    ListCell *lc;
    int group = 0;
    MemoryContext old;
    foreach (lc, decision_groups) {
        group++;
        if (lfirst(lc) == rel)
            return group;
    }
    old = MemoryContextSwitchTo(GetMemoryChunkContext(trace->data));
    decision_groups = lappend(decision_groups, rel);
    MemoryContextSwitchTo(old);
    return group + 1;
}

double pgwhatif_finite_estimate(double value)
{
    if (!isfinite(value))
        elog(ERROR, "planner estimate exceeds the finite numeric range");
    return value;
}

static void trace_relations(Relids relids)
{
    int member = -1;
    bool first = true;
    appendStringInfoString(trace, ",\"relations\":[");
    while ((member = bms_next_member(relids, member)) >= 0) {
        appendStringInfo(trace, "%s%d", first ? "" : ",", member);
        first = false;
    }
    appendStringInfoChar(trace, ']');
}

static void trace_index(const char *key, Path *path)
{
    if (IsA(path, IndexPath)) {
        const char *name = get_rel_name(((IndexPath *)path)->indexinfo->indexoid);
        if (name) {
            appendStringInfo(trace, ",\"%s\":", key);
            escape_json(trace, name);
        }
    }
}

void pgwhatif_path(RelOptInfo *rel, Path *path, const char *decision)
{
    if (!trace_event())
        return;
    appendStringInfo(trace,
                     "\"kind\":\"path\",\"group\":%d,\"path\":\"%s\",\"decision\":\"%s\","
                     "\"rows\":%.17g,\"startup_cost\":%.17g,\"total_cost\":%.17g",
                     decision_group(rel), path_name(path->pathtype), decision,
                     pgwhatif_finite_estimate(path->rows),
                     pgwhatif_finite_estimate(path->startup_cost),
                     pgwhatif_finite_estimate(path->total_cost));
    trace_relations(rel->relids);
    trace_index("index", path);
    appendStringInfoChar(trace, '}');
}

void pgwhatif_comparison(Path *candidate, Path *existing, bool replaced, bool partial)
{
    Path *kept = replaced ? candidate : existing;
    Path *loser = replaced ? existing : candidate;
    if (!trace_event())
        return;
    appendStringInfo(trace, "\"group\":%d", decision_group(candidate->parent));
    trace_relations(candidate->parent->relids);
    trace_index("index", kept);
    trace_index("alternative_index", loser);
    appendStringInfo(
        trace,
        ",\"kind\":\"comparison\",\"path\":\"%s\",\"alternative\":\"%s\","
        "\"partial\":%s,\"rows\":%.17g,\"startup_cost\":%.17g,\"total_cost\":%.17g,"
        "\"alternative_startup_cost\":%.17g,\"alternative_cost\":%.17g,\"order_keys\":"
        "%d,\"alternative_order_keys\":%d,"
        "\"required_outer\":%d,\"alternative_required_outer\":%d}",
        path_name(kept->pathtype), path_name(loser->pathtype), partial ? "true" : "false",
        pgwhatif_finite_estimate(kept->rows), pgwhatif_finite_estimate(kept->startup_cost),
        pgwhatif_finite_estimate(kept->total_cost), pgwhatif_finite_estimate(loser->startup_cost),
        pgwhatif_finite_estimate(loser->total_cost), list_length(kept->pathkeys),
        list_length(loser->pathkeys), bms_num_members(PATH_REQ_OUTER(kept)),
        bms_num_members(PATH_REQ_OUTER(loser)));
}

void pgwhatif_selectivity(Node *clause, Selectivity fraction)
{
    if (!trace_event())
        return;
    appendStringInfo(trace, "\"kind\":\"selectivity\",\"fraction\":%.17g",
                     pgwhatif_finite_estimate(fraction));
    if (is_opclause(clause)) {
        char *op = get_opname(((OpExpr *)clause)->opno);
        if (op) {
            appendStringInfoString(trace, ",\"operator\":");
            escape_json(trace, op);
        }
    }
    appendStringInfoChar(trace, '}');
}

static char *parameter_value(JsonbValue *v)
{
    if (v->type == jbvNull)
        return "NULL";
    if (v->type == jbvNumeric)
        return DatumGetCString(DirectFunctionCall1(numeric_out, NumericGetDatum(v->val.numeric)));
    if (v->type == jbvBool)
        return v->val.boolean ? "TRUE" : "FALSE";
    return pgwhatif_string_value(v);
}

typedef struct ReferenceScope {
    StringInfo out;
    List *ctes;
    RangeVar *write_target;
} ReferenceScope;

static bool collect_references(Node *node, ReferenceScope *scope)
{
    ReferenceScope local = *scope;
    WithClause *with = NULL;
    ListCell *lc;

    if (!node)
        return false;
    check_stack_depth();
    if (IsA(node, RangeVar)) {
        RangeVar *r = (RangeVar *)node;
        if (!r->schemaname && r != scope->write_target) {
            foreach (lc, scope->ctes) {
                CommonTableExpr *cte = lfirst_node(CommonTableExpr, lc);
                if (strcmp(cte->ctename, r->relname) == 0)
                    return false;
            }
        }
        if (scope->out->len > 1)
            appendStringInfoChar(scope->out, ',');
        appendStringInfoString(scope->out, "{\"name\":");
        escape_json(scope->out, r->relname);
        if (r->schemaname) {
            appendStringInfoString(scope->out, ",\"schema\":");
            escape_json(scope->out, r->schemaname);
        }
        appendStringInfoChar(scope->out, '}');
        return false;
    }
    /* WITH bodies are visited below, in namespace order. Row locks name aliases. */
    if (IsA(node, WithClause) || IsA(node, LockingClause))
        return false;
    if (IsA(node, SelectStmt))
        with = ((SelectStmt *)node)->withClause;
    else if (IsA(node, InsertStmt)) {
        with = ((InsertStmt *)node)->withClause;
        local.write_target = ((InsertStmt *)node)->relation;
    } else if (IsA(node, UpdateStmt)) {
        with = ((UpdateStmt *)node)->withClause;
        local.write_target = ((UpdateStmt *)node)->relation;
    } else if (IsA(node, DeleteStmt)) {
        with = ((DeleteStmt *)node)->withClause;
        local.write_target = ((DeleteStmt *)node)->relation;
#if PG_VERSION_NUM >= 150000
    } else if (IsA(node, MergeStmt)) {
        with = ((MergeStmt *)node)->withClause;
        local.write_target = ((MergeStmt *)node)->relation;
#endif
    }

    if (with) {
        local.ctes = list_copy(scope->ctes);
        if (with->recursive)
            local.ctes = list_concat(local.ctes, with->ctes);
        foreach (lc, with->ctes) {
            CommonTableExpr *cte = lfirst_node(CommonTableExpr, lc);
            collect_references(cte->ctequery, &local);
            if (!with->recursive)
                local.ctes = lappend(local.ctes, cte);
        }
    }
    raw_expression_tree_walker(node, collect_references, &local);
    if (with)
        list_free(local.ctes);
    return false;
}

void pgwhatif_load_snapshot(JsonbContainer *snap)
{
    ListCell *lc;
    pgwhatif_settings(NULL);
    pgwhatif_default_tablespace(snap);
    if (snap) {
        List *relations = pgwhatif_items(snap, "relations");
        char *locale = pgwhatif_string_field(snap, "database_collation", "C");
        JsonbValue *options = pgwhatif_field(snap, "settings");
        bool require_order = pgwhatif_flag(snap, "require_session_datestyle", false);
        DateOrder = require_order ? -1 : DATEORDER_MDY;
        DateStyle = require_order ? -1 : USE_ISO_DATES;
        const char *default_style = require_order ? "" : "ISO, MDY";
        char *style =
            options ? pgwhatif_string_field(pgwhatif_object(options), "DateStyle", default_style)
                    : pstrdup(default_style);
        int parsed[2];
        void *style_state = parsed;
        if (!check_datestyle(&style, &style_state, PGC_S_SESSION))
            elog(ERROR, "invalid session DateStyle: %s", style);
        assign_datestyle(style, style_state);
        unknown_date_order = DateOrder < 0;
        if (unknown_date_order)
            DateOrder = DATEORDER_MDY;
        JsonbValue *interval =
            options ? pgwhatif_field(pgwhatif_object(options), "IntervalStyle") : NULL;
        IntervalStyle =
            pgwhatif_flag(snap, "require_session_intervalstyle", false) ? -1 : INTSTYLE_POSTGRES;
        if (interval) {
            const char *value = pgwhatif_string_value(interval);
            static const char *const names[] = {[INTSTYLE_POSTGRES] = "postgres",
                                                [INTSTYLE_POSTGRES_VERBOSE] = "postgres_verbose",
                                                [INTSTYLE_SQL_STANDARD] = "sql_standard",
                                                [INTSTYLE_ISO_8601] = "iso_8601"};
            int i;
            for (i = 0; i < lengthof(names); i++)
                if (!pg_strcasecmp(value, names[i]))
                    break;
            if (i == lengthof(names))
                elog(ERROR, "invalid session IntervalStyle: %s", value);
            IntervalStyle = i;
        }
        JsonbValue *set =
            options ? pgwhatif_field(pgwhatif_object(options), "timezone_abbreviations") : NULL;
        unknown_abbreviations = pgwhatif_flag(snap, "require_session_timezone", false) && !set;
        if (set)
            pgwhatif_set_abbreviations(pgwhatif_string_value(set));
        char *zone =
            options ? pgwhatif_string_field(pgwhatif_object(options), "TimeZone", "GMT") : "GMT";
        bool unknown_zone = pgwhatif_flag(snap, "require_session_timezone", false) &&
                            (!options || !pgwhatif_field(pgwhatif_object(options), "TimeZone"));
        /* A private POSIX zone distinguishes implicit conversions from explicit GMT. */
        unknown_session_timezone = NULL;
        if (unknown_zone)
            zone = "PGWHATIF0";
        pg_tz *resolved_zone;
        void *timezone_state = &resolved_zone;
        if (!check_timezone(&zone, &timezone_state, PGC_S_SESSION))
            elog(ERROR, "unsupported session TimeZone: %s", zone);
        assign_timezone(zone, timezone_state);
        if (unknown_zone)
            unknown_session_timezone = session_timezone;
        pgwhatif_database_collation(locale);
        if (pgwhatif_field(snap, "as_of_unix_ms")) {
            /* Milliseconds since 1970, in the civil date range 0001 through 9999. */
            double ms =
                pgwhatif_number(snap, "as_of_unix_ms", 0, -62135596800000.0, 253402300799999.0);
            if (floor(ms) != ms)
                elog(ERROR, "as_of_unix_ms must be an integer");
            snapshot_time =
                (int64)ms * 1000 - (int64)(POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) * USECS_PER_DAY;
            have_snapshot_time = true;
        }
        if (pgwhatif_number(snap, "format", 1, 1, 1) != 1)
            elog(ERROR, "unsupported snapshot version");
        foreach (lc, relations) {
            JsonbContainer *spec = pgwhatif_object(lfirst(lc));
            pgwhatif_snapshot_table(spec);
            pgwhatif_snapshot_indexes(spec);
        }
        foreach (lc, relations) {
            JsonbContainer *spec = pgwhatif_object(lfirst(lc));
            if (pgwhatif_field(spec, "partition_parent"))
                pgwhatif_attach(pgwhatif_snapshot_lookup(spec, "schema", "name"),
                                pgwhatif_object(pgwhatif_field(spec, "partition_parent")));
            if (pgwhatif_items(spec, "foreign_keys"))
                pgwhatif_foreign_keys(spec);
        }
        pgwhatif_finish_partitions();
        pgwhatif_settings(snap);
        if (relations)
            pgwhatif_warning(
                "Most-common values and histogram bounds are unavailable. Selectivity uses the "
                "supplied statistics and PostgreSQL defaults.");
    }
}

/* The field table is generated from the Python snapshot models at build time. */
static void validate_fields(JsonbContainer *object, const char *model)
{
    static const struct {
        const char *model, *field, *child;
    } fields[] = {
#include "snapshot_fields.inc"
    };
    check_stack_depth();
    if (!strcmp(model, "IndexOrDefinition"))
        model = pgwhatif_field(object, "definition") ? "IndexDefinition" : "Index";
    JsonbIterator *iter = JsonbIteratorInit(object);
    JsonbValue value;
    JsonbIteratorToken token;
    while ((token = JsonbIteratorNext(&iter, &value, true)) != WJB_DONE) {
        if (token != WJB_KEY)
            continue;
        const char *key = pgwhatif_string_value(&value);
        size_t i;
        for (i = 0; i < lengthof(fields); i++)
            if (!strcmp(fields[i].model, model) && !strcmp(fields[i].field, key))
                break;
        if (i == lengthof(fields))
            elog(ERROR, "Unknown field %s.%s", model, key);
        JsonbIteratorNext(&iter, &value, true);
        if (!fields[i].child || value.type == jbvNull)
            continue;
        if (value.type == jbvBinary && JsonContainerIsArray(value.val.binary.data)) {
            ListCell *lc;
            foreach (lc, pgwhatif_items(object, key))
                validate_fields(pgwhatif_object(lfirst(lc)), fields[i].child);
        } else
            validate_fields(pgwhatif_object(&value), fields[i].child);
    }
}

static char *plan_request(const char *input)
{
    Jsonb *json = DatumGetJsonbP(DirectFunctionCall1(jsonb_in, CStringGetDatum(input)));
    JsonbContainer *req = &json->root;
    JsonbValue *snapshot = pgwhatif_field(req, "snapshot");
    JsonbValue *observed = pgwhatif_field(req, "explain");
    char *sql = pgwhatif_string_field(req, "sql", "");
    char *mode = pgwhatif_string_field(req, "mode",
                                       pgwhatif_field(req, "parameters") ? "custom" : "generic");
    List *types = pgwhatif_items(req, "parameter_types");
    List *params = pgwhatif_items(req, "parameters");
    ListCell *lc;
    StringInfoData events, notices;
    RawStmt *raw;
    Query *query;
    PlannedStmt *planned;
    Oid *param_types;
    ParamListInfo bindings = NULL;
    char *document, *spans;
    Node *stmt;
    if (snapshot)
        validate_fields(pgwhatif_object(snapshot), "Snapshot");
    int i, nparams;
    bool generic = !strcmp(mode, "generic");

    if (pgwhatif_field(req, "hypothetical_indexes"))
        elog(ERROR, "apply CREATE INDEX to the snapshot before planning");
    if (pgwhatif_field(req, "apply")) {
        initStringInfo(&notices);
        warnings = &notices;
        return pgwhatif_apply(snapshot ? pgwhatif_object(snapshot) : NULL,
                              pgwhatif_string_field(req, "apply", NULL));
    }
    if (pgwhatif_field(req, "parse_search_path")) {
        List *names =
            pgwhatif_parse_search_path(pgwhatif_string_field(req, "parse_search_path", NULL));
        StringInfoData out;
        initStringInfo(&out);
        appendStringInfoString(&out, "{\"search_path\":[");
        foreach (lc, names) {
            if (lc != list_head(names))
                appendStringInfoChar(&out, ',');
            escape_json(&out, lfirst(lc));
        }
        appendStringInfoString(&out, "]}");
        return out.data;
    }
    if (pgwhatif_field(req, "describe_index")) {
        IndexStmt *idx =
            pgwhatif_index_statement(pgwhatif_string_field(req, "describe_index", NULL));
        StringInfoData out;
        initStringInfo(&out);
        appendStringInfoString(&out, "{\"name\":");
        if (!idx->idxname)
            elog(ERROR, "provide an index name");
        escape_json(&out, idx->idxname);
        appendStringInfoString(&out, ",\"schema\":");
        escape_json(&out, idx->relation->schemaname);
        appendStringInfoString(&out, ",\"table\":");
        escape_json(&out, idx->relation->relname);
        appendStringInfoString(&out, ",\"method\":");
        escape_json(&out, idx->accessMethod);
        appendStringInfo(&out, ",\"unique\":%s,\"partial\":%s}", idx->unique ? "true" : "false",
                         idx->whereClause ? "true" : "false");
        return out.data;
    }
    if (observed && !*sql)
        return psprintf("{\"origin\":\"observed\",\"explain\":%s,\"trace\":[],\"warnings\":[]}",
                        pgwhatif_observed(observed));
    stmt = single_statement(sql);
    if (!(IsA(stmt, SelectStmt) || IsA(stmt, InsertStmt) || IsA(stmt, DeleteStmt) ||
          IsA(stmt, UpdateStmt)
#if PG_VERSION_NUM >= 150000
          || IsA(stmt, MergeStmt)
#endif
              ))
        elog(ERROR, "expected a query that PostgreSQL can prepare");
    if (IsA(stmt, SelectStmt)) {
        SelectStmt *left = (SelectStmt *)stmt;
        while (left->op != SETOP_NONE)
            left = left->larg;
        if (left->intoClause)
            elog(ERROR, "SELECT INTO is not a preparable query");
    }
    if (pgwhatif_flag(req, "source_only", false))
        return pgwhatif_source_spans(stmt, sql);
    if (pgwhatif_flag(req, "references_only", false)) {
        StringInfoData refs;
        initStringInfo(&refs);
        appendStringInfoChar(&refs, '[');
        collect_references(stmt, &(ReferenceScope){.out = &refs});
        appendStringInfoChar(&refs, ']');
        return refs.data;
    }
    if (!generic && strcmp(mode, "custom"))
        elog(ERROR, "mode must be generic or custom");
    initStringInfo(&notices);
    warnings = &notices;
    pgwhatif_load_snapshot(snapshot ? pgwhatif_object(snapshot) : NULL);
    spans = pgwhatif_source_spans(stmt, sql);
    raw = makeNode(RawStmt);
    raw->stmt = stmt;
    nparams = list_length(types);
    param_types = nparams ? palloc(nparams * sizeof(Oid)) : NULL;
    i = 0;
    foreach (lc, types) {
        int32 mod;
        param_types[i++] = pgwhatif_type(pgwhatif_string_value(lfirst(lc)), &mod);
    }
    query = parse_analyze_varparams(raw, sql, &param_types, &nparams
#if PG_VERSION_NUM >= 150000
                                    ,
                                    NULL
#endif
    );
    if ((!generic || params) && list_length(params) != nparams)
        elog(ERROR, "expected %d parameter values", nparams);
    if (!generic && nparams) {
        bindings = makeParamList(nparams);
        i = 0;
        foreach (lc, params) {
            JsonbValue *v = lfirst(lc);
            ParamExternData *p = &bindings->params[i];
            Oid input_function, io_parameter;
            p->ptype = param_types[i++];
            p->pflags = PARAM_FLAG_CONST;
            p->isnull = v->type == jbvNull;
            if (!p->isnull) {
                getTypeInputInfo(p->ptype, &input_function, &io_parameter);
                p->value =
                    OidInputFunctionCall(input_function, parameter_value(v), io_parameter, -1);
            }
        }
    }
    initStringInfo(&events);
    trace = pgwhatif_flag(req, "trace", true) ? &events : NULL;
    trace_count = 0;
    trace_truncated = false;
    if (query->commandType != CMD_SELECT || query->hasModifyingCTE) {
        pgwhatif_check_rewrite_rules((Node *)query, NULL);
        List *rewritten = QueryRewrite(query);
        if (list_length(rewritten) != 1)
            elog(ERROR, "expected a single rewritten query");
        query = linitial_node(Query, rewritten);
    }
    if (query->commandType == CMD_UTILITY)
        elog(ERROR, "expected a query that PostgreSQL can prepare");
    planned = standard_planner(query, sql, CURSOR_OPT_PARALLEL_OK, bindings
#if PG_VERSION_NUM >= 190000
                               ,
                               NULL
#endif
    );
    trace = NULL;
    document = pgwhatif_explain(planned, bindings, generic && nparams > 0);
    return psprintf("{\"origin\":\"simulated\",\"observed\":%s,\"version\":\"%s\",\"mode\":\"%s\","
                    "\"explain\":%s,"
                    "\"source_spans\":%s,\"trace\":[%s],\"trace_truncated\":%s,\"warnings\":[%s]}",
                    observed ? pgwhatif_observed(observed) : "null", PG_VERSION, mode, document,
                    spans, events.data, trace_truncated ? "true" : "false", notices.data);
}

/* The ABI wrapper copies this response before releasing the request heap. */
char *pgwhatif_compute(const char *input)
{
    char *volatile result = NULL;
    MemoryContext request;
    MemoryContextInit();
    set_stack_base();
    request = AllocSetContextCreate(TopMemoryContext, "pgwhatif request", ALLOCSET_DEFAULT_SIZES);
    current_request = request;
    MemoryContextSwitchTo(request);
    PG_TRY();
    {
        InterruptPending = true;
        InitializeSession();
        SetDatabaseEncoding(PG_UTF8);
        session_timezone = log_timezone = pg_tzset("GMT");
        pgwhatif_catalog_init();
        pgwhatif_snapshot_reset();
        result = plan_request(input);
    }
    PG_CATCH();
    {
        ErrorData *err;
        StringInfoData out;
        MemoryContextSwitchTo(request);
        err = CopyErrorData();
        FlushErrorState();
        initStringInfo(&out);
        appendStringInfoString(&out, "{\"error\":");
        char *message = err->detail && err->sqlerrcode == ERRCODE_GENERATED_ALWAYS
                            ? psprintf("%s. %s", err->message, err->detail)
                            : err->message;
        escape_json(&out, pgwhatif_statement_error(message, err->cursorpos));
        appendStringInfoChar(&out, '}');
        result = out.data;
    }
    PG_END_TRY();
    return result;
}

void pgwhatif_relation(Index varno, Oid oid)
{
    char *name, *schema;
    if (!trace_event())
        return;
    name = get_rel_name(oid);
    schema = get_namespace_name(get_rel_namespace(oid));
    appendStringInfo(trace, "\"kind\":\"relation\",\"number\":%u,\"name\":", varno);
    escape_json(trace, quote_qualified_identifier(schema, name));
    appendStringInfoChar(trace, '}');
}

void pgwhatif_estimator(PlannerInfo *root, List *args, Oid function, Oid op, double fraction)
{
    ListCell *lc;
    bool first = true;
    if (!trace_event())
        return;
    appendStringInfo(trace, "\"kind\":\"estimator\",\"fraction\":%.17g,\"function\":",
                     pgwhatif_finite_estimate(fraction));
    escape_json(trace, get_func_name(function));
    appendStringInfoString(trace, ",\"operator\":");
    escape_json(trace, get_opname(op));
    appendStringInfoString(trace, ",\"columns\":[");
    foreach (lc, args) {
        Node *arg = lfirst(lc);
        Var *var;
        RangeTblEntry *rte;
        char *column;
        while (IsA(arg, RelabelType))
            arg = (Node *)((RelabelType *)arg)->arg;
        if (!IsA(arg, Var))
            continue;
        var = (Var *)arg;
        if (var->varlevelsup || var->varno <= 0 || var->varno > list_length(root->parse->rtable))
            continue;
        rte = rt_fetch(var->varno, root->parse->rtable);
        if (rte->rtekind != RTE_RELATION || var->varattno <= 0)
            continue;
        column = get_attname(rte->relid, var->varattno, true);
        if (!column)
            continue;
        if (!first)
            appendStringInfoChar(trace, ',');
        appendStringInfo(trace, "{\"relation_number\":%u,\"schema\":", var->varno);
        escape_json(trace, get_namespace_name(get_rel_namespace(rte->relid)));
        appendStringInfoString(trace, ",\"table\":");
        escape_json(trace, get_rel_name(rte->relid));
        appendStringInfoString(trace, ",\"name\":");
        escape_json(trace, column);
        RelOptInfo *rel = root->simple_rel_array && var->varno < root->simple_rel_array_size
                              ? root->simple_rel_array[var->varno]
                              : NULL;
        ListCell *index_cell;
        foreach (index_cell, rel ? rel->indexlist : NIL) {
            IndexOptInfo *index = lfirst_node(IndexOptInfo, index_cell);
            if (index->relam == BTREE_AM_OID && index->indpred == NIL &&
                index->indexkeys[0] == var->varattno &&
                index->indexcollations[0] == var->varcollid &&
                get_op_opfamily_strategy(op, index->opfamily[0]) == BTEqualStrategyNumber) {
                appendStringInfoString(trace, ",\"equality_indexed\":true");
                break;
            }
        }
        appendStringInfoChar(trace, '}');
        first = false;
    }
    appendStringInfoString(trace, "]}");
}

void pgwhatif_unavailable(const char *service)
{
    pgwhatif_fail_service(service);
    pg_unreachable();
}

Datum pgwhatif_unsupported_builtin(PG_FUNCTION_ARGS)
{
    Oid oid = fcinfo->flinfo ? fcinfo->flinfo->fn_oid : InvalidOid;
    const char *name = OidIsValid(oid) ? get_func_name(oid) : NULL;
    elog(ERROR,
         "built-in function %s (OID %u) is unavailable for evaluation in the standalone planner",
         name ? name : "<unknown>", oid);
    PG_RETURN_NULL();
}
