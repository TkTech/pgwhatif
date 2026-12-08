"""Exercise the packaged browser worker from its public URL."""

import functools
import os
import threading
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

import pytest


@pytest.fixture(scope="module")
def page(pytestconfig):
    package = pytestconfig.getoption("--browser-package")
    if package is None:
        pytest.skip("requires --browser-package")
    from playwright.sync_api import sync_playwright

    # Serve files from the installed package, with no development server or bundler.
    handler = functools.partial(SimpleHTTPRequestHandler, directory=package)
    with (
        ThreadingHTTPServer(("127.0.0.1", 0), handler) as http,
        sync_playwright() as playwright,
    ):
        server = threading.Thread(target=http.serve_forever, daemon=True)
        server.start()
        try:
            browser = playwright.chromium.launch(executable_path=os.environ.get("CHROMIUM_PATH"))
            page = browser.new_page()
            page.set_default_timeout(30_000)
            page.goto(f"http://127.0.0.1:{http.server_port}/")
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
            yield page
            browser.close()
        finally:
            http.shutdown()
            server.join()


def test_unsupported_major(page):
    response = page.evaluate("() => window.plan(0, {sql: 'SELECT 1'})")
    assert response["error"] == "Unsupported PostgreSQL major"


def test_packaged_worker(page, major, release):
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
    baseline = page.evaluate("args => window.plan(...args)", [major, request])["result"]
    assert baseline["version"] == release
    assert baseline["explain"][0]["Plan"]["Node Type"] == "Seq Scan"
    request["snapshot"] = page.evaluate(
        "args => window.plan(...args)",
        [
            major,
            {
                "apply": "CREATE INDEX test_id ON public.orders (id)",
                "snapshot": snapshot,
            },
        ],
    )["result"]
    scenario = page.evaluate("args => window.plan(...args)", [major, request])["result"]
    assert "Index" in scenario["explain"][0]["Plan"]["Node Type"]
    error = page.evaluate("args => window.plan(...args)", [major, {"sql": "SELECT * FROM orders"}])
    assert "does not exist" in error["error"]


def test_worker_reports_nonfinite_estimate(page, major):
    request = {
        "sql": "SELECT * FROM orders",
        "snapshot": {
            "relations": [
                {
                    "name": "orders",
                    "rows": 100,
                    "pages": 10,
                    "columns": [{"name": "id", "type": "integer"}],
                }
            ],
            "settings": {"seq_page_cost": "1e308"},
        },
    }
    response = page.evaluate("args => window.plan(...args)", [major, request])
    assert "finite numeric range" in response["error"]


def test_worker_inspects_sql_without_catalog(page, major):
    sql = "WITH items AS (SELECT id FROM public.orders) SELECT id FROM items"
    refs = page.evaluate(
        "args => window.plan(...args)", [major, {"sql": sql, "references_only": True}]
    )
    assert refs["result"] == [{"name": "orders", "schema": "public"}]
    spans = page.evaluate(
        "args => window.plan(...args)", [major, {"sql": sql, "source_only": True}]
    )
    text = sql.encode()
    assert {
        text[span["start"] : span["end"]] for span in spans["result"] if span["kind"] == "relation"
    } == {b"public.orders", b"items"}
