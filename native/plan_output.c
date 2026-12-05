/* PostgreSQL's EXPLAIN formatter consumes PlanState. Supply only the tree and
 * range table it reads for a non-ANALYZE report. No executor is initialized. */
#include "postgres.h"
#include "commands/explain.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_state.h"
#include "commands/explain_format.h"
#endif
#include "executor/execdesc.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "nodes/nodeFuncs.h"
#include "parser/parsetree.h"
#include "catalog_memory.h"
#include "snapshot.h"
#include "pgwhatif.h"

static PlanState *display_node(Plan *plan, EState *estate);

static SubPlanState *subplan_state(SubPlan *plan, EState *estate)
{
    SubPlanState *state = makeNode(SubPlanState);
    if (plan->plan_id <= 0 || plan->plan_id > list_length(estate->es_subplanstates))
        elog(ERROR, "invalid subplan identifier %d", plan->plan_id);
    state->subplan = plan;
    state->planstate = list_nth(estate->es_subplanstates, plan->plan_id - 1);
    return state;
}

static bool expression_subplans(Node *expr, PlanState *owner)
{
    if (!expr)
        return false;
    if (IsA(expr, SubPlan))
        owner->subPlan = lappend(owner->subPlan, subplan_state((SubPlan *)expr, owner->state));
    return expression_tree_walker(expr, expression_subplans, owner);
}

static PlanState **children(List *plans, EState *estate)
{
    PlanState **states = palloc0(list_length(plans) * sizeof(*states));
    ListCell *lc;
    int i = 0;
    foreach (lc, plans)
        states[i++] = display_node(lfirst(lc), estate);
    return states;
}

static PlanState *display_node(Plan *plan, EState *estate)
{
    PlanState *state;
    ListCell *lc;
    if (!plan)
        return NULL;
    check_stack_depth();
    pgwhatif_finite_estimate(plan->startup_cost);
    pgwhatif_finite_estimate(plan->total_cost);
    pgwhatif_finite_estimate(plan->plan_rows);
    switch (nodeTag(plan)) {
#define DISPLAY(tag)                                                                               \
    case T_##tag:                                                                                  \
        state = (PlanState *)makeNode(tag##State);                                                 \
        break
        DISPLAY(ModifyTable);
        DISPLAY(LockRows);
        DISPLAY(Result);
        DISPLAY(ProjectSet);
        DISPLAY(SeqScan);
        DISPLAY(SampleScan);
        DISPLAY(IndexScan);
        DISPLAY(IndexOnlyScan);
        DISPLAY(BitmapIndexScan);
        DISPLAY(BitmapHeapScan);
        DISPLAY(TidScan);
        DISPLAY(TidRangeScan);
        DISPLAY(SubqueryScan);
        DISPLAY(FunctionScan);
        DISPLAY(ValuesScan);
        DISPLAY(TableFuncScan);
        DISPLAY(CteScan);
        DISPLAY(WorkTableScan);
        DISPLAY(NestLoop);
        DISPLAY(MergeJoin);
        DISPLAY(HashJoin);
        DISPLAY(Material);
        DISPLAY(Memoize);
        DISPLAY(Sort);
        DISPLAY(IncrementalSort);
        DISPLAY(Group);
        DISPLAY(Agg);
        DISPLAY(WindowAgg);
        DISPLAY(Unique);
        DISPLAY(Gather);
        DISPLAY(GatherMerge);
        DISPLAY(Hash);
        DISPLAY(SetOp);
        DISPLAY(Limit);
        DISPLAY(Append);
        DISPLAY(MergeAppend);
        DISPLAY(RecursiveUnion);
        DISPLAY(BitmapAnd);
        DISPLAY(BitmapOr);
#undef DISPLAY
    default:
        elog(ERROR, "no EXPLAIN display state for plan node %d", (int)nodeTag(plan));
    }
    state->plan = plan;
    state->state = estate;
    outerPlanState(state) = display_node(outerPlan(plan), estate);
    innerPlanState(state) = display_node(innerPlan(plan), estate);
    foreach (lc, plan->initPlan) {
        SubPlan *sp = lfirst_node(SubPlan, lc);
        state->initPlan = lappend(state->initPlan, subplan_state(sp, estate));
    }
    expression_subplans((Node *)plan->targetlist, state);
    expression_subplans((Node *)plan->qual, state);
    switch (nodeTag(plan)) {
    case T_ModifyTable: {
        ModifyTable *modify = (ModifyTable *)plan;
        ModifyTableState *ms = (ModifyTableState *)state;
        int i = 0;
        ms->operation = modify->operation;
        ms->mt_nrels = list_length(modify->resultRelations);
        ms->resultRelInfo = palloc0(ms->mt_nrels * sizeof(ResultRelInfo));
        foreach (lc, modify->resultRelations) {
            Index rti = lfirst_int(lc);
            ms->resultRelInfo[i].ri_RangeTableIndex = rti;
            ms->resultRelInfo[i++].ri_RelationDesc =
                pgwhatif_model_open(rt_fetch(rti, estate->es_range_table)->relid, false);
        }
        expression_subplans((Node *)modify->returningLists, state);
        break;
    }
    case T_HashJoin:
    case T_MergeJoin:
    case T_NestLoop:
        expression_subplans((Node *)((Join *)plan)->joinqual, state);
        break;
    case T_IndexScan:
        expression_subplans((Node *)((IndexScan *)plan)->indexqual, state);
        break;
    case T_IndexOnlyScan:
        expression_subplans((Node *)((IndexOnlyScan *)plan)->indexqual, state);
        break;
    case T_Result:
        expression_subplans(((Result *)plan)->resconstantqual, state);
        break;
    case T_Limit:
        expression_subplans(((Limit *)plan)->limitOffset, state);
        expression_subplans(((Limit *)plan)->limitCount, state);
        break;
    case T_Append: {
        AppendState *as = (AppendState *)state;
        List *plans = ((Append *)plan)->appendplans;
        as->as_nplans = list_length(plans);
        as->appendplans = children(plans, estate);
        break;
    }
    case T_MergeAppend: {
        MergeAppendState *ms = (MergeAppendState *)state;
        List *plans = ((MergeAppend *)plan)->mergeplans;
        ms->ms_nplans = list_length(plans);
        ms->mergeplans = children(plans, estate);
        break;
    }
    case T_SubqueryScan:
        ((SubqueryScanState *)state)->subplan =
            display_node(((SubqueryScan *)plan)->subplan, estate);
        break;
    case T_BitmapAnd:
        ((BitmapAndState *)state)->nplans = list_length(((BitmapAnd *)plan)->bitmapplans);
        ((BitmapAndState *)state)->bitmapplans = children(((BitmapAnd *)plan)->bitmapplans, estate);
        break;
    case T_BitmapOr:
        ((BitmapOrState *)state)->nplans = list_length(((BitmapOr *)plan)->bitmapplans);
        ((BitmapOrState *)state)->bitmapplans = children(((BitmapOr *)plan)->bitmapplans, estate);
        break;
    default:
        break;
    }
    return state;
}

char *pgwhatif_explain(PlannedStmt *planned)
{
    QueryDesc query = {0};
    EState *estate = makeNode(EState);
    ExplainState *es = NewExplainState();
    ListCell *lc;
    query.plannedstmt = planned;
    query.estate = estate;
    estate->es_plannedstmt = planned;
    estate->es_range_table = planned->rtable;
    foreach (lc, planned->subplans)
        estate->es_subplanstates =
            lappend(estate->es_subplanstates, display_node(lfirst(lc), estate));
    query.planstate = display_node(planned->planTree, estate);
    es->verbose = true;
    es->costs = true;
    es->format = EXPLAIN_FORMAT_JSON;
    ExplainBeginOutput(es);
    ExplainOpenGroup("Query", NULL, true, es);
    ExplainPrintPlan(es, &query);
    ExplainCloseGroup("Query", NULL, true, es);
    ExplainEndOutput(es);
    return es->str->data;
}
