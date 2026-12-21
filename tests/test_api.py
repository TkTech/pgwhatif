"""Type-check the public interface and exercise it with an installed planner."""

from typing import assert_type

import pytest

from pgwhatif import (
    Column,
    ColumnStats,
    ComparisonEvent,
    DistinctCount,
    EstimatorEvent,
    Explain,
    ExtendedStatistics,
    ForeignKey,
    FunctionalDependency,
    Index,
    IndexDefinition,
    JSONObject,
    PartitionKey,
    PartitionParent,
    PathEvent,
    PlanError,
    PlanNode,
    PlanResult,
    Relation,
    RelationEvent,
    SelectivityEvent,
    Snapshot,
    parse_search_path,
    plan,
)


def test_parse_search_path(major: int) -> None:
    path = parse_search_path('PUBLIC, "Sales, ""East"""', version=major)
    assert assert_type(path, list[str]) == ["public", 'Sales, "East"']
    with pytest.raises(PlanError, match="resolved search_path"):
        parse_search_path('"$user", public', version=major)
    with pytest.raises(PlanError, match="invalid search_path"):
        parse_search_path("public,", version=major)


def test_qualified_relation_and_column_lookup() -> None:
    orders = Relation("Open.Orders", [Column("Customer.ID", "int")])
    archive = Relation(orders.name, [], schema="archive")
    snapshot = Snapshot(relations=[orders, archive], search_path=["archive"])
    assert assert_type(snapshot.relation(orders.name, schema="public"), Relation) is orders
    assert assert_type(orders.column("Customer.ID"), Column) is orders.columns[0]
    with pytest.raises(KeyError, match="public.*archive"):
        snapshot.relation(orders.name)
    with pytest.raises(KeyError, match="No relation"):
        snapshot.relation("open.orders")
    with pytest.raises(KeyError, match="No column"):
        orders.column("customer.id")


def test_snapshot_json() -> None:
    stats = ExtendedStatistics(
        ["tenant", "id"],
        ndistinct=[DistinctCount(["tenant", "id"], 120)],
        dependencies=[FunctionalDependency(["id"], "tenant", 0.9)],
    )
    table = Relation(
        "ventes.été",
        [Column("tenant", "int", inherited_stats=ColumnStats(null_frac=0)), Column("id", "int")],
        rows=0,
        indexes=[
            Index("plain", ["id"]),
            IndexDefinition('CREATE INDEX part ON public."ventes.été"(id) WHERE tenant > 0'),
        ],
        extended_statistics=[stats],
    )
    catalog = Snapshot(
        relations=[table],
        version=16,
        search_path=["sales"],
        settings={"work_mem": "8MB"},
        as_of_unix_ms=0,
        database_collation="C",
    )
    saved = assert_type(catalog.to_json(), str)
    loaded = assert_type(Snapshot.from_json(saved.encode()), Snapshot)
    assert loaded == catalog
    loaded.relation(table.name).resize(10)
    assert table.rows == 0
    assert Snapshot.from_json("{}") == Snapshot()


@pytest.mark.parametrize(
    ("data", "error"),
    [
        ('{"format": 2}', "format"),
        ('{"format": true}', "format"),
        ('{"relations": {}}', "relations"),
        ('{"relations": [{"name": "t", "columns": [], "rows": "100"}]}', "rows"),
        ('{"settings": {"work_mem": 10}}', "work_mem"),
        ('{"unknown": 1}', "unknown"),
    ],
)
def test_invalid_snapshot_json(data: str, error: str) -> None:
    with pytest.raises(ValueError, match=error):
        Snapshot.from_json(data)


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
    proposed = snapshot.apply(ddl)
    assert_type(proposed.index("by_id"), Index | IndexDefinition).tree_height = 0
    restored = Snapshot.from_json(proposed.to_json())
    assert restored == proposed
    result = plan(sql, snapshot=restored, explain=baseline.explain)
    assert result.version and result.version.split(".")[0] == str(major)
    assert result.mode == "generic" and result.root.index_name == "by_id"
    assert result.observed == baseline.explain
    assert result.root.total_cost is not None and root.total_cost is not None
    assert result.root.total_cost < root.total_cost
    assert result.trace
    for event in result.trace:
        if event.kind == "estimator":
            assert_type(event, EstimatorEvent)
        elif event.kind == "selectivity":
            assert_type(event, SelectivityEvent)
        elif event.kind == "relation":
            assert_type(event, RelationEvent)
        elif event.kind == "comparison":
            assert_type(event, ComparisonEvent)
        else:
            assert_type(event, PathEvent)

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
