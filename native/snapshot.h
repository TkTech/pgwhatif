#ifndef PGWHATIF_SNAPSHOT_H
#define PGWHATIF_SNAPSHOT_H
#include "utils/jsonb.h"
#include "nodes/params.h"
#include "nodes/plannodes.h"
#include "utils/rel.h"

extern JsonbContainer *pgwhatif_object(JsonbValue *value);
extern JsonbValue *pgwhatif_field(JsonbContainer *obj, const char *key);
extern char *pgwhatif_string_value(JsonbValue *value);
extern char *pgwhatif_string_field(JsonbContainer *obj, const char *key, const char *fallback);
extern double pgwhatif_number(JsonbContainer *obj, const char *key, double fallback, double low,
                              double high);
extern bool pgwhatif_flag(JsonbContainer *obj, const char *key, bool fallback);
extern List *pgwhatif_items(JsonbContainer *obj, const char *key);
extern void pgwhatif_warning(const char *message);
extern Oid pgwhatif_snapshot_index(IndexStmt *stmt, JsonbContainer *spec, const char *sql);
extern Constraint *pgwhatif_index_constraint(AlterTableStmt *stmt);
extern IndexStmt *pgwhatif_index_statement(const char *sql);
extern Oid pgwhatif_table_namespace(const char *name);
extern Relation pgwhatif_create_table(JsonbContainer *spec, bool defining);
extern void pgwhatif_snapshot_table(JsonbContainer *table);
extern void pgwhatif_partitions_reset(void);
extern void pgwhatif_partition_key(Relation rel, JsonbContainer *spec);
extern void pgwhatif_attach(Relation rel, JsonbContainer *spec);
extern void pgwhatif_finish_partitions(void);
extern void pgwhatif_refresh_partitions(Oid parent);
extern void pgwhatif_extended_stats(Relation rel, JsonbContainer *obj, Oid oid);
extern void pgwhatif_foreign_keys(JsonbContainer *spec);
extern Relation pgwhatif_snapshot_lookup(JsonbContainer *spec, const char *schema,
                                         const char *name);
extern void pgwhatif_default_tablespace(JsonbContainer *spec);
extern bool pgwhatif_check_rewrite_rules(Node *node, void *context);
extern List *pgwhatif_parse_search_path(const char *path);
extern List *pgwhatif_search_path(JsonbContainer *snapshot);
extern void pgwhatif_settings(JsonbContainer *snapshot);
extern Node *pgwhatif_raw_expression(const char *sql);
extern const char *pgwhatif_expression_context(void);
extern void pgwhatif_cook_default(Relation rel, int attno, const char *sql);
extern void pgwhatif_remember_default(Relation rel, int attno, const char *sql);
extern void pgwhatif_prepare_default(Relation rel, int attno);
extern void pgwhatif_reference_index(Oid id);
extern bool pgwhatif_index_referenced(const char *schema, const char *name);
extern void pgwhatif_store_check(Relation rel, const char *name, Node *expr, bool no_inherit);
extern void pgwhatif_store_default(Relation rel, int attno, Node *expr);
extern void pgwhatif_cook_checks(Relation rel, JsonbContainer *spec);
extern void pgwhatif_constraints(Relation rel, JsonbContainer *spec);
extern void pgwhatif_snapshot_reset(void);
extern Oid pgwhatif_type(const char *spec, int32 *typmod);
extern char *pgwhatif_explain(PlannedStmt *planned, ParamListInfo bindings, bool generic_params);
extern void pgwhatif_snapshot_indexes(JsonbContainer *table);
extern void pgwhatif_load_snapshot(JsonbContainer *snapshot);
extern char *pgwhatif_apply(JsonbContainer *snapshot, const char *sql);
extern char *pgwhatif_statement_error(char *message, int position);
extern void pgwhatif_attach_index(Relation child, Relation index, Relation parent);
extern bool pgwhatif_altering_index(void);
extern void pgwhatif_record_index(const IndexStmt *stmt, Oid oid, const char *parent_schema,
                                  const char *parent_index);
#endif
