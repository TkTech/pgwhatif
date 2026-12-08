#ifndef PGWHATIF_INTERNAL_H
#define PGWHATIF_INTERNAL_H
#include "nodes/execnodes.h"
#include "nodes/pathnodes.h"
#include "utils/jsonb.h"
#include "utils/relcache.h"

extern void pgwhatif_index_attributes(IndexInfo *info, IndexStmt *stmt, Relation heap, Oid am,
                                      bool can_order, Oid *types, Oid *collations, Oid *opclasses,
                                      Datum *options, int16 *flags);
extern char *pgwhatif_child_index_name(IndexStmt *stmt, Oid nsp);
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
