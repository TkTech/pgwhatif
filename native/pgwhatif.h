#ifndef PGWHATIF_INTERNAL_H
#define PGWHATIF_INTERNAL_H
#include "catalog/objectaddress.h"
#include "nodes/execnodes.h"
#include "nodes/pathnodes.h"
#include "utils/jsonb.h"
#include "utils/relcache.h"

extern int pgwhatif_enter_query_block(void);
extern void pgwhatif_leave_query_block(int previous);
extern IndexStmt *pgwhatif_constraint_index(RangeVar *relation, Constraint *constraint,
                                            const char *sql);
/* Metadata produced by the selected major's DefineIndex at its index_create boundary. */
typedef struct {
    char *name;
    TupleDesc attrs;
    IndexInfo *info;
    Datum *opclass_options;
    Oid *collations;
    Oid *opclasses;
    int16 *options;
    Datum reloptions;
    bool valid;
} PgwhatifIndexDefinition;
extern void pgwhatif_set_not_null(Relation rel, AttrNumber attnum);
extern void pgwhatif_delete_object(const ObjectAddress *object);
extern bool pgwhatif_deferred_default(Relation rel, int attno);
extern Oid pgwhatif_table_definition(TupleDesc attrs, Oid access_method, Datum options,
                                     List *inherited);
extern void pgwhatif_define_partition_key(Relation rel, PartitionSpec *part, const char *sql);
extern void pgwhatif_partition_family(Relation rel);
extern void pgwhatif_store_bound(Relation rel, Relation parent, PartitionBoundSpec *bound);
struct ParseState;
extern Node *pgwhatif_cook_check(struct ParseState *pstate, Node *expr, char *relname);
extern void pgwhatif_table_constraints(List *constraints);
#if PG_VERSION_NUM >= 180000
extern void pgwhatif_store_not_null(Relation rel, AttrNumber attnum, const char *name,
                                    bool noinherit);
#endif
extern void pgwhatif_set_index_descriptor(TupleDesc attrs);
extern Oid pgwhatif_next_oid(void);
extern Oid pgwhatif_define_fk(Relation rel, Constraint *fk, bool authored);
extern void pgwhatif_resolved_fk(Relation rel, Relation parent, int count, int16 *keys,
                                 int16 *refkeys, Oid *operators);
extern void pgwhatif_reserve_constraint(Relation rel, const char *name);
extern bool pgwhatif_declared_constraint(Oid schema, Oid relation, const char *name);
extern void pgwhatif_store_tuple(Oid catalog, HeapTuple tuple);
extern void pgwhatif_write_index(Oid id, Oid heap, PgwhatifIndexDefinition *def, bool primary,
                                 bool exclusion, bool immediate, bool valid);
extern Oid pgwhatif_store_index(Oid heap, const IndexStmt *stmt, PgwhatifIndexDefinition definition,
                                Oid parent, Oid parent_constraint, Oid *constraint);
extern void pgwhatif_link_index(Relation child, Oid parent);
extern bool pgwhatif_index_attached(Oid id);
extern Oid pgwhatif_define_index(Oid table_id, IndexStmt *stmt);
/* PG14–15 have no EXPLAIN GENERIC_PLAN flag. Their pruning backport uses
 * the next free executor flag bit to leave external parameters unbound. */
#if PG_VERSION_NUM < 160000
#define EXEC_FLAG_EXPLAIN_GENERIC 0x0040
#endif
struct QueryDesc;
extern PlanState *pgwhatif_init_plan_tree(struct QueryDesc *queryDesc, int eflags);
extern TupleTableSlot *pgwhatif_deny_tuple_fetch(PlanState *state);
extern double pgwhatif_finite_estimate(double value);
extern int pgwhatif_tree_height(Relation rel);
extern void pgwhatif_path(RelOptInfo *rel, Path *path, const char *decision);
extern void pgwhatif_comparison(Path *candidate, Path *existing, bool replaced, bool partial);
extern void pgwhatif_selectivity(Node *clause, Selectivity fraction);
extern bool pgwhatif_size(Relation relation, BlockNumber *pages, double *tuples,
                          double *allvisfrac);
extern BlockNumber pgwhatif_physical_pages(Relation rel);
extern void pgwhatif_index_height(IndexOptInfo *index);
extern void pgwhatif_estimator(PlannerInfo *root, List *args, Oid function, Oid op,
                               double fraction);
extern BlockNumber pgwhatif_index_pages(Relation rel);
extern void pgwhatif_prepare_checks(Relation rel);
extern void pgwhatif_relation(Index varno, Oid oid);
extern double pgwhatif_brin_pages_per_range(Oid oid);
extern char *pgwhatif_source_spans(Node *stmt, const char *sql);
extern char *pgwhatif_observed(JsonbValue *value);
#endif
