"""Compile immutable, detoasted planner catalog rows from a pristine reference build."""

import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from stock import pg_config_path

CATALOGS = (
    "pg_namespace",
    "pg_type",
    "pg_proc",
    "pg_cast",
    "pg_operator",
    "pg_opclass",
    "pg_opfamily",
    "pg_amop",
    "pg_amproc",
    "pg_collation",
    "pg_aggregate",
    "pg_am",
    "pg_language",
    "pg_range",
    "pg_class",
    "pg_attribute",
    "pg_constraint",
    "pg_depend",
    "pg_trigger",
    "pg_index",
    "pg_statistic",
    "pg_statistic_ext",
    "pg_statistic_ext_data",
    "pg_inherits",
    "pg_partitioned_table",
    "pg_tablespace",
)


def literal(value):
    return "'" + str(value).replace("'", "''") + "'"


def generate(base: Path, output: Path):
    exporter = Path(__file__).with_name("catalog_export.c")
    with tempfile.TemporaryDirectory(dir=base) as directory:
        work = Path(directory)
        data = work / "data"
        shutil.copytree(base / "template", data)
        module = work / "export.so"
        subprocess.run(
            [
                "cc",
                *(
                    ["-bundle", "-bundle_loader", str(base / "reference/bin/postgres")]
                    if sys.platform == "darwin"
                    else ["-shared"]
                ),
                "-fPIC",
                "-D_GNU_SOURCE",
                "-I" + str(pg_config_path(base, "--includedir-server")),
                exporter,
                "-o",
                module,
            ],
            check=True,
        )
        sql = [
            f"CREATE FUNCTION pgwhatif_export_catalog(oid) RETURNS bytea AS {literal(module)}, "
            "'pgwhatif_export_catalog' LANGUAGE C STRICT;"
        ]
        for name in CATALOGS:
            sql.append(
                f"COPY (SELECT pgwhatif_export_catalog('pg_catalog.{name}'::regclass)) "
                f"TO {literal(work / name)} WITH (FORMAT binary);"
            )
        # Stock installs selectable sets under bare names and include files as *.txt.
        zone_dir = pg_config_path(base, "--sharedir") / "timezonesets"
        sets = sorted(p.name for p in zone_dir.iterdir() if p.is_file() and p.name.isalpha())
        sql.append(
            f"CREATE FUNCTION pgwhatif_export_abbrevs(text) RETURNS bytea AS {literal(module)}, "
            "'pgwhatif_export_abbrevs' LANGUAGE C STRICT;"
        )
        for name in sets:
            sql.append(
                f"COPY (SELECT pgwhatif_export_abbrevs({literal(name)})) "
                f"TO {literal(work / name)} WITH (FORMAT binary);"
            )
        run = subprocess.run(
            [base / "reference/bin/postgres", "--single", "-D", data, "postgres"],
            input="\n".join(sql) + "\n",
            capture_output=True,
            text=True,
            check=True,
        )
        if "ERROR:" in run.stderr:
            raise RuntimeError(run.stderr)
        with output.open("w") as out:
            print("/* Generated from the pinned release's built-in catalog. */", file=out)
            print("static const unsigned char builtin_catalog[] =", file=out)
            for name in (*CATALOGS, *sets):
                if name in sets:
                    print(f";\nstatic const unsigned char abbrevs_{name}[] =", file=out)
                packet = (work / name).read_bytes()
                # COPY BINARY header, one bytea field, end-of-copy marker.
                if packet[:19] != b"PGCOPY\n\xff\r\n\0" + bytes(8) or packet[19:21] != b"\0\1":
                    raise ValueError(f"Invalid COPY header for {name}")
                (length,) = struct.unpack_from("!I", packet, 21)
                blob = packet[25 : 25 + length]
                if packet[25 + length :] != b"\xff\xff":
                    raise ValueError(f"Invalid COPY trailer for {name}")
                for offset in range(0, len(blob), 48):
                    out.write(
                        '"' + "".join(f"\\{b:03o}" for b in blob[offset : offset + 48]) + '"\n'
                    )
            print(";", file=out)
            print(
                "static const struct { const char *name; const unsigned char *data; size_t size; } abbreviation_sets[] = {",
                file=out,
            )
            for name in sets:
                print(f'    {{"{name}", abbrevs_{name}, sizeof(abbrevs_{name}) - 1}},', file=out)
            print("};", file=out)
