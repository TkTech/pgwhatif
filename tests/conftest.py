"""Pytest options shared by the source, installed-wheel, and browser suites."""

import json
import subprocess
from functools import partial
from pathlib import Path

import pytest
from plan_compare import assert_almost_equal

ROOT = Path(__file__).resolve().parents[1]
RELEASES = {
    int(v.split(".")[0]): v for v in json.loads((ROOT / "pgwhatif/versions.json").read_text())
}


def pytest_addoption(parser):
    group = parser.getgroup("pgwhatif")
    group.addoption(
        "--pg-version",
        type=int,
        choices=sorted(RELEASES),
        help="Test one PostgreSQL major.",
    )
    group.addoption(
        "--plan-corpus",
        type=Path,
        default=ROOT / "tests/data/captures",
        help="Read saved SQL, snapshots and stock EXPLAIN plans from this directory.",
    )
    group.addoption(
        "--web-dir",
        type=Path,
        help="Compare native results with the WASM engines in this directory.",
    )
    group.addoption(
        "--browser-package",
        type=Path,
        help="Exercise this installed npm package in Chromium.",
    )
    group.addoption(
        "--memcheck",
        action="store_true",
        help="Replay differential requests through the native C ABI under Valgrind (Linux).",
    )
    group.addoption(
        "--large",
        action="store_true",
        help="Include the 500,000-partition recovery test.",
    )


def selected_majors(config):
    selected = config.getoption("--pg-version")
    return [selected] if selected else list(RELEASES)


@pytest.fixture(scope="session")
def majors(pytestconfig):
    return selected_majors(pytestconfig)


def pytest_generate_tests(metafunc):
    if "capture_query" in metafunc.fixturenames:
        directory = metafunc.config.getoption("--plan-corpus")
        queries = sorted(directory.rglob("*.sql"))
        if not queries:
            raise pytest.UsageError(f"No captured SQL cases in {directory}")
        metafunc.parametrize(
            "capture_query", queries, ids=lambda path: str(path.relative_to(directory))
        )
    if "major" in metafunc.fixturenames:
        metafunc.parametrize(
            "major",
            selected_majors(metafunc.config),
            scope="session",
            ids=lambda n: f"pg{n}",
        )


@pytest.fixture(scope="session")
def release(major):
    return RELEASES[major]


@pytest.fixture(scope="session")
def memcheck_driver(major, pytestconfig, tmp_path_factory):
    if not pytestconfig.getoption("--memcheck"):
        return None
    import pgwhatif

    engines = Path(pgwhatif.__file__).parent / "engines" / str(major)
    driver = tmp_path_factory.mktemp(f"memcheck-{major}") / "replay"
    subprocess.run(
        [
            "cc",
            "-I",
            ROOT / "include",
            ROOT / "tests/memcheck.c",
            "-L",
            engines,
            f"-Wl,-rpath,{engines}",
            "-lpgwhatif",
            "-o",
            driver,
        ],
        check=True,
    )
    return driver


def assert_replay_matches(actual, expected):
    if isinstance(expected, dict) and expected.get("origin") == "simulated":
        actual, expected = actual.copy(), expected.copy()
        assert_almost_equal(actual.pop("explain"), expected.pop("explain"), path="explain")
        # Trace estimates retain full precision.
        assert_almost_equal(actual.pop("trace"), expected.pop("trace"), atol=1e-10, path="trace")
    assert actual == expected


@pytest.fixture(scope="module")
def recorded_cases(major, pytestconfig, memcheck_driver):
    examples = []
    web = pytestconfig.getoption("--web-dir")

    from pgwhatif.catalog import _dump_json

    def record(request, **outcome):
        # Freeze the wire data before a caller can edit its snapshot or result.
        examples.append(json.loads(_dump_json({"request": request, **outcome})))

    yield record if web or memcheck_driver else None
    if web and examples:
        result = subprocess.run(
            ["node", Path(__file__).with_name("wasm.mjs"), web.resolve(), str(major)],
            input=json.dumps(examples),
            stdout=subprocess.PIPE,
            text=True,
            check=True,
        )
        for line in result.stdout.splitlines():
            mismatch = json.loads(line)
            try:
                assert_replay_matches(mismatch["actual"], mismatch["expected"])
            except AssertionError as error:
                request = examples[mismatch["index"]]["request"]
                error.add_note(
                    f"PostgreSQL {major} WASM case {mismatch['index']}: {request.get('sql', '')}"
                )
                raise
    if memcheck_driver and examples:
        # Keep one process alive across successes and errors to exercise request cleanup.
        result = subprocess.run(
            [
                "valgrind",
                "--quiet",
                "--error-exitcode=1",
                "--leak-check=full",
                "--errors-for-leak-kinds=definite,indirect",
                memcheck_driver,
            ],
            input="".join(json.dumps(case["request"]) + "\n" for case in examples),
            stdout=subprocess.PIPE,
            text=True,
            check=True,
        )
        for line, case in zip(result.stdout.removesuffix("\0").split("\0"), examples, strict=True):
            expected = {"error": case["error"]} if "error" in case else case["result"]
            assert_replay_matches(json.loads(line), expected)


@pytest.fixture
def run_request(major, recorded_cases, monkeypatch):
    import pgwhatif

    if recorded_cases is not None:
        native_request = pgwhatif._request

        expected_major = major

        def record(payload, major):
            assert major == expected_major
            try:
                result = native_request(payload, major)
            except pgwhatif.PlanError as error:
                recorded_cases(payload, error=str(error))
                raise
            recorded_cases(payload, result=result)
            return result

        monkeypatch.setattr(pgwhatif, "_request", record)
    return partial(pgwhatif._request, major=major)


@pytest.fixture
def check(run_request, release):
    def check_plan(sql, snapshot, **kwargs):
        result = run_request({"sql": sql, "snapshot": snapshot, **kwargs})
        assert result["version"] == release
        return result

    return check_plan


@pytest.fixture
def apply(run_request):
    def edit(snapshot, sql):
        return run_request({"apply": sql, "snapshot": snapshot})

    return edit
