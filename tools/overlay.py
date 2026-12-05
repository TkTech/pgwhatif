"""Apply shared and version-specific patches in an out-of-tree PostgreSQL build."""

import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def patches_for(major: int) -> list[Path]:
    directory = ROOT / "patches"
    patches = sorted(directory.glob("*.patch"))
    for group in sorted(path for path in directory.iterdir() if path.is_dir()):
        first, _, last = group.name.partition("-")
        if int(first) <= major <= int(last or first):
            patches.extend(sorted(group.glob("*.patch")))
    return patches


def overlay(source: Path, build: Path, major: int) -> None:
    patches = patches_for(major)
    paths = {
        line.removeprefix("--- a/")
        for patch in patches
        for line in patch.read_text().splitlines()
        if line.startswith("--- a/")
    }
    # Restore any file that an earlier revision patched in this build directory.
    record = build / "pgwhatif-patched-files.txt"
    previous = set(record.read_text().splitlines()) if record.is_file() else set()
    for relative in sorted(paths | previous):
        dest = build / relative
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / relative, dest)
    record.write_text("".join(f"{path}\n" for path in sorted(paths)))
    for patch in patches:
        subprocess.run(
            ["git", "apply", "--no-index", "--ignore-space-change", "--whitespace=nowarn", patch],
            cwd=build,
            check=True,
        )
    headers = build / "src/include"
    headers.mkdir(parents=True, exist_ok=True)
    for header in [*(ROOT / "native").glob("*.h"), *(ROOT / "native").glob("*.inc")]:
        shutil.copyfile(header, headers / header.name)
