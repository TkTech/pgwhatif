"""Identify the source inputs that produced an embedded planner engine."""

import hashlib
import json
import platform
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def manifest(release: str) -> dict[str, str]:
    upstream = json.loads((ROOT / "pgwhatif/versions.json").read_text())[release]
    digest = hashlib.sha256()
    for pattern in (
        "patches/**/*.patch",
        "native/*",
        "pgwhatif/catalog.py",
        "include/*.h",
        "tools/*.py",
        "tools/*.c",
        "web/*.mjs",
    ):
        for path in sorted(ROOT.glob(pattern)):
            digest.update(str(path.relative_to(ROOT)).encode() + b"\0")
            digest.update(hashlib.sha256(path.read_bytes()).digest())
    return {"release": release, "postgres_sha256": upstream, "adapter_sha256": digest.hexdigest()}


def native_manifest(release: str) -> dict[str, str]:
    result = manifest(release)
    result.update(system=sys.platform, machine=platform.machine().lower())
    return result
