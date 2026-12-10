/* Build tuple descriptor expressions for the same rewrite and exclusion code
 * PostgreSQL uses on a relation opened from pg_class. */
#include "postgres.h"
#include "access/htup_details.h"
#include "catalog/heap.h"
#include "utils/syscache.h"
#include "pgwhatif.h"
#include "parser/parser.h"
#include "parser/parse_clause.h"
#include "parser/parse_relation.h"
#include "parser/parse_expr.h"
#include "parser/parse_coerce.h"
#include "parser/parse_collate.h"
#include "snapshot.h"

Node *pgwhatif_raw_expression(const char *sql)
{
    List *tree = raw_parser(psprintf("SELECT (%s\n)", sql), RAW_PARSE_DEFAULT);
    if (list_length(tree) == 1) {
        Node *node = linitial_node(RawStmt, tree)->stmt;
        if (IsA(node, SelectStmt)) {
            SelectStmt *select = (SelectStmt *)node;
            if (list_length(select->targetList) == 1) {
                ResTarget *value = linitial_node(ResTarget, select->targetList);
                select->targetList = NIL;
                if (!value->name && equal(select, makeNode(SelectStmt)))
                    return value->val;
            }
        }
    }
    elog(ERROR, "expected a single column expression");
    return NULL;
}

static const char *expression_context;

const char *pgwhatif_expression_context(void)
{
    return expression_context;
}

static ParseState *relation_namespace(Relation rel)
{
    ParseState *state = make_parsestate(NULL);
    addNSItemToQuery(state,
                     addRangeTableEntryForRelation(state, rel, AccessShareLock, NULL, false, true),
                     false, true, true);
    return state;
}

void pgwhatif_store_default(Relation rel, int attno, Node *expr)
{
    TupleDesc desc = rel->rd_att;
    if (!desc->constr)
        desc->constr = palloc0(sizeof(TupleConstr));
    TupleConstr *con = desc->constr;
    if (!TupleDescAttr(desc, attno - 1)->atthasdef) {
        TupleDescAttr(desc, attno - 1)->atthasdef = true;
        HeapTuple attr =
            SearchSysCache2(ATTNUM, ObjectIdGetDatum(rel->rd_id), Int16GetDatum(attno));
        ((Form_pg_attribute)GETSTRUCT(attr))->atthasdef = true;
        ReleaseSysCache(attr);
    }
    for (int i = 0; i < con->num_defval; i++) {
        if (con->defval[i].adnum == attno) {
            con->defval[i].adbin = nodeToString(expr);
            return;
        }
    }
    size_t bytes = (con->num_defval + 1) * sizeof(AttrDefault);
    con->defval = con->defval ? repalloc(con->defval, bytes) : palloc(bytes);
    con->defval[con->num_defval++] = (AttrDefault){.adnum = attno, .adbin = nodeToString(expr)};
}

void pgwhatif_cook_default(Relation rel, int attno, const char *sql)
{
    TupleDesc desc = rel->rd_att;
    Form_pg_attribute attr = TupleDescAttr(desc, attno - 1);
    expression_context =
        psprintf("default for %s.%s", RelationGetRelationName(rel), NameStr(attr->attname));
    ParseState *state = relation_namespace(rel);
    Node *expr = cookDefault(state, pgwhatif_raw_expression(sql), attr->atttypid, attr->atttypmod,
                             NameStr(attr->attname), attr->attgenerated);
    pgwhatif_store_default(rel, attno, expr);
    free_parsestate(state);
    expression_context = NULL;
}

void pgwhatif_constraints(Relation rel, JsonbContainer *spec)
{
    TupleDesc desc = rel->rd_att;
    List *columns = pgwhatif_items(spec, "columns");
    ListCell *lc;
    int i = 0;
    if (!desc->constr)
        return;
    foreach (lc, columns) {
        JsonbContainer *col = pgwhatif_object(lfirst(lc));
        Form_pg_attribute attr = TupleDescAttr(desc, i++);
        if (attr->atthasdef) {
            const char *sql = pgwhatif_string_field(
                col, attr->attgenerated ? "generation_expr" : "default_expr", NULL);
            if (attr->attgenerated)
                pgwhatif_cook_default(rel, i, sql);
            else
                pgwhatif_remember_default(rel, i, sql);
        }
    }
}

void pgwhatif_store_check(Relation rel, const char *name, Node *expr, bool no_inherit)
{
    TupleDesc desc = rel->rd_att;
    if (!desc->constr)
        desc->constr = palloc0(sizeof(TupleConstr));
    TupleConstr *con = desc->constr;
    size_t bytes = (con->num_check + 1) * sizeof(ConstrCheck);
    con->check = con->check ? repalloc(con->check, bytes) : palloc(bytes);
    con->check[con->num_check++] = (ConstrCheck){
        .ccbin = nodeToString(expr),
        .ccname = pstrdup(name),
        .ccvalid = true,
        .ccnoinherit = no_inherit,
#if PG_VERSION_NUM >= 180000
        .ccenforced = true,
#endif
    };
}

void pgwhatif_cook_checks(Relation rel, JsonbContainer *spec)
{
    List *checks = pgwhatif_items(spec, "checks");
    ListCell *lc;
    if (!checks)
        return;
    ParseState *state = relation_namespace(rel);
    foreach (lc, checks) {
        JsonbContainer *check = pgwhatif_object(lfirst(lc));
        if (!pgwhatif_flag(check, "validated", true))
            continue;
        expression_context =
            psprintf("CHECK %s on %s", pgwhatif_string_field(check, "name", "check"),
                     RelationGetRelationName(rel));
        Node *raw = pgwhatif_raw_expression(pgwhatif_string_field(check, "expression", NULL));
        Node *expr = pgwhatif_cook_check(state, raw, RelationGetRelationName(rel));
        pgwhatif_store_check(rel, pgwhatif_string_field(check, "name", "check"), expr,
                             pgwhatif_flag(check, "no_inherit", false));
        expression_context = NULL;
    }
    free_parsestate(state);
}
