"""Compare schema-sensitive rewrites with the same query on two stock schemas."""

import json
from dataclasses import dataclass
from pathlib import Path

import pytest
from plan_compare import assert_almost_equal
from reference_db import CAPTURE, stock_plan, stock_server

from pgwhatif import PlanError


@dataclass
class SchemaCase:
    name: str
    plain: str
    schema: str
    sql: str
    relations: list[dict]
    refusal: str | None = None
    affects_plan: bool = True
    minimum_version: int = 14
    stock_rejects: bool = False


def table(*columns, **metadata):
    return {
        # Fresh, unanalyzed heap, matching the reference database.
        "name": "probe",
        "rows": 0,
        "pages": 0,
        "catalog_pages": 0,
        "catalog_tuples": -1,
        "columns": [{"type": "integer", **c} for c in columns],
        **metadata,
    }


DEFAULT = table({"name": "k", "default_expr": "41"})
IDENTITY = table({"name": "k", "nullable": False, "identity": "always"})
STORED = table({"name": "k"}, {"name": "v", "generated": "stored", "generation_expr": "k + 1"})
VIRTUAL = table({"name": "k"}, {"name": "v", "generated": "virtual", "generation_expr": "k + 1"})
PARENT = table({"name": "k"}, {"name": "v"}, partition_by={"strategy": "range", "columns": ["k"]})
LEAF = {
    **table({"name": "k"}, {"name": "v"}),
    "name": "leaf",
    "partition_parent": {"name": "probe", "bounds": "FOR VALUES FROM (0) TO (10)"},
}
PARTITION = """
CREATE TABLE probe (k int, v int) PARTITION BY RANGE (k);

CREATE TABLE leaf PARTITION OF probe FOR VALUES FROM (0) TO (10);
"""
CHECK_DDL = PARTITION + "\n\nALTER TABLE leaf ADD CHECK (v >= 0)"
CHECK_QUERY = "SELECT * FROM probe WHERE k = 1 AND v < 0"


def hash_partition_ddl(keys):
    return f"""CREATE TABLE probe (k int, v int) PARTITION BY HASH ({keys});

CREATE TABLE leaf0 PARTITION OF probe FOR VALUES WITH (MODULUS 2, REMAINDER 0);

CREATE TABLE leaf1 PARTITION OF probe FOR VALUES WITH (MODULUS 2, REMAINDER 1);"""


def text_partition_ddl(key):
    return f"""CREATE TABLE probe (v text) PARTITION BY RANGE ({key});

CREATE TABLE first_leaf PARTITION OF probe FOR VALUES FROM (MINVALUE) TO ('m');

CREATE TABLE last_leaf PARTITION OF probe FOR VALUES FROM ('m') TO (MAXVALUE);"""


CASES = [
    SchemaCase(
        "default-insert",
        "k int",
        "k int DEFAULT 41",
        "INSERT INTO probe DEFAULT VALUES",
        [DEFAULT],
    ),
    SchemaCase(
        "omitted-default",
        "k int, v int",
        "k int DEFAULT 41, v int",
        "INSERT INTO probe(v) VALUES (7)",
        [table(*DEFAULT["columns"], {"name": "v"})],
    ),
    SchemaCase(
        "omitted-identity",
        "k int NOT NULL, v int",
        "k int GENERATED ALWAYS AS IDENTITY, v int",
        "INSERT INTO probe(v) VALUES (7)",
        [table(*IDENTITY["columns"], {"name": "v"})],
        "identity|sequence",
    ),
    SchemaCase(
        "default-update",
        "k int",
        "k int DEFAULT 41",
        "UPDATE probe SET k = DEFAULT",
        [DEFAULT],
    ),
    SchemaCase(
        "default-read",
        "k int",
        "k int DEFAULT 41",
        "SELECT k FROM probe",
        [DEFAULT],
        affects_plan=False,
    ),
    SchemaCase(
        "explicit-value",
        "k int",
        "k int DEFAULT 41",
        "INSERT INTO probe VALUES (7)",
        [DEFAULT],
        affects_plan=False,
    ),
    SchemaCase(
        "identity-default",
        "k int NOT NULL",
        "k int GENERATED ALWAYS AS IDENTITY",
        "INSERT INTO probe DEFAULT VALUES",
        [IDENTITY],
        "identity|sequence",
    ),
    SchemaCase(
        "identity-explicit",
        "k int NOT NULL",
        "k int GENERATED ALWAYS AS IDENTITY",
        "INSERT INTO probe VALUES (7)",
        [IDENTITY],
        "identity|generated",
        stock_rejects=True,
    ),
    SchemaCase(
        "stored-write",
        "k int, v int",
        "k int, v int GENERATED ALWAYS AS (k + 1) STORED",
        "UPDATE probe SET v = 7",
        [STORED],
        "generated",
        stock_rejects=True,
    ),
    SchemaCase(
        "stored-read",
        "k int, v int",
        "k int, v int GENERATED ALWAYS AS (k + 1) STORED",
        "SELECT v FROM probe WHERE v = 7",
        [STORED],
        affects_plan=False,
    ),
    SchemaCase(
        "virtual-read",
        "k int, v int",
        "k int, v int GENERATED ALWAYS AS (k + 1) VIRTUAL",
        "SELECT v FROM probe WHERE v = 7",
        [VIRTUAL],
        minimum_version=18,
    ),
    SchemaCase(
        "check-exclusion",
        PARTITION,
        CHECK_DDL + ";",
        CHECK_QUERY,
        [PARENT, {**LEAF, "checks": [{"expression": "v >= 0", "validated": True}]}],
    ),
    SchemaCase(
        "unvalidated-check",
        PARTITION,
        CHECK_DDL + " NOT VALID;",
        CHECK_QUERY,
        [PARENT, {**LEAF, "checks": [{"expression": "v >= 0", "validated": False}]}],
        affects_plan=False,
    ),
    SchemaCase(
        "partition-pruning",
        "k int, v int",
        PARTITION,
        "SELECT * FROM probe WHERE k = 20",
        [PARENT, LEAF],
    ),
    SchemaCase(
        "mixed-hash-key",
        hash_partition_ddl("k"),
        hash_partition_ddl("k, abs(v)"),
        "SELECT * FROM probe WHERE k = 7",
        [
            {
                **PARENT,
                "partition_by": {
                    "strategy": "hash",
                    "columns": [],
                    "definition": "HASH (k, abs(v))",
                },
            },
            *[
                {
                    **LEAF,
                    "name": f"leaf{i}",
                    "partition_parent": {
                        "name": "probe",
                        "bounds": f"FOR VALUES WITH (MODULUS 2, REMAINDER {i})",
                    },
                }
                for i in range(2)
            ],
        ],
    ),
    SchemaCase(
        "partition-opclass",
        text_partition_ddl("v"),
        text_partition_ddl("v text_pattern_ops"),
        "SELECT * FROM probe WHERE v < 'b'",
        [
            table(
                {"name": "v", "type": "text"},
                partition_by={
                    "strategy": "range",
                    "columns": [],
                    "definition": "RANGE (v text_pattern_ops)",
                },
            ),
            *[
                {
                    **table({"name": "v", "type": "text"}),
                    "name": name,
                    "partition_parent": {"name": "probe", "bounds": bounds},
                }
                for name, bounds in [
                    ("first_leaf", "FOR VALUES FROM (MINVALUE) TO ('m')"),
                    ("last_leaf", "FOR VALUES FROM ('m') TO (MAXVALUE)"),
                ]
            ],
        ],
    ),
]


def create_sql(schema):
    return schema if "CREATE TABLE" in schema else f"CREATE TABLE probe ({schema});"


@pytest.mark.parametrize("case", CASES, ids=lambda case: case.name)
def test_schema_semantics(case, major, check, server):
    if major < case.minimum_version:
        pytest.skip(f"PostgreSQL introduced this syntax in {case.minimum_version}")

    def explain(schema):
        # Each psql connection rolls back its own temporary schema, including on error.
        return json.loads(
            server(
                r"\set VERBOSITY verbose"
                + "\n"
                + f"BEGIN; {create_sql(schema)} EXPLAIN (VERBOSE, FORMAT JSON) {case.sql}; ROLLBACK;"
            )
        )[0]["Plan"]

    plain = explain(case.plain)
    if case.stock_rejects:
        with pytest.raises(AssertionError, match="428C9"):
            explain(case.schema)
        rich = None
    else:
        rich = explain(case.schema)
    assert (rich != plain) is case.affects_plan, "Stock control did not isolate the schema feature"
    if case.refusal:
        with pytest.raises(PlanError, match="(?i)" + case.refusal):
            check(case.sql, {"relations": case.relations})
    else:
        assert_almost_equal(
            check(case.sql, {"relations": case.relations})["explain"][0]["Plan"], rich
        )


@pytest.fixture(scope="module")
def server(release):
    with stock_server(release) as sql:
        yield sql


@pytest.fixture(scope="module")
def secured_table(server):
    server("""
        CREATE TABLE secured (tenant int);
        ALTER TABLE secured ENABLE ROW LEVEL SECURITY;
        CREATE ROLE app_reader LOGIN;
        GRANT SELECT ON secured TO app_reader;
        CREATE POLICY tenant_filter ON secured FOR SELECT TO app_reader USING (tenant = 7);
    """)


def test_rls_uses_application_role(server, secured_table):
    sql = "SELECT * FROM secured"
    explain = "EXPLAIN (VERBOSE, FORMAT JSON) " + sql
    owner = json.loads(server(explain))[0]["Plan"]
    restricted = json.loads(server(explain, role="app_reader"))[0]["Plan"]
    assert "Filter" not in owner
    assert restricted["Filter"] == "(secured.tenant = 7)"


@pytest.mark.parametrize(
    "column_collation", [True, False], ids=["column-collation", "database-collation"]
)
def test_collation_index_path(server, check, column_collation):
    database = "postgres"
    if not column_collation:
        # Use a libc UTF-8 locale actually installed on this runner. initdb --no-locale
        # makes the template database unsuitable as an oracle for non-C prefix matching.
        locale = server("""
            SELECT collcollate FROM pg_collation WHERE collprovider = 'c'
              AND collencoding = pg_char_to_encoding('UTF8') AND collcollate NOT IN ('C', 'POSIX')
            ORDER BY collcollate LIMIT 1
        """)
        if not locale:
            pytest.skip("stock server has no non-C libc UTF-8 locale")
        database = "locale_fidelity"
        quoted_locale = "'" + locale.replace("'", "''") + "'"
        server(f"CREATE DATABASE {database} TEMPLATE template0 LC_COLLATE {quoted_locale}")
    collate = 'COLLATE "C"' if column_collation else ""
    server(
        f"""
        CREATE EXTENSION pageinspect;
        CREATE TABLE words (k text {collate});
        INSERT INTO words SELECT i::text FROM generate_series(1, 10000) AS i;
        CREATE INDEX sort_words ON words(k);
        VACUUM ANALYZE words;
    """,
        database=database,
    )
    rows = map(json.loads, server(CAPTURE, database=database).splitlines())
    row = next(row for row in rows if row["name"] == "words")
    snapshot = {"relations": [row], "settings": {"enable_seqscan": "off"}}
    if column_collation:
        row["columns"][0]["collation"] = "C"
        sql = 'SELECT k FROM words ORDER BY k COLLATE "C" LIMIT 10'
    else:
        snapshot["database_collation"] = locale
        sql = "SELECT k FROM words WHERE k LIKE '123%'"
    stock = stock_plan(server, sql, settings=snapshot["settings"], database=database)
    scan = stock["Plans"][0] if column_collation else stock
    assert scan["Node Type"] == "Index Only Scan" and scan["Index Name"] == "sort_words"
    assert "Index Cond" not in scan
    if not column_collation:
        with pytest.raises(PlanError, match="collation"):
            check(sql, snapshot)
        # Initializing a merge join describes its keys without comparing any text.
        sql = """
            SELECT * FROM (VALUES ('a'::text), ('b')) l(k)
            FULL JOIN (VALUES ('a'::text), ('c')) r(k) USING (k)
        """
        settings = {"enable_hashjoin": "off"}
        expected = stock_plan(server, sql, settings=settings, database=database)
        assert expected["Node Type"] == "Merge Join"
        assert_almost_equal(
            check(sql, {"database_collation": locale, "settings": settings})["explain"][0]["Plan"],
            expected,
        )
        return
    actual = check(sql, snapshot)["explain"][0]["Plan"]
    assert actual["Node Type"] == stock["Node Type"]
    actual_scan = actual["Plans"][0]
    # Costs also reflect omitted histogram data. Check the access path and bounds.
    for key in ("Node Type", "Index Name", "Index Cond"):
        assert actual_scan.get(key) == scan.get(key)


INDEX_SCAN_SETTINGS = {"enable_seqscan": "off", "enable_bitmapscan": "off"}


def test_exclusion_constraint(server, apply, check):
    ddl = """
        CREATE TABLE public.bookings (
            slot int4range, active boolean,
            CONSTRAINT no_overlap EXCLUDE USING gist ((coalesce(slot, 'empty'::int4range)) WITH &&) INCLUDE (active)
                WHERE (active) DEFERRABLE INITIALLY DEFERRED
        )
    """
    server(ddl)
    snapshot = apply({"settings": INDEX_SCAN_SETTINGS}, ddl)
    select = "SELECT slot FROM bookings WHERE active AND coalesce(slot, 'empty'::int4range) && '[4,8)'::int4range"
    insert = "INSERT INTO bookings VALUES ('[2,5)', true) ON CONFLICT ON CONSTRAINT no_overlap"
    for sql, fields in [
        (select, ["Node Type", "Index Name", "Index Cond"]),
        (
            insert + " DO NOTHING",
            ["Node Type", "Conflict Resolution", "Conflict Arbiter Indexes"],
        ),
    ]:
        stock = stock_plan(server, sql, settings=INDEX_SCAN_SETTINGS)
        actual = check(sql, snapshot)["explain"][0]["Plan"]
        assert {k: actual[k] for k in fields} == {k: stock[k] for k in fields}
    update = insert + " DO UPDATE SET active = false"
    reason = "ON CONFLICT DO UPDATE not supported with exclusion constraints"
    with pytest.raises(AssertionError, match=reason):
        server("EXPLAIN " + update)
    with pytest.raises(PlanError, match=reason):
        check(update, snapshot)
    with pytest.raises(PlanError, match="constraint"):
        apply(snapshot, "DROP INDEX public.no_overlap")


def test_partition_exclusion(server, major, apply, check):
    tables = """
        CREATE TABLE public.slots (k int) PARTITION BY LIST(k);
        CREATE TABLE public.slots_one PARTITION OF public.slots FOR VALUES IN (1)
    """
    constraint = "ALTER TABLE public.slots ADD CONSTRAINT slots_excl EXCLUDE USING btree (k WITH =)"
    server(tables)
    base = apply({"settings": INDEX_SCAN_SETTINGS}, tables)
    if major < 17:
        with pytest.raises(AssertionError, match="exclusion constraints are not supported"):
            server(constraint)
        with pytest.raises(PlanError, match="exclusion constraints are not supported"):
            apply(base, constraint)
        return
    server(constraint)
    snapshot = apply(base, constraint)
    sql = "SELECT * FROM slots WHERE k = 1"
    stock = stock_plan(server, sql, settings=INDEX_SCAN_SETTINGS)
    actual = check(sql, snapshot)["explain"][0]["Plan"]
    assert actual["Index Name"] == stock["Index Name"]


def test_exclusion_range_constants(server, apply, check):
    ddl = """
        CREATE TABLE public.availability (
            days datemultirange, ids int8range,
            EXCLUDE USING gist (days WITH &&), EXCLUDE USING gist (ids WITH &&)
        )
    """
    server(ddl)
    snapshot = apply({"settings": INDEX_SCAN_SETTINGS}, ddl)
    for predicate in (
        "days && datemultirange(daterange(date '2025-01-01', date '2025-01-08'))",
        "ids && '(1,5]'::int8range",
    ):
        sql = "SELECT * FROM availability WHERE " + predicate
        stock = stock_plan(server, sql, settings=INDEX_SCAN_SETTINGS)
        actual = check(sql, snapshot)["explain"][0]["Plan"]
        assert actual["Index Name"] == stock["Index Name"]
        assert actual["Index Cond"] == stock["Index Cond"]


def test_unnamed_index_round_trip(server, apply, check):
    ddl = """
        CREATE TABLE public.ranges (k int4range, active boolean);
        ALTER TABLE public.ranges ADD EXCLUDE USING gist (
            (coalesce(k, 'empty'::int4range)) WITH &&
        ) INCLUDE (active) WITH (fillfactor = 70) WHERE (active)
    """
    server(ddl)
    snapshot = apply({}, ddl)
    name = server("SELECT conname FROM pg_constraint WHERE conrelid = 'ranges'::regclass")
    definition = server(
        f"SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = '{name}'"
    )
    (index,) = snapshot["relations"][0]["indexes"]
    assert index["name"] == name
    assert index["definition"] == f"ALTER TABLE public.ranges ADD CONSTRAINT {name} {definition}"
    sql = f"INSERT INTO ranges VALUES ('[1,4)', true) ON CONFLICT ON CONSTRAINT {name} DO NOTHING"
    stock = stock_plan(server, sql)
    assert (
        check(sql, snapshot)["explain"][0]["Plan"]["Conflict Arbiter Indexes"]
        == stock["Conflict Arbiter Indexes"]
    )


def test_partition_index_definition(server, apply, check):
    ddl = """
        CREATE TABLE public.sales (k int, qty int) PARTITION BY LIST(k);
        CREATE TABLE public.sale PARTITION OF public.sales FOR VALUES IN (1);
        CREATE INDEX ON public.sales(qty DESC) WITH (fillfactor=80) WHERE sales.qty > 0 AND sales.k < 5
    """
    server(ddl)
    snapshot = apply({"settings": INDEX_SCAN_SETTINGS}, ddl)
    (index,) = snapshot["relations"][1]["indexes"]
    assert index["definition"] == server(
        f"SELECT pg_get_indexdef('public.{index['name']}'::regclass)"
    )
    sql = "SELECT qty FROM sales WHERE k=1 AND qty > 0 ORDER BY qty DESC"
    stock = stock_plan(server, sql, settings=INDEX_SCAN_SETTINGS)
    assert check(sql, snapshot)["explain"][0]["Plan"]["Index Name"] == stock["Index Name"]


def test_exclusion_constraint_identity(server, apply):
    ddl = "CREATE TABLE public.named (k int CONSTRAINT named_k_excl CHECK (k > 0))"
    server(ddl)
    base = apply({}, ddl)
    conflict = "ALTER TABLE public.named ADD CONSTRAINT named_k_excl EXCLUDE USING btree (k WITH =)"
    with pytest.raises(AssertionError, match='constraint "named_k_excl".*already exists'):
        server(conflict)
    with pytest.raises(PlanError, match='constraint "named_k_excl".*already exists'):
        apply(base, conflict)
    automatic = "ALTER TABLE public.named ADD EXCLUDE USING btree (k WITH =)"
    server(automatic)
    name = server(
        "SELECT conname FROM pg_constraint WHERE conrelid='named'::regclass AND contype='x'"
    )
    (index,) = apply(base, automatic)["relations"][0]["indexes"]
    assert index["name"] == name


def test_partition_exclusion_arbiter(server, major, apply, check):
    if major < 17:
        pytest.skip("partitioned exclusion constraints require PostgreSQL 17")
    ddl = """
        CREATE TABLE public.arbiter_ranges (k int4range) PARTITION BY LIST(k);
        CREATE TABLE public.arbiter_ranges_child PARTITION OF public.arbiter_ranges DEFAULT
    """
    server(ddl)
    snapshot = apply({}, ddl)
    bad = "ALTER TABLE public.arbiter_ranges ADD EXCLUDE USING gist (k WITH &&, k WITH =)"
    with pytest.raises(AssertionError, match="non-equal operator"):
        server(bad)
    with pytest.raises(PlanError, match="non-equal operator"):
        apply(snapshot, bad)
    only = "ALTER TABLE ONLY public.arbiter_ranges ADD CONSTRAINT avail_excl EXCLUDE USING btree (k WITH =)"
    server(only)
    snapshot = apply(snapshot, only)
    assert snapshot["relations"][0]["indexes"][0]["valid"] is False
    sql = (
        "INSERT INTO arbiter_ranges DEFAULT VALUES ON CONFLICT ON CONSTRAINT avail_excl DO NOTHING"
    )
    with pytest.raises(AssertionError, match="no unique or exclusion constraint"):
        server("EXPLAIN " + sql)
    with pytest.raises(PlanError, match="no unique or exclusion constraint"):
        check(sql, snapshot)


def test_index_opclass_options_round_trip(server, apply, check):
    ddl = """
        CREATE TABLE public.docs (terms tsvector, seq integer);
        CREATE INDEX ON public.docs USING gist (terms tsvector_ops(siglen=256));
        CREATE INDEX ON public.docs USING brin (seq int4_bloom_ops(false_positive_rate=0.03))
    """
    server(ddl)
    snapshot = apply({}, ddl)
    for index in snapshot["relations"][0]["indexes"]:
        assert index["definition"] == server(
            f"SELECT pg_get_indexdef('public.{index['name']}'::regclass)"
        )
    check("SELECT * FROM docs WHERE seq = 1", snapshot)


def test_attaching_invalid_index_invalidates_parent(server, apply):
    tables = """
        CREATE TABLE public.samples (k int) PARTITION BY LIST(k);
        CREATE TABLE public.sample PARTITION OF public.samples FOR VALUES IN (1)
    """
    server(tables + "; INSERT INTO samples VALUES (1), (1)")
    with pytest.raises(AssertionError, match="could not create unique index"):
        server("CREATE UNIQUE INDEX CONCURRENTLY sample_key ON public.sample(k)")
    # Capture the definition and validity of the index left by the failed build.
    definition = server("SELECT pg_get_indexdef('sample_key'::regclass)")
    valid = server("SELECT indisvalid FROM pg_index WHERE indexrelid='sample_key'::regclass") == "t"
    base = apply({}, tables)
    parent, leaf = base["relations"]
    captured = {
        **base,
        "relations": [parent, {**leaf, "indexes": [{"definition": definition, "valid": valid}]}],
    }
    ddl = "CREATE UNIQUE INDEX samples_key ON public.samples(k)"
    server(ddl)
    result = apply(captured, ddl)
    expected = (
        server("SELECT indisvalid FROM pg_index WHERE indexrelid='samples_key'::regclass") == "t"
    )
    assert result["relations"][0]["indexes"][0]["valid"] == expected
    assert result["relations"][1]["indexes"][0]["parent_index"] == "samples_key"


def test_generated_constraint_names_survive_edits(server, apply):
    ddl = """
        CREATE TABLE public.grouping (id integer PRIMARY KEY);
        CREATE TABLE public.members (
            member_id int REFERENCES public.grouping(id),
            qty int CHECK (qty > 0 AND qty < 200), CHECK (qty <> member_id)
        )
    """
    server(ddl)
    snapshot = apply({}, ddl)
    names = server(
        "SELECT conname FROM pg_constraint WHERE conrelid='members'::regclass AND contype IN ('c', 'f') ORDER BY 1"
    ).splitlines()
    member = snapshot["relations"][1]
    assert sorted(c["name"] for c in member["checks"] + member["foreign_keys"]) == names
    for name in names:
        collide = (
            f"ALTER TABLE public.members ADD CONSTRAINT {name} EXCLUDE USING btree (qty WITH =)"
        )
        with pytest.raises(AssertionError, match="already exists"):
            server(collide)
        with pytest.raises(PlanError, match="already exists"):
            apply(snapshot, collide)


def test_inline_keys_follow_postgres_expansion(server, apply, check, major):
    nulls = "NULLS NOT DISTINCT" if major >= 15 else ""
    ddl = f"""
        CREATE TABLE public.inline_keys (
            id int PRIMARY KEY UNIQUE,
            label text COLLATE pg_catalog."C",
            payload integer,
            UNIQUE {nulls} (label) INCLUDE (payload) DEFERRABLE INITIALLY DEFERRED
        )
    """
    server(ddl)
    snapshot = apply({}, ddl)
    indexes = snapshot["relations"][0]["indexes"]
    expected = server(
        "SELECT 'ALTER TABLE public.inline_keys ADD CONSTRAINT ' || conname || ' ' || "
        "pg_get_constraintdef(oid) FROM pg_constraint "
        "WHERE conrelid='inline_keys'::regclass AND contype IN ('p','u') ORDER BY conname"
    ).splitlines()
    assert [idx["definition"] for idx in sorted(indexes, key=lambda idx: idx["name"])] == expected
    assert sorted(idx["columns"] for idx in indexes) == [["id"], ["label"]]
    sql = "INSERT INTO inline_keys(id) VALUES(1) ON CONFLICT (id) DO NOTHING"
    stock = stock_plan(server, sql)
    replay = check(sql, snapshot)["explain"][0]["Plan"]
    assert replay["Conflict Arbiter Indexes"] == stock["Conflict Arbiter Indexes"]


@pytest.mark.parametrize(
    "declaration,reason", [("k SETOF integer", "SETOF"), ("k void", "pseudo-type")]
)
def test_invalid_column_declarations(server, apply, declaration, reason):
    ddl = f"CREATE TABLE public.invalid_column ({declaration})"
    with pytest.raises(AssertionError, match=reason):
        server(ddl)
    with pytest.raises(PlanError, match=reason):
        apply({}, ddl)


def test_table_options_control_parallel_scans(server, apply, check):
    settings = {
        "max_parallel_workers_per_gather": "4",
        "min_parallel_table_scan_size": "0",
        "parallel_setup_cost": "0",
        "parallel_tuple_cost": "0",
    }
    for workers in (0, 2):
        name = f"work_{workers}"
        ddl = f"CREATE TABLE {name}(id integer) USING heap WITH (parallel_workers={workers}, fillfactor=80)"
        server(ddl)
        server(f"INSERT INTO {name} SELECT generate_series(1, 10000); ANALYZE {name}")
        options, rows, pages = json.loads(
            server(
                f"SELECT json_build_array(reloptions, reltuples, relpages) FROM pg_class WHERE oid='{name}'::regclass"
            )
        )
        scenario = apply({"settings": settings}, ddl)
        (table,) = scenario["relations"]
        assert table["access_method"] == "heap"
        assert table["reloptions"] == options
        sized = {**scenario, "relations": [{**table, "rows": rows, "pages": pages}]}
        sql = f"SELECT * FROM {name}"
        stock = stock_plan(server, sql, settings=settings)
        replay = check(sql, sized)["explain"][0]["Plan"]
        assert replay["Node Type"] == stock["Node Type"] == ("Gather" if workers else "Seq Scan")
        assert replay.get("Workers Planned", 0) == stock.get("Workers Planned", 0) == workers
    invalid = "CREATE TABLE bad_options (id int) WITH (parallel_workers=-2)"
    with pytest.raises(AssertionError, match="out of bounds"):
        server(invalid)
    with pytest.raises(PlanError, match="out of bounds"):
        apply({}, invalid)
    invalid_table = {
        "name": "bad_options",
        "columns": [{"name": "id", "type": "int"}],
        "reloptions": ["parallel_workers=-2"],
    }
    with pytest.raises(PlanError, match="out of bounds"):
        check("SELECT * FROM bad_options", {"relations": [invalid_table]})


def test_partitioned_access_method(server, apply, major):
    ddl = "CREATE TABLE method_root (id int) PARTITION BY RANGE (id) USING heap"
    if major < 17:
        with pytest.raises(AssertionError, match="access method"):
            server(ddl)
        with pytest.raises(PlanError, match="access method"):
            apply({}, ddl)
    else:
        server(ddl)
        expected = server(
            "SELECT amname FROM pg_class JOIN pg_am ON pg_am.oid = relam "
            "WHERE pg_class.oid='method_root'::regclass"
        )
        assert apply({}, ddl)["relations"][0]["access_method"] == expected


def test_partition_creation_uses_versioned_inheritance(server, apply):
    ddl = """
        CREATE TABLE public.identity_root (
            k int GENERATED ALWAYS AS IDENTITY,
            v int DEFAULT 3 CHECK (v > 0),
            doubled int GENERATED ALWAYS AS (v * 2) STORED,
            PRIMARY KEY (k)
        ) PARTITION BY RANGE (k);
        CREATE TABLE public.identity_leaf PARTITION OF public.identity_root
            (CONSTRAINT identity_root_v_check CHECK (v > 0)) FOR VALUES FROM (0) TO (10) WITH (parallel_workers=1)
    """
    server(ddl)
    root, leaf = apply({}, ddl)["relations"]
    assert root["columns"][0]["identity"] == "always"
    identity = server(
        "SELECT attidentity FROM pg_attribute "
        "WHERE attrelid='identity_leaf'::regclass AND attname='k'"
    )
    assert leaf["columns"][0].get("identity") == {"a": "always"}.get(identity)
    assert leaf["indexes"][0]["parent_index"] == root["indexes"][0]["name"]
    assert leaf["checks"][0]["name"] == server(
        "SELECT conname FROM pg_constraint WHERE conrelid='identity_leaf'::regclass AND contype='c'"
    )
    assert leaf["reloptions"] == ["parallel_workers=1"]


def test_like_and_implicit_fk_use_resolved_catalog(server, apply, check):
    ddl = """
        CREATE TABLE public.original (k int PRIMARY KEY, v int DEFAULT 3 CHECK (v > 0));
        CREATE TABLE public.duplicate (
            prefix bigint, LIKE public.original INCLUDING DEFAULTS INCLUDING CONSTRAINTS INCLUDING INDEXES
        );
        CREATE TABLE public.referencing (k smallint REFERENCES public.duplicate)
    """
    server(ddl)
    snapshot = apply({}, ddl)
    original, duplicate, referencing = snapshot["relations"]
    assert duplicate["indexes"][0]["name"] != original["indexes"][0]["name"]
    fk = referencing["foreign_keys"][0]
    assert fk["ref_index"] == server(
        "SELECT conindid::regclass::text FROM pg_constraint WHERE conrelid='referencing'::regclass"
    )
    assert fk["ref_columns"] == ["k"]
    sql = "INSERT INTO duplicate(k) VALUES(1)"
    assert (
        check(sql, snapshot)["explain"][0]["Plan"]["Plans"][0]["Output"]
        == stock_plan(server, sql)["Plans"][0]["Output"]
    )


def test_partition_expression_survives_snapshot_round_trip(server, apply, check):
    ddl = """
        CREATE TABLE public.labels (v text) PARTITION BY LIST (lower(v) COLLATE "C");
        CREATE TABLE public.labels_a PARTITION OF public.labels FOR VALUES IN ('a');
        CREATE TABLE public.labels_rest PARTITION OF public.labels DEFAULT
    """
    server(ddl)
    snapshot = apply({}, ddl)
    assert snapshot["relations"][0]["partition_by"]["definition"] == server(
        "SELECT pg_get_partkeydef('labels'::regclass)"
    )
    sql = """SELECT v FROM labels WHERE lower(v) COLLATE "C" = 'a'"""
    expected = stock_plan(server, sql)
    assert check(sql, snapshot)["explain"][0]["Plan"]["Relation Name"] == expected["Relation Name"]


def test_alter_primary_key_sets_nullability(server, apply):
    ddl = "CREATE TABLE public.nullable_key(k int); ALTER TABLE public.nullable_key ADD PRIMARY KEY(k)"
    server(ddl)
    table = apply({}, ddl)["relations"][0]
    assert table["columns"][0]["nullable"] is False
    assert table["indexes"][0]["name"] == server(
        "SELECT conname FROM pg_constraint WHERE conrelid='nullable_key'::regclass AND contype='p'"
    )


def test_implicit_sequences_survive_replay(server, apply, check):
    invalid = "CREATE TABLE bad_identity (k text GENERATED ALWAYS AS IDENTITY)"
    with pytest.raises(AssertionError, match="identity column type"):
        server(invalid)
    with pytest.raises(PlanError, match="identity column type"):
        apply({}, invalid)
    ddl = "CREATE TABLE public.counters (k int GENERATED ALWAYS AS IDENTITY, v serial)"
    server(ddl)
    snapshot = apply({}, ddl)
    sql = "INSERT INTO counters DEFAULT VALUES"
    expected = stock_plan(server, sql)
    assert_almost_equal(check(sql, snapshot)["explain"][0]["Plan"], expected)
    with pytest.raises(PlanError, match="already exists"):
        apply(snapshot, "CREATE TABLE public.counters_k_seq (v int)")


@pytest.mark.parametrize(
    "local_key", [True, False], ids=["leaf-primary-key", "inherited-primary-key"]
)
def test_partition_primary_key_nullability(server, apply, check, local_key):
    parent = "CREATE TABLE public.p(k int) PARTITION BY RANGE(k)"
    clause = "PRIMARY KEY (k)" if local_key else "k NOT NULL"
    leaf = f"CREATE TABLE public.leaf PARTITION OF public.p ({clause}) FOR VALUES FROM (0) TO (10)"
    ddl = f"{parent}; {leaf};"
    snapshot = apply({}, ddl)
    if not local_key:
        alter = "ALTER TABLE public.p ADD PRIMARY KEY(k)"
        snapshot = apply(snapshot, alter)
        ddl += alter + ";"
    query = "INSERT INTO leaf VALUES (1) ON CONFLICT (k) DO NOTHING"
    stock = json.loads(server(f"BEGIN; {ddl} EXPLAIN (VERBOSE, FORMAT JSON) {query}; ROLLBACK;"))[
        0
    ]["Plan"]
    assert snapshot["relations"][1]["columns"][0]["nullable"] is False
    assert (
        check(query, snapshot)["explain"][0]["Plan"]["Conflict Arbiter Indexes"]
        == stock["Conflict Arbiter Indexes"]
    )


def test_like_including_identity(apply):
    copy = "CREATE TABLE public.copy (LIKE public.source INCLUDING IDENTITY)"
    with pytest.raises(PlanError, match="statement 2.*INCLUDING IDENTITY.*sequence options"):
        apply({}, f"CREATE TABLE public.source(k int GENERATED ALWAYS AS IDENTITY); {copy}")
    copied = apply({}, f"CREATE TABLE public.source(k int); {copy}")["relations"][1]
    assert [column["name"] for column in copied["columns"]] == ["k"]


def test_session_namespace_and_timezone(server, apply, check):
    ddl = """
        CREATE TABLE public.tz_events (t timestamptz) PARTITION BY RANGE (t);
        CREATE TABLE public.tz_early PARTITION OF public.tz_events
            FOR VALUES FROM (MINVALUE) TO ('2026-05-01 03:00+00');
        CREATE TABLE public.tz_late PARTITION OF public.tz_events
            FOR VALUES FROM ('2026-05-01 03:00+00') TO (MAXVALUE);
    """
    server(ddl)
    snapshot = apply({}, ddl)
    query = "SELECT * FROM tz_events WHERE t = '2026-05-01 01:00'"
    for zone, leaf in [("UTC", "tz_early"), ("America/New_York", "tz_late"), ("2.5", "tz_early")]:
        settings = {"TimeZone": zone}
        expected = stock_plan(server, query, settings=settings)
        actual = check(query, {**snapshot, "settings": settings})["explain"][0]["Plan"]
        assert actual["Relation Name"] == expected["Relation Name"] == leaf
    with pytest.raises(PlanError, match="session's TimeZone"):
        check(query, {**snapshot, "require_session_timezone": True})

    server("CREATE ROLE reviewer LOGIN; CREATE SCHEMA reviewer AUTHORIZATION postgres")
    ddl = "CREATE TABLE public.visible (id int); CREATE TABLE reviewer.visible (id int)"
    server(ddl + "; GRANT SELECT ON reviewer.visible, public.visible TO reviewer")
    snapshot = apply({}, ddl)
    query = "SELECT * FROM visible"
    raw = {**snapshot, "settings": {"search_path": '"$user", public'}}
    with pytest.raises(PlanError, match="resolved search_path"):
        check(query, raw)
    for schema in ["public", "reviewer"]:
        if schema == "reviewer":
            server("GRANT USAGE ON SCHEMA reviewer TO reviewer")
        path = json.loads(server("SELECT to_json(current_schemas(false))", role="reviewer"))
        expected = json.loads(server("EXPLAIN (VERBOSE, FORMAT JSON) " + query, role="reviewer"))
        assert (
            check(query, {**raw, "search_path": path})["explain"][0]["Plan"]["Schema"]
            == expected[0]["Plan"]["Schema"]
            == schema
        )
    with pytest.raises(PlanError, match="does not exist"):
        check(query, {**raw, "search_path": []})


def test_tablespace_costs(server, apply, check):
    ddl = "CREATE TABLE priced_heap (k integer)"
    server(ddl + "; INSERT INTO priced_heap SELECT generate_series(1,10000); ANALYZE priced_heap")
    rows, pages = json.loads(
        server(
            "SELECT json_build_array(reltuples, relpages) FROM pg_class WHERE oid='priced_heap'::regclass"
        )
    )
    snapshot = apply({}, ddl)
    snapshot["relations"][0].update(rows=rows, pages=pages)
    query = "SELECT * FROM priced_heap"
    expected = json.loads(
        server(
            "BEGIN; ALTER TABLESPACE pg_default SET (seq_page_cost=7); EXPLAIN (FORMAT JSON) "
            + query
            + "; ROLLBACK"
        )
    )
    cost = {"Total Cost": expected[0]["Plan"]["Total Cost"]}
    options = ["seq_page_cost=7"]
    for catalog in (
        {**snapshot, "tablespace_options": options},
        {**snapshot, "relations": [{**snapshot["relations"][0], "tablespace_options": options}]},
    ):
        actual = check(query, catalog)["explain"][0]["Plan"]
        assert_almost_equal({"Total Cost": actual["Total Cost"]}, cost)


def test_observed_aggregate_formats(server, major):
    from pgwhatif import plan

    sql = "SELECT k % 2, count(*) FROM generate_series(1, 10) AS s(k) GROUP BY k % 2 ORDER BY count(*), (k % 2)"
    text = plan(server("EXPLAIN " + sql), version=major).root
    structured = plan(json.loads(server("EXPLAIN (FORMAT JSON) " + sql)), version=major).root
    assert text.properties["Sort Key"] == structured.properties["Sort Key"]
    assert text.children[0].node_type == structured.children[0].node_type
    for key in ("Strategy", "Group Key", "Partial Mode"):
        assert text.children[0].properties[key] == structured.children[0].properties[key]


@pytest.mark.parametrize("method", ["hashjoin", "mergejoin", "nestloop"])
def test_observed_join_formats(server, major, method):
    from pgwhatif import plan

    sql = "SELECT * FROM join_l l LEFT JOIN join_r r ON l.i=r.i"
    setup = "BEGIN; CREATE TABLE join_l(i int); CREATE TABLE join_r(i int); " + "".join(
        f"SET LOCAL enable_{other}=off; "
        for other in ("hashjoin", "mergejoin", "nestloop")
        if other != method
    )
    text = plan(server(setup + "EXPLAIN " + sql + "; ROLLBACK"), version=major).root
    stock = plan(
        json.loads(server(setup + "EXPLAIN (FORMAT JSON) " + sql + "; ROLLBACK")), version=major
    ).root
    assert (text.node_type, text.join_type) == (stock.node_type, stock.join_type)


def test_date_partition_startup_and_session_inputs(server, apply, check):
    ddl = """
        CREATE TABLE dated (d date, id int) PARTITION BY RANGE (d);
        CREATE TABLE historical PARTITION OF dated FOR VALUES FROM ('1990-01-01') TO ('2000-04-01');
        CREATE TABLE recent PARTITION OF dated FOR VALUES FROM ('2000-04-01') TO (MAXVALUE);
    """
    server(ddl)
    snapshot = apply({"require_session_timezone": True, "require_session_datestyle": True}, ddl)
    for relation in snapshot["relations"]:
        relation.update(rows=0, pages=0, catalog_pages=0, catalog_tuples=-1)
    snapshot["as_of_unix_ms"] = int(server("SELECT (extract(epoch FROM now()) * 1000)::bigint"))
    query = "SELECT * FROM dated WHERE d = '03/04/2000'"
    for style in [None, "ISO", "DEFAULT"]:
        snapshot["settings"] = {} if style is None else {"DateStyle": style}
        with pytest.raises(PlanError, match="DateStyle"):
            check(query, snapshot)
    for style, leaf in [("ISO, MDY", "historical"), ("ISO, DMY", "recent")]:
        settings = snapshot["settings"] = {"DateStyle": style}
        expected = stock_plan(server, query, settings=settings)
        assert expected["Relation Name"] == leaf
        assert_almost_equal(check(query, snapshot)["explain"][0]["Plan"], expected)
    settings = snapshot["settings"] = {"TimeZone": "UTC"}
    query = "SELECT * FROM dated WHERE d = CURRENT_DATE"
    expected = stock_plan(server, query, settings=settings)
    assert expected["Subplans Removed"] == 1
    assert_almost_equal(check(query, snapshot)["explain"][0]["Plan"], expected)

    query = "SELECT * FROM dated WHERE d = least(CURRENT_DATE, DATE '1900-01-01')"
    expected = stock_plan(server, query, settings=settings)
    assert expected["Subplans Removed"] == 2
    assert_almost_equal(check(query, snapshot)["explain"][0]["Plan"], expected)

    ddl = "CREATE INDEX dated_by_id ON public.dated(id)"
    server(ddl)
    snapshot = apply(snapshot, ddl)
    settings = snapshot["settings"] = {**settings, "enable_seqscan": "off", "enable_sort": "off"}
    query = "SELECT * FROM dated WHERE d >= CURRENT_DATE ORDER BY id"
    expected = stock_plan(server, query, settings=settings)
    actual = check(query, snapshot)["explain"][0]["Plan"]
    assert expected["Node Type"] == actual["Node Type"] == "Merge Append"
    assert expected["Subplans Removed"] == actual["Subplans Removed"] == 1
    assert [c["Relation Name"] for c in actual["Plans"]] == [
        c["Relation Name"] for c in expected["Plans"]
    ]
    generic = check(query.replace("CURRENT_DATE", "$1"), snapshot, mode="generic")["explain"][0][
        "Plan"
    ]
    assert len(generic["Plans"]) == 2


@pytest.mark.parametrize(
    ("column_type", "bound", "value", "setting", "sessions"),
    [
        ("text", "'2'", "DATE '2026-01-12'::text", "DateStyle", ["ISO, MDY", "SQL, DMY"]),
        (
            "timestamptz",
            "'2026-01-12 12:00+00'",
            "'2026-01-12 08:00 CST'",
            "TimeZone",
            ["UTC", "Asia/Shanghai"],
        ),
        (
            "timestamptz",
            "'2026-01-12 12:00+00'",
            "'2026-01-12 08:00 CST'",
            "timezone_abbreviations",
            ["Default", "Australia"],
        ),
        (
            "timestamptz",
            "'2026-01-12 04:00+00'",
            "'2026-01-12 08:00 IST'",
            "timezone_abbreviations",
            ["Default", "India"],
        ),
    ],
)
def test_missing_session_input(
    request, server, major, apply, check, column_type, bound, value, setting, sessions
):
    ddl = f"""
        CREATE TABLE session_events(k {column_type}) PARTITION BY RANGE (k);
        CREATE TABLE session_before PARTITION OF session_events FOR VALUES FROM (MINVALUE) TO ({bound});
        CREATE TABLE session_after PARTITION OF session_events FOR VALUES FROM ({bound}) TO (MAXVALUE);
    """
    server(ddl)
    request.addfinalizer(lambda: server("DROP TABLE session_events"))
    snapshot = apply({}, ddl)
    snapshot.update(require_session_datestyle=True, require_session_timezone=True)
    sql = f"SELECT * FROM session_events WHERE k = {value}"
    settings = {"TimeZone": "UTC", "timezone_abbreviations": "Default", "DateStyle": "ISO, MDY"}

    # A stable date-to-text cast can leave a one-child Append after startup pruning.
    def leaf(plan):
        while "Plans" in plan:
            (plan,) = plan["Plans"]
        return plan["Relation Name"]

    leaves = set()
    for session in sessions:
        snapshot["settings"] = {**settings, setting: session}
        expected = leaf(stock_plan(server, sql, settings=snapshot["settings"]))
        assert leaf(check(sql, snapshot)["explain"][0]["Plan"]) == expected
        leaves.add(expected)
    del snapshot["settings"][setting]
    if setting == "TimeZone" and major < 18:
        # Before PG18 abbreviation lookup consults only timezone_abbreviations.
        assert leaves == {leaf(check(sql, snapshot)["explain"][0]["Plan"])}
    else:
        assert leaves == {"session_before", "session_after"}
        with pytest.raises(PlanError, match=setting):
            check(sql, snapshot)
    if setting == "DateStyle":
        for partial in ("DMY", "SQL"):
            snapshot["settings"][setting] = partial
            with pytest.raises(PlanError, match=setting):
                check(sql, snapshot)


def test_datetime_literals_with_missing_session_zone(server, check):
    query = (
        "SELECT DATE '2026-06-01', TIMESTAMP '2026-01-12 08:00', TIMESTAMPTZ '2026-03-01 08:00-08'"
    )
    snapshot = {"require_session_timezone": True, "require_session_datestyle": True}
    assert_almost_equal(
        check(query, snapshot)["explain"][0]["Plan"],
        stock_plan(server, query, settings={"TimeZone": "UTC"}),
    )
    query = """
        SELECT TIMESTAMPTZ '2026-03-01 08:00 PST', TIMESTAMPTZ '2026-07-01 08:00 CEST',
               TIMESTAMPTZ '2012-01-01 08:00 MSK'
    """
    settings = snapshot["settings"] = {"TimeZone": "UTC", "timezone_abbreviations": "Default"}
    assert_almost_equal(
        check(query, snapshot)["explain"][0]["Plan"], stock_plan(server, query, settings=settings)
    )
    snapshot["settings"] = {**settings, "timezone_abbreviations": "custom"}
    with pytest.raises(PlanError, match="set custom is not included"):
        check(query, snapshot)


def test_text_explain_grouping_sets(server, run_request):
    query = (
        "SELECT a,b,count(*) FROM (VALUES (1,2),(2,1)) t(a,b) GROUP BY GROUPING SETS ((a),(b),())"
    )
    for hashagg in ["on", "off"]:
        settings = {"enable_hashagg": hashagg}
        expected = stock_plan(server, query, settings=settings)["Grouping Sets"]
        text = server("SET enable_hashagg = " + hashagg + "; EXPLAIN (VERBOSE) " + query)
        actual = run_request({"explain": text})["explain"][0]["Plan"]
        assert actual["Grouping Sets"] == expected


def test_index_predicate_keeps_ddl_session_date(server, apply, check):
    ddl = """
        CREATE TABLE cutoffs(d date);
        CREATE INDEX early_cutoffs ON public.cutoffs(d) WHERE d < '03/04/2000'
    """
    server("SET DateStyle TO 'SQL, MDY';" + ddl)
    snapshot = apply({"settings": {"DateStyle": "SQL, MDY"}}, ddl)
    settings = snapshot["settings"] = {"DateStyle": "ISO, DMY", "enable_seqscan": "off"}
    query = "SELECT d FROM cutoffs WHERE d = DATE '2000-03-20'"
    expected = stock_plan(server, query, settings=settings)
    assert expected["Node Type"] == "Seq Scan"
    assert check(query, snapshot)["explain"][0]["Plan"]["Node Type"] == expected["Node Type"]


REPLAY_SQL = Path(__file__).parent / "data" / "replay"


@pytest.fixture(scope="module")
def replay_schema(server):
    ddl = (REPLAY_SQL / "schema.sql").read_text()
    server("CREATE SCHEMA alternate;" + ddl)
    return ddl


@pytest.mark.parametrize(
    "query_file",
    sorted(set(REPLAY_SQL.rglob("*.sql")) - {REPLAY_SQL / "schema.sql"}),
    ids=lambda path: path.stem,
)
def test_sql_replay(query_file, replay_schema, server, major, apply, check):
    generic = query_file.stem.startswith("generic_")
    if query_file.parent != REPLAY_SQL:
        minimum = int(query_file.parent.name.removeprefix("pg"))
        if major < minimum:
            pytest.skip(f"requires PostgreSQL {minimum} or later")
    query = query_file.read_text()
    scenarios = json.loads((REPLAY_SQL / "settings.json").read_text())
    settings = scenarios.get(query_file.stem, {"TimeZone": "UTC"})
    snapshot = apply({}, replay_schema)
    for relation in snapshot["relations"]:
        relation.update(rows=0, pages=0, catalog_pages=0, catalog_tuples=-1)
    snapshot.update(
        require_session_intervalstyle=True,
        require_session_timezone=True,
        as_of_unix_ms=int(server("SELECT (extract(epoch FROM now()) * 1000)::bigint")),
    )
    # An array varies one session setting. Stock decides whether omitting it
    # leaves a single answer on this PostgreSQL major.
    varying = [key for key, value in settings.items() if isinstance(value, list)]
    if not varying:
        assert_almost_equal(
            check(query, {**snapshot, "settings": settings})["explain"][0]["Plan"],
            stock_plan(server, query, settings=settings, generic=generic),
        )
        return
    (key,) = varying
    known = settings.copy()
    answers = []
    for value in settings[key]:
        known[key] = value
        expected = stock_plan(server, query, settings=known)
        assert_almost_equal(
            check(query, {**snapshot, "settings": known})["explain"][0]["Plan"], expected
        )
        answers.append(expected)
    del known[key]
    if all(plan == answers[0] for plan in answers):
        assert_almost_equal(
            check(query, {**snapshot, "settings": known})["explain"][0]["Plan"], answers[0]
        )
    else:
        with pytest.raises(PlanError, match=key):
            check(query, {**snapshot, "settings": known})
