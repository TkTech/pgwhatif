"""Extract the release's planner GUC defaults, units, bounds and variable names."""

import csv
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

COSTS = {
    "cpu_index_tuple_cost",
    "cpu_operator_cost",
    "cpu_tuple_cost",
    "cursor_tuple_fraction",
    "effective_cache_size",
    "effective_io_concurrency",
    "from_collapse_limit",
    "geqo",
    "geqo_seed",
    "geqo_threshold",
    "hash_mem_multiplier",
    "join_collapse_limit",
    "max_parallel_workers_per_gather",
    "min_parallel_index_scan_size",
    "min_parallel_table_scan_size",
    "parallel_leader_participation",
    "parallel_setup_cost",
    "parallel_tuple_cost",
    "random_page_cost",
    "recursive_worktable_factor",
    "seq_page_cost",
    "work_mem",
}


def generate(source: Path, base: Path, output: Path):
    # The stock installation is already used to create the immutable catalog.
    # Query a private copy because even a read-only backend updates control files.
    with tempfile.TemporaryDirectory(dir=base) as directory:
        work = Path(directory)
        shutil.copytree(base / "template", work / "data")
        dest = work / "settings.csv"
        destination = str(dest).replace("'", "''")
        sql = f"""
            COPY (
                SELECT name, vartype, boot_val, min_val, max_val, unit
                FROM pg_settings
                ORDER BY name
            ) TO '{destination}' WITH (FORMAT CSV);
        """
        subprocess.run(
            [base / "reference/bin/postgres", "--single", "-j", "-D", work / "data", "postgres"],
            input=sql.strip() + "\n\n",
            capture_output=True,
            text=True,
            check=True,
        )
        with dest.open(newline="") as rows:
            settings = list(csv.reader(rows))
    path = source / "src/backend/utils/misc"
    if (path / "guc_parameters.dat").exists():
        config = (path / "guc_parameters.dat").read_text()
        variables = dict(re.findall(r"\{ name => '([^']+)',[^}]*?variable => '&?(\w+)'", config))
    else:
        config = next(p for p in [path / "guc_tables.c", path / "guc.c"] if p.exists()).read_text()
        variables = dict(
            re.findall(r'\{\s*"([\w.]+)",\s*PGC_.*?\n\s*\},\s*\n\s*&(\w+),', config, re.S)
        )
    types = {"bool": "bool", "integer": "int", "real": "double"}
    metadata = {}
    declarations, entries = [], []
    for name, typ, default, low, high, unit in settings:
        if name in {
            "constraint_exclusion",
            "search_path",
            "TimeZone",
            "DateStyle",
            "IntervalStyle",
            "timezone_abbreviations",
        }:
            metadata[name] = {
                "type": typ,
                "default": {
                    "search_path": "public",
                    "TimeZone": "GMT",
                    "timezone_abbreviations": "Default",
                    "DateStyle": "ISO, MDY",
                }.get(name, default),
                "unit": unit,
            }
        if name not in COSTS and not (name.startswith("enable_") and typ == "bool"):
            continue
        metadata[name] = {"type": typ, "default": default, "unit": unit, "min": low, "max": high}
        variable = variables[name]
        declarations.append(f"extern {types[typ]} {variable};")
        flags = {"": "0", "kB": "GUC_UNIT_KB", "8kB": "GUC_UNIT_BLOCKS"}[unit]
        if typ == "bool":
            default, low, high = ("1" if default == "on" else "0"), "0", "1"
        entries.append(
            f'    {{"{name}", &{variable}, SETTING_{typ.upper()}, {flags}, {default}, {low}, {high}}},'
        )
    output.write_text(
        "\n".join(declarations + ["static const Setting settings[] = {", *entries, "};", ""])
    )
    return metadata
