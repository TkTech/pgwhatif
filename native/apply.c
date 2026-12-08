/* Edit snapshot documents with the selected major's parser. Keep captured metadata
 * verbatim. Catalog loading and index validation use the same routines as plan(). */
#include "postgres.h"
#include <limits.h>
#include "catalog/namespace.h"
#include "catalog/pg_namespace_d.h"
#include "common/keywords.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "parser/parser.h"
#include "parser/parse_type.h"
#include "parser/scanner.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/json.h"
#include "nodes/nodeFuncs.h"
#include "utils/lsyscache.h"
#include "catalog_memory.h"
#include "snapshot.h"
#include "pgwhatif.h"

typedef struct TableKey {
    NameData schema;
    NameData name;
} TableKey;

typedef struct EditTable {
    TableKey key;
    JsonbContainer *original;
    JsonbValue *source;
    bool changed;
    List *indexes;
} EditTable;

static HTAB *tables;
static List *ordered;
static bool custom_path;

static const char *edit_schema(const RangeVar *relation)
{
    if (relation->catalogname)
        elog(ERROR, "cross-database schema edits are unsupported");
    if (relation->schemaname)
        return relation->schemaname;
    if (custom_path)
        elog(ERROR, "schema-qualify table names for edits with a custom search_path");
    return "public";
}

static int statement_number;
static int statement_offset;

char *pgwhatif_statement_error(char *message, int position)
{
    const char *context = pgwhatif_expression_context();
    if (context)
        message = psprintf("%s: %s", context, message);
    if (statement_number)
        return psprintf("statement %d (byte %d): %s", statement_number, statement_offset + 1,
                        message);
    return position ? psprintf("%s (character %d)", message, position) : message;
}

static JsonbContainer *json(const char *text)
{
    return &DatumGetJsonbP(DirectFunctionCall1(jsonb_in, CStringGetDatum(text)))->root;
}

static char *quoted(const char *text)
{
    StringInfoData out;
    initStringInfo(&out);
    escape_json(&out, text);
    return out.data;
}

#if PG_VERSION_NUM >= 190000
typedef JsonbInState Builder;
static JsonbValue *push(Builder *state, JsonbIteratorToken token, JsonbValue *value)
{
    pushJsonbValue(state, token, value);
    return state->result;
}
#else
typedef JsonbParseState *Builder;
#define push pushJsonbValue
#endif

/* jsonb's object builder resolves duplicate keys in favor of the last value. */
static JsonbContainer *replace_field(JsonbContainer *obj, const char *key, JsonbValue *replacement)
{
    Builder state = {0};
    JsonbValue value;
    JsonbIteratorToken token;
    JsonbIterator *it = JsonbIteratorInit(obj);
    push(&state, WJB_BEGIN_OBJECT, NULL);
    while ((token = JsonbIteratorNext(&it, &value, true)) != WJB_DONE) {
        if (token == WJB_KEY || token == WJB_VALUE)
            push(&state, token, &value);
    }
    value.type = jbvString;
    value.val.string.val = (char *)key;
    value.val.string.len = strlen(key);
    push(&state, WJB_KEY, &value);
    push(&state, WJB_VALUE, replacement);
    return &JsonbValueToJsonb(push(&state, WJB_END_OBJECT, NULL))->root;
}

static JsonbValue *array(List *values)
{
    Builder state = {0};
    ListCell *lc;
    push(&state, WJB_BEGIN_ARRAY, NULL);
    foreach (lc, values)
        push(&state, WJB_ELEM, lfirst(lc));
    return push(&state, WJB_END_ARRAY, NULL);
}

static JsonbValue *document(JsonbContainer *container)
{
    JsonbValue *value = palloc(sizeof(*value));
    /* Called with the root of a freshly built Jsonb. */
    Jsonb *root = (Jsonb *)((char *)container - offsetof(Jsonb, root));
    JsonbToJsonbValue(root, value);
    return value;
}

static EditTable *table(const char *schema, const char *name, bool add)
{
    TableKey key = {0};
    EditTable *entry;
    bool found;
    namestrcpy(&key.schema, schema);
    namestrcpy(&key.name, name);
    entry = hash_search(tables, &key, add ? HASH_ENTER : HASH_FIND, &found);
    if (add && found)
        elog(ERROR, "table %s.%s already exists", schema, name);
    if (!entry)
        elog(ERROR, "table %s.%s is outside the supplied snapshot", schema, name);
    return entry;
}

static EditTable *add_table(JsonbValue *source)
{
    JsonbContainer *obj = pgwhatif_object(source);
    EditTable *entry = table(pgwhatif_string_field(obj, "schema", "public"),
                             pgwhatif_string_field(obj, "name", NULL), true);
    entry->source = source;
    entry->original = obj;
    entry->changed = false;
    entry->indexes = pgwhatif_items(obj, "indexes");
    ordered = lappend(ordered, entry);
    return entry;
}

static JsonbContainer *materialize(JsonbContainer *snap)
{
    List *relations = NIL;
    ListCell *lc;
    foreach (lc, ordered) {
        EditTable *entry = lfirst(lc);
        JsonbValue *value = entry->source;
        if (entry->changed)
            value = document(replace_field(entry->original, "indexes", array(entry->indexes)));
        relations = lappend(relations, value);
    }
    return replace_field(snap, "relations", array(relations));
}

/* A child uses the parent's keys, INCLUDE, predicate and options. The scanner
 * finds the key list even with quoted identifiers or comments containing '('. */
void pgwhatif_record_index(IndexStmt *stmt, const char *sql, const char *parent_schema,
                           const char *parent_index)
{
    EditTable *entry = table(stmt->relation->schemaname, stmt->relation->relname, false);
    char *lineage = "";
    if (parent_index) {
        core_yy_extra_type extra;
        core_yyscan_t scanner = scanner_init(sql, &extra, &ScanKeywords, ScanKeywordTokens);
        core_YYSTYPE value;
        int location, token;
        while ((token = core_yylex(&value, &location, scanner)) && token != '(')
            ;
        scanner_finish(scanner);
        if (!token)
            elog(ERROR, "missing index keys");
        sql = psprintf(
            "CREATE %sINDEX %s ON %s USING %s %s", stmt->unique ? "UNIQUE " : "",
            quote_identifier(stmt->idxname),
            quote_qualified_identifier(stmt->relation->schemaname, stmt->relation->relname),
            quote_identifier(stmt->accessMethod), sql + location);
        lineage = psprintf(",\"parent_index\":%s,\"parent_schema\":%s", quoted(parent_index),
                           quoted(parent_schema));
    }
    entry->changed = true;
    entry->indexes =
        lappend(entry->indexes,
                document(json(psprintf("{\"name\":%s,\"definition\":%s,\"constraint\":false%s}",
                                       quoted(stmt->idxname), quoted(sql), lineage))));
}

static bool key_member(List *keys, const char *name)
{
    ListCell *lc;
    foreach (lc, keys)
        if (!strcmp(strVal(lfirst(lc)), name))
            return true;
    return false;
}

/* Retain source text for portable JSON. The parser supplies the constraint's
 * start and the expression tree. Check the slice against that same tree. */
static char *constraint_expression(Constraint *c, const char *sql, int limit)
{
    core_yy_extra_type extra;
    core_yyscan_t scanner =
        scanner_init(sql + c->location, &extra, &ScanKeywords, ScanKeywordTokens);
    core_YYSTYPE value;
    int loc, token, depth = 0, start = 0;
    bool enclosed = c->contype != CONSTR_DEFAULT;
    core_yylex(&value, &loc, scanner);
    if (c->conname) { /* CONSTRAINT name precedes the constraint keyword. */
        core_yylex(&value, &loc, scanner);
        core_yylex(&value, &loc, scanner);
    }
    if (enclosed) {
        while ((token = core_yylex(&value, &loc, scanner)) && token != '(')
            ;
        if (!token)
            elog(ERROR, "missing constraint expression");
        start = loc + 1;
    } else
        start = loc + strlen(extra.scanbuf + loc);
    while ((token = core_yylex(&value, &loc, scanner))) {
        if (c->location + loc >= limit || (!depth && (token == ')' || token == ',')))
            break;
        if (token == '(' || token == '[')
            depth++;
        if (token == ')' || token == ']')
            depth--;
    }
    scanner_finish(scanner);
    char *result = pnstrdup(sql + c->location + start, loc - start);
    if (!equal(c->raw_expr, pgwhatif_raw_expression(result)))
        elog(ERROR, "cannot preserve constraint expression");
    return result;
}

static JsonbContainer *set_string(JsonbContainer *obj, const char *key, const char *value)
{
    JsonbValue text = {.type = jbvString,
                       .val.string = {.len = strlen(value), .val = (char *)value}};
    return replace_field(obj, key, &text);
}

static List *check_constraint(List *checks, Constraint *c, const char *sql)
{
#if PG_VERSION_NUM >= 180000
    if (!c->is_enforced)
        elog(ERROR, "unsupported unenforced CHECK constraint");
#endif
    return lappend(
        checks, document(json(psprintf(
                    "{\"name\":%s,\"expression\":%s,\"validated\":%s,\"no_inherit\":%s}",
                    quoted(c->conname ? c->conname : "check"),
                    quoted(constraint_expression(c, sql, INT_MAX)),
                    c->initially_valid ? "true" : "false", c->is_no_inherit ? "true" : "false"))));
}

static void column_constraint(Constraint *c, const char *column, const char *name, List **not_null,
                              List **indexes)
{
    List *keys = column ? list_make1(makeString(pstrdup(column))) : c->keys;
    ListCell *lc;
    bool primary = c->contype == CONSTR_PRIMARY;
    if (c->contype == CONSTR_NULL)
        return;
    if (c->contype == CONSTR_NOTNULL || primary)
        *not_null = list_concat(*not_null, list_copy(keys));
    if (c->contype == CONSTR_NOTNULL)
        return;
    if (!primary && c->contype != CONSTR_UNIQUE)
        elog(ERROR, "unsupported deferrable or other CREATE TABLE constraint");
    if (c->including || c->options || c->indexspace || c->deferrable
#if PG_VERSION_NUM >= 150000
        || c->nulls_not_distinct
#endif
#if PG_VERSION_NUM >= 180000
        || c->without_overlaps
#endif
    )
        elog(ERROR, "unsupported unique constraint options");
    StringInfoData cols, suffix;
    initStringInfo(&cols);
    initStringInfo(&suffix);
    List *seen = NIL;
    foreach (lc, keys) {
        if (list_member(seen, lfirst(lc)))
            elog(ERROR, "column %s appears twice in a key constraint", strVal(lfirst(lc)));
        seen = lappend(seen, lfirst(lc));
        if (cols.len)
            appendStringInfoChar(&cols, ',');
        appendStringInfoString(&cols, quoted(strVal(lfirst(lc))));
        appendStringInfoString(&suffix, strVal(lfirst(lc)));
        if (lnext(keys, lc))
            appendStringInfoChar(&suffix, '_');
    }
    const char *idx =
        c->conname ? c->conname
                   : makeObjectName(name, primary ? NULL : suffix.data, primary ? "pkey" : "key");
    *indexes = lappend(
        *indexes,
        document(json(psprintf(
            "{\"name\":%s,\"unique\":true,\"constraint\":true,\"primary\":%s,\"columns\":[%s]}",
            quoted(idx), primary ? "true" : "false", cols.data))));
}

void pgwhatif_attach_index(Relation child, Relation index, Relation parent)
{
    EditTable *entry = table(get_namespace_name(child->rd_rel->relnamespace),
                             RelationGetRelationName(child), false);
    ListCell *lc;
    foreach (lc, entry->indexes) {
        JsonbContainer *spec = pgwhatif_object(lfirst(lc));
        char *name = pgwhatif_string_field(spec, "name", "");
        if (!*name)
            name =
                pgwhatif_index_statement(pgwhatif_string_field(spec, "definition", NULL))->idxname;
        if (!strcmp(name, RelationGetRelationName(index))) {
            spec =
                set_string(spec, "parent_schema", get_namespace_name(parent->rd_rel->relnamespace));
            spec = set_string(spec, "parent_index", RelationGetRelationName(parent));
            lfirst(lc) = document(spec);
            entry->changed = true;
            return;
        }
    }
    elog(ERROR, "cannot identify matching child index");
}

static JsonbValue *string_list(List *names)
{
    List *values = NIL;
    ListCell *lc;
    foreach (lc, names) {
        char *name = strVal(lfirst(lc));
        JsonbValue *v = palloc(sizeof(*v));
        v->type = jbvString;
        v->val.string.val = name;
        v->val.string.len = strlen(name);
        values = lappend(values, v);
    }
    return array(values);
}

static JsonbValue *foreign_key(Constraint *c, const char *column)
{
    RangeVar *ref = c->pktable;
    if (ref->catalogname || !c->pk_attrs || c->deferrable)
        elog(ERROR, "foreign key requires explicit referenced columns and immediate enforcement");
#if PG_VERSION_NUM >= 180000
    if (c->fk_with_period || !c->is_enforced)
        elog(ERROR, "unsupported temporal or unenforced foreign key");
#endif
    JsonbContainer *obj = json(psprintf("{\"ref_schema\":%s,\"ref_relation\":%s}",
                                        quoted(edit_schema(ref)), quoted(ref->relname)));
    obj =
        replace_field(obj, "columns",
                      string_list(column ? list_make1(makeString(pstrdup(column))) : c->fk_attrs));
    obj = replace_field(obj, "ref_columns", string_list(c->pk_attrs));
    return document(obj);
}

static JsonbValue *partition_key(PartitionSpec *part)
{
    List *names = NIL;
    ListCell *lc;
    foreach (lc, part->partParams) {
        PartitionElem *key = lfirst_node(PartitionElem, lc);
        if (!key->name || key->expr || key->collation || key->opclass)
            elog(ERROR, "unsupported partition key expression, collation or operator class");
        names = lappend(names, makeString(key->name));
    }
#if PG_VERSION_NUM >= 160000
    const char *strategy = part->strategy == 'r'   ? "range"
                           : part->strategy == 'h' ? "hash"
                                                   : "list";
#else
    const char *strategy = part->strategy;
#endif
    return document(replace_field(json(psprintf("{\"strategy\":%s}", quoted(strategy))), "columns",
                                  string_list(names)));
}

static JsonbContainer *create_table(CreateStmt *stmt, const char *sql)
{
    RangeVar *r = stmt->relation;
    const char *schema = edit_schema(r);
    List *not_null = NIL, *indexes = NIL, *cols = NIL, *names = NIL, *checks = NIL, *fks = NIL;
    ListCell *lc;
    if (stmt->if_not_exists)
        elog(ERROR, "unsupported CREATE TABLE IF NOT EXISTS");
    if (r->relpersistence != 'p' || r->catalogname)
        elog(ERROR, "use a plain CREATE TABLE");
    if (stmt->inhRelations && !stmt->partbound)
        elog(ERROR, "CREATE TABLE partition or inheritance clauses require a structured partition "
                    "snapshot");
    if (stmt->options || stmt->accessMethod || stmt->tablespacename || stmt->ofTypename ||
        stmt->oncommit != ONCOMMIT_NOOP)
        elog(ERROR, "unsupported CREATE TABLE options, tablespace or typed table");
    foreach (lc, stmt->tableElts) {
        Node *elem = lfirst(lc);
        if (IsA(elem, Constraint)) {
            Constraint *c = (Constraint *)elem;
            if (c->contype == CONSTR_CHECK)
                checks = check_constraint(checks, c, sql);
            else if (c->contype == CONSTR_FOREIGN)
                fks = lappend(fks, foreign_key(c, NULL));
            else
                column_constraint(c, NULL, r->relname, &not_null, &indexes);
        } else if (IsA(elem, ColumnDef)) {
            ColumnDef *col = (ColumnDef *)elem;
            ListCell *con;
            if (key_member(names, col->colname))
                elog(ERROR, "duplicate column %s", col->colname);
            names = lappend(names, makeString(col->colname));
            foreach (con, col->constraints) {
                Constraint *c = lfirst_node(Constraint, con);
                if (c->contype == CONSTR_IDENTITY) {
                    if (c->options)
                        elog(ERROR, "unsupported identity sequence options");
                    not_null = lappend(not_null, makeString(col->colname));
                } else if (c->contype == CONSTR_CHECK)
                    checks = check_constraint(checks, c, sql);
                else if (c->contype == CONSTR_FOREIGN)
                    fks = lappend(fks, foreign_key(c, col->colname));
                else if (c->contype != CONSTR_DEFAULT && c->contype != CONSTR_GENERATED)
                    column_constraint(c, col->colname, r->relname, &not_null, &indexes);
            }
        } else
            elog(ERROR, "expected a column definition (LIKE is unsupported)");
    }
    foreach (lc, not_null)
        if (!key_member(names, strVal(lfirst(lc))))
            elog(ERROR, "unknown constraint column %s", strVal(lfirst(lc)));
    foreach (lc, stmt->tableElts) {
        ColumnDef *col;
        Oid type;
        int32 mod;
        if (!IsA(lfirst(lc), ColumnDef))
            continue;
        col = lfirst_node(ColumnDef, lc);
        if (col->compression || col->storage)
            elog(ERROR, "unsupported column collation, compression or storage");
        typenameTypeIdAndMod(NULL, col->typeName, &type, &mod);
        JsonbContainer *column =
            json(psprintf("{\"name\":%s,\"type\":%s,\"nullable\":%s}", quoted(col->colname),
                          quoted(format_type_with_typemod(type, mod)),
                          key_member(not_null, col->colname) ? "false" : "true"));
        if (col->collClause) {
            if (list_length(col->collClause->collname) != 1)
                elog(ERROR, "unsupported schema-qualified column collation");
            column = set_string(column, "collation", strVal(linitial(col->collClause->collname)));
        }
        ListCell *cell;
        bool has_default = false;
        foreach (cell, col->constraints) {
            Constraint *c = lfirst_node(Constraint, cell);
            if (c->contype == CONSTR_NULL && key_member(not_null, col->colname))
                elog(ERROR, "conflicting NULL and NOT NULL clauses on %s", col->colname);
            if (c->contype != CONSTR_DEFAULT && c->contype != CONSTR_IDENTITY &&
                c->contype != CONSTR_GENERATED)
                continue;
            if (has_default)
                elog(ERROR, "multiple defaults or generation clauses on %s", col->colname);
            has_default = true;
            if (c->contype == CONSTR_IDENTITY) {
                if (type != INT2OID && type != INT4OID && type != INT8OID)
                    elog(ERROR, "identity column requires a smallint, integer, or bigint type");
                column = set_string(column, "identity",
                                    c->generated_when == 'a' ? "always" : "by default");
            } else {
                ListCell *next = lnext(col->constraints, cell);
                int limit = next ? lfirst_node(Constraint, next)->location : INT_MAX;
                if (col->collClause && col->collClause->location > c->location)
                    limit = Min(limit, col->collClause->location);
                char *expr = constraint_expression(c, sql, limit);
                if (c->contype == CONSTR_GENERATED) {
                    const char *kind = "stored";
#if PG_VERSION_NUM >= 180000
                    if (c->generated_kind == 'v')
                        kind = "virtual";
#endif
                    column = set_string(column, "generated", kind);
                    column = set_string(column, "generation_expr", expr);
                } else
                    column = set_string(column, "default_expr", expr);
            }
        }
        cols = lappend(cols, document(column));
    }
    JsonbContainer *obj = json(
        psprintf("{\"schema\":%s,\"name\":%s,\"rows\":1000}", quoted(schema), quoted(r->relname)));
    if (stmt->partspec) {
        if (indexes)
            elog(ERROR, "create partitioned unique indexes after defining the table");
        obj = replace_field(obj, "partition_by", partition_key(stmt->partspec));
    }
    if (stmt->partbound) {
        if (list_length(stmt->inhRelations) != 1)
            elog(ERROR, "a partition requires one parent table");
        RangeVar *parent = linitial_node(RangeVar, stmt->inhRelations);
        const char *ns = edit_schema(parent);
        EditTable *entry = table(ns, parent->relname, false);
        if (parent->catalogname || stmt->tableElts || entry->indexes ||
            pgwhatif_items(entry->original, "foreign_keys") ||
            pgwhatif_items(entry->original, "checks") ||
            pgwhatif_flag(entry->original, "checks_incomplete", false) || stmt->partspec)
            elog(ERROR, "partition attachment with inherited constraints, indexes or overrides "
                        "requires a captured snapshot");
        const char *bounds = sql + stmt->partbound->location;
        if (!stmt->partbound->is_default)
            bounds = psprintf("FOR VALUES %s", bounds);
        obj = replace_field(
            obj, "partition_parent",
            document(json(psprintf("{\"schema\":%s,\"name\":%s,\"bounds\":%s}", quoted(ns),
                                   quoted(parent->relname), quoted(bounds)))));
        foreach (lc, pgwhatif_items(entry->original, "columns")) {
            JsonbContainer *col = pgwhatif_object(lfirst(lc));
            /* Inherit schema, never the parent's measured statistics. */
            JsonbContainer *copy = json("{}");
            const char *fields[] = {"name",     "type",      "nullable",        "default_expr",
                                    "identity", "generated", "generation_expr", "collation"};
            for (size_t i = 0; i < lengthof(fields); i++) {
                JsonbValue *v = pgwhatif_field(col, fields[i]);
                if (v)
                    copy = replace_field(copy, fields[i], v);
            }
            cols = lappend(cols, document(copy));
        }
    }
    if (fks)
        obj = replace_field(obj, "foreign_keys", array(fks));
    if (checks)
        obj = replace_field(obj, "checks", array(checks));
    return replace_field(replace_field(obj, "columns", array(cols)), "indexes", array(indexes));
}

static void drop_index(const char *schema, const char *name, bool dependent, bool missing_ok)
{
    ListCell *lc, *ic;
    bool found = false;
    check_stack_depth();
    foreach (lc, ordered) {
        EditTable *entry = lfirst(lc);
        if (strcmp(NameStr(entry->key.schema), schema))
            continue;
        foreach (ic, entry->indexes) {
            JsonbContainer *idx = pgwhatif_object(lfirst(ic));
            char *definition = pgwhatif_string_field(idx, "definition", "");
            IndexStmt *ddl = *definition ? pgwhatif_index_statement(definition) : NULL;
            char *idxname = pgwhatif_string_field(idx, "name", ddl ? ddl->idxname : NULL);
            if (strcmp(idxname, name))
                continue;
            if (pgwhatif_index_referenced(schema, name))
                elog(ERROR, "cannot drop index %s: a foreign key may depend on it", name);
            if (!dependent && pgwhatif_field(idx, "parent_index"))
                elog(ERROR, "index %s belongs to a partitioned index", name);
            if (pgwhatif_flag(idx, "primary", false) || !pgwhatif_flag(idx, "immediate", true) ||
                pgwhatif_flag(idx, "constraint",
                              ddl ? ddl->unique : pgwhatif_flag(idx, "unique", false)))
                elog(ERROR,
                     "cannot drop index %s without independent, non-constraint index metadata",
                     name);
            if (pgwhatif_field(entry->original, "partition_by") &&
                !pgwhatif_field(idx, "constraint"))
                elog(ERROR, "partitioned index %s is missing its dependency metadata", name);
            entry->changed = true;
            entry->indexes = foreach_delete_current(entry->indexes, ic);
            found = true;
            break;
        }
    }
    if (!found && !missing_ok)
        elog(ERROR, "index %s.%s does not exist", schema, name);
    if (!found)
        return;
    foreach (lc, ordered) {
        EditTable *entry = lfirst(lc);
        List *children = NIL;
        foreach (ic, entry->indexes) {
            JsonbContainer *idx = pgwhatif_object(lfirst(ic));
            if (!strcmp(pgwhatif_string_field(idx, "parent_schema", ""), schema) &&
                !strcmp(pgwhatif_string_field(idx, "parent_index", ""), name))
                children = lappend(children, pgwhatif_string_field(idx, "name", NULL));
        }
        foreach (ic, children)
            drop_index(NameStr(entry->key.schema), lfirst(ic), true, false);
    }
}

char *pgwhatif_apply(JsonbContainer *snap, const char *sql)
{
    HASHCTL ctl = {.keysize = sizeof(TableKey), .entrysize = sizeof(EditTable)};
    List *statements = raw_parser(sql, RAW_PARSE_DEFAULT);
    ListCell *lc;
    if (!snap)
        snap = json("{}");
    pgwhatif_number(snap, "version", PG_VERSION_NUM / 10000, PG_VERSION_NUM / 10000,
                    PG_VERSION_NUM / 10000);
    List *path = pgwhatif_items(snap, "search_path");
    JsonbValue *options = pgwhatif_field(snap, "settings");
    if (path)
        custom_path =
            list_length(path) != 1 || strcmp(pgwhatif_string_value(linitial(path)), "public");
    else if (options)
        custom_path =
            strcmp(pgwhatif_string_field(pgwhatif_object(options), "search_path", "public"),
                   "public") != 0;
    tables = hash_create("snapshot edits", 64, &ctl, HASH_BLOBS | HASH_ELEM);
    foreach (lc, pgwhatif_items(snap, "relations"))
        add_table(lfirst(lc));
    pgwhatif_load_snapshot(snap);
    foreach (lc, statements) {
        RawStmt *raw = lfirst_node(RawStmt, lc);
        Node *stmt = raw->stmt;
        char *text = raw->stmt_len ? pnstrdup(sql + raw->stmt_location, raw->stmt_len)
                                   : pstrdup(sql + raw->stmt_location);
        statement_number++;
        statement_offset = raw->stmt_location;
        if (IsA(stmt, IndexStmt)) {
            IndexStmt *idx = pgwhatif_index_statement(text);
            if (idx->if_not_exists)
                elog(ERROR, "unsupported CREATE INDEX IF NOT EXISTS");
            pgwhatif_record_index(idx, text, NULL, NULL);
            pgwhatif_snapshot_index(idx, NULL, text, true);
        } else if (IsA(stmt, CreateStmt)) {
            JsonbContainer *obj = create_table(
                (CreateStmt *)linitial_node(RawStmt, raw_parser(text, RAW_PARSE_DEFAULT))->stmt,
                text);
            add_table(document(obj));
            if (pgwhatif_field(obj, "partition_parent") || pgwhatif_field(obj, "partition_by")) {
                pgwhatif_snapshot_reset();
                pgwhatif_load_snapshot(materialize(snap));
            } else {
                pgwhatif_snapshot_table(obj);
                pgwhatif_snapshot_indexes(obj);
                if (pgwhatif_items(obj, "foreign_keys"))
                    pgwhatif_foreign_keys(obj, true);
                pgwhatif_settings(snap);
            }
            Relation added = pgwhatif_snapshot_lookup(obj, "schema", "name");
            if (!pgwhatif_field(obj, "partition_parent")) {
                for (int i = 1; i <= added->rd_att->natts; i++)
                    pgwhatif_prepare_default(added, i);
                pgwhatif_prepare_checks(added);
                if (pgwhatif_field(obj, "partition_by") && pgwhatif_items(obj, "foreign_keys"))
                    pgwhatif_foreign_keys(obj, true);
            }
        } else if (IsA(stmt, DropStmt) && ((DropStmt *)stmt)->removeType == OBJECT_INDEX) {
            DropStmt *drop = (DropStmt *)stmt;
            ListCell *obj;
            if (drop->concurrent || drop->behavior != DROP_RESTRICT)
                elog(ERROR, "unsupported DROP INDEX CONCURRENTLY or CASCADE");
            foreach (obj, drop->objects) {
                List *parts = lfirst(obj);
                RangeVar *r = makeRangeVarFromNameList(parts);
                if (r->catalogname || !r->schemaname)
                    elog(ERROR, "provide a schema-qualified DROP INDEX name");
                drop_index(r->schemaname, r->relname, false, drop->missing_ok);
            }
            /* Rebuild the overlay so subsequent statements see drops, including
             * reused names, and validate remaining foreign keys. */
            pgwhatif_snapshot_reset();
            pgwhatif_load_snapshot(materialize(snap));
        } else
            elog(ERROR, "snapshot edits accept CREATE TABLE, CREATE INDEX and DROP INDEX");
    }
    snap = materialize(snap);
    snap = replace_field(snap, "version",
                         pgwhatif_field(json(psprintf("{\"v\":%d}", PG_VERSION_NUM / 10000)), "v"));
    /* Validate the serialized child definitions in their own table namespaces. */
    if (statements) {
        pgwhatif_snapshot_reset();
        pgwhatif_load_snapshot(snap);
    }
    return JsonbToCString(NULL, snap, 1024);
}
