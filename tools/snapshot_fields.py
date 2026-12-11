"""Generate the native snapshot field allowlist from the public dataclasses."""

import runpy
from dataclasses import fields, is_dataclass
from pathlib import Path
from typing import get_args


def generate(output: Path):
    models = runpy.run_path(str(Path(__file__).resolve().parents[1] / "pgwhatif/catalog.py"))
    entries = []
    for name, cls in models.items():
        if not isinstance(cls, type) or not is_dataclass(cls) or name.startswith("_"):
            continue
        for field in fields(cls):
            typ = field.type
            args = get_args(typ)
            if type(None) in args:
                typ = args[0]
            children = get_args(typ)
            child = children[0] if children else typ
            if field.name == "indexes":
                target = '"IndexOrDefinition"'
            else:
                target = f'"{child.__name__}"' if is_dataclass(child) else "NULL"
            entries.append(f'    {{"{name}", "{field.name}", {target}}},')
    output.write_text("\n".join(entries) + "\n")
