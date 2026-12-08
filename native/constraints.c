/* Build tuple descriptor expressions for the same rewrite and exclusion code
 * PostgreSQL uses on a relation opened from pg_class. */
#include "postgres.h"
#include "catalog/heap.h"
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

void pgwhatif_cook_default(Relation rel, int attno, const char *sql)
{
    TupleDesc desc = rel->rd_att;
    Form_pg_attribute attr = TupleDescAttr(desc, attno - 1);
    TupleConstr *con = desc->constr;
    expression_context =
        psprintf("default for %s.%s", RelationGetRelationName(rel), NameStr(attr->attname));
    ParseState *state = relation_namespace(rel);
    Node *expr = cookDefault(state, pgwhatif_raw_expression(sql), attr->atttypid, attr->atttypmod,
                             NameStr(attr->attname), attr->attgenerated);
    if (!con->defval)
        con->defval = palloc0(sizeof(AttrDefault) * desc->natts);
    con->defval[con->num_defval++] = (AttrDefault){.adnum = attno, .adbin = nodeToString(expr)};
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

void pgwhatif_cook_checks(Relation rel, JsonbContainer *spec)
{
    List *checks = pgwhatif_items(spec, "checks");
    ListCell *lc;
    if (!checks)
        return;
    TupleDesc desc = rel->rd_att;
    if (!desc->constr)
        desc->constr = palloc0(sizeof(TupleConstr));
    ParseState *state = relation_namespace(rel);
    desc->constr->check = palloc0(sizeof(ConstrCheck) * list_length(checks));
    foreach (lc, checks) {
        JsonbContainer *check = pgwhatif_object(lfirst(lc));
        if (!pgwhatif_flag(check, "validated", true))
            continue;
        expression_context =
            psprintf("CHECK %s on %s", pgwhatif_string_field(check, "name", "check"),
                     RelationGetRelationName(rel));
        Node *raw = pgwhatif_raw_expression(pgwhatif_string_field(check, "expression", NULL));
        Node *expr = coerce_to_boolean(state, transformExpr(state, raw, EXPR_KIND_CHECK_CONSTRAINT),
                                       "CHECK");
        ConstrCheck *slot = &desc->constr->check[desc->constr->num_check++];
        assign_expr_collations(state, expr);
        slot->ccbin = nodeToString(expr);
        slot->ccname = pgwhatif_string_field(check, "name", "check");
        slot->ccvalid = pgwhatif_flag(check, "validated", true);
        expression_context = NULL;
        slot->ccnoinherit = pgwhatif_flag(check, "no_inherit", false);
#if PG_VERSION_NUM >= 180000
        slot->ccenforced = true;
#endif
    }
    free_parsestate(state);
}
