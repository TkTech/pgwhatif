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
    relations=[Relation("orders", [Column("id", "bigint", n_distinct=-1)], rows=10_000, pages=100)],
)
sql = "SELECT id FROM orders WHERE id = $1"

baseline = plan(sql, snapshot=snapshot)
scenario = plan(
    sql, snapshot=snapshot, hypothetical_indexes=["CREATE INDEX by_id ON public.orders (id)"]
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

### Advanced Example

Would a partial covering index help a prepared statement that fetches a
customer’s open orders? This example gives PostgreSQL 16 the same query and
column statistics in each scenario. It also supplies size estimates for both
the existing index and the candidate.

```python
from dataclasses import replace
from pprint import pp

from pgwhatif import Column, Index, IndexDefinition, PathEvent, Relation, Snapshot, plan

# Define the schema for the table(s) we're interested in
orders = Relation(
    "orders",
    columns=[
        Column("id", "bigint", nullable=False, n_distinct=-1),
        Column("customer_id", "bigint", n_distinct=10_000),
        Column("status", "text", n_distinct=4, avg_width=8),
    ],
    schema="public",
    rows=1_000_000,
    pages=12_500,
    all_visible_pages=11_000,
    indexes=[Index("orders_customer", ["customer_id"], pages=1_100, tree_height=2)],
)
# Define the current/hypothetical state of the catalog
snapshot = Snapshot(
    version=16,
    relations=[orders],
    settings={"random_page_cost": "1.1", "max_parallel_workers_per_gather": "0"},
)
sql = "SELECT id FROM public.orders WHERE customer_id = $1 AND status = $2"

baseline = plan(
    sql,
    snapshot=snapshot,
    mode="custom",
    parameter_types=["bigint", "text"],
    parameters=[42, "open"],
    trace=False,
)
candidate = IndexDefinition(
    "CREATE INDEX open_orders ON public.orders (customer_id) INCLUDE (id) WHERE status = 'open'",
    rows=250_000,
    pages=960,
    tree_height=2,
)
# A custom version of the plan, where every parameter is known. Since the
# planner knows status = 'open', we can see it picks our new open_orders index.
custom = plan(
    sql,
    snapshot=snapshot,
    parameter_types=["bigint", "text"],
    mode="custom",
    parameters=[42, "open"],
    hypothetical_indexes=[candidate],
    trace=True,
)
# A generic version of the plan, where we don't know the values of the
# parameters so we can't use the covering index.
generic = plan(
    sql,
    snapshot=snapshot,
    mode="generic",
    parameter_types=["bigint", "text"],
    hypothetical_indexes=[candidate],
    trace=False,
)
# What happens if we removed the existing index? We'll see the plan drop to a
# sequential scan.
removed = plan(
    sql,
    snapshot=replace(snapshot, relations=[replace(orders, indexes=[])]),
    mode="custom",
    parameter_types=["bigint", "text"],
    parameters=[42, "open"],
    trace=False,
)

pp(
    {
        "Current indexes": baseline.explain.to_dict(),
        "Candidate, custom": custom.explain.to_dict(),
        "Candidate, generic": generic.explain.to_dict(),
        "Existing index removed": removed.explain.to_dict(),
    }
)

print(
    "Index paths considered:",
    sorted({e.index for e in custom.trace if isinstance(e, PathEvent) and e.index}),
)
```

The custom plan knows that `$2` is `'open'`, so it can use the partial index.
Its estimated cost falls from 113.53 to 5.26. The generic plan must work for
every status and keeps the existing index. Removing that index gives a
sequential scan.

#### Extended statistics

Suppose `ANALYZE` reports a dependency of 0.8 from `customer_id` to `status`
and 12,000 distinct customer/status pairs. The dependency affects the estimate
for the two equality filters above. The distinct count affects the estimate
for `GROUP BY` on the same columns.

```python
from pgwhatif import DistinctCount, ExtendedStatistics, FunctionalDependency

stats = ExtendedStatistics(
    columns=["customer_id", "status"],
    dependencies=[FunctionalDependency(["customer_id"], "status", degree=0.8)],
    ndistinct=[DistinctCount(["customer_id", "status"], count=12_000)],
)
with_stats = replace(snapshot, relations=[replace(orders, extended_statistics=[stats])])

filtered = plan(
    sql,
    snapshot=with_stats,
    mode="custom",
    parameter_types=["bigint", "text"],
    parameters=[42, "open"],
    trace=False,
)
print("Matching orders:", baseline.root.plan_rows, "->", filtered.root.plan_rows)

groups = "SELECT customer_id, status, count(*) FROM public.orders GROUP BY customer_id, status"
print(
    "Customer/status groups:",
    plan(groups, snapshot=snapshot, trace=False).root.plan_rows,
    "->",
    plan(groups, snapshot=with_stats, trace=False).root.plan_rows,
)
```

PostgreSQL 16 raises the estimated number of matching orders from 25 to 85 and
lowers the estimated number of groups from 40,000 to 12,000. The more
information we can give the planner, the more accurate our hypothetical plans
can be.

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
