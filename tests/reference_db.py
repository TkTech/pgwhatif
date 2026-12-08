"""Capture reference plans and statistics from an unmodified PostgreSQL release."""

import json
import os
import re
import shutil
import subprocess
import tempfile
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path

from provenance import build_directory

DDL = """
CREATE TABLE orders (
    id integer NOT NULL,
    status integer NOT NULL
);

INSERT INTO orders
SELECT i, CASE WHEN i % 100 = 0 THEN 1 ELSE 0 END
FROM generate_series(1, 10000) AS i;

VACUUM ANALYZE orders;

CREATE TABLE accounts (
    region integer NOT NULL,
    account varchar(8) NOT NULL,
    label text,
    PRIMARY KEY (region, account)
);

CREATE TABLE invoices (
    region integer NOT NULL,
    account varchar(8) NOT NULL,
    memo text,
    CONSTRAINT account_fk FOREIGN KEY (region, account) REFERENCES accounts
);

INSERT INTO accounts SELECT i, i::text, i::text FROM generate_series(1, 256) AS i;

INSERT INTO invoices
SELECT region, account, CASE WHEN invoice % 4 <> 0 THEN 'paid' END
FROM accounts CROSS JOIN generate_series(1, 8) AS invoice;

VACUUM ANALYZE accounts;

VACUUM ANALYZE invoices;

CREATE TABLE correlated (a integer, b integer);

INSERT INTO correlated SELECT i % 100, i % 100 FROM generate_series(1, 10000) AS i;

CREATE STATISTICS correlated_stats (dependencies, ndistinct) ON a, b FROM correlated;

VACUUM ANALYZE correlated;

SET plan_cache_mode = force_generic_plan;

PREPARE lookup(integer) AS SELECT id FROM orders WHERE id = $1;
"""

# These plans exercise planner services that also exist in the backend executor.
# Stock EXPLAIN plans the write statements without applying them to the fixture.
REFERENCE_QUERIES = (
    "SELECT DISTINCT id FROM orders",
    "SELECT bit_length(id::text) FROM orders",
    "SELECT id FROM orders WHERE id IS NULL",
    "SELECT 'e913eb08-b350-4c01-8dbc-e75960cd0041'::uuid",
    "SELECT 123.456::numeric = 123.456::numeric, 0.1::numeric + 0.2::numeric",
    """SELECT 'alpha'::text COLLATE "C" < 'beta', DATE '2020-01-01' < TIMESTAMP '2021-01-01'""",
    "SELECT row_number() OVER (ORDER BY id) FROM orders",
    "SELECT * FROM generate_series(1, 3)",
    "SELECT make_interval(secs => id, days => 2), make_interval(mins => 3) FROM orders",
    """SELECT * FROM jsonb_to_recordset('[{"id": 1}]'::jsonb) AS r(id integer, label text)""",
    """SELECT key, value FROM jsonb_each_text('{"order": 42}'::jsonb)""",
    "SELECT * FROM unnest(ARRAY[1, 2, 3], ARRAY['one', 'two'])",
    "SELECT (id::text::varchar(8))::varchar(16), 'alphabet'::varchar(3) FROM orders",
    "SELECT id FROM orders TABLESAMPLE SYSTEM (10)",
    "SELECT (SELECT b.id FROM orders b WHERE b.id = a.id LIMIT 1) FROM orders a",
    "UPDATE orders SET status = 4 WHERE id = 7",
    "DELETE FROM orders WHERE id = 7",
    "INSERT INTO orders (id, status) VALUES (3, 1)",
)
BULK_INSERT = "INSERT INTO orders (id, status) SELECT * FROM unnest($1::int[], $2::int[])"
GROUP_ACCOUNTS = "SELECT region, account, label, count(*) FROM accounts GROUP BY region, account"
GROUP_REDUNDANT = GROUP_ACCOUNTS + ", label"
JOIN_ACCOUNTS = """
SELECT invoices.memo FROM invoices
JOIN accounts USING (region, account)
""".strip()
NULL_MEMOS = JOIN_ACCOUNTS + " WHERE invoices.memo IS NULL"
CORRELATED_QUERIES = (
    "SELECT * FROM correlated WHERE a = 17 AND b = 17",
    "SELECT a, b, count(*) FROM correlated GROUP BY a, b",
)

# Compute the portable snapshot in the reference backend. Only scalar pg_stats
# fields leave it. The skewed status column tests the consequence of that policy.
CAPTURE = """
SELECT json_build_object(
    'name', c.relname,
    'rows', c.reltuples,
    'pages', pg_relation_size(c.oid) / current_setting('block_size')::integer,
    'catalog_tuples', c.reltuples,
    'catalog_pages', c.relpages,
    'all_visible_pages', c.relallvisible,
    'columns', (
        SELECT json_agg(
            json_build_object(
                'name', a.attname,
                'type', format_type(a.atttypid, a.atttypmod),
                'nullable', NOT a.attnotnull,
                'n_distinct', s.n_distinct,
                'null_frac', s.null_frac,
                'avg_width', s.avg_width,
                'correlation', s.correlation
            ) ORDER BY a.attnum
        )
        FROM pg_attribute AS a
        LEFT JOIN pg_stats AS s ON s.schemaname = n.nspname AND s.tablename = c.relname
            AND s.attname = a.attname AND NOT s.inherited
        WHERE a.attrelid = c.oid AND a.attnum > 0 AND NOT a.attisdropped
    )
) AS snapshot
FROM pg_class AS c
JOIN pg_namespace AS n ON n.oid = c.relnamespace
WHERE n.nspname = 'public' AND c.relkind = 'r'
ORDER BY c.relname;
"""


@dataclass
class Reference:
    relations: dict[str, dict]
    account_index_pages: int
    expensive_join: list
    unconstrained_join: list
    index_pages: int
    heap: list
    indexed: list
    skewed: list
    plans: dict[str, list]


@contextmanager
def stock_cluster(release: str):
    """Provide an isolated stock cluster, including inside the root-run wheel builds."""
    build = build_directory(release)
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
        data = Path(tmp) / "data"
        shutil.copytree(build / "template", data)
        credentials = {}
        if os.geteuid() == 0:
            # cibuildwheel installs and tests as root in manylinux. Hand only this
            # disposable data directory to the user who built the reference server.
            owner = (build / "template").stat()
            if owner.st_uid == 0:
                raise ValueError("The stock PostgreSQL template needs a non-root owner")
            for path in (Path(tmp), data, *data.rglob("*")):
                os.chown(path, owner.st_uid, owner.st_gid)
            credentials = dict(user=owner.st_uid, group=owner.st_gid, extra_groups=[])
        yield build / "reference/bin", data, credentials


def run_stock(release: str, statements: list[str]) -> str:
    """Run multiline SQL against a private copy of the matching stock cluster."""
    with stock_cluster(release) as (binaries, data, credentials):
        stock = subprocess.run(
            [binaries / "postgres", "--single", "-j", "-D", data, "postgres"],
            input="\n\n".join(statements) + "\n\n",
            text=True,
            capture_output=True,
            check=True,
            **credentials,
        )
    if "ERROR:" in stock.stderr:
        raise AssertionError(stock.stderr)

    return stock.stdout


@contextmanager
def stock_server(release: str):
    """Use real connections for reference cases that depend on the role or database."""
    with stock_cluster(release) as (binaries, data, credentials):
        ctl = [binaries / "pg_ctl", "-D", data, "-w", "-t", "30"]
        log = data / "server.log"
        start = subprocess.run(
            [*ctl, "-l", log, "-o", "-c listen_addresses= -p 5432 -k .", "start"],
            capture_output=True,
            text=True,
            **credentials,
        )
        if start.returncode:
            raise RuntimeError(start.stderr + (log.read_text() if log.exists() else ""))

        def sql(statement, *, role="postgres", database="postgres"):
            result = subprocess.run(
                [
                    binaries / "psql",
                    "-XqAt",
                    "-v",
                    "ON_ERROR_STOP=1",
                    "-h",
                    data,
                    "-p",
                    "5432",
                    "-U",
                    role,
                    "-d",
                    database,
                    "-f",
                    "-",
                ],
                # The relocatable stock installation is built with --disable-rpath.
                env={**os.environ, "LD_LIBRARY_PATH": str(binaries.parent / "lib")},
                input=statement,
                text=True,
                capture_output=True,
                **credentials,
            )
            if result.returncode:
                raise AssertionError(result.stderr)
            return result.stdout.strip()

        try:
            yield sql
        finally:
            subprocess.run(
                [*ctl, "-m", "immediate", "stop"], check=True, capture_output=True, **credentials
            )


def stock_fields(output: str, name: str) -> list:
    return [
        json.loads(match) for match in re.findall(rf'1: {name} = "(.*?)"\t\(typeid', output, re.S)
    ]


def capture_reference(release: str) -> Reference:
    """Capture plans and statistics from one disposable stock database per major."""
    # In single-user mode, -j reads multiline commands up to a semicolon and a blank line.
    statements = [
        DDL.strip(),
        CAPTURE.strip(),
        "EXPLAIN (FORMAT JSON, VERBOSE) EXECUTE lookup(NULL);",
        "CREATE INDEX orders_id ON orders (id);",
        "SELECT to_json(pg_relation_size('orders_id') / current_setting('block_size')::integer) AS index_pages;",
        "EXPLAIN (FORMAT JSON, VERBOSE) EXECUTE lookup(NULL);",
        "EXPLAIN (FORMAT JSON, VERBOSE) SELECT id FROM orders WHERE status = 1;",
        f"PREPARE bulk_insert AS {BULK_INSERT};",
        "EXPLAIN (FORMAT JSON, VERBOSE) EXECUTE bulk_insert(NULL, NULL);",
    ]
    queries = (
        *REFERENCE_QUERIES,
        *CORRELATED_QUERIES,
        JOIN_ACCOUNTS,
        NULL_MEMOS,
        GROUP_ACCOUNTS,
        GROUP_REDUNDANT,
    )
    statements.extend(f"EXPLAIN (FORMAT JSON, VERBOSE) {query};" for query in queries)
    statements.extend(
        [
            """SELECT to_json(pg_relation_size('accounts_pkey') / current_setting('block_size')::integer)
           AS account_index_pages;""",
            "SET seq_page_cost = 2;",
            f"EXPLAIN (FORMAT JSON, VERBOSE) {JOIN_ACCOUNTS};",
            "RESET seq_page_cost;",
            "ALTER TABLE invoices DROP CONSTRAINT account_fk;",
            f"EXPLAIN (FORMAT JSON, VERBOSE) {JOIN_ACCOUNTS};",
        ]
    )
    output = run_stock(release, statements)

    relations = {relation["name"]: relation for relation in stock_fields(output, "snapshot")}
    (account_pages,) = stock_fields(output, "account_index_pages")
    (pages,) = stock_fields(output, "index_pages")
    heap, indexed, skewed, *reference_plans, expensive_join, unconstrained_join = stock_fields(
        output, "QUERY PLAN"
    )
    return Reference(
        relations=relations,
        account_index_pages=account_pages,
        expensive_join=expensive_join,
        unconstrained_join=unconstrained_join,
        index_pages=pages,
        heap=heap,
        indexed=indexed,
        skewed=skewed,
        plans=dict(zip((BULK_INSERT, *queries), reference_plans, strict=True)),
    )
