"""Capture reference plans and statistics from an unmodified PostgreSQL release."""

import json
import os
import shutil
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path

from stock import build_directory

DATA = Path(__file__).parent / "data" / "reference"
QUERIES = {
    str(path.relative_to(DATA).with_suffix("")): path.read_text().strip().removesuffix(";")
    for path in sorted(DATA.glob("*/*.sql"))
}
JOIN_ACCOUNTS = QUERIES["billing/join"]
GROUP_ACCOUNTS = QUERIES["billing/group"]
LOOKUP = QUERIES["orders/lookup"]
CAPTURE = (DATA / "capture.sql").read_text()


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


def stock_plan(server, query, *, settings=None, database="postgres", generic=False):
    def literal(value):
        return "'" + value.replace("'", "''") + "'"

    setup = [
        f"SELECT set_config({literal(name)}, {literal(value)}, false) AS setting \\gset"
        for name, value in (settings or {}).items()
    ]
    explain = "EXPLAIN (VERBOSE, FORMAT JSON" + (", GENERIC_PLAN" if generic else "") + ") "
    result = server("\n".join([*setup, explain + query]), database=database)
    return json.loads(result)[0]["Plan"]


def stock_explain(server, query, *, setup=""):
    # GENERIC_PLAN leaves parameters unbound. Older servers can only EXPLAIN
    # EXECUTE, which may prune partitions using the supplied NULL values.
    result = server(rf"""
        BEGIN;
        SET LOCAL plan_cache_mode = force_generic_plan;
        {setup}
        PREPARE probe AS {query};
        SELECT current_setting('server_version_num')::int >= 160000
               AND cardinality(parameter_types) > 0 AS unbound
        FROM pg_prepared_statements WHERE name = 'probe' \gset
        \if :unbound
        EXPLAIN (VERBOSE, FORMAT JSON, GENERIC_PLAN) {query};
        \else
        SELECT 'EXPLAIN (VERBOSE, FORMAT JSON) EXECUTE probe' ||
               coalesce('(' || string_agg('NULL', ',') || ')', '')
        FROM pg_prepared_statements, unnest(parameter_types)
        WHERE name = 'probe'
        \gexec
        \endif
        ROLLBACK;
    """)
    return json.loads(result)


def reference_relations(server):
    tables = {r["name"]: r for r in map(json.loads, server(CAPTURE).splitlines())}
    # Both columns contain the same 100 values, each repeated equally often.
    tables["correlated"]["extended_statistics"] = [
        {
            "columns": ["a", "b"],
            "ndistinct": [{"columns": ["a", "b"], "count": 100}],
            "dependencies": [
                {"determinants": [left], "dependent": right, "degree": 1}
                for left, right in (("a", "b"), ("b", "a"))
            ],
        }
    ]
    return tables
