"""Build pgwhatif engines from checksum-pinned PostgreSQL release sources."""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

from catalog_image import generate as catalog_image
from catalog_image import pg_config_path
from extraction import PUBLIC_ABI, audit_native, extract
from fmgr import fmgr_table
from overlay import ROOT, overlay
from planner_settings import generate as planner_settings
from provenance import build_directory, manifest, native_manifest
from web_assets import web_assets

VERSIONS = json.loads((ROOT / "pgwhatif/versions.json").read_text())
BUILD = ROOT / ".build"
JOBS = min(os.cpu_count() or 1, 12)


def run(args, cwd, **kwargs):
    subprocess.run(list(map(str, args)), cwd=cwd, check=True, **kwargs)


def source_tree(version, cache):
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / f"postgresql-{version}.tar.bz2"
    if not archive.exists():
        url = f"https://ftp.postgresql.org/pub/source/v{version}/{archive.name}"
        with (
            urllib.request.urlopen(url, timeout=120) as response,
            tempfile.NamedTemporaryFile(dir=cache, delete=False) as out,
        ):
            shutil.copyfileobj(response, out)
        downloaded = Path(out.name)
        try:
            with downloaded.open("rb") as f:
                if hashlib.file_digest(f, "sha256").hexdigest() != VERSIONS[version]:
                    raise ValueError(f"Checksum mismatch for {url}")
            downloaded.replace(archive)
        finally:
            downloaded.unlink(missing_ok=True)
    with archive.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != VERSIONS[version]:
            raise ValueError(f"Checksum mismatch for {archive}")
    tree = cache / f"postgresql-{version}"
    if not (tree / "configure").is_file():
        with tarfile.open(archive) as tar, tempfile.TemporaryDirectory(dir=cache) as tmp:
            tar.extractall(tmp, filter="data")
            (Path(tmp) / tree.name).rename(tree)
    return tree


def make(build, subdir, *targets, **variables):
    args = [f"{key}={value}" for key, value in variables.items()]
    run(["make", "-s", f"-j{JOBS}", "-C", f"src/{subdir}", *targets, *args], build)


def native_codegen_flags():
    # Use baseline AArch64 atomics directly. The outlined libgcc helper runs a
    # CPU-feature detection constructor when the shared object is loaded.
    if sys.platform == "linux" and platform.machine().lower() == "aarch64":
        return ["-mno-outline-atomics"]
    return []


def configure(source, build, prefix, *, wasm=False, pic=False, llvm=False):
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
    if wasm:
        # The bootstrap catalog uses the LP64 on-disk Datum representation.
        # MEMORY64=2 preserves that ABI and lowers the final module to wasm32.
        args = [
            "emconfigure",
            *args,
            "--host=x86_64-pc-linux-gnu",
            "--build=x86_64-pc-linux-gnu",
            "--disable-spinlocks",
            "--disable-atomics",
            "CC=emcc -sMEMORY64=2",
            "LDFLAGS=-sMEMORY64=2",
            "ac_cv_exeext=.js",
            "ac_cv_sizeof_void_p=8",
            "ac_cv_sizeof_long=8",
            "ac_cv_c_bigendian=no",
            "ac_cv_header_sys_epoll_h=no",
            "ac_cv_header_sys_signalfd_h=no",
        ]
    if not wasm and sys.platform == "darwin":
        # Recent SDKs declare strchrnul, first shipped in macOS 15.4. Build the
        # upstream fallback so earlier deployment targets use the same binary.
        args.append("ac_cv_have_decl_strchrnul=no")
    if llvm and not wasm and sys.platform == "darwin":
        args.append("CPPFLAGS=-D_DONT_USE_CTYPE_INLINE_")
    if llvm and not wasm:
        args += ["CC=clang", "AR=llvm-ar", "RANLIB=llvm-ranlib", "LDFLAGS=-fuse-ld=lld"]
    run(
        [
            *args,
            "CFLAGS=-O1 -g0 -ffunction-sections -fdata-sections"
            + (" -fPIC" if pic else "")
            + (" -flto" if llvm else "")
            + (" " + " ".join(native_codegen_flags()) if llvm and not wasm else ""),
        ],
        build,
    )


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


def publish(source, destination):
    # Existing interpreters may still map the previous shared object.
    with tempfile.NamedTemporaryFile(dir=destination.parent, delete=False) as handle:
        pending = Path(handle.name)
    try:
        shutil.copyfile(source, pending)
        pending.chmod(0o644)
        pending.replace(destination)
    finally:
        pending.unlink(missing_ok=True)


def engine(source, base, out, target):
    wasm = target == "web"
    build = base / ("wasm-ir" if wasm else "llvm")
    if platform.architecture()[0] != "64bit" or os.sys.byteorder != "little":
        raise RuntimeError("Catalog generation requires little-endian LP64.")
    configure(source, build, "/pgwhatif", wasm=wasm, pic=not wasm, llvm=True)
    make(build, "backend", "generated-headers")
    make(build, "common", "all", enable_rpath="no")
    make(build, "port", "all", enable_rpath="no")
    major = int(base.name.split(".")[0])
    overlay(source, build, major)
    backend = build / "src/backend"
    make(build, "backend", "objfiles.txt", enable_rpath="no", CUSTOM_COPT="-DPGWHATIF_STANDALONE")
    driver = ["emcc", "-sMEMORY64=2"] if wasm else ["clang", *native_codegen_flags()]
    llvm_bin = (
        Path(subprocess.check_output(["em-config", "LLVM_ROOT"], text=True).strip())
        if wasm
        else None
    )
    stage = build / "planner"
    stage.mkdir(exist_ok=True)
    catalog_image(base, stage / "catalog_image.inc")
    planner_settings(source, base, stage / "planner_settings.inc")
    fmgr = stage / "fmgrtab.c"
    dispatch = backend / "utils/fmgrtab.c"
    if not dispatch.exists():
        dispatch = source / "src/backend/utils/fmgrtab.c"
    fmgr.write_text(fmgr_table(dispatch.read_text()))
    objs = {
        build / name
        for listing in [*backend.glob("*/objfiles.txt"), build / "src/timezone/objfiles.txt"]
        for name in listing.read_text().split()
    }
    objs = {
        o
        for o in objs
        if o != backend / "access/common/relation.o"
        and o.name not in {"main.o", "pgwhatif.o", "source_map.o", "observed.o", "fmgrtab.o"}
    }
    for file in [fmgr, *(ROOT / "native").glob("*.c")]:
        if file.name == "runtime.c":
            continue
        obj = stage / file.with_suffix(".o").name
        run(
            [
                *driver,
                "-std=gnu17" if major < 19 else "-std=gnu2x",
                "-O1",
                "-flto",
                "-fPIC",
                "-D_GNU_SOURCE",
                *(["-D_DONT_USE_CTYPE_INLINE_"] if not wasm and sys.platform == "darwin" else []),
                "-I" + str(stage),
                "-I" + str(build / "src/include"),
                "-I" + str(source / "src/include"),
                "-c",
                file,
                "-o",
                obj,
            ],
            build,
        )
        objs.add(obj)
    bitcode = stage / "pgwhatif.bc"
    archives = [build / "src/common/libpgcommon_srv.a", build / "src/port/libpgport_srv.a"]
    cut_symbols = extract(objs, archives, build, bitcode, llvm_bin)
    wrapper = stage / "runtime.bc"
    run(
        [
            *driver,
            "-std=gnu17",
            "-O2",
            "-fPIC",
            "-flto",
            "-D_GNU_SOURCE",
            "-c",
            ROOT / "native/runtime.c",
            "-o",
            wrapper,
        ],
        build,
    )
    linker = str(llvm_bin / "llvm-link") if wasm else "llvm-link"
    combined = stage / "library.bc"
    run([linker, bitcode, wrapper, "-o", combined], build)
    if wasm:
        run(
            [
                *driver,
                combined,
                "-O2",
                "--no-entry",
                "-sALLOW_MEMORY_GROWTH=1",
                "-sSTACK_SIZE=4194304",
                "-sMODULARIZE=1",
                "-sEXPORT_ES6=1",
                "-sENVIRONMENT=worker,node",
                "-sFILESYSTEM=0",
                "-sEXPORTED_FUNCTIONS=_pgwhatif_request,_pgwhatif_free,_pgwhatif_abi_version,_malloc,_free",
                "-sEXPORTED_RUNTIME_METHODS=ccall,UTF8ToString,stringToNewUTF8",
                "-o",
                stage / "engine.mjs",
            ],
            build,
        )
        for name in ("engine.mjs", "engine.wasm"):
            publish(stage / name, out / name)
        for name, content in web_assets(ROOT).items():
            (stage / name).write_bytes(content)
            publish(stage / name, out.parent / name)
    else:
        if sys.platform == "darwin":
            library = stage / "libpgwhatif.dylib"
            link_flags = [
                "-dynamiclib",
                "-Wl,-install_name,@rpath/libpgwhatif.dylib",
                *(f"-Wl,-exported_symbol,_{name}" for name in sorted(PUBLIC_ABI)),
            ]
        else:
            library = stage / "libpgwhatif.so"
            link_flags = [
                "-shared",
                "-Wl,-z,defs",
                f"-Wl,--version-script={ROOT / 'native/exports.map'}",
            ]
        run(
            [
                *driver,
                combined,
                "-O2",
                "-fPIC",
                "-fuse-ld=lld",
                *link_flags,
                "-pthread",
                "-lm",
                "-o",
                library,
            ],
            build,
        )
        audit_native(library)
        publish(library, out / library.name)
    report = stage / "cut-symbols.txt"
    report.write_text("".join(name + "\n" for name in cut_symbols))
    publish(report, out / report.name)
    if target == "extract":
        shutil.copyfile(combined, out / "pgwhatif.bc")
        shutil.copyfile(ROOT / "include/pgwhatif.h", out / "pgwhatif.h")


def lint_c(source: Path, base: Path):
    server_headers = pg_config_path(base, "--includedir-server")
    with tempfile.TemporaryDirectory(dir=base) as directory:
        generated = Path(directory)
        catalog_image(base, generated / "catalog_image.inc")
        planner_settings(source, base, generated / "planner_settings.inc")
        sources = sorted((ROOT / "native").glob("*.c"))
        sources.extend(sorted((ROOT / "tools").glob("*.c")))
        # Internal headers are analyzed through their translation units.
        sources.extend(sorted((ROOT / "include").glob("*.h")))
        run(
            [
                "clang-tidy",
                "--quiet",
                *sources,
                "--",
                "-x",
                "c",
                "-std=gnu2x" if int(base.name.split(".")[0]) >= 19 else "-std=gnu17",
                "-D_GNU_SOURCE",
                "-isystem",
                server_headers,
                "-I",
                generated,
            ],
            ROOT,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", choices=["native", "web", "extract", "lint-c", "check-patches"])
    parser.add_argument("--version", choices=[v.split(".")[0] for v in VERSIONS])
    parser.add_argument("--source-cache", type=Path, default=BUILD / "sources")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if args.target == "lint-c" and args.version is None:
        args.version = next(reversed(VERSIONS)).split(".")[0]
    # Start each upstream make as a top-level build. PostgreSQL skips header
    # generation in submakes, and the caller may override VERSION or other flags.
    for name in ("MAKELEVEL", "MAKEFLAGS", "MFLAGS"):
        os.environ.pop(name, None)
    dest = args.out or (BUILD / "web" if args.target == "web" else ROOT / "pgwhatif/engines")
    if args.target == "extract" and not args.out:
        dest = BUILD / "extracted"
    for version in VERSIONS:
        major = version.split(".")[0]
        if args.version and args.version != major:
            continue
        BUILD.mkdir(exist_ok=True)
        with (BUILD / f"{version}.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            describe = manifest if args.target == "web" else native_manifest
            inputs = describe(version)
            src = source_tree(version, args.source_cache.resolve())
            if args.target == "check-patches":
                with tempfile.TemporaryDirectory() as tmp:
                    overlay(src, Path(tmp), int(major))
                print(f"Checked patches for PostgreSQL {version}", flush=True)
                continue
            base = reference(src, version)
            if args.target == "lint-c":
                lint_c(src, base)
                continue
            out = dest.resolve() / major
            out.mkdir(parents=True, exist_ok=True)
            engine(src, base, out, args.target)
            shutil.copyfile(ROOT / "LICENSE.md", out / "LICENSE.md")
            shutil.copyfile(src / "COPYRIGHT", out / "POSTGRES-LICENSE")
            stamp = out / "manifest.json"
            if describe(version) != inputs:
                raise RuntimeError("Planner sources changed during the build. Rebuild the engine.")
            stamp.write_text(json.dumps(inputs, indent=2) + "\n")
            print(f"Built PostgreSQL {version} {args.target} engine in {out}", flush=True)


if __name__ == "__main__":
    main()
