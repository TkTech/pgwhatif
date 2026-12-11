/* Build the EXPLAIN state tree using PostgreSQL's own node initializers. */
#include "postgres.h"
#include "commands/explain.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_state.h"
#include "commands/explain_format.h"
#endif
#include "executor/executor.h"
#include "pgwhatif.h"
#include "snapshot.h"
#include "timezone_input.h"

TupleTableSlot *pgwhatif_deny_tuple_fetch(PlanState *state)
{
    elog(ERROR, "tuple execution is unavailable in the standalone planner");
    return NULL;
}

char *pgwhatif_explain(PlannedStmt *planned, ParamListInfo bindings, bool generic_params)
{
    EState *estate = CreateExecutorState();
    QueryDesc query = {.plannedstmt = planned, .estate = estate, .operation = planned->commandType};
    ExplainState *es = NewExplainState();
    estate->es_param_list_info = bindings;
    estate->es_top_eflags = EXEC_FLAG_EXPLAIN_ONLY;
    if (generic_params)
        estate->es_top_eflags |= EXEC_FLAG_EXPLAIN_GENERIC;
    if (planned->paramExecTypes)
        estate->es_param_exec_vals =
            palloc0(list_length(planned->paramExecTypes) * sizeof(ParamExecData));
    query.planstate = pgwhatif_init_plan_tree(&query, estate->es_top_eflags);
    es->verbose = true;
    es->costs = true;
    es->format = EXPLAIN_FORMAT_JSON;
    ExplainBeginOutput(es);
    ExplainOpenGroup("Query", NULL, true, es);
    SnapshotDisplay display = pgwhatif_begin_display(false);
    ExplainPrintPlan(es, &query);
    pgwhatif_end_display(display);
    ExplainCloseGroup("Query", NULL, true, es);
    ExplainEndOutput(es);
    return es->str->data;
}
