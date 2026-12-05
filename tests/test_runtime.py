"""Independent requests, concurrent callers, and recovery after exceeding a quota."""

from concurrent.futures import ThreadPoolExecutor

import pytest

import pgwhatif


def check(major, name, rows):
    snapshot = pgwhatif.Snapshot(
        relations=[pgwhatif.Relation(name, [pgwhatif.Column("id", "integer")], rows=rows, pages=40)]
    )
    sql = f"SELECT id FROM {name} WHERE id = $1"
    idx = f"CREATE INDEX candidate ON public.{name} (id)"
    assert pgwhatif.describe_index(idx, version=major).table == name
    opts = {"snapshot": snapshot, "version": major}
    result = pgwhatif.plan(sql, hypothetical_indexes=[idx], **opts)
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
