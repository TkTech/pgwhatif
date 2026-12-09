"""Compare each extracted engine with its unmodified PostgreSQL release."""

from __future__ import annotations

import copy
from dataclasses import asdict

import pytest
from reference_db import (
    BULK_INSERT,
    CORRELATED_QUERIES,
    GROUP_ACCOUNTS,
    GROUP_REDUNDANT,
    JOIN_ACCOUNTS,
    NULL_MEMOS,
    REFERENCE_QUERIES,
    capture_reference,
)

from pgwhatif import Column, Index, PlanError, Relation, Snapshot, describe_index, plan

QUERY = "SELECT id FROM orders WHERE id = $1"


@pytest.fixture(scope="module")
def stock(release):
    return capture_reference(release)


@pytest.fixture
def snapshot(stock):
    return {"format": 1, "relations": [copy.deepcopy(stock.relations["orders"])]}


@pytest.fixture
def indexed_snapshot(stock, snapshot):
    snapshot["relations"][0]["indexes"] = [
        {
            "name": "orders_id",
            "columns": ["id"],
            "pages": stock.index_pages,
            "tree_height": 1,
        }
    ]
    return snapshot


def test_generic_plan_and_estimator(check, snapshot, stock):
    baseline = check(QUERY, snapshot)
    assert baseline["explain"][0]["Plan"] == stock.heap[0]["Plan"]
    assert any(
        e.get("function") == "eqsel" and e["columns"] == ["orders.id"] for e in baseline["trace"]
    )


def test_hypothetical_index(check, snapshot, major, cases, apply):
    # Exercise candidate DDL through the same public interface an advisor would use.
    ddl = """
        CREATE INDEX candidate ON public.orders (id DESC NULLS LAST)
        INCLUDE (status)
        WHERE status = 1
    """
    parsed = asdict(describe_index(ddl, version=major))
    assert parsed == {
        "name": "candidate",
        "schema": "public",
        "table": "orders",
        "method": "btree",
        "unique": False,
        "partial": True,
    }
    cases.append({"request": {"describe_index": ddl}, "result": parsed})
    proposed = copy.deepcopy(apply(snapshot, ddl))
    proposed["relations"][0]["indexes"][-1].update(pages=2, rows=100, tree_height=0)
    candidate = check(
        "SELECT status FROM orders WHERE id = $1 AND status = 1",
        proposed,
    )
    assert candidate["explain"][0]["Plan"]["Index Name"] == "candidate"
    assert candidate["explain"][0]["Plan"]["Node Type"] == "Index Only Scan"
    assert "candidate" not in str(check(QUERY, proposed)["explain"])


@pytest.mark.parametrize(
    ("method", "typ", "key", "condition"),
    [
        ("btree", "integer", "(abs(k))", "abs(k) = 8"),
        ("hash", "integer", "k", "k = 42"),
        ("brin", "integer", "k", "k BETWEEN 10 AND 15"),
        ("gist", "point", "k", "k <@ box '((1,1),(2,2))'"),
        ("spgist", "point", "k", "k ~= point '(1,1)'"),
        ("gin", "jsonb", "k jsonb_path_ops", """k @> '{"ok":true}'::jsonb"""),
    ],
)
def test_index_method(check, apply, method, typ, key, condition):
    test_snapshot = {
        "settings": {"enable_seqscan": "off"},
        "relations": [
            {
                "name": "sample",
                "rows": 100000,
                "pages": 1000,
                "columns": [{"name": "k", "type": typ}],
            }
        ],
    }
    result = check(
        "SELECT * FROM sample WHERE " + condition,
        apply(
            test_snapshot,
            f"CREATE INDEX try_{method} ON public.sample USING {method} ({key})"
            + (" WITH (pages_per_range=16)" if method == "brin" else ""),
        ),
    )
    assert f"try_{method}" in str(result["explain"]), (method, result["explain"])


@pytest.mark.parametrize(
    "invalid",
    [
        "SELECT 1",
        "CREATE INDEX outside ON public.unknown (id)",
        "CREATE INDEX candidate ON public.orders (id); SELECT 1",
        "CREATE INDEX invalid_key ON public.orders (absent)",
    ],
)
def test_invalid_index(apply, snapshot, invalid):
    with pytest.raises(PlanError):
        apply(snapshot, invalid)


def test_existing_index(check, indexed_snapshot, stock):
    result = check(QUERY, indexed_snapshot)
    assert result["explain"][0]["Plan"] == stock.indexed[0]["Plan"]
    assert stock.indexed[0]["Plan"]["Node Type"] != stock.heap[0]["Plan"]["Node Type"]


@pytest.mark.parametrize("sql", (*REFERENCE_QUERIES, BULK_INSERT))
def test_plan_matches_stock(sql, check, indexed_snapshot, stock):
    reference = stock.plans[sql]
    assert check(sql, indexed_snapshot)["explain"][0]["Plan"] == reference[0]["Plan"]


@pytest.mark.parametrize("sql", CORRELATED_QUERIES)
def test_extended_statistics_match_stock(sql, stock, check):
    table = stock.relations["correlated"]
    reference = stock.plans[sql][0]["Plan"]
    baseline = check(sql, {"relations": [table]})["explain"][0]["Plan"]
    assert baseline["Plan Rows"] != reference["Plan Rows"]
    stats = [
        {
            "columns": ["a", "b"],
            "ndistinct": [{"columns": ["a", "b"], "count": 100}],
            "dependencies": [
                {"determinants": [left], "dependent": right, "degree": 1}
                for left, right in (("a", "b"), ("b", "a"))
            ],
        }
    ]
    scenario = {**table, "extended_statistics": stats}
    assert check(sql, {"relations": [scenario]})["explain"][0]["Plan"] == reference
    inherited = {**table, "extended_statistics": [{**stats[0], "inherited": True}]}
    assert check(sql, {"relations": [inherited]})["explain"][0]["Plan"] == baseline


def test_partition_parent_uses_tree_distinct_count(check, partition_tree):
    parent, *leaves = partition_tree
    for relation in partition_tree:
        relation["columns"] = [
            {"name": name, "type": "integer", "n_distinct": 100} for name in ("day", "region")
        ]
    for leaf in leaves:
        leaf.update(rows=5000, pages=25)
    counts = [
        {
            "columns": ["day", "region"],
            "inherited": inherited,
            "ndistinct": [{"columns": ["day", "region"], "count": count}],
        }
        for inherited, count in [(False, 3), (True, 100)]
    ]
    result = check(
        "SELECT day, region, count(*) FROM events GROUP BY day, region",
        {"relations": [{**parent, "extended_statistics": counts}, *leaves]},
    )
    assert result["explain"][0]["Plan"]["Plan Rows"] == 100


def test_extended_distinct_counts_require_all_subsets(snapshot, check):
    table = snapshot["relations"][0]
    table["columns"].append({"name": "region", "type": "int"})
    table["extended_statistics"] = [
        {
            "columns": ["id", "status", "region"],
            "ndistinct": [{"columns": ["id", "status"], "count": 100}],
        }
    ]
    with pytest.raises(PlanError, match="incomplete extended distinct counts"):
        check(QUERY, snapshot)


@pytest.fixture
def billing_snapshot(stock):
    accounts = copy.deepcopy(stock.relations["accounts"])
    invoices = copy.deepcopy(stock.relations["invoices"])
    keys = ["region", "account"]
    accounts["indexes"] = [
        {
            "name": "accounts_pkey",
            "primary": True,
            "columns": keys,
            "unique": True,
            "pages": stock.account_index_pages,
            "tree_height": 0,
        }
    ]
    invoices["foreign_keys"] = [{"columns": keys, "ref_relation": "accounts", "ref_columns": keys}]
    return {"relations": [accounts, invoices]}


@pytest.mark.parametrize("sql", [JOIN_ACCOUNTS, NULL_MEMOS, GROUP_ACCOUNTS, GROUP_REDUNDANT])
def test_join_matches_stock(check, billing_snapshot, stock, sql):
    assert check(sql, billing_snapshot)["explain"][0]["Plan"] == stock.plans[sql][0]["Plan"]


@pytest.mark.parametrize("metadata", [{"primary": False}, {"immediate": False}])
def test_grouping_requires_immediate_primary_key(billing_snapshot, check, metadata):
    billing_snapshot["relations"][0]["indexes"][0].update(metadata)
    with pytest.raises(PlanError, match="must appear in the GROUP BY"):
        check(GROUP_ACCOUNTS, billing_snapshot)


def test_primary_key_excludes_include_columns(check, billing_snapshot):
    index = billing_snapshot["relations"][0]["indexes"][0]
    index["definition"] = (
        "CREATE UNIQUE INDEX accounts_pkey ON public.accounts(region, account) INCLUDE (label)"
    )
    check(GROUP_ACCOUNTS, billing_snapshot)
    with pytest.raises(PlanError, match="must appear in the GROUP BY"):
        check("SELECT label FROM accounts GROUP BY region", billing_snapshot)


def test_foreign_key_without_backing_index(check, billing_snapshot):
    billing_snapshot["relations"][0]["indexes"].clear()
    result = check(JOIN_ACCOUNTS, billing_snapshot)
    assert any("no matching immediate unique index" in warning for warning in result["warnings"])


def test_foreign_key_join_estimate(check, billing_snapshot, stock):
    # The two key columns are correlated. Only the FK tells the planner that each
    # invoice matches one account when both equality clauses apply together.
    del billing_snapshot["relations"][1]["foreign_keys"]
    reference = stock.unconstrained_join[0]["Plan"]
    assert reference["Plan Rows"] < stock.plans[JOIN_ACCOUNTS][0]["Plan"]["Plan Rows"]
    assert check(JOIN_ACCOUNTS, billing_snapshot)["explain"][0]["Plan"] == reference


def test_join_with_nondefault_cost(check, billing_snapshot, stock):
    billing_snapshot["settings"] = {"seq_page_cost": "2"}
    reference = stock.expensive_join[0]["Plan"]
    assert reference["Total Cost"] != stock.plans[JOIN_ACCOUNTS][0]["Plan"]["Total Cost"]
    assert check(JOIN_ACCOUNTS, billing_snapshot)["explain"][0]["Plan"] == reference


@pytest.mark.parametrize("trace", [True, False])
def test_nonfinite_estimate(check, snapshot, trace):
    snapshot["settings"] = {"seq_page_cost": "1e308"}
    with pytest.raises(PlanError, match="finite numeric range"):
        check("SELECT * FROM orders", snapshot, trace=trace)


def test_snapshot_clock(check):
    sql = "SELECT 'today'::date"
    for timestamp, date in [(0, "1970-01-01"), (86_400_000, "1970-01-02")]:
        result = check(sql, {"as_of_unix_ms": timestamp})
        assert result["explain"][0]["Plan"]["Output"] == [f"'{date}'::date"]
    with pytest.raises(PlanError, match="as_of_unix_ms"):
        check(sql, {})


def test_missing_distribution_statistics(check, indexed_snapshot, stock):
    result = check("SELECT id FROM orders WHERE status = 1", indexed_snapshot, mode="custom")
    assert result["explain"][0]["Plan"]["Plan Rows"] != stock.skewed[0]["Plan"]["Plan Rows"]
    assert any("histogram" in warning for warning in result["warnings"])


def test_custom_parameters(check, indexed_snapshot):
    bound = check(QUERY, indexed_snapshot, mode="custom", parameters=[42])
    assert bound["explain"][0]["Plan"]["Index Cond"] == "(orders.id = 42)"


@pytest.mark.parametrize(
    ("options", "expected_mode", "expected_value"),
    [
        ({}, "generic", "$1"),
        (
            {"parameters": ["11111111-1111-1111-1111-111111111111"]},
            "custom",
            "11111111",
        ),
        ({"parameters": [None]}, "custom", "NULL"),
        ({"parameters": [None], "mode": "generic"}, "generic", "$1"),
    ],
)
def test_parameter_mode(check, options, expected_mode, expected_value):
    result = check("SELECT $1::uuid", {}, **options)
    assert result["mode"] == expected_mode
    assert expected_value in result["explain"][0]["Plan"]["Output"][0]


def test_empty_parameter_list(check):
    assert check("SELECT 1", {}, parameters=[])["mode"] == "custom"


@pytest.mark.parametrize(
    ("typ", "first", "second"),
    [
        (
            "uuid",
            "00000000-0000-0000-0000-000000000001",
            "00000000-0000-0000-0000-000000000002",
        ),
        ("numeric", "1.25", "2.50"),
    ],
)
def test_scalar_partition_key(check, typ, first, second):
    columns = [{"name": "k", "type": typ}]
    parent = {
        "name": "items",
        "columns": columns,
        "partition_by": {"strategy": "list", "columns": ["k"]},
    }
    leaves = [
        {
            "name": name,
            "columns": columns,
            "partition_parent": {
                "name": "items",
                "bounds": f"FOR VALUES IN ('{value}')",
            },
        }
        for name, value in [("first_item", first), ("second_item", second)]
    ]
    result = check(
        "SELECT k FROM items WHERE k = $1",
        {"relations": [parent, *leaves]},
        parameters=[second],
    )
    assert result["explain"][0]["Plan"]["Relation Name"] == "second_item"


@pytest.mark.parametrize(("rows", "pages"), [(1000, None), (10000, 0)])
def test_resized_relation(check, rows, pages):
    index = Index("orders_id", ["id"], pages=12)
    orders = Relation(
        "orders",
        [Column("id", "int")],
        pages=100,
        catalog_pages=50,
        catalog_tuples=5000,
        indexes=[index],
    )
    snapshot = Snapshot(relations=[orders])
    captured_pages = orders.pages
    assert orders.catalog_tuples is not None and orders.catalog_pages is not None
    orders.all_visible_pages = captured_pages
    orders.resize(rows, pages=pages)
    assert orders.all_visible_pages == (
        captured_pages if pages is None else min(captured_pages, pages)
    )
    assert orders.pages == (captured_pages if pages is None else pages)
    assert index.pages == 12
    assert (
        check("SELECT * FROM orders", asdict(snapshot))["explain"][0]["Plan"]["Plan Rows"] == rows
    )


@pytest.fixture
def partition_tree():
    part = {
        "name": "events",
        "columns": [{"name": "day", "type": "integer"}],
        "partition_by": {"strategy": "range", "columns": ["day"]},
    }
    leaves = [
        {
            "name": f"events_{i}",
            "rows": 50,
            "pages": 1,
            "columns": part["columns"],
            "partition_parent": {
                "name": "events",
                "bounds": f"FOR VALUES FROM ({i}) TO ({i + 1})",
            },
        }
        for i in range(2)
    ]
    return [part, *leaves]


def test_partition_pruning_and_indexes(check, apply, partition_tree):
    part, *leaves = partition_tree
    pruned = check("SELECT * FROM events WHERE day = 1", {"relations": [part, *leaves]})
    assert pruned["explain"][0]["Plan"]["Relation Name"] == "events_1"

    child_indexes = copy.deepcopy([part, *leaves])
    for child in child_indexes[1:]:
        child.update(rows=100000, pages=2000)
    tree = {"relations": child_indexes, "settings": {"enable_seqscan": "off"}}
    candidate = check(
        "SELECT * FROM events WHERE day = 1",
        apply(tree, "CREATE INDEX by_day ON public.events (day) WHERE day IS NOT NULL"),
    )
    chosen = candidate["explain"][0]["Plan"]
    assert any(
        node.get("Index Name") == "events_1_day_idx" for node in [chosen, *chosen.get("Plans", [])]
    )
    only = check(
        "SELECT * FROM events WHERE day = 1",
        apply(tree, "CREATE INDEX by_day ON ONLY public.events (day)"),
    )
    assert only["explain"][0]["Plan"]["Node Type"] == "Seq Scan"


@pytest.mark.parametrize(
    ("strategy", "bounds", "predicate"),
    [
        ("list", ["FOR VALUES IN (1, 3)", "DEFAULT"], "day = 0"),
        (
            "hash",
            [
                "FOR VALUES WITH (modulus 2, remainder 0)",
                "FOR VALUES WITH (modulus 2, remainder 1)",
            ],
            "day = 4",
        ),
    ],
)
def test_partition_strategy(check, partition_tree, strategy, bounds, predicate):
    hierarchy = partition_tree
    hierarchy[0]["partition_by"]["strategy"] = strategy
    for child, bound in zip(hierarchy[1:], bounds, strict=True):
        child["partition_parent"]["bounds"] = bound
    chosen = check("SELECT * FROM events WHERE " + predicate, {"relations": hierarchy})
    assert chosen["explain"][0]["Plan"]["Relation Name"] in {"events_0", "events_1"}


def test_overlapping_partitions(check, partition_tree):
    partition_tree[2]["partition_parent"]["bounds"] = partition_tree[1]["partition_parent"][
        "bounds"
    ]
    with pytest.raises(PlanError, match="overlap"):
        check("SELECT * FROM events", {"relations": partition_tree})


def test_source_spans_and_decisions(check, indexed_snapshot):
    source_sql = (
        "/* π */ SELECT a.id FROM orders AS a JOIN orders b ON a.id = b.id ORDER BY a.id LIMIT 2"
    )
    joined = check(source_sql, indexed_snapshot)
    assert all(e.get("group") for e in joined["trace"] if e["kind"] in ("path", "comparison"))
    assert any(e["kind"] == "comparison" and e["relations"] for e in joined["trace"])
    source = source_sql.encode()
    spans = {(s["kind"], source[s["start"] : s["end"]].decode()) for s in joined["source_spans"]}
    assert {
        ("relation", "orders AS a"),
        ("relation", "orders b"),
        ("join", "ON a.id = b.id"),
        ("order", "ORDER BY a.id"),
        ("limit", "LIMIT 2"),
    } <= spans


def test_observed_plans(major, stock, indexed_snapshot, check, cases):
    heap = stock.heap
    observed = plan(heap, version=major).to_dict()
    assert observed["origin"] == "observed" and observed["explain"] == heap
    cases.append({"request": {"explain": heap}, "result": observed})
    compared = check(QUERY, indexed_snapshot, explain=heap)
    assert compared["observed"] == heap
    line = "Seq Scan on orders  (cost=0.00..3.50 rows=5 width=4) (actual rows=3 loops=1)"
    imported = plan(line, version=major).to_dict()
    assert imported["explain"][0]["Plan"]["Actual Rows"] == 3
    assert imported["explain"][0]["Plan"]["Relation Name"] == "orders"
    cases.append({"request": {"explain": line}, "result": imported})


def test_text_explain_precision_and_quoted_identifiers(major, cases):
    text = (
        'Seq Scan on "odd.schema"."sales$2026 (cost=old)""!" "q/1"  '
        "(cost=12345.67..154327.45 rows=12345678 width=8) "
        "(actual time=12.345678..98.765432 rows=9007199254740993 loops=12345678)\n"
        "Planning Time: 23456.789 ms\nExecution Time: 34567.891 ms"
    )
    imported = plan(text, version=major)
    node = imported.root
    assert (node.schema, node.relation_name, node.alias) == (
        "odd.schema",
        'sales$2026 (cost=old)"!',
        "q/1",
    )
    assert (node.startup_cost, node.total_cost, node.plan_rows) == (
        12345.67,
        154327.45,
        12345678,
    )
    assert (node.properties["Actual Startup Time"], node.actual_total_time) == (
        12.345678,
        98.765432,
    )
    assert (node.actual_rows, node.actual_loops) == (9007199254740993, 12345678)
    assert (imported.explain.planning_time, imported.explain.execution_time) == (
        23456.789,
        34567.891,
    )
    cases.append({"request": {"explain": text}, "result": imported.to_dict()})
