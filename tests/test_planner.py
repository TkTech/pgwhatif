"""Compare each extracted engine with its unmodified PostgreSQL release."""

from __future__ import annotations

import copy
import json
from dataclasses import asdict

import pytest
from plan_compare import assert_almost_equal
from reference_db import (
    CAPTURE,
    DATA,
    GROUP_ACCOUNTS,
    JOIN_ACCOUNTS,
    LOOKUP,
    QUERIES,
    reference_relations,
    stock_explain,
    stock_server,
)

from pgwhatif import Column, Index, PlanError, Relation, Snapshot, describe_index, plan, versions


def test_plan_rounding():
    actual = {"Plans": [{"Total Cost": 2.65}]}
    assert_almost_equal(actual, {"Plans": [{"Total Cost": 2.64}]})
    with pytest.raises(AssertionError, match=r"Plans\[0\]\.Total Cost"):
        assert_almost_equal(actual, {"Plans": [{"Total Cost": 2.63}]})


@pytest.fixture
def recorded_plan(capture_query, majors):
    snapshot = Snapshot.from_json((capture_query.parent / "snapshot.json").read_bytes())
    if snapshot.version not in versions:
        pytest.fail(f"{capture_query.parent.name}/snapshot.json needs a supported PostgreSQL major")
    if snapshot.version not in majors:
        pytest.skip(f"Captured on PostgreSQL {snapshot.version}")
    options_path = capture_query.with_suffix(".options.json")
    options = json.loads(options_path.read_text()) if options_path.exists() else {}
    if not isinstance(options, dict) or options.keys() - {"mode", "parameter_types", "parameters"}:
        pytest.fail(f"Invalid plan options in {options_path}")
    [document] = json.loads(capture_query.with_suffix(".plan.json").read_text())
    return capture_query.read_text(), snapshot, options, document["Plan"]


def test_recorded_plan(recorded_plan):
    sql, snapshot, options, expected = recorded_plan
    assert_almost_equal(
        plan(sql, snapshot=snapshot, trace=False, **options).root.to_dict(), expected
    )


@pytest.fixture(scope="module")
def server(release):
    with stock_server(release) as sql:
        sql((DATA / "schema.sql").read_text())
        yield sql


@pytest.fixture(scope="module")
def relations(server):
    return reference_relations(server)


@pytest.fixture
def indexed_snapshot(relations):
    return {"relations": [copy.deepcopy(relations["orders"])]}


@pytest.fixture
def snapshot(relations):
    orders = copy.deepcopy(relations["orders"])
    del orders["indexes"]
    return {"relations": [orders]}


@pytest.fixture(scope="module")
def heap_plan(server):
    return stock_explain(server, LOOKUP, setup="DROP INDEX orders_id;")


def test_generic_plan_and_estimator(check, snapshot, heap_plan):
    baseline = check(LOOKUP, snapshot)
    assert_almost_equal(baseline["explain"][0]["Plan"], heap_plan[0]["Plan"])
    assert any(
        e.get("function") == "eqsel"
        and e["columns"]
        == [{"schema": "public", "table": "orders", "name": "id", "relation_number": 1}]
        for e in baseline["trace"]
    )


def test_hypothetical_index(check, snapshot, major, apply):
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
    proposed = copy.deepcopy(apply(snapshot, ddl))
    proposed["relations"][0]["indexes"][-1].update(pages=2, rows=100, tree_height=0)
    candidate = check(
        "SELECT status FROM orders WHERE id = $1 AND status = 1",
        proposed,
    )
    assert candidate["explain"][0]["Plan"]["Index Name"] == "candidate"
    assert candidate["explain"][0]["Plan"]["Node Type"] == "Index Only Scan"
    assert "candidate" not in str(check(LOOKUP, proposed)["explain"])


def test_partial_covering_index_matches_stock(server, snapshot, apply, check):
    ddl = "CREATE INDEX sample_orders ON public.orders(id) INCLUDE (status) WHERE id % 100 = 0"
    sql = "SELECT status FROM orders WHERE id = $1 AND id % 100 = 0"
    # The heap fixture has no indexes. Match it on stock inside a rolled-back transaction.
    setup = f"DROP INDEX orders_id; {ddl};"
    capture = server(f"BEGIN; {setup} {CAPTURE} ROLLBACK;")
    [measured] = next(
        r["indexes"] for r in map(json.loads, capture.splitlines()) if r["name"] == "orders"
    )
    scenario = apply(snapshot, ddl)
    [candidate] = scenario["relations"][0]["indexes"]
    candidate.update({key: measured[key] for key in ("rows", "pages", "tree_height")})
    expected = stock_explain(server, sql, setup=setup)[0]["Plan"]
    assert (
        expected["Node Type"] == "Index Only Scan" and expected["Index Name"] == candidate["name"]
    )
    assert_almost_equal(check(sql, scenario)["explain"][0]["Plan"], expected)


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


@pytest.mark.parametrize("name", QUERIES)
def test_plan_matches_stock(name, check, relations, server):
    sql = QUERIES[name]
    expected = stock_explain(server, sql)[0]["Plan"]
    assert_almost_equal(
        check(sql, {"relations": list(relations.values())})["explain"][0]["Plan"], expected
    )


@pytest.mark.parametrize("name", ("correlated/filter", "correlated/group"))
def test_inherited_statistics_do_not_apply_to_heap(name, relations, server, check):
    sql = QUERIES[name]
    table = relations["correlated"]
    plain = {**table, "extended_statistics": []}
    baseline = check(sql, {"relations": [plain]})["explain"][0]["Plan"]
    assert baseline["Plan Rows"] != stock_explain(server, sql)[0]["Plan"]["Plan Rows"]
    [stats] = table["extended_statistics"]
    inherited = {**table, "extended_statistics": [{**stats, "inherited": True}]}
    assert_almost_equal(check(sql, {"relations": [inherited]})["explain"][0]["Plan"], baseline)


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
        check(LOOKUP, snapshot)


@pytest.fixture
def billing_snapshot(relations):
    return {"relations": copy.deepcopy([relations["accounts"], relations["invoices"]])}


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


def test_foreign_key_join_estimate(check, billing_snapshot, server):
    # The two key columns are correlated. Only the FK tells the planner that each
    # invoice matches one account when both equality clauses apply together.
    del billing_snapshot["relations"][1]["foreign_keys"]
    reference = stock_explain(
        server, JOIN_ACCOUNTS, setup="ALTER TABLE invoices DROP CONSTRAINT account_fk;"
    )[0]["Plan"]
    assert reference["Plan Rows"] < stock_explain(server, JOIN_ACCOUNTS)[0]["Plan"]["Plan Rows"]
    assert_almost_equal(check(JOIN_ACCOUNTS, billing_snapshot)["explain"][0]["Plan"], reference)


def test_join_with_nondefault_cost(check, billing_snapshot, server):
    billing_snapshot["settings"] = {"seq_page_cost": "2"}
    reference = stock_explain(server, JOIN_ACCOUNTS, setup="SET LOCAL seq_page_cost = 2;")[0][
        "Plan"
    ]
    assert reference["Total Cost"] != stock_explain(server, JOIN_ACCOUNTS)[0]["Plan"]["Total Cost"]
    assert_almost_equal(check(JOIN_ACCOUNTS, billing_snapshot)["explain"][0]["Plan"], reference)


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


def test_missing_distribution_statistics(check, indexed_snapshot, server):
    sql = "SELECT id FROM orders WHERE status = 1"
    result = check(sql, indexed_snapshot, mode="custom")
    assert (
        result["explain"][0]["Plan"]["Plan Rows"]
        != stock_explain(server, sql)[0]["Plan"]["Plan Rows"]
    )
    assert any("histogram" in warning for warning in result["warnings"])


def test_custom_parameters(check, indexed_snapshot):
    bound = check(LOOKUP, indexed_snapshot, mode="custom", parameters=[42])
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
    nested = check(
        "SELECT (SELECT max(id) FROM orders), (SELECT min(id) FROM orders)", indexed_snapshot
    )
    assert len({e["query_block"] for e in nested["trace"] if e["kind"] == "relation"}) == 2
    source = source_sql.encode()
    spans = {(s["kind"], source[s["start"] : s["end"]].decode()) for s in joined["source_spans"]}
    assert {
        ("relation", "orders AS a"),
        ("relation", "orders b"),
        ("join", "ON a.id = b.id"),
        ("order", "ORDER BY a.id"),
        ("limit", "LIMIT 2"),
    } <= spans


def test_observed_plans(major, heap_plan, indexed_snapshot, check):
    heap = heap_plan
    observed = plan(heap, version=major).to_dict()
    assert observed["origin"] == "observed"
    assert observed["explain"] == heap
    compared = check(LOOKUP, indexed_snapshot, explain=heap)
    assert compared["observed"] == heap
    line = "Seq Scan on orders  (cost=0.00..3.50 rows=5 width=4) (actual rows=3 loops=1)"
    imported = plan(line, version=major).to_dict()
    assert imported["explain"][0]["Plan"]["Actual Rows"] == 3
    assert imported["explain"][0]["Plan"]["Relation Name"] == "orders"


@pytest.mark.usefixtures("run_request")
def test_text_explain_precision_and_quoted_identifiers(major):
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
