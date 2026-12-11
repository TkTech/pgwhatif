"""Exercise the packaged browser worker from its public URL."""

import functools
import os
import threading
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

import pytest

pytestmark = pytest.mark.skipif(
    "config.getoption('--browser-package') is None", reason="requires --browser-package"
)


@pytest.fixture(scope="session")
def browser_type_launch_args(browser_type_launch_args, browser_name):
    if browser_name == "chromium" and (path := os.environ.get("CHROMIUM_PATH")):
        return {**browser_type_launch_args, "executable_path": path}
    return browser_type_launch_args


@pytest.fixture(scope="session")
def base_url(pytestconfig):
    handler = functools.partial(
        SimpleHTTPRequestHandler, directory=pytestconfig.getoption("--browser-package")
    )
    with ThreadingHTTPServer(("127.0.0.1", 0), handler) as http:
        server = threading.Thread(target=http.serve_forever, daemon=True)
        server.start()
        try:
            yield f"http://127.0.0.1:{http.server_port}/"
        finally:
            http.shutdown()
            server.join()


@pytest.fixture
def plan(page):
    page.goto("/")
    page.evaluate("""() => {
        const worker = new Worker('/worker.mjs', {type: 'module'});
        let nextId = 0;
        window.plan = (version, request) => new Promise((resolve, reject) => {
            const id = ++nextId;
            const timer = setTimeout(() => reject(new Error('Worker timed out')), 30000);
            worker.onerror = e => { clearTimeout(timer); reject(new Error(e.message)); };
            worker.onmessage = ({data}) => {
                clearTimeout(timer);
                if (data.id !== id) reject(new Error('Incorrect response id'));
                else resolve(data);
            };
            worker.postMessage({id, version, request});
        });
    }""")

    def request(version, payload):
        return page.evaluate("args => window.plan(...args)", [version, payload])

    return request


def test_unsupported_major(plan):
    response = plan(0, {"sql": "SELECT 1"})
    assert response["error"] == "Unsupported PostgreSQL major"


def test_packaged_worker(plan, major, release):
    snapshot = {
        "relations": [
            {
                "name": "orders",
                "rows": 10000,
                "pages": 100,
                "columns": [{"name": "id", "type": "integer", "n_distinct": -1}],
            }
        ]
    }
    request = {"sql": "SELECT id FROM orders WHERE id = $1", "snapshot": snapshot}
    baseline = plan(major, request)["result"]
    assert baseline["version"] == release
    assert baseline["explain"][0]["Plan"]["Node Type"] == "Seq Scan"
    request["snapshot"] = plan(
        major, {"apply": "CREATE INDEX test_id ON public.orders (id)", "snapshot": snapshot}
    )["result"]
    scenario = plan(major, request)["result"]
    assert "Index" in scenario["explain"][0]["Plan"]["Node Type"]
    error = plan(major, {"sql": "SELECT * FROM orders"})
    assert "does not exist" in error["error"]
    invalid = plan(
        major, {"sql": "SELECT $1::float8 IS NULL", "mode": "custom", "parameters": [float("nan")]}
    )
    assert "Non-finite number" in invalid["error"]
    snapshot["relations"][0]["columns"][0]["n_distnict"] = 1
    assert "n_distnict" in plan(major, {"sql": "SELECT 1", "snapshot": snapshot})["error"]


def test_worker_inspects_sql_without_catalog(plan, major):
    sql = "WITH items AS (SELECT id FROM public.orders) SELECT id FROM items"
    refs = plan(major, {"sql": sql, "references_only": True})
    assert refs["result"] == [{"name": "orders", "schema": "public"}]
    spans = plan(major, {"sql": sql, "source_only": True})
    text = sql.encode()
    assert {
        text[span["start"] : span["end"]] for span in spans["result"] if span["kind"] == "relation"
    } == {b"public.orders", b"items"}
