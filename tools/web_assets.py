"""Prepare self-contained ES modules for the browser package."""

from pathlib import Path


def web_assets(root: Path) -> dict[str, bytes]:
    web = root / "web"
    runtime = (web / "runtime.mjs").read_text()
    # The checkout imports the JSON directly. Inline it for static hosting.
    declaration = "import releases from '../pgwhatif/versions.json' with { type: 'json' };"
    if runtime.count(declaration) != 1:
        raise ValueError("Expected the release manifest import in web/runtime.mjs")
    pins = (root / "pgwhatif/versions.json").read_text().strip()
    return {
        "runtime.mjs": runtime.replace(declaration, f"const releases = {pins};").encode(),
        "worker.mjs": (web / "worker.mjs").read_bytes(),
    }
