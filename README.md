# pgwhatif

Run the real PostgreSQL 14–19 query planners against a schema and statistics you
supply. Change a row estimate, add a hypothetical index, or tweak table
statistics to see how the plan changes in real time.

Currently available as a C library, Python binding, and WASM. This is the
underlying engine that powers the Query Lab and index advisories on
https://pgeye.com / https://github.com/tktech/pgeye, check em out.

## Python

Install from PyPI with:

```
python -m pip install pgwhatif
```

This example compares a generic plan before and after adding an index:
```python
from pgwhatif import Column, Relation, Snapshot, plan

snapshot = Snapshot(
    version=16,
    relations=[
        Relation("orders", [Column("id", "bigint", n_distinct=-1)], rows=10_000, pages=100)
    ]
)
sql = "SELECT id FROM orders WHERE id = $1"

baseline = plan(sql, snapshot=snapshot)
scenario = plan(
    sql, 
    snapshot=snapshot,
    hypothetical_indexes=[
        "CREATE INDEX by_id ON public.orders (id)"
    ]
)
print(baseline.root.node_type, scenario.root.node_type)  # Seq Scan, Index Only Scan
```

Pass EXPLAIN text or JSON to inspect a captured plan. Supply the SQL and
snapshot to compare it with a simulation.

```python
from pathlib import Path

captured = Path("explain.json").read_text()
comparison = plan(captured, sql=sql, snapshot=snapshot)
if comparison.observed:
    print(comparison.observed.plan.node_type, comparison.root.node_type)
```

Walk the tree with `node.children` and inspect planner decisions in
`comparison.trace`.

## Browser

Install from npm and copy the worker and its versioned engines to your site's
public directory. The worker loads the requested major on demand.

```sh
npm install pgwhatif
mkdir -p public/pgwhatif && cp -R node_modules/pgwhatif/. public/pgwhatif/
```

```js
const worker = new Worker('/pgwhatif/worker.mjs', { type: 'module' });
worker.onmessage = ({ data }) => console.log(data.result ?? data.error);
worker.postMessage({ id: 1, version: 16, request: { sql: 'SELECT 1' } });
```

The worker can also inspect SQL without a snapshot. Send `{ sql, references_only: true }`
to get relation names and any explicit schemas. Send `{ sql, source_only: true }` to get
source spans. Each span has a kind and UTF-8 byte offsets from `start` (inclusive)
to `end` (exclusive).

## Local development

```sh
make test VERSION=16
```

## Known Limitations

- pgwhatif plans one SQL statement at a time. Simulated plans report estimated costs
  and row counts. For actual timings and buffer counts, use PostgreSQL's
  `EXPLAIN (ANALYZE, BUFFERS)`.
- The snapshot omits most-common values and histogram bounds. For unevenly
  distributed data, the planner can choose a different plan from the one on your
  server. The primary user of this library (https://pgeye.com) never collects this
  data because it can expose PII or other sensitive real values.
- The library supports a subset of PostgreSQL's built-in functions and types.
  Queries that depend on extension code, such as a PostGIS operator, are
  currently outside its scope (but PRs are welcome :))
- A captured EXPLAIN plan shows the paths PostgreSQL chose. A new what-if plan
  or decision trace still requires the original SQL and a snapshot of the tables
  it references.
- Each request has a 128 MiB input limit and a 512 MiB planner heap limit. Large
  partition trees can exceed the memory or work limit.

## How does this work?

For each supported major version, pgwhatif builds from a pinned PostgreSQL release.
Clang compiles the parser, planner, and supporting code to LLVM bitcode. The build
redirects catalog lookups to an in-memory catalog, then uses LLVM to discard code
the library cannot reach. It also embeds catalog entries from a clean build of
that release, so the planner knows its own types, operators, and index methods.

When you call `plan()`, the library adds your tables, statistics, and hypothetical
indexes to a private catalog in memory. A hypothetical index needs only a catalog
entry, even for a table with millions of rows. PostgreSQL's planner uses that catalog
to compare paths and choose a plan. Small patches record the path comparisons
for the decision trace. The library returns the result and discards the request's
temporary catalog.

## Adding a new Postgres version

1. Append the full release number and the published SHA-256 checksum for its
   `.tar.bz2` source archive to `pgwhatif/versions.json`. Both bindings use these pins.
2. Review the patches for the previous major. Extend each applicable directory
   range under `patches/`, or add a patch for the new major where upstream code
   differs. Run `make check-patches` to check every supported release.
3. Compare the two releases’ generated function tables with
   `python tools/fmgr.py OLD/fmgrtab.c NEW/fmgrtab.c`. Update
   `tools/planner_builtins.py` for any changed C symbols the planner needs.
4. Run `make verify VERSION=N`, where `N` is the new major. This builds both
   engines and compares their plans with stock PostgreSQL.
5. Compare `pgwhatif/engines/N/cut-symbols.txt` with the previous major's report
   from the same platform. Each name identifies an unavailable function that
   the extracted planner still references. Web builds write the same report to
   `.build/web/N/cut-symbols.txt`.
