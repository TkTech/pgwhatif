/* Import PostgreSQL's text and JSON EXPLAIN output without running a planner. */
#include "postgres.h"
#include "parser/scanner.h"
#include "common/keywords.h"
#include <ctype.h>
#include "common/jsonapi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "utils/json.h"
#include "utils/jsonb.h"
#include "utils/builtins.h"
#include "pgwhatif.h"

typedef struct ObservedNode {
    int indent;
    char *label;
    char *startup, *total, *rows, *width;
    char *actual_start, *actual_total, *actual_rows, *loops;
    bool never_executed;
    struct ObservedNode *parent;
    List *children;
    List *details;
} ObservedNode;

static char *identifier(char **cursor)
{
    char *p = *cursor;
    StringInfoData name;
    while (*p == ' ')
        p++;
    initStringInfo(&name);
    if (*p == '"') {
        p++;
        while (*p) {
            if (*p == '"') {
                p++;
                if (*p != '"')
                    break;
            }
            appendStringInfoChar(&name, *p++);
        }
    } else {
        while (*p && *p != ' ' && *p != '.')
            appendStringInfoChar(&name, *p++);
    }
    *cursor = p;
    return name.data;
}

/* Text EXPLAIN separates keys with commas. PostgreSQL's lexer skips quoted
 * commas; parentheses and array subscripts can contain their own lists. */
static void expression_list(StringInfo out, const char *text)
{
    core_yy_extra_type extra;
    core_yyscan_t scanner = scanner_init(text, &extra, &ScanKeywords, ScanKeywordTokens);
    core_YYSTYPE value;
    int token, pos, depth = 0, start = 0;
    appendStringInfoChar(out, '[');
    do {
        token = core_yylex(&value, &pos, scanner);
        if (token == '(' || token == '[')
            depth++;
        else if (token == ')' || token == ']')
            depth--;
        if (!token || (token == ',' && depth == 0)) {
            int end = token ? pos : strlen(text);
            if (start)
                appendStringInfoChar(out, ',');
            while (start < end && text[start] == ' ')
                start++;
            while (end > start && text[end - 1] == ' ')
                end--;
            escape_json(out, pnstrdup(text + start, end - start));
            start = pos + 1;
        }
    } while (token);
    scanner_finish(scanner);
    appendStringInfoChar(out, ']');
}

/* Text EXPLAIN places identifiers in the node heading. Preserve the original
 * heading if it does not follow a core scan's grammar. */
static void render_heading(StringInfo out, char *heading)
{
    static const char *const types[] = {"Seq Scan",         "Index Scan",        "Index Only Scan",
                                        "Bitmap Heap Scan", "Bitmap Index Scan", "CTE Scan"};
    bool parallel = strncmp(heading, "Parallel ", 9) == 0;
    const char *mode = "Simple";
    const char *aggregate = heading;
    if (!strncmp(aggregate, "Partial ", 8)) {
        aggregate += 8;
        mode = "Partial";
    } else if (!strncmp(aggregate, "Finalize ", 9)) {
        aggregate += 9;
        mode = "Finalize";
    }
    const char *strategy = !strcmp(aggregate, "HashAggregate")    ? "Hashed"
                           : !strcmp(aggregate, "GroupAggregate") ? "Sorted"
                           : !strcmp(aggregate, "MixedAggregate") ? "Mixed"
                           : !strcmp(aggregate, "Aggregate")      ? "Plain"
                                                                  : NULL;
    if (strategy) {
        appendStringInfo(out, "\"Aggregate\",\"Strategy\":\"%s\",\"Partial Mode\":\"%s\"", strategy,
                         mode);
        return;
    }
    char *name = parallel ? heading + 9 : heading;
    static const char *const join_names[] = {"Nested Loop", "Hash", "Merge"};
    static const char *const join_types[] = {"Inner", "Left", "Right",      "Full",
                                             "Semi",  "Anti", "Right Semi", "Right Anti"};
    for (size_t j = 0; j < lengthof(join_names); j++) {
        size_t n = strlen(join_names[j]);
        if (strncmp(name, join_names[j], n))
            continue;
        const char *suffix = name + n;
        for (size_t t = 0; t < lengthof(join_types); t++) {
            const char *expected = t ? psprintf(" %s Join", join_types[t]) : (j ? " Join" : "");
            if (strcmp(suffix, expected))
                continue;
            escape_json(out, j ? psprintf("%s Join", join_names[j]) : join_names[j]);
            appendStringInfo(out, ",\"Join Type\":\"%s\",\"Parallel Aware\":%s", join_types[t],
                             parallel ? "true" : "false");
            return;
        }
    }
    size_t i;
    for (i = 0; i < lengthof(types); i++) {
        size_t len = strlen(types[i]);
        char *p, *index = NULL, *rel, *schema = NULL, *alias;
        bool backward;
        if (strncmp(name, types[i], len) != 0)
            continue;
        p = name + len;
        backward = strncmp(p, " Backward", 9) == 0;
        if (backward)
            p += 9;
        if (strncmp(p, " using ", 7) == 0) {
            p += 7;
            index = identifier(&p);
        }
        if (strncmp(p, " on ", 4) != 0)
            continue;
        p += 4;
        rel = identifier(&p);
        if (*p == '.') {
            p++;
            schema = rel;
            rel = identifier(&p);
        }
        alias = identifier(&p);
        if (*p || !*rel)
            continue;
        escape_json(out, types[i]);
        if (strcmp(types[i], "Bitmap Index Scan") == 0)
            index = rel;
        else {
            appendStringInfoString(out, strcmp(types[i], "CTE Scan") == 0 ? ",\"CTE Name\":"
                                                                          : ",\"Relation Name\":");
            escape_json(out, rel);
            appendStringInfoString(out, ",\"Alias\":");
            escape_json(out, *alias ? alias : rel);
        }
        if (index) {
            appendStringInfoString(out, ",\"Index Name\":");
            escape_json(out, index);
        }
        if (schema) {
            appendStringInfoString(out, ",\"Schema\":");
            escape_json(out, schema);
        }
        if (parallel)
            appendStringInfoString(out, ",\"Parallel Aware\":true");
        if (backward)
            appendStringInfoString(out, ",\"Scan Direction\":\"Backward\"");
        return;
    }
    escape_json(out, heading);
}

/* Text EXPLAIN flattens grouping sets into a sequence of key lines. Each
 * hash set starts a phase; sorted sets share a phase until the next sort. */
static bool group_sets(StringInfo out, List *details)
{
    int keys = 0;
    bool grouped = false;
    ListCell *lc;
    foreach (lc, details) {
        const char *line = lfirst(lc);
        if (!strncmp(line, "Hash Key: ", 10) || !strcmp(line, "Group Key: ()"))
            grouped = true;
        if (!strncmp(line, "Group Key: ", 11))
            keys++;
    }
    if (!grouped && keys < 2)
        return false;
    appendStringInfoString(out, ",\"Grouping Sets\":[");
    bool open = false, sorted = false;
    const char *sort = NULL;
    foreach (lc, details) {
        const char *line = lfirst(lc);
        if (!strncmp(line, "Sort Key: ", 10)) {
            sort = line + 10;
            continue;
        }
        bool hash = !strncmp(line, "Hash Key: ", 10);
        if (!hash && strncmp(line, "Group Key: ", 11))
            continue;
        if (!open || hash || !sorted || sort) {
            if (open)
                appendStringInfoString(out, "]},");
            appendStringInfoChar(out, '{');
            if (sort) {
                appendStringInfoString(out, "\"Sort Key\":");
                expression_list(out, sort);
                appendStringInfoChar(out, ',');
                sort = NULL;
            }
            appendStringInfoString(out, hash ? "\"Hash Keys\":[" : "\"Group Keys\":[");
            sorted = !hash;
            open = true;
        } else
            appendStringInfoChar(out, ',');
        const char *value = line + (hash ? 10 : 11);
        if (!strcmp(value, "()"))
            appendStringInfoString(out, "[]");
        else
            expression_list(out, value);
    }
    appendStringInfoString(out, "]}]");
    return true;
}

static void render_node(StringInfo out, ObservedNode *node)
{
    ListCell *lc;
    check_stack_depth();
    appendStringInfoString(out, "{\"Node Type\":");
    render_heading(out, node->label);
    appendStringInfoString(out, ",\"Text Format\":true");
    appendStringInfo(out,
                     ",\"Startup Cost\":%s,\"Total Cost\":%s,\"Plan Rows\":%s,\"Plan Width\":%s",
                     node->startup, node->total, node->rows, node->width);
    if (node->actual_rows) {
        appendStringInfo(out, ",\"Actual Rows\":%s,\"Actual Loops\":%s", node->actual_rows,
                         node->loops);
        if (node->actual_start)
            appendStringInfo(out, ",\"Actual Startup Time\":%s,\"Actual Total Time\":%s",
                             node->actual_start, node->actual_total);
    }
    if (node->never_executed)
        appendStringInfoString(out, ",\"Actual Loops\":0");
    if (node->details) {
        bool grouped = group_sets(out, node->details);
        static const char *const keys[] = {"Filter",    "Index Cond", "Recheck Cond",
                                           "Hash Cond", "Merge Cond", "Join Filter",
                                           "Sort Key",  "Group Key",  "Presorted Key"};
        foreach (lc, node->details) {
            char *detail = lfirst(lc);
            if (grouped &&
                (!strncmp(detail, "Group Key: ", 11) || !strncmp(detail, "Sort Key: ", 10)))
                continue;
            size_t i;
            for (i = 0; i < lengthof(keys); i++) {
                size_t n = strlen(keys[i]);
                if (strncmp(detail, keys[i], n) == 0 && strncmp(detail + n, ": ", 2) == 0) {
                    appendStringInfoChar(out, ',');
                    escape_json(out, keys[i]);
                    appendStringInfoChar(out, ':');
                    if (!strcmp(keys[i], "Sort Key") || !strcmp(keys[i], "Group Key") ||
                        !strcmp(keys[i], "Presorted Key"))
                        expression_list(out, detail + n + 2);
                    else
                        escape_json(out, detail + n + 2);
                }
            }
        }
        appendStringInfoString(out, ",\"Details\":[");
        foreach (lc, node->details) {
            if (lc != list_head(node->details))
                appendStringInfoChar(out, ',');
            escape_json(out, lfirst(lc));
        }
        appendStringInfoChar(out, ']');
    }
    if (node->children) {
        appendStringInfoString(out, ",\"Plans\":[");
        foreach (lc, node->children) {
            if (lc != list_head(node->children))
                appendStringInfoChar(out, ',');
            render_node(out, lfirst(lc));
        }
        appendStringInfoChar(out, ']');
    }
    appendStringInfoChar(out, '}');
}

/* Keep EXPLAIN's decimal tokens intact when emitting JSON, including large
 * integer counters. The double dot separates startup and total cost/time. */
static char *read_metric(char **cursor, const char *prefix)
{
    size_t len = strlen(prefix);
    char *start, *end;
    if (strncmp(*cursor, prefix, len) != 0)
        elog(ERROR, "invalid EXPLAIN metric: expected %s", prefix);
    start = *cursor + len;
    end = start;
    while (*end && strchr("0123456789.+-eE", *end) && !(end[0] == '.' && end[1] == '.'))
        end++;
    if (!IsValidJsonNumber(start, end - start))
        elog(ERROR, "invalid EXPLAIN number after %s", prefix);
    *cursor = end;
    return pnstrdup(start, end - start);
}

/* A quoted relation or alias can itself contain "(cost=". */
static char *cost_field(char *heading)
{
    char quote = 0;
    for (char *p = heading; *p; p++) {
        if (quote) {
            if (*p == quote) {
                if (p[1] == quote)
                    p++;
                else
                    quote = 0;
            }
        } else if (*p == '"' || *p == '\'')
            quote = *p;
        else if (*p == '(' && strncmp(p, "(cost=", 6) == 0)
            return p;
    }
    return NULL;
}

static char *import_text(char *text)
{
    char *line, *next;
    ObservedNode *root = NULL, *current = NULL;
    StringInfoData out;
    char *planning_ms = NULL, *execution_ms = NULL;
    for (line = strtok_r(text, "\n", &next); line; line = strtok_r(NULL, "\n", &next)) {
        char *label = line;
        char *cost, *actual, *end, *cursor;
        ObservedNode *node;
        int indent;
        while (isspace((unsigned char)*label))
            label++;
        indent = label - line;
        if (!strncmp(label, "->", 2)) {
            label += 2;
            while (*label == ' ')
                label++;
        }
        cost = cost_field(label);
        if (!cost) {
            if (strncmp(label, "Planning Time: ", 15) == 0) {
                planning_ms = read_metric(&label, "Planning Time: ");
                continue;
            }
            if (strncmp(label, "Execution Time: ", 16) == 0) {
                execution_ms = read_metric(&label, "Execution Time: ");
                continue;
            }
            if (current && *label && *label != '(')
                current->details = lappend(current->details, pstrdup(label));
            continue;
        }
        node = palloc0(sizeof(*node));
        cursor = cost;
        node->startup = read_metric(&cursor, "(cost=");
        node->total = read_metric(&cursor, "..");
        node->rows = read_metric(&cursor, " rows=");
        node->width = read_metric(&cursor, " width=");
        actual = strstr(cursor, "(actual ");
        if (actual) {
            cursor = actual + strlen("(actual ");
            if (strncmp(cursor, "time=", 5) == 0) {
                node->actual_start = read_metric(&cursor, "time=");
                node->actual_total = read_metric(&cursor, "..");
                node->actual_rows = read_metric(&cursor, " rows=");
            } else
                node->actual_rows = read_metric(&cursor, "rows=");
            node->loops = read_metric(&cursor, " loops=");
        }
        node->never_executed = strstr(cost, "(never executed)") != NULL;
        end = cost;
        while (end > label && isspace((unsigned char)end[-1]))
            end--;
        node->label = pnstrdup(label, end - label);
        node->indent = indent;
        while (current && current->indent >= indent)
            current = current->parent;
        node->parent = current;
        if (current)
            current->children = lappend(current->children, node);
        else if (root)
            elog(ERROR, "expected one EXPLAIN plan");
        else
            root = node;
        current = node;
    }
    if (!root)
        elog(ERROR, "expected EXPLAIN JSON or text with cost estimates");
    initStringInfo(&out);
    appendStringInfoString(&out, "[{\"Plan\":");
    render_node(&out, root);
    if (planning_ms)
        appendStringInfo(&out, ",\"Planning Time\":%s", planning_ms);
    if (execution_ms)
        appendStringInfo(&out, ",\"Execution Time\":%s", execution_ms);
    appendStringInfoString(&out, "}]");
    return out.data;
}

static void validate_node(JsonbValue *node)
{
    JsonbValue *tag, *children;
    JsonbContainer *obj;
    uint32 i;
    check_stack_depth();
    if (!node || node->type != jbvBinary || !JsonContainerIsObject(node->val.binary.data))
        elog(ERROR, "missing EXPLAIN Plan");
    obj = node->val.binary.data;
    tag = getKeyJsonValueFromContainer(obj, "Node Type", 9, NULL);
    if (!tag || tag->type != jbvString || !tag->val.string.len)
        elog(ERROR, "missing EXPLAIN Node Type");
    children = getKeyJsonValueFromContainer(obj, "Plans", 5, NULL);
    if (!children)
        return;
    if (children->type != jbvBinary || !JsonContainerIsArray(children->val.binary.data))
        elog(ERROR, "EXPLAIN Plans must be an array");
    for (i = 0; i < JsonContainerSize(children->val.binary.data); i++)
        validate_node(getIthJsonbValueFromContainer(children->val.binary.data, i));
}

char *pgwhatif_observed(JsonbValue *value)
{
    JsonbContainer *doc;
    JsonbValue *root, *plan;
    bool array;
    char *encoded;
    if (value->type == jbvString) {
        char *s = pnstrdup(value->val.string.val, value->val.string.len);
        while (isspace((unsigned char)*s))
            s++;
        if (*s != '[' && *s != '{')
            return import_text(s);
        doc = &DatumGetJsonbP(DirectFunctionCall1(jsonb_in, CStringGetDatum(s)))->root;
    } else {
        if (value->type != jbvBinary)
            elog(ERROR, "expected EXPLAIN text or JSON");
        doc = value->val.binary.data;
    }
    array = JsonContainerIsArray(doc);
    if (array) {
        if (JsonContainerSize(doc) != 1)
            elog(ERROR, "expected one EXPLAIN statement");
        root = getIthJsonbValueFromContainer(doc, 0);
        if (!root || root->type != jbvBinary)
            elog(ERROR, "expected an EXPLAIN document");
        doc = root->val.binary.data;
    }
    if (!JsonContainerIsObject(doc))
        elog(ERROR, "expected an EXPLAIN document");
    plan = getKeyJsonValueFromContainer(doc, "Plan", 4, NULL);
    validate_node(plan);
    encoded = JsonbToCString(NULL, doc, 1024);
    return psprintf("[%s]", encoded);
}
