"""Assemble the installable worker and its versioned engines from verified build outputs."""

import argparse
import json
import re
import runpy
import shutil
import subprocess
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def npm_version(version):
    match = re.fullmatch(r"(\d+\.\d+\.\d+)(?:(a|b|rc)(\d+))?", version)
    if not match:
        raise ValueError(f"Expected X.Y.Z with an optional aN, bN or rcN suffix: {version}")
    base, stage, number = match.groups()
    if stage:
        label = {"a": "alpha", "b": "beta", "rc": "rc"}[stage]
        return f"{base}-{label}.{number}"
    return base


def pack(assets, output):
    project = tomllib.loads((ROOT / "pyproject.toml").read_text())["project"]
    manifest = runpy.run_path(str(ROOT / "tools/provenance.py"))["manifest"]
    web_assets = runpy.run_path(str(ROOT / "tools/web_assets.py"))["web_assets"]
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as directory:
        package = Path(directory)
        metadata = {
            "name": project["name"],
            "version": npm_version(project["version"]),
            "description": project["description"],
            "license": project["license"],
            "repository": {"type": "git", "url": "git+" + project["urls"]["Repository"] + ".git"},
            "type": "module",
            "exports": {
                ".": "./runtime.mjs",
                "./settings.json": "./settings.json",
                "./worker.mjs": "./worker.mjs",
                "./package.json": "./package.json",
            },
        }
        (package / "package.json").write_text(json.dumps(metadata, indent=2) + "\n")
        shutil.copyfile(ROOT / "README.md", package / "README.md")
        shutil.copyfile(ROOT / "LICENSE.md", package / "LICENSE.md")
        for name, content in web_assets(ROOT).items():
            if (assets / name).read_bytes() != content:
                raise ValueError(f"Rebuild {assets / name} from this checkout")
            shutil.copyfile(assets / name, package / name)
        settings = {}
        for release in json.loads((ROOT / "pgwhatif/versions.json").read_text()):
            major = release.split(".")[0]
            if json.loads((assets / major / "manifest.json").read_text()) != manifest(release):
                raise ValueError(f"Rebuild the PostgreSQL {release} web engine from this checkout")
            settings[major] = json.loads((assets / major / "settings.json").read_text())
            (package / major).mkdir()
            for name in (
                "engine.mjs",
                "engine.wasm",
                "manifest.json",
                "LICENSE.md",
                "POSTGRES-LICENSE",
            ):
                shutil.copyfile(assets / major / name, package / major / name)
        (package / "settings.json").write_text(json.dumps(settings) + "\n")
        subprocess.run(
            ["npm", "pack", "--ignore-scripts", "--pack-destination", output.resolve()],
            cwd=package,
            check=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("assets", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    pack(args.assets, args.output)
