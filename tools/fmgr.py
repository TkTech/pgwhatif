"""Filter PostgreSQL's generated function table and review changes between releases."""

import argparse
import re
from collections.abc import Iterator
from pathlib import Path
from typing import NamedTuple, Self

from planner_builtins import PLANNER_BUILTINS

TABLE_HEADER = "const FmgrBuiltin fmgr_builtins[] = {"
UNSUPPORTED = "pgwhatif_unsupported_builtin"
# Gen_fmgrtab.pl emits one initializer per line. Only the final field is rewritten.
ENTRY = re.compile(
    r'\s*\{\s*\d+,\s*\d+,\s*(?:true|false),\s*(?:true|false),\s*"[^"]+",\s*(\w+)\s*\},?\s*'
)


class Table(NamedTuple):
    prefix: str
    rows: str
    suffix: str

    @classmethod
    def parse(cls, source: str) -> Self:
        prefix, start, body = source.partition(TABLE_HEADER + "\n")
        rows, end, suffix = body.partition("\n};")
        if not start or not end or not rows:
            raise ValueError("Missing PostgreSQL fmgr_builtins table")
        return cls(prefix + start, rows, end + suffix)

    def entries(self) -> Iterator[re.Match[str]]:
        for line in self.rows.splitlines():
            match = ENTRY.fullmatch(line)
            if not match:
                raise ValueError(f"Unexpected fmgr_builtins entry: {line}")
            yield match


def fmgr_table(source: str) -> str:
    table = Table.parse(source)
    rows = []
    for entry in table.entries():
        line = entry.string
        if entry[1] not in PLANNER_BUILTINS:
            line = line[: entry.start(1)] + UNSUPPORTED + line[entry.end(1) :]
        rows.append(line)
    header = '#include "utils/fmgrtab.h"'
    if table.prefix.count(header) != 1:
        raise ValueError("Missing PostgreSQL fmgrtab.h include")
    prefix = table.prefix.replace(
        header, f"{header}\nextern Datum {UNSUPPORTED}(PG_FUNCTION_ARGS);"
    )
    return prefix + "\n".join(rows) + table.suffix


def main():
    parser = argparse.ArgumentParser(
        description="Compare the C dispatch targets in two generated PostgreSQL fmgrtab.c files."
    )
    parser.add_argument("old", type=Path)
    parser.add_argument("new", type=Path)
    args = parser.parse_args()
    old, new = (
        {entry[1] for entry in Table.parse(path.read_text()).entries()}
        for path in (args.old, args.new)
    )
    for label, names in (("added", new - old), ("removed", old - new)):
        for name in sorted(names):
            status = "allowed" if name in PLANNER_BUILTINS else "unsupported"
            print(f"{label} {name} ({status})")


if __name__ == "__main__":
    main()
