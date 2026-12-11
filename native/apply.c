/* Edit snapshot documents with the selected major's parser. Keep captured metadata
 * verbatim. Catalog loading and index validation use the same routines as plan(). */
#include "postgres.h"
#include "timezone_input.h"
#include "optimizer/optimizer.h"
#include <limits.h>
#include "catalog/namespace.h"
#include "catalog/dependency.h"
#include "catalog/pg_depend.h"
#include "catalog/pg_namespace_d.h"
#include "parser/parse_node.h"
#include "commands/defrem.h"
#include "commands/sequence.h"
#include "miscadmin.h"
#include "parser/parser.h"
#include "parser/parse_utilcmd.h"
#include "commands/tablecmds.h"
#include "tcop/utility.h"
#include "catalog/heap.h"
#include "catalog/pg_am_d.h"
#include "utils/array.h"

#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/json.h"
#include "utils/ruleutils.h"
#include "utils/fmgrprotos.h"
#include "utils/syscache.h"
#include "catalog/pg_class.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_authid_d.h"
#include "catalog/pg_index.h"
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

void pgwhatif_record_index(const IndexStmt *stmt, Oid oid, const char *parent_schema,
                           const char *parent_index)
{
    Relation index = pgwhatif_model_open(oid, false);
    Relation heap = pgwhatif_model_open(index->rd_index->indrelid, false);
    EditTable *entry =
        table(get_namespace_name(RelationGetNamespace(heap)), RelationGetRelationName(heap), false);
    char *lineage = "";
    char *sql;
    SnapshotDisplay display = pgwhatif_begin_display(true);
    if (stmt->isconstraint) {
        Oid constraint = get_relation_idx_constraint_oid(index->rd_index->indrelid, oid);
        sql = pg_get_constraintdef_command(constraint);
    } else
        sql = pg_get_indexdef_string(oid);
    pgwhatif_end_display(display);
    if (parent_index) {
        lineage = psprintf(",\"parent_index\":%s,\"parent_schema\":%s", quoted(parent_index),
                           quoted(parent_schema));
    }
    entry->changed = true;
    JsonbContainer *spec = json(psprintf(
        "{\"name\":%s,\"definition\":%s,\"constraint\":%s%s%s%s%s}",
        quoted(RelationGetRelationName(index)), quoted(sql), stmt->isconstraint ? "true" : "false",
        index->rd_index->indisprimary ? ",\"primary\":true" : "",
        index->rd_index->indimmediate ? "" : ",\"immediate\":false",
        index->rd_index->indisvalid ? "" : ",\"valid\":false", lineage));
    if (stmt->isconstraint && stmt->unique) {
        List *keys = NIL;
        for (int k = 0; k < index->rd_index->indnkeyatts; k++) {
            char *key =
                get_attname(index->rd_index->indrelid, index->rd_index->indkey.values[k], false);
            keys = lappend(keys, makeString(key));
        }
        spec = replace_field(spec, "columns", string_list(keys));
    }
    entry->indexes = lappend(entry->indexes, document(spec));
}

static JsonbContainer *set_string(JsonbContainer *obj, const char *key, const char *value)
{
    JsonbValue text = {.type = jbvString,
                       .val.string = {.len = strlen(value), .val = (char *)value}};
    return replace_field(obj, key, &text);
}

static const char *index_name(JsonbContainer *spec)
{
    const char *name = pgwhatif_string_field(spec, "name", "");
    if (!*name)
        name = pgwhatif_index_statement(pgwhatif_string_field(spec, "definition", NULL))->idxname;
    if (!name)
        elog(ERROR, "captured index has no name");
    return name;
}

void pgwhatif_attach_index(Relation child, Relation index, Relation parent)
{
    EditTable *entry = table(get_namespace_name(child->rd_rel->relnamespace),
                             RelationGetRelationName(child), false);
    ListCell *lc;
    foreach (lc, entry->indexes) {
        JsonbContainer *spec = pgwhatif_object(lfirst(lc));
        if (!strcmp(index_name(spec), RelationGetRelationName(index))) {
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

static JsonbValue *foreign_key(Relation rel, Constraint *c)
{
    RangeVar *ref = c->pktable;
    if (ref->catalogname)
        elog(ERROR, "cross-database references are unsupported");
#if PG_VERSION_NUM >= 180000
    if (c->fk_with_period || c->pk_with_period || !c->is_enforced)
        elog(ERROR, "unsupported temporal or unenforced foreign key");
#endif
    if (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE)
        elog(ERROR, "foreign keys on partitioned tables require inherited foreign key metadata");
    Oid index = pgwhatif_define_fk(rel, c, true);
    pgwhatif_reference_index(index);
    JsonbContainer *obj =
        json(psprintf("{\"ref_schema\":%s,\"ref_relation\":%s}",
                      quoted(get_namespace_name(get_rel_namespace(index))), quoted(ref->relname)));
    obj = set_string(obj, "name", c->conname);
    obj = set_string(obj, "ref_index", get_rel_name(index));
    obj = replace_field(obj, "columns", string_list(c->fk_attrs));
    obj = replace_field(obj, "ref_columns", string_list(c->pk_attrs));
    pgwhatif_reserve_constraint(rel, c->conname);
    return document(obj);
}

static JsonbValue *partition_key(PartitionSpec *part)
{
    List *names = NIL;
    ListCell *lc;
    foreach (lc, part->partParams) {
        PartitionElem *key = lfirst_node(PartitionElem, lc);
        if (!key->name || key->expr || key->collation || key->opclass) {
            names = NIL;
            break;
        }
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

typedef struct CreateTableState {
    JsonbContainer *table;
    List *columns;
    List *checks;
    Relation relation;
    List *parent_columns;
    CreateStmt *statement;
} CreateTableState;

/* PostgreSQL's DefineRelation callbacks run synchronously in the current request. */
static CreateTableState *current_create;

/* Snapshot expressions must survive a subsequent session changing DateStyle. */
static char *snapshot_expression(Node *expr, List *context)
{
    SnapshotDisplay display = pgwhatif_begin_display(true);
    char *sql = deparse_expression(expr, context, false, false);
    pgwhatif_end_display(display);
    return sql;
}

void pgwhatif_table_constraints(List *constraints)
{
    if (!current_create || !current_create->relation || !constraints)
        return;
    List *context = deparse_context_for(RelationGetRelationName(current_create->relation),
                                        current_create->relation->rd_id);
    ListCell *lc;
    foreach (lc, constraints) {
        CookedConstraint *c = lfirst(lc);
        char *sql = snapshot_expression(c->expr, context);
        if (c->contype == CONSTR_DEFAULT) {
            pgwhatif_store_default(current_create->relation, c->attnum, c->expr);
            ListCell *cell = list_nth_cell(current_create->columns, c->attnum - 1);
            Form_pg_attribute attr = TupleDescAttr(current_create->relation->rd_att, c->attnum - 1);
            lfirst(cell) =
                document(set_string(pgwhatif_object(lfirst(cell)),
                                    attr->attgenerated ? "generation_expr" : "default_expr", sql));
        } else if (c->contype == CONSTR_CHECK) {
            pgwhatif_store_check(current_create->relation, c->name, c->expr, c->is_no_inherit);
            JsonbContainer *check = json(
                psprintf("{\"expression\":%s,\"name\":%s,\"validated\":true,\"no_inherit\":%s}",
                         quoted(sql), quoted(c->name), c->is_no_inherit ? "true" : "false"));
            current_create->checks = lappend(current_create->checks, document(check));
        } else
            elog(ERROR, "unexpected cooked table constraint");
    }
}

Oid pgwhatif_table_definition(TupleDesc attrs, Oid access_method, Datum options, List *inherited)
{
    if (OidIsValid(access_method) && access_method != HEAP_TABLE_AM_OID)
        elog(ERROR, "only the heap table access method is available in the snapshot");
    for (int i = 0; i < attrs->natts; i++) {
        Form_pg_attribute attr = TupleDescAttr(attrs, i);
        JsonbContainer *col = json(
            psprintf("{\"name\":%s,\"type\":%s,\"nullable\":%s}", quoted(NameStr(attr->attname)),
                     quoted(format_type_with_typemod(attr->atttypid, attr->atttypmod)),
                     attr->attnotnull ? "false" : "true"));
        ColumnDef *column = list_nth_node(ColumnDef, current_create->statement->tableElts, i);
        if (column->identitySequence) {
            if (column->identitySequence->schemaname &&
                strcmp(column->identitySequence->schemaname,
                       current_create->statement->relation->schemaname))
                elog(ERROR, "owned sequence must be in the same schema as its table");
            col = set_string(col, "owned_sequence", column->identitySequence->relname);
        }
        if (attr->attidentity)
            col = set_string(col, "identity", attr->attidentity == 'a' ? "always" : "by default");
        if (attr->attgenerated)
            col = set_string(col, "generated", attr->attgenerated == 's' ? "stored" : "virtual");
        if (attr->attcollation != get_typcollation(attr->atttypid))
            col = set_string(col, "collation", get_collation_name(attr->attcollation));
        if (current_create->parent_columns &&
            !list_nth_node(ColumnDef, current_create->statement->tableElts, i)->raw_default) {
            JsonbContainer *parent = pgwhatif_object(list_nth(current_create->parent_columns, i));
            JsonbValue *value = pgwhatif_field(parent, "default_expr");
            if (value)
                col = replace_field(col, "default_expr", value);
        }
        current_create->columns = lappend(current_create->columns, document(col));
    }
    if (options) {
        Datum *values;
        int count;
        List *names = NIL;
        deconstruct_array(DatumGetArrayTypeP(options), TEXTOID, -1, false, TYPALIGN_INT, &values,
                          NULL, &count);
        for (int i = 0; i < count; i++)
            names = lappend(names, makeString(TextDatumGetCString(values[i])));
        current_create->table =
            replace_field(current_create->table, "reloptions", string_list(names));
    }
    add_table(document(current_create->table));
    current_create->relation = pgwhatif_create_table(
        replace_field(current_create->table, "columns", array(current_create->columns)), true);
    pgwhatif_table_constraints(inherited);
    if (current_create->parent_columns) {
        int i = 0;
        ListCell *lc;
        foreach (lc, current_create->columns) {
            i++;
            JsonbValue *value = pgwhatif_field(pgwhatif_object(lfirst(lc)), "default_expr");
            if (value && !list_nth_node(ColumnDef, current_create->statement->tableElts, i - 1)
                              ->cooked_default)
                pgwhatif_remember_default(current_create->relation, i,
                                          pgwhatif_string_value(value));
        }
    }
    return current_create->relation->rd_id;
}

static JsonbContainer *create_table(CreateStmt *stmt, const char *sql, List **after,
                                    List **foreign_keys, CreateTableState *created)
{
    RangeVar *r = stmt->relation;
    const char *schema = edit_schema(r);
    ListCell *lc;
    if (stmt->if_not_exists)
        elog(ERROR, "unsupported CREATE TABLE IF NOT EXISTS");
    if (r->relpersistence != 'p' || r->catalogname)
        elog(ERROR, "use a plain CREATE TABLE");
    if (stmt->inhRelations && !stmt->partbound)
        elog(ERROR, "CREATE TABLE partition or inheritance clauses require a structured partition "
                    "snapshot");
    if (stmt->tablespacename || stmt->ofTypename || stmt->oncommit != ONCOMMIT_NOOP)
        elog(ERROR, "unsupported CREATE TABLE options, tablespace or typed table");
    foreach (lc, stmt->options) {
        DefElem *option = lfirst_node(DefElem, lc);
        if (option->defnamespace)
            elog(ERROR, "storage options for auxiliary relations are unsupported");
    }
    List *like_clauses = NIL;
    foreach (lc, stmt->tableElts) {
        if (!IsA(lfirst(lc), TableLikeClause))
            continue;
        TableLikeClause *like = lfirst_node(TableLikeClause, lc);
        /* The portable schema does not capture physical column storage,
         * sequence parameters, comments or statistics definitions without data. */
        if (like->options & (CREATE_TABLE_LIKE_STORAGE | CREATE_TABLE_LIKE_COMPRESSION |
                             CREATE_TABLE_LIKE_COMMENTS | CREATE_TABLE_LIKE_STATISTICS))
            elog(ERROR, "LIKE requested properties outside the captured schema");
        EditTable *source = table(edit_schema(like->relation), like->relation->relname, false);
        Relation rel = pgwhatif_snapshot_lookup(source->original, "schema", "name");
        if (like->options & CREATE_TABLE_LIKE_IDENTITY) {
            for (int i = 0; i < rel->rd_att->natts; i++)
                if (TupleDescAttr(rel->rd_att, i)->attidentity)
                    elog(ERROR,
                         "LIKE INCLUDING IDENTITY requires sequence options outside the snapshot");
        }
        if (like->options & CREATE_TABLE_LIKE_CONSTRAINTS)
            pgwhatif_prepare_checks(rel);
        if (like->options & CREATE_TABLE_LIKE_DEFAULTS)
            for (int i = 1; i <= rel->rd_att->natts; i++)
                pgwhatif_prepare_default(rel, i);
    }

    r->schemaname = pstrdup(schema);
    pgwhatif_table_namespace(schema);
    /* PostgreSQL expands inline constraints and merges redundant keys. Consume
     * every generated utility command before publishing the edited snapshot. */
    Oid caller;
    int context;
    GetUserIdAndSecContext(&caller, &context);
    SetUserIdAndSecContext(BOOTSTRAP_SUPERUSERID, context);
    List *commands = transformCreateStmt(stmt, sql);
    foreach (lc, commands) {
        Node *command = lfirst(lc);
        if (command == (Node *)stmt)
            continue;
        if (IsA(command, IndexStmt))
            *after = lappend(*after, command);
        else if (IsA(command, TableLikeClause))
            like_clauses = lappend(like_clauses, command);
        else if (IsA(command, AlterTableStmt)) {
            ListCell *sub;
            AlterTableStmt *alter = castNode(AlterTableStmt, command);
            if (linitial_node(AlterTableCmd, alter->cmds)->subtype == AT_SetNotNull) {
                /* Older majors emit a separate ALTER before the primary index
                 * when its key is inherited from a partition parent. */
                foreach (sub, alter->cmds)
                    if (lfirst_node(AlterTableCmd, sub)->subtype != AT_SetNotNull)
                        elog(ERROR, "unsupported generated ALTER TABLE command");
                *after = lappend(*after, alter);
                continue;
            }
            foreach (sub, alter->cmds) {
                AlterTableCmd *cmd = lfirst_node(AlterTableCmd, sub);
                if (cmd->subtype != AT_AddConstraint || !IsA(cmd->def, Constraint) ||
                    ((Constraint *)cmd->def)->contype != CONSTR_FOREIGN)
                    elog(ERROR, "unsupported generated ALTER TABLE command");
                *foreign_keys = lappend(*foreign_keys, cmd->def);
            }
        } else if (IsA(command, CreateSeqStmt)) {
            ParseState *state = make_parsestate(NULL);
            state->p_sourcetext = sql;
            DefineSequence(state, castNode(CreateSeqStmt, command));
            free_parsestate(state);
        } else if (!IsA(command, AlterSeqStmt))
            elog(ERROR, "snapshot cannot represent this generated CREATE TABLE command");
    }

    foreach (lc, stmt->tableElts) {
        ColumnDef *col = lfirst_node(ColumnDef, lc);
        if (col->compression || col->storage
#if PG_VERSION_NUM >= 160000
            || col->storage_name
#endif
        )
            elog(ERROR, "unsupported column compression or storage");
        ListCell *cell;
        foreach (cell, col->constraints) {
            Constraint *c = lfirst_node(Constraint, cell);
            if (c->contype == CONSTR_IDENTITY && c->options)
                elog(ERROR, "unsupported identity sequence options");
        }
    }
    foreach (lc, stmt->constraints) {
        Constraint *c = lfirst_node(Constraint, lc);
        if (!c->initially_valid)
            elog(ERROR, "CREATE TABLE requires a validated CHECK constraint");
#if PG_VERSION_NUM >= 180000
        if (!c->is_enforced)
            elog(ERROR, "unsupported unenforced CHECK constraint");
#endif
    }
    JsonbContainer *obj = json(
        psprintf("{\"schema\":%s,\"name\":%s,\"rows\":1000}", quoted(schema), quoted(r->relname)));
    if (stmt->accessMethod)
        obj = set_string(obj, "access_method", stmt->accessMethod);
    if (stmt->partspec) {
        obj = replace_field(obj, "partition_by", partition_key(stmt->partspec));
    }
    if (stmt->partbound) {
        if (list_length(stmt->inhRelations) != 1)
            elog(ERROR, "a partition requires one parent table");
        RangeVar *parent = linitial_node(RangeVar, stmt->inhRelations);
        const char *ns = edit_schema(parent);
        EditTable *entry = table(ns, parent->relname, false);
        if (pgwhatif_items(entry->original, "foreign_keys") ||
            pgwhatif_flag(entry->original, "checks_incomplete", false))
            elog(ERROR, "partition attachment requires complete inherited constraint metadata");
        Relation parent_rel = pgwhatif_snapshot_lookup(entry->original, "schema", "name");
        pgwhatif_prepare_checks(parent_rel);
        created->parent_columns = pgwhatif_items(entry->original, "columns");
    }
    created->statement = stmt;
    created->table = obj;
    current_create = created;
    ObjectAddress address = DefineRelation(stmt, RELKIND_RELATION, InvalidOid, NULL, sql);
    if (!OidIsValid(address.objectId))
        elog(ERROR, "PostgreSQL did not create a relation");
    JsonbValue *key = pgwhatif_field(created->table, "partition_by");
    if (key && !pgwhatif_items(pgwhatif_object(key), "columns")) {
        SnapshotDisplay display = pgwhatif_begin_display(true);
        Datum ddl = DirectFunctionCall1(pg_get_partkeydef, ObjectIdGetDatum(address.objectId));
        pgwhatif_end_display(display);
        created->table = replace_field(
            created->table, "partition_by",
            document(set_string(pgwhatif_object(key), "definition", TextDatumGetCString(ddl))));
    }
    if (stmt->partbound) {
        HeapTuple relation = SearchSysCache1(RELOID, ObjectIdGetDatum(address.objectId));
        bool isnull;
        Datum bound = SysCacheGetAttr(RELOID, relation, Anum_pg_class_relpartbound, &isnull);
        if (isnull)
            elog(ERROR, "missing partition bound");
        const char *bound_sql = snapshot_expression(stringToNode(TextDatumGetCString(bound)), NIL);
        RangeVar *parent = linitial_node(RangeVar, stmt->inhRelations);
        created->table =
            replace_field(created->table, "partition_parent",
                          document(json(psprintf("{\"schema\":%s,\"name\":%s,\"bounds\":%s}",
                                                 quoted(edit_schema(parent)),
                                                 quoted(parent->relname), quoted(bound_sql)))));
        ReleaseSysCache(relation);
    }
#if PG_VERSION_NUM >= 180000
    foreach (lc, RelationGetNotNullConstraints(address.objectId, true, true)) {
        CookedConstraint *nn = lfirst(lc);
        ListCell *cell = list_nth_cell(created->columns, nn->attnum - 1);
        JsonbContainer *col = set_string(pgwhatif_object(lfirst(cell)), "not_null_name", nn->name);
        JsonbValue no = {.type = jbvBool, .val.boolean = false};
        col = replace_field(col, "nullable", &no);
        if (nn->is_no_inherit) {
            JsonbValue yes = {.type = jbvBool, .val.boolean = true};
            col = replace_field(col, "not_null_no_inherit", &yes);
        }
        lfirst(cell) = document(col);
    }
#endif
    foreach (lc, like_clauses) {
        ListCell *child;
        foreach (child, expandTableLikeClause(r, lfirst_node(TableLikeClause, lc))) {
            Node *command = lfirst(child);
            if (IsA(command, IndexStmt)) {
                *after = lappend(*after, command);
                continue;
            }
            if (!IsA(command, AlterTableStmt))
                elog(ERROR, "unsupported generated LIKE command");
            ListCell *cell;
            foreach (cell, ((AlterTableStmt *)command)->cmds) {
                AlterTableCmd *cmd = lfirst_node(AlterTableCmd, cell);
                if (cmd->subtype == AT_CookedColumnDefault) {
                    CookedConstraint cooked = {
                        .contype = CONSTR_DEFAULT, .attnum = cmd->num, .expr = cmd->def};
                    pgwhatif_table_constraints(list_make1(&cooked));
                } else if (cmd->subtype == AT_AddConstraint) {
                    AddRelationNewConstraints(created->relation, NIL, list_make1(cmd->def), true,
                                              true, true, sql);
                } else
                    elog(ERROR, "unsupported generated LIKE alteration");
            }
        }
    }
    SetUserIdAndSecContext(caller, context);
    if (created->checks)
        created->table = replace_field(created->table, "checks", array(created->checks));
    current_create = NULL;
    return replace_field(created->table, "columns", array(created->columns));
}

static bool altering_index;

bool pgwhatif_altering_index(void)
{
    return altering_index;
}

void pgwhatif_set_not_null(Relation rel, AttrNumber attnum)
{
    Form_pg_attribute attr = TupleDescAttr(rel->rd_att, attnum - 1);
    HeapTuple tup = SearchSysCache2(ATTNUM, ObjectIdGetDatum(rel->rd_id), Int16GetDatum(attnum));
    if (!HeapTupleIsValid(tup))
        elog(ERROR, "missing catalog attribute %d", attnum);
    ((Form_pg_attribute)GETSTRUCT(tup))->attnotnull = attr->attnotnull = true;
    ReleaseSysCache(tup);
    if (!rel->rd_att->constr)
        rel->rd_att->constr = palloc0(sizeof(TupleConstr));
    rel->rd_att->constr->has_not_null = true;
#if PG_VERSION_NUM >= 180000
    TupleDescCompactAttr(rel->rd_att, attnum - 1)->attnullability = ATTNULLABLE_VALID;
#endif
    if (altering_index) {
        EditTable *entry = table(get_namespace_name(RelationGetNamespace(rel)),
                                 RelationGetRelationName(rel), false);
        List *cols = pgwhatif_items(entry->original, "columns");
        ListCell *cell = list_nth_cell(cols, attnum - 1);
        JsonbValue no = {.type = jbvBool, .val.boolean = false};
        JsonbContainer *col = replace_field(pgwhatif_object(lfirst(cell)), "nullable", &no);
#if PG_VERSION_NUM >= 180000
        HeapTuple nn = findNotNullConstraint(rel->rd_id, NameStr(attr->attname));
        if (nn)
            col = set_string(col, "not_null_name",
                             NameStr(((Form_pg_constraint)GETSTRUCT(nn))->conname));
#endif
        lfirst(cell) = document(col);
        entry->original = replace_field(entry->original, "columns", array(cols));
        entry->changed = true;
    }
}

static void alter_table(AlterTableStmt *stmt, const char *sql)
{
    RangeVar *rv = stmt->relation;
    if (!rv->schemaname || rv->catalogname)
        elog(ERROR, "provide a schema-qualified table");
    table(rv->schemaname, rv->relname, false);
    Oid caller;
    int context;
    GetUserIdAndSecContext(&caller, &context);
    SetUserIdAndSecContext(BOOTSTRAP_SUPERUSERID, context);
    PlannedStmt *plan = makeNode(PlannedStmt);
    plan->commandType = CMD_UTILITY;
    plan->utilityStmt = (Node *)stmt;
    AlterTableUtilityContext utility = {
        .pstmt = plan, .queryString = sql, .relid = RangeVarGetRelid(rv, NoLock, false)};
    altering_index = true;
    AlterTable(stmt, AlterTableGetLockLevel(stmt->cmds), &utility);
    altering_index = false;
    SetUserIdAndSecContext(caller, context);
}

static void dependency(Oid index, Oid refclass, Oid refid, char type)
{
    FormData_pg_depend row = {.classid = RelationRelationId,
                              .objid = index,
                              .refclassid = refclass,
                              .refobjid = refid,
                              .deptype = type};
    pgwhatif_catalog_fixed(DependRelationId, Natts_pg_depend, &row, sizeof(row));
}

/* Serialize the deletion order chosen by PostgreSQL. Incomplete captures
 * have no dependency object to visit, so refuse those at the storage boundary. */
void pgwhatif_delete_object(const ObjectAddress *object)
{
    if (object->classId != RelationRelationId || object->objectSubId)
        elog(ERROR, "snapshot can remove only indexes");
    Relation index = pgwhatif_model_open(object->objectId, false);
    if (!index->rd_index)
        elog(ERROR, "object is not an index in the snapshot");
    Relation rel = pgwhatif_model_open(index->rd_index->indrelid, false);
    const char *schema = get_namespace_name(RelationGetNamespace(rel));
    const char *name = RelationGetRelationName(index);
    EditTable *entry = table(schema, RelationGetRelationName(rel), false);
    ListCell *lc;
    foreach (lc, entry->indexes) {
        JsonbContainer *spec = pgwhatif_object(lfirst(lc));
        if (strcmp(index_name(spec), name))
            continue;
        if (pgwhatif_index_referenced(schema, name))
            elog(ERROR, "cannot drop index %s: a foreign key may depend on it", name);
        if (!pgwhatif_field(spec, "constraint") &&
            (index->rd_index->indisunique || rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE))
            elog(ERROR, "index %s lacks complete constraint dependency metadata", name);
        entry->indexes = foreach_delete_current(entry->indexes, lc);
        entry->changed = true;
        return;
    }
    elog(ERROR, "index %s is outside the supplied snapshot", name);
}

static void drop_indexes(DropStmt *drop)
{
    ListCell *lc;
    if (drop->concurrent || drop->behavior != DROP_RESTRICT)
        elog(ERROR, "unsupported DROP INDEX CONCURRENTLY or CASCADE");
    foreach (lc, drop->objects) {
        RangeVar *name = makeRangeVarFromNameList(lfirst(lc));
        if (name->catalogname || !name->schemaname)
            elog(ERROR, "provide a schema-qualified DROP INDEX name");
    }
    foreach (lc, ordered) {
        EditTable *entry = lfirst(lc);
        Relation rel = pgwhatif_snapshot_lookup(entry->original, "schema", "name");
        ListCell *cell;
        foreach (cell, entry->indexes) {
            JsonbContainer *spec = pgwhatif_object(lfirst(cell));
            Oid id = get_relname_relid(index_name(spec), RelationGetNamespace(rel));
            Oid constraint = get_relation_idx_constraint_oid(rel->rd_id, id);
            if (OidIsValid(constraint))
                dependency(id, ConstraintRelationId, constraint, DEPENDENCY_INTERNAL);
            if (pgwhatif_field(spec, "parent_index")) {
                const char *ns =
                    pgwhatif_string_field(spec, "parent_schema", NameStr(entry->key.schema));
                Oid parent = get_relname_relid(pgwhatif_string_field(spec, "parent_index", NULL),
                                               get_namespace_oid(ns, false));
                if (!OidIsValid(parent))
                    elog(ERROR, "partitioned index is missing from the snapshot");
                dependency(id, RelationRelationId, parent, DEPENDENCY_PARTITION_PRI);
                dependency(id, RelationRelationId, rel->rd_id, DEPENDENCY_PARTITION_SEC);
            }
        }
    }
    Oid caller;
    int context;
    GetUserIdAndSecContext(&caller, &context);
    SetUserIdAndSecContext(BOOTSTRAP_SUPERUSERID, context);
    RemoveRelations(drop);
    SetUserIdAndSecContext(caller, context);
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
    List *path = pgwhatif_search_path(snap);
    custom_path = list_length(path) != 1 || strcmp(linitial(path), "public");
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
        if (IsA(stmt, AlterTableStmt)) {
            pgwhatif_index_constraint((AlterTableStmt *)stmt);
            alter_table((AlterTableStmt *)stmt, text);
        } else if (IsA(stmt, IndexStmt)) {
            IndexStmt *idx = pgwhatif_index_statement(text);
            if (idx->if_not_exists)
                elog(ERROR, "unsupported CREATE INDEX IF NOT EXISTS");
            Oid oid = pgwhatif_snapshot_index(idx, NULL, text);
            pgwhatif_record_index(idx, oid, NULL, NULL);
        } else if (IsA(stmt, CreateStmt)) {
            CreateStmt *create = castNode(
                CreateStmt, linitial_node(RawStmt, raw_parser(text, RAW_PARSE_DEFAULT))->stmt);
            List *after = NIL, *fks = NIL;
            CreateTableState created = {0};
            JsonbContainer *obj = create_table(create, text, &after, &fks, &created);
            EditTable *entry =
                table(edit_schema(create->relation), create->relation->relname, false);
            entry->original = obj;
            entry->changed = true;
            ListCell *cell;
            foreach (cell, after) {
                Node *command = lfirst(cell);
                if (IsA(command, AlterTableStmt)) {
                    alter_table(castNode(AlterTableStmt, command), text);
                    continue;
                }
                IndexStmt *stmt = castNode(IndexStmt, command);
                if (stmt->tableSpace)
                    elog(ERROR, "unsupported index tablespace");
#if PG_VERSION_NUM >= 180000
                if (stmt->iswithoutoverlaps)
                    elog(ERROR, "temporal keys require WITHOUT OVERLAPS catalog metadata");
#endif
                Oid oid = pgwhatif_snapshot_index(stmt, NULL, text);
                pgwhatif_record_index(stmt, oid, NULL, NULL);
            }
            List *foreign_keys = NIL;
            ListCell *fk;
            foreach (fk, fks)
                foreign_keys = lappend(foreign_keys,
                                       foreign_key(created.relation, lfirst_node(Constraint, fk)));
            if (foreign_keys)
                entry->original =
                    replace_field(entry->original, "foreign_keys", array(foreign_keys));
            if (create->partbound) {
                RangeVar *parent = linitial_node(RangeVar, create->inhRelations);
                pgwhatif_refresh_partitions(RangeVarGetRelid(parent, NoLock, false));
            }
        } else if (IsA(stmt, DropStmt) && ((DropStmt *)stmt)->removeType == OBJECT_INDEX) {
            drop_indexes((DropStmt *)stmt);
            /* Rebuild the overlay so subsequent statements see drops, including
             * reused names, and validate remaining foreign keys. */
            pgwhatif_snapshot_reset();
            pgwhatif_load_snapshot(materialize(snap));
        } else
            elog(ERROR, "snapshot edits accept CREATE TABLE, CREATE INDEX, DROP INDEX and ALTER "
                        "TABLE ADD PRIMARY KEY, UNIQUE or EXCLUDE");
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
