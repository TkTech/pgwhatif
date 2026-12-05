/* Original SQL coordinates come from the raw parser and the matching scanner.
 * Emit byte intervals independently of EXPLAIN so the upstream tree stays intact. */
#include "postgres.h"
#include "pgwhatif.h"
#include "common/keywords.h"
#include "nodes/nodeFuncs.h"
#include "parser/scanner.h"
#include "utils/json.h"

typedef struct SqlToken {
    int start, end, depth;
} SqlToken;

typedef struct SourceMap {
    const char *sql;
    SqlToken *tokens;
    int count;
    StringInfoData spans;
} SourceMap;

static bool word(SourceMap *map, int i, const char *text)
{
    SqlToken t = map->tokens[i];
    return (size_t)(t.end - t.start) == strlen(text) &&
           pg_strncasecmp(map->sql + t.start, text, t.end - t.start) == 0;
}

static int token_at(SourceMap *map, int location)
{
    int low = 0, high = map->count;
    while (low < high) {
        int mid = low + (high - low) / 2;
        if (map->tokens[mid].start < location)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

static void span(SourceMap *map, const char *kind, int first, int last, RangeVar *relation)
{
    StringInfo out = &map->spans;
    if (out->len > 1)
        appendStringInfoChar(out, ',');
    appendStringInfo(out, "{\"kind\":\"%s\",\"start\":%d,\"end\":%d", kind,
                     map->tokens[first].start, map->tokens[last].end);
    if (relation) {
        appendStringInfoString(out, ",\"name\":");
        escape_json(out, relation->relname);
        appendStringInfoString(out, ",\"alias\":");
        escape_json(out, relation->alias ? relation->alias->aliasname : relation->relname);
        if (relation->schemaname) {
            appendStringInfoString(out, ",\"schema\":");
            escape_json(out, relation->schemaname);
        }
    }
    appendStringInfoChar(out, '}');
}

static bool boundary(SourceMap *map, int i)
{
    static const char *const stops[] = {
        "from",  "where", "group", "having",  "order",     "window", "limit", "offset",
        "fetch", "for",   "union", "except",  "intersect", "join",   "inner", "left",
        "right", "full",  "cross", "natural", "returning", ";"};
    size_t j;
    for (j = 0; j < lengthof(stops); j++)
        if (word(map, i, stops[j]))
            return true;
    return false;
}

static void clause(SourceMap *map, Node *expr, const char *keyword, const char *kind)
{
    int first, last, location;
    if (!expr || (location = exprLocation(expr)) < 0)
        return;
    first = token_at(map, location);
    if (first >= map->count)
        return;
    while (first >= 0 && !word(map, first, keyword))
        first--;
    if (first < 0)
        return;
    for (last = first + 1; last < map->count; last++) {
        if (map->tokens[last].depth < map->tokens[first].depth ||
            (map->tokens[last].depth == map->tokens[first].depth && boundary(map, last)))
            break;
    }
    span(map, kind, first, last - 1, NULL);
}

static bool visit(Node *node, SourceMap *map)
{
    if (!node)
        return false;
    if (IsA(node, RangeVar)) {
        RangeVar *rel = (RangeVar *)node;
        int first = token_at(map, rel->location), last = first;
        if (rel->location < 0 || first >= map->count)
            return false;
        while (last + 2 < map->count && word(map, last + 1, "."))
            last += 2;
        if (rel->alias && last + 1 < map->count) {
            last++;
            if (word(map, last, "as") && last + 1 < map->count)
                last++;
        }
        span(map, "relation", first, last, rel);
    } else if (IsA(node, SelectStmt)) {
        SelectStmt *stmt = (SelectStmt *)node;
        clause(map, (Node *)stmt->targetList, "select", "projection");
        clause(map, stmt->whereClause, "where", "filter");
        clause(map, (Node *)stmt->groupClause, "group", "group");
        clause(map, stmt->havingClause, "having", "having");
        clause(map, (Node *)stmt->sortClause, "order", "order");
        clause(map, stmt->limitCount, "limit", "limit");
        clause(map, stmt->limitOffset, "offset", "offset");
    } else if (IsA(node, JoinExpr)) {
        clause(map, ((JoinExpr *)node)->quals, "on", "join");
    }
    return raw_expression_tree_walker(node, visit, map);
}

char *pgwhatif_source_spans(Node *stmt, const char *sql)
{
    SourceMap map = {0};
    core_yy_extra_type extra;
    core_yyscan_t scanner = scanner_init(sql, &extra, &ScanKeywords, ScanKeywordTokens);
    core_YYSTYPE value;
    int start, token, capacity = 64, depth = 0;
    map.sql = sql;
    map.tokens = palloc(capacity * sizeof(SqlToken));
    initStringInfo(&map.spans);
    appendStringInfoChar(&map.spans, '[');
    while ((token = core_yylex(&value, &start, scanner)) != 0) {
        if (map.count == capacity) {
            capacity *= 2;
            map.tokens = repalloc(map.tokens, capacity * sizeof(SqlToken));
        }
        if (token == ')')
            depth--;
        /* Flex temporarily terminates the current token in its scan buffer. */
        map.tokens[map.count++] = (SqlToken){start, start + strlen(extra.scanbuf + start), depth};
        if (token == '(')
            depth++;
    }
    scanner_finish(scanner);
    visit(stmt, &map);
    appendStringInfoChar(&map.spans, ']');
    return map.spans.data;
}
