/* Reuse PostgreSQL's constraint-to-index transformation without executing ALTER TABLE. */
#include "pgwhatif.h"

IndexStmt *pgwhatif_constraint_index(RangeVar *relation, Constraint *constraint, const char *sql)
{
    CreateStmtContext context = {0};
    context.relation = relation;
    context.isalter = true;
    context.pstate = make_parsestate(NULL);
    context.pstate->p_sourcetext = sql;
    IndexStmt *index = transformIndexConstraint(constraint, &context);
    free_parsestate(context.pstate);
    return index;
}
