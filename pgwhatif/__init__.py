"""Run a PostgreSQL planner against a private catalog snapshot."""

from __future__ import annotations

import ctypes
import functools
import json
import re
import sys
from collections.abc import Sequence
from dataclasses import fields, is_dataclass
from pathlib import Path
from typing import Any, cast

from .catalog import (
    Column,
    ColumnStats,
    DistinctCount,
    ExtendedStatistics,
    ForeignKey,
    FunctionalDependency,
    Index,
    IndexDefinition,
    PartitionKey,
    PartitionParent,
    Relation,
    Snapshot,
)
from .results import (
    ComparisonEvent,
    EstimatorEvent,
    Explain,
    IndexDescription,
    JSONObject,
    JSONValue,
    PathEvent,
    PlanMode,
    PlanNode,
    PlanResult,
    RelationEvent,
    SelectivityEvent,
    SourceSpan,
    TraceEvent,
)

__all__ = [
    "Column",
    "ColumnStats",
    "ComparisonEvent",
    "EstimatorEvent",
    "Explain",
    "DistinctCount",
    "ExtendedStatistics",
    "ForeignKey",
    "FunctionalDependency",
    "IndexDefinition",
    "Index",
    "IndexDescription",
    "JSONObject",
    "JSONValue",
    "PartitionKey",
    "PartitionParent",
    "PathEvent",
    "PlanError",
    "PlanMode",
    "PlanNode",
    "PlanResult",
    "Relation",
    "RelationEvent",
    "SelectivityEvent",
    "Snapshot",
    "SourceSpan",
    "TraceEvent",
    "describe_index",
    "plan",
    "versions",
]
versions = tuple(
    sorted(
        int(release.split(".")[0])
        for release in json.loads(Path(__file__).with_name("versions.json").read_bytes())
    )
)


class PlanError(ValueError):
    """PostgreSQL rejected the request or could not model an input."""


@functools.lru_cache(maxsize=len(versions))
def _engine(major: int) -> ctypes.CDLL:
    library = "libpgwhatif.dylib" if sys.platform == "darwin" else "libpgwhatif.so"
    path = Path(__file__).parent / "engines" / str(major) / library
    try:
        engine = ctypes.CDLL(str(path))
        version = engine.pgwhatif_abi_version
    except (OSError, AttributeError) as exc:
        raise RuntimeError(
            f"Build the PostgreSQL {major} planner with tools/build.py native."
        ) from exc
    version.argtypes = []
    version.restype = ctypes.c_uint
    if version() != 2:
        raise RuntimeError(f"Incompatible PostgreSQL {major} planner ABI.")
    engine.pgwhatif_request.argtypes = [ctypes.c_char_p]
    engine.pgwhatif_request.restype = ctypes.c_void_p
    engine.pgwhatif_free.argtypes = [ctypes.c_void_p]
    engine.pgwhatif_free.restype = None
    return engine


def _encode(value: object) -> dict[str, object]:
    if not is_dataclass(value) or isinstance(value, type):
        raise TypeError(f"Cannot encode {type(value).__name__} as planner JSON")
    # Let the encoder visit nested tables on demand, including large partition hierarchies.
    return {f.name: v for f in fields(value) if (v := getattr(value, f.name)) is not None}


def _request(request: dict[str, object], major: int) -> dict[str, Any]:
    engine = _engine(major)
    payload = json.dumps(request, allow_nan=False, default=_encode).encode("utf-8")
    address = engine.pgwhatif_request(payload)
    if not address:
        raise MemoryError("Unable to allocate the planner response.")
    try:
        document = json.loads(ctypes.string_at(address))
    finally:
        engine.pgwhatif_free(address)
    if "error" in document:
        raise PlanError(document["error"])
    return cast(dict[str, Any], document)


def describe_index(definition: str, *, version: int = versions[-1]) -> IndexDescription:
    """Parse one named CREATE INDEX on a schema-qualified table for the selected major."""
    if version not in versions:
        raise ValueError(f"Unsupported PostgreSQL major {version!r}. Choose one of {versions}.")
    return IndexDescription(**_request({"describe_index": definition}, version))


def plan(
    source: str | JSONObject | list[JSONObject] | Explain,
    *,
    version: int | None = None,
    snapshot: Snapshot | JSONObject | None = None,
    sql: str | None = None,
    explain: str | JSONObject | list[JSONObject] | Explain | None = None,
    parameter_types: Sequence[str] | None = None,
    parameters: Sequence[str | int | float | bool | None] | None = None,
    mode: PlanMode | None = None,
    trace: bool = True,
    hypothetical_indexes: Sequence[str | IndexDefinition | JSONObject] | None = None,
) -> PlanResult:
    """Plan SQL, inspect EXPLAIN output, or compare the two. Return a structured planner result.

    Select the engine from version, then snapshot.version, then the latest shipped
    major. To replan an imported EXPLAIN tree, supply the original SQL via sql.
    """
    snapshot_version = (
        snapshot.version if isinstance(snapshot, Snapshot) else (snapshot or {}).get("version")
    )
    major = version if version is not None else snapshot_version
    if major is None:
        major = versions[-1]
    if not isinstance(major, int) or major not in versions:
        raise ValueError(f"Unsupported PostgreSQL major {major!r}. Choose one of {versions}.")
    observed = isinstance(source, (list, dict, Explain)) or (
        isinstance(source, str)
        and (
            source.lstrip().startswith(("[", "{", "QUERY PLAN"))
            or re.match(
                r'^\s*[A-Z](?:[\w .$()\t-]|"[^"\n]*")*?(?<=\s)\(cost=\d+(?:\.\d+)?\.\.\d+',
                source,
            )
            is not None
        )
    )
    if observed and explain is not None:
        raise ValueError("Supply one observed EXPLAIN document.")
    if sql is not None and not observed:
        raise ValueError("Use sql with an imported EXPLAIN document.")
    request: dict[str, object] = {
        "sql": (sql or "") if observed else source,
        "snapshot": snapshot if snapshot is not None else {},
        "trace": trace,
        "hypothetical_indexes": list(hypothetical_indexes or ()),
        "parameter_types": list(parameter_types or ()),
    }
    if mode is not None:
        request["mode"] = mode
    if parameters is not None:
        request["parameters"] = list(parameters)
    baseline = source if observed else explain
    if baseline is not None:
        request["explain"] = baseline.to_dict() if isinstance(baseline, Explain) else baseline
    return PlanResult._decode(_request(request, major))
