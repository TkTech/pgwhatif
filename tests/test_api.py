"""Type-check the public interface and exercise it with an installed planner."""

from typing import assert_type

from pgwhatif import (
    Column,
    ColumnStats,
    ComparisonEvent,
    EstimatorEvent,
    Explain,
    ForeignKey,
    Index,
    IndexDefinition,
    IndexDescription,
    JSONObject,
    PartitionKey,
    PartitionParent,
    PathEvent,
    PlanNode,
    PlanResult,
    Relation,
    RelationEvent,
    SelectivityEvent,
    Snapshot,
    SourceSpan,
    describe_index,
    plan,
)


def test_typed_catalog(major: int) -> None:
    orders = Relation(
        "orders",
        [Column("id", "integer", nullable=False, n_distinct=-1, null_frac=0)],
        rows=10000,
        pages=100,
    )
    snapshot = Snapshot(version=major, relations=[orders])
    sql = "SELECT id FROM orders WHERE id = $1"
    baseline = assert_type(plan(sql, snapshot=snapshot), PlanResult)
    root = assert_type(baseline.root, PlanNode)
    assert root.node_type == "Seq Scan"
    ddl = "CREATE INDEX by_id ON public.orders (id)"
    description = assert_type(describe_index(ddl, version=major), IndexDescription)
    assert description.name == "by_id" and description.table == orders.name
    proposed = snapshot.apply(ddl)
    assert_type(proposed.index("by_id"), Index | IndexDefinition).tree_height = 0
    result = plan(sql, snapshot=proposed, explain=baseline.explain)
    assert result.version and result.version.split(".")[0] == str(major)
    assert result.mode == "generic" and result.root.index_name == description.name
    assert result.observed == baseline.explain
    assert result.root.total_cost is not None and root.total_cost is not None
    assert result.root.total_cost < root.total_cost
    assert isinstance(assert_type(result.source_spans[0], SourceSpan).start, int)
    assert result.trace
    for event in result.trace:
        if event.kind == "estimator":
            assert assert_type(event, EstimatorEvent).function
        elif event.kind == "selectivity":
            assert 0 <= assert_type(event, SelectivityEvent).fraction <= 1
        elif event.kind == "relation":
            assert assert_type(event, RelationEvent).name
        elif event.kind == "comparison":
            assert assert_type(event, ComparisonEvent).alternative
        else:
            assert assert_type(event, PathEvent).decision

    orders.indexes = [Index("orders_id", ["id"], unique=True)]
    columns = [Column("order_id", "integer", inherited_stats=ColumnStats(n_distinct=10))]
    lines = Relation(
        "lines",
        columns,
        partition_by=PartitionKey("list", ["order_id"]),
        foreign_keys=[ForeignKey(["order_id"], "orders", ["id"])],
    )
    leaf = Relation(
        "lines_first",
        columns,
        partition_parent=PartitionParent("lines", "FOR VALUES IN (1)"),
    )
    snapshot.relations.extend([lines, leaf])
    bound = plan("SELECT * FROM lines WHERE order_id = $1", snapshot=snapshot, parameters=[1])
    assert bound.mode == "custom" and bound.root.relation_name == leaf.name


def test_observed(major: int) -> None:
    document: JSONObject = {
        "Plan": {
            "Node Type": "Sort",
            "Sort Key": ["id"],
            "Plans": [{"Node Type": "Seq Scan", "Actual Rows": 0, "Plans": []}],
        },
        "Execution Time": 2.5,
        "Extension Metadata": {"samples": [True, None]},
    }
    result = plan([document], version=major)
    assert result.origin == "observed" and result.trace == []
    assert assert_type(result.explain, Explain).execution_time == 2.5
    assert result.root.children[0].actual_rows == 0
    assert result.explain.to_dict() == document
    wire = assert_type(result.to_dict(), JSONObject)
    assert wire["explain"] == [document]
    assert plan(result.explain, version=major).explain == result.explain
