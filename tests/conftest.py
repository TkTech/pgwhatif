"""Pytest options shared by the source, installed-wheel, and browser suites."""

import json
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
RELEASES = {
    int(v.split(".")[0]): v for v in json.loads((ROOT / "pgwhatif/versions.json").read_text())
}


def pytest_addoption(parser):
    group = parser.getgroup("pgwhatif")
    group.addoption(
        "--pg-version", type=int, choices=sorted(RELEASES), help="Test one PostgreSQL major."
    )
    group.addoption(
        "--web-dir",
        type=Path,
        help="Compare native results with the WASM engines in this directory.",
    )
    group.addoption(
        "--browser-package", type=Path, help="Exercise this installed npm package in Chromium."
    )
    group.addoption(
        "--large", action="store_true", help="Include the 500,000-partition recovery test."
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
