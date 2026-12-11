"""Build and locate the unmodified PostgreSQL installation used by extraction and tests."""

import os
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
JOBS = min(os.cpu_count() or 1, 12)


def run(args, cwd, **kwargs):
    subprocess.run(list(map(str, args)), cwd=cwd, check=True, **kwargs)


def build_directory(release: str) -> Path:
    # Stock catalogs and LLVM objects contain target-native data and code.
    return ROOT / ".build" / sys.platform / platform.machine().lower() / release


def pg_config_path(base: Path, option: str) -> Path:
    return Path(
        subprocess.check_output([base / "reference/bin/pg_config", option], text=True).strip()
    )


def configure(source, build, prefix, *, command=(), options=(), cflags=(), native=True):
    if (build / "src/Makefile.global").exists():
        return
    build.mkdir(parents=True, exist_ok=True)
    args = [
        source / "configure",
        f"--prefix={prefix}",
        "--without-icu",
        "--without-readline",
        "--without-zlib",
        "--disable-rpath",
    ]
    if native and sys.platform == "darwin":
        # Recent SDKs declare strchrnul, first shipped in macOS 15.4. Build the
        # upstream fallback so earlier deployment targets use the same binary.
        args.append("ac_cv_have_decl_strchrnul=no")
    flags = " ".join(["-O1 -g0 -ffunction-sections -fdata-sections", *cflags])
    run([*command, *args, *options, "CFLAGS=" + flags], build)


def reference(source, version):
    base = build_directory(version)
    build, prefix, template = base / "stock", base / "reference", base / "template"
    if not (template / "PG_VERSION").is_file():
        configure(source, build, prefix)
        run(["make", "-s", f"-j{JOBS}", "-C", "src", "install"], build)
        with tempfile.TemporaryDirectory(dir=base) as tmp:
            data = Path(tmp) / "data"
            run(
                [
                    prefix / "bin/initdb",
                    "--no-locale",
                    "--encoding=UTF8",
                    "-U",
                    "postgres",
                    "--no-sync",
                    "-D",
                    data,
                ],
                build,
                env={
                    **os.environ,
                    "TZ": "UTC",
                    "LC_ALL": "C",
                    "LD_LIBRARY_PATH": str(prefix / "lib"),
                },
            )
            data.rename(template)
    # Stock comparisons read the B-tree fast-root level through pageinspect.
    if not (pg_config_path(base, "--sharedir") / "extension/pageinspect.control").is_file():
        configure(source, build, prefix)
        run(["make", "-s", f"-j{JOBS}", "-C", "contrib/pageinspect", "install"], build)
    return base
