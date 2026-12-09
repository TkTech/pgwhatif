"""Pytest options shared by the source, installed-wheel, and browser suites."""

import json
import subprocess
from pathlib import Path

import pytest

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


@pytest.fixture(scope="module")
def cases(major, pytestconfig):
    examples = []
    yield examples
    web = pytestconfig.getoption("--web-dir")
    if web and examples:
        subprocess.run(
            ["node", Path(__file__).with_name("wasm.mjs"), web.resolve(), str(major)],
            input=json.dumps(examples),
            text=True,
            check=True,
        )


@pytest.fixture
def check(major, release, cases):
    from pgwhatif import PlanError, PlanResult, _request

    def check_plan(sql, snapshot, **kwargs):
        request = {"sql": sql, "snapshot": snapshot, **kwargs}
        try:
            result = PlanResult._decode(_request(request, major)).to_dict()
        except PlanError as error:
            cases.append({"request": request, "error": str(error)})
            raise
        assert result["version"] == release
        cases.append({"request": request, "result": result})
        return result

    return check_plan


@pytest.fixture
def apply(major, cases):
    from pgwhatif import PlanError, _request

    def edit(snapshot, sql):
        request = {"snapshot": snapshot, "apply": sql}
        try:
            result = _request(request, major)
        except PlanError as error:
            cases.append({"request": request, "error": str(error)})
            raise
        cases.append({"request": request, "result": result})
        return result

    return edit
