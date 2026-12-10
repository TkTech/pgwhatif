#include "postgres.h"
#include <math.h>
#include "pgwhatif.h"
#include "runtime.h"
#include "catalog_memory.h"
#include "snapshot.h"
#include "access/session.h"
#include "mb/pg_wchar.h"
#include "pgtime.h"
#include "rewrite/rewriteHandler.h"
#include "optimizer/planner.h"
#include "parser/analyze.h"
#include "nodes/params.h"
#include "catalog/namespace.h"
#include "catalog/pg_type_d.h"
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
                     "{\"kind\":\"path\",\"group\":%d,\"path\":\"%s\",\"decision\":\"%s\","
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
    appendStringInfo(trace, "{\"group\":%d", decision_group(candidate->parent));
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
    appendStringInfo(trace, "{\"kind\":\"selectivity\",\"fraction\":%.17g",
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
    if (snap) {
        List *relations = pgwhatif_items(snap, "relations");
        char *locale = pgwhatif_string_field(snap, "database_collation", "C");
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
    document = pgwhatif_explain(planned);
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
    appendStringInfo(trace, "{\"kind\":\"relation\",\"number\":%u,\"name\":", varno);
    escape_json(trace, quote_qualified_identifier(schema, name));
    appendStringInfoChar(trace, '}');
}

void pgwhatif_estimator(PlannerInfo *root, List *args, Oid function, Oid op, double fraction)
{
    ListCell *lc;
    bool first = true;
    if (!trace_event())
        return;
    appendStringInfo(trace, "{\"kind\":\"estimator\",\"fraction\":%.17g,\"function\":",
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
        escape_json(trace, quote_qualified_identifier(get_rel_name(rte->relid), column));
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
