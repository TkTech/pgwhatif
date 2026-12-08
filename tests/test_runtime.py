"""Independent requests, concurrent callers, and recovery after exceeding a quota."""

from concurrent.futures import ThreadPoolExecutor

import pytest

import pgwhatif


def check(major, name, rows):
    snapshot = pgwhatif.Snapshot(
        version=major,
        relations=[
            pgwhatif.Relation(name, [pgwhatif.Column("id", "integer")], rows=rows, pages=40)
        ],
    )
    sql = f"SELECT id FROM {name} WHERE id = $1"
    idx = f"CREATE INDEX candidate ON public.{name} (id)"
    opts = {"snapshot": snapshot, "version": major}
    result = pgwhatif.plan(sql, snapshot=snapshot.apply(idx))
    assert result.origin == "simulated"
    assert "Execution Time" not in result.explain.properties
    assert pgwhatif.plan(result.explain, version=major).origin == "observed"
    estimate = pgwhatif.plan(f"SELECT * FROM {name}", **opts).root
    assert estimate.plan_rows == rows
    with pytest.raises(pgwhatif.PlanError, match="does not exist"):
        pgwhatif.plan(sql, version=major)


def test_concurrent_catalogs(majors):
    with ThreadPoolExecutor(max_workers=8) as pool:
        jobs = [pool.submit(check, majors[i % len(majors)], f"r{i}", 100 + i) for i in range(24)]
        for job in jobs:
            job.result()


def test_large_partition_request_recovers(majors, pytestconfig):
    if not pytestconfig.getoption("--large"):
        pytest.skip("requires --large")
    major = max(majors)
    # Reuse column metadata to avoid materializing a second copy in Python.
    columns = [pgwhatif.Column("n", "integer")]
    relations = [
        pgwhatif.Relation("events", columns, partition_by=pgwhatif.PartitionKey("range", ["n"]))
    ]
    relations.extend(
        pgwhatif.Relation(
            f"p{i}",
            columns,
            partition_parent=pgwhatif.PartitionParent(
                "events", f"FOR VALUES FROM ({i}) TO ({i + 1})"
            ),
        )
        for i in range(500_000)
    )
    try:
        result = pgwhatif.plan(
            "SELECT * FROM events WHERE n = 42",
            version=major,
            snapshot=pgwhatif.Snapshot(relations=relations),
        )
    except pgwhatif.PlanError as exc:
        assert "limit" in str(exc) or "128 MiB" in str(exc), str(exc)
    else:
        assert result.root.relation_name == "p42"
    assert pgwhatif.plan("SELECT 1", version=major).root.node_type == "Result"


@pytest.mark.parametrize(
    ("sql", "expected"),
    [
        (
            "WITH a AS (SELECT * FROM a), b AS (SELECT * FROM a) SELECT * FROM b",
            [{"name": "a"}],
        ),
        (
            "WITH RECURSIVE a AS (SELECT * FROM b), b AS (SELECT * FROM public.a) SELECT * FROM a",
            [{"name": "a", "schema": "public"}],
        ),
        ("SELECT * FROM (WITH t AS (SELECT 1) SELECT * FROM t) q, t", [{"name": "t"}]),
        ('WITH "X" AS (SELECT 1) SELECT * FROM x, "X"', [{"name": "x"}]),
        ("WITH t AS (SELECT 1) UPDATE t SET id = 1 FROM t src", [{"name": "t"}]),
        (
            "WITH t AS (DELETE FROM t RETURNING *) INSERT INTO t SELECT * FROM t",
            [{"name": "t"}, {"name": "t"}],
        ),
        ("SELECT * FROM t AS alias FOR UPDATE OF alias", [{"name": "t"}]),
    ],
)
def test_cte_reference_scope(major, sql, expected):
    assert pgwhatif._request({"sql": sql, "references_only": True}, major) == expected


def test_preparable_statement_gate(major):
    for query in ("CREATE TABLE t (id int)", "SELECT 1 INTO t UNION ALL SELECT 2"):
        for options in ({}, {"references_only": True}, {"source_only": True}):
            with pytest.raises(pgwhatif.PlanError, match="prepar"):
                pgwhatif._request({"sql": query, **options}, major)
    assert pgwhatif.plan("SELECT 1", version=major).root.node_type == "Result"
