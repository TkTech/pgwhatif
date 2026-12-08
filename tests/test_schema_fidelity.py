"""Compare schema-sensitive rewrites with the same query on two stock schemas."""

import json
from dataclasses import dataclass

import pytest
from reference_db import CAPTURE, run_stock, stock_fields, stock_server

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
INHERITS_DDL = "CREATE TABLE probe (k int);\n\nCREATE TABLE leaf () INHERITS (probe);"
INHERITS_TABLES = [
    table({"name": "k"}),
    {**table({"name": "k"}), "name": "leaf", "inherits": ["probe"]},
]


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
                    "columns": ["k"],
                    "expressions": [{"position": 2, "expression": "abs(v)"}],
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
        "partition.*(key|expression)",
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
                    "columns": ["v"],
                    "opclasses": ["text_pattern_ops"],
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
        "opclass|operator class|partition.*key",
    ),
    SchemaCase(
        "inheritance",
        "k int",
        INHERITS_DDL,
        "SELECT * FROM probe",
        INHERITS_TABLES,
        "inherit",
    ),
    # Even with ONLY, relhassubclass changes the estimate for an empty parent.
    SchemaCase(
        "only-parent",
        "k int",
        INHERITS_DDL,
        "SELECT * FROM ONLY probe",
        INHERITS_TABLES,
        "inherit",
    ),
]


def create_sql(schema):
    return schema if "CREATE TABLE" in schema else f"CREATE TABLE probe ({schema});"


@pytest.fixture(scope="module")
def reference_schemas(release, major):
    supported = [case for case in CASES if major >= case.minimum_version]
    commands = []
    for case in supported:
        explain = f"EXPLAIN (VERBOSE, FORMAT JSON) {case.sql}"
        commands.extend(["BEGIN;", create_sql(case.plain), explain + ";", "ROLLBACK;"])
        if case.stock_rejects:
            # Only the expected generated_always SQLSTATE counts as stock refusing.
            command = f"""DO $$
                BEGIN
                    BEGIN
                        EXECUTE '{explain}';
                    EXCEPTION WHEN SQLSTATE '428C9' THEN RETURN;
                    END;
                    RAISE EXCEPTION 'Expected SQLSTATE 428C9 for {case.name}';
                END $$;"""
        else:
            command = explain + ";"
        commands.extend(["BEGIN;", create_sql(case.schema), command, "ROLLBACK;"])
    plans = iter(doc[0]["Plan"] for doc in stock_fields(run_stock(release, commands), "QUERY PLAN"))
    results = {c.name: (next(plans), None if c.stock_rejects else next(plans)) for c in supported}
    assert next(plans, None) is None
    return results


@pytest.mark.parametrize("case", CASES, ids=lambda case: case.name)
def test_schema_semantics(case, major, check, reference_schemas):
    if major < case.minimum_version:
        pytest.skip(f"PostgreSQL introduced this syntax in {case.minimum_version}")
    plain, rich = reference_schemas[case.name]
    assert (rich != plain) is case.affects_plan, "Stock control did not isolate the schema feature"
    if case.refusal:
        with pytest.raises(PlanError, match="(?i)" + case.refusal):
            check(case.sql, {"relations": case.relations})
    else:
        assert check(case.sql, {"relations": case.relations})["explain"][0]["Plan"] == rich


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
    return {
        **table({"name": "tenant"}),
        "name": "secured",
        "row_security": True,
        "policies": [
            {
                "name": "tenant_filter",
                "command": "select",
                "roles": ["app_reader"],
                "using": "tenant = 7",
            }
        ],
    }


RLS_REASON = r"(?i)row[- ](?:level )?security|\bRLS\b|polic(?:y|ies)"


def test_rls_uses_application_role(server, secured_table, check):
    sql = "SELECT * FROM secured"
    explain = "EXPLAIN (VERBOSE, FORMAT JSON) " + sql
    owner = json.loads(server(explain))[0]["Plan"]
    restricted = json.loads(server(explain, role="app_reader"))[0]["Plan"]
    assert "Filter" not in owner
    assert restricted["Filter"] == "(secured.tenant = 7)"
    for context in ({}, {"role": "app_reader"}):
        with pytest.raises(PlanError, match=RLS_REASON):
            check(sql, {"relations": [secured_table], **context})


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
        CREATE TABLE words (k text {collate});
        INSERT INTO words SELECT i::text FROM generate_series(1, 10000) AS i;
        CREATE INDEX sort_words ON words(k);
        VACUUM ANALYZE words;
    """,
        database=database,
    )
    rows = map(json.loads, server(CAPTURE, database=database).splitlines())
    row = next(row for row in rows if row["name"] == "words")
    ddl, pages = json.loads(
        server(
            """
        SELECT json_build_array(pg_get_indexdef('sort_words'::regclass),
               pg_relation_size('sort_words') / current_setting('block_size')::integer)
    """,
            database=database,
        )
    )
    row["indexes"] = [{"name": "sort_words", "definition": ddl, "pages": pages}]
    snapshot = {"relations": [row], "settings": {"enable_seqscan": "off"}}
    if column_collation:
        row["columns"][0]["collation"] = "C"
        sql = 'SELECT k FROM words ORDER BY k COLLATE "C" LIMIT 10'
    else:
        snapshot["database_collation"] = locale
        sql = "SELECT k FROM words WHERE k LIKE '123%'"
    stock = json.loads(
        server("SET enable_seqscan=off; EXPLAIN (VERBOSE, FORMAT JSON) " + sql, database=database)
    )[0]["Plan"]
    scan = stock["Plans"][0] if column_collation else stock
    assert scan["Node Type"] == "Index Only Scan" and scan["Index Name"] == "sort_words"
    assert "Index Cond" not in scan
    if not column_collation:
        with pytest.raises(PlanError, match="collation"):
            check(sql, snapshot)
        return
    actual = check(sql, snapshot)["explain"][0]["Plan"]
    assert actual["Node Type"] == stock["Node Type"]
    actual_scan = actual["Plans"][0]
    # Costs also reflect omitted histogram data. Check the access path and bounds.
    for key in ("Node Type", "Index Name", "Index Cond"):
        assert actual_scan.get(key) == scan.get(key)
