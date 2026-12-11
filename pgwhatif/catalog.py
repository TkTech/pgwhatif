"""Inputs for the planner's synthetic catalog. Omitted estimates use PostgreSQL defaults."""

import json
import math
from collections.abc import Iterator
from dataclasses import KW_ONLY, dataclass, field, fields, is_dataclass
from functools import cache
from typing import Any, Literal, Self, cast, get_args, get_origin


@dataclass(slots=True, kw_only=True)
class ColumnStats:
    null_frac: float | None = None
    avg_width: int | None = None
    n_distinct: float | None = None
    correlation: float | None = None


@dataclass(slots=True)
class Column(ColumnStats):
    name: str
    type: str
    _: KW_ONLY
    nullable: bool | None = None
    not_null_name: str | None = None
    not_null_no_inherit: bool | None = None
    inherited_stats: ColumnStats | None = None
    default_expr: str | None = None
    identity: str | None = None
    owned_sequence: str | None = None
    generated: str | None = None
    generation_expr: str | None = None
    collation: str | None = None


@dataclass(slots=True, kw_only=True)
class IndexColumnStats(ColumnStats):
    """Statistics for an expression key at its one-based index position."""

    position: int


@dataclass(slots=True, kw_only=True)
class _IndexSize:
    tablespace_options: list[str] | None = None
    expression_stats: list[IndexColumnStats] | None = None
    valid: bool | None = None
    rows: float | None = None
    pages: int | None = None
    tree_height: int | None = None
    referenced_by_fk: bool | None = None
    constraint: bool | None = None
    constraint_keys: list[str] | None = None
    parent_index: str | None = None
    parent_schema: str | None = None


@dataclass(slots=True)
class IndexDefinition(_IndexSize):
    """Index DDL: CREATE INDEX or an index-backed ALTER TABLE ADD CONSTRAINT."""

    definition: str
    _: KW_ONLY
    name: str | None = None
    primary: bool | None = None
    immediate: bool | None = None
    columns: list[str] | None = None


@dataclass(slots=True)
class Index(_IndexSize):
    """An existing index on named columns. Use IndexDefinition for expression or partial indexes."""

    name: str
    columns: list[str]
    _: KW_ONLY
    method: str | None = None
    unique: bool | None = None
    primary: bool | None = None
    immediate: bool | None = None


@dataclass(slots=True)
class PartitionKey:
    strategy: Literal["range", "list", "hash"]
    columns: list[str]
    _: KW_ONLY
    definition: str | None = None


@dataclass(slots=True)
class PartitionParent:
    name: str
    bounds: str
    _: KW_ONLY
    schema: str | None = None


@dataclass(slots=True)
class ForeignKey:
    columns: list[str]
    ref_relation: str
    ref_columns: list[str]
    _: KW_ONLY
    ref_schema: str | None = None
    name: str | None = None
    ref_index: str | None = None


@dataclass(slots=True)
class DistinctCount:
    columns: list[str]
    count: float


@dataclass(slots=True)
class FunctionalDependency:
    determinants: list[str]
    dependent: str
    degree: float


@dataclass(slots=True)
class ExtendedStatistics:
    """Estimates on plain columns. Set inherited when the sample includes descendants.

    PostgreSQL 14 uses tree estimates for partitioned tables and own-row estimates
    for other relations.
    """

    columns: list[str]
    _: KW_ONLY
    ndistinct: list[DistinctCount] = field(default_factory=list)
    dependencies: list[FunctionalDependency] = field(default_factory=list)
    inherited: bool = False


@dataclass(slots=True)
class Check:
    expression: str
    _: KW_ONLY
    name: str | None = None
    validated: bool = True
    no_inherit: bool = False


@dataclass(slots=True)
class Relation:
    name: str
    columns: list[Column]
    _: KW_ONLY
    schema: str | None = None
    rows: float | None = None
    pages: int | None = None
    all_visible_pages: int | None = None
    catalog_tuples: float | None = None
    catalog_pages: int | None = None
    rewrite_rules: list[str] | None = None
    tablespace_options: list[str] | None = None
    access_method: str | None = None
    reloptions: list[str] | None = None
    indexes: list[Index | IndexDefinition] | None = None
    partition_by: PartitionKey | None = None
    partition_parent: PartitionParent | None = None
    checks: list[Check] | None = None
    checks_incomplete: bool = False
    foreign_keys: list[ForeignKey] | None = None
    extended_statistics: list[ExtendedStatistics] | None = None

    def column(self, name: str) -> Column:
        """Return this relation's mutable column with the exact catalog name."""
        matches = [column for column in self.columns if column.name == name]
        if not matches:
            raise KeyError(f"No column named {name!r} on relation {self.name!r}")
        if len(matches) > 1:
            raise KeyError(f"Ambiguous column {name!r} on relation {self.name!r}")
        return matches[0]

    def resize(self, rows: float, *, pages: int | None = None) -> None:
        """Override the heap's row estimate in place, clearing any captured catalog density.

        Captured catalog density takes precedence over the raw rows field during planning.
        Omit pages to keep the current heap size. Explicit index estimates remain independent.
        """
        if self.partition_by is not None:
            raise ValueError("Resize individual partitions of a partitioned table.")
        self.rows = rows
        self.catalog_tuples = None
        self.catalog_pages = None
        if pages is not None:
            self.pages = pages
            if self.all_visible_pages is not None:
                self.all_visible_pages = min(self.all_visible_pages, pages)


def _named_match[T](kind: str, name: str, schema: str | None, matches: list[tuple[str, T]]) -> T:
    if not matches:
        location = f" in schema {schema!r}" if schema is not None else ""
        raise KeyError(f"No {kind} named {name!r}{location}")
    if len(matches) > 1:
        schemas = ", ".join(repr(namespace) for namespace, _ in matches)
        raise KeyError(f"Ambiguous {kind} {name!r}. Matching schemas: {schemas}")
    return matches[0][1]


@dataclass(slots=True, kw_only=True)
class Snapshot:
    relations: list[Relation] = field(default_factory=list)
    version: int | None = None
    format: Literal[1] = 1
    tablespace_options: list[str] | None = None
    require_session_timezone: bool = False
    require_session_intervalstyle: bool = False
    require_session_datestyle: bool = False
    search_path: list[str] | None = None
    settings: dict[str, str] | None = None
    as_of_unix_ms: int | None = None
    database_collation: str | None = None

    def to_json(self) -> str:
        """Serialize this catalog as a format-1 JSON document."""
        return _dump_json(self)

    @classmethod
    def from_json(cls, data: str | bytes | bytearray) -> Self:
        """Load a format-1 catalog. Missing format means 1. Invalid documents raise ValueError."""
        return cls._decode(json.loads(data))

    @classmethod
    def _decode(cls, document: object) -> Self:
        return cast(Self, _decode_value(cls, document, "snapshot"))

    def _scoped_relations(self, schema: str | None) -> Iterator[tuple[str, Relation]]:
        for relation in self.relations:
            namespace = relation.schema if relation.schema is not None else "public"
            if schema is None or namespace == schema:
                yield namespace, relation

    def relation(self, name: str, *, schema: str | None = None) -> Relation:
        """Return a mutable relation from this snapshot. Use schema for ambiguous catalog names."""
        matches = [(ns, rel) for ns, rel in self._scoped_relations(schema) if rel.name == name]
        return _named_match("relation", name, schema, matches)

    def index(self, name: str, *, schema: str | None = None) -> Index | IndexDefinition:
        """Look up a mutable index by its exact catalog name. Qualify ambiguous names with schema."""
        from . import describe_index, versions

        matches = []
        for namespace, relation in self._scoped_relations(schema):
            for index in relation.indexes or ():
                index_name = index.name
                if index_name is None and isinstance(index, IndexDefinition):
                    major = self.version if self.version is not None else versions[-1]
                    index_name = describe_index(index.definition, version=major).name
                if index_name == name:
                    matches.append((namespace, index))

        return _named_match("index", name, schema, matches)

    def apply(self, sql: str) -> "Snapshot":
        """Return an independent snapshot after applying the DDL in order."""
        from . import _request, versions

        major = self.version if self.version is not None else versions[-1]
        if major not in versions:
            raise ValueError(f"Unsupported PostgreSQL major {major!r}. Choose one of {versions}.")
        return self._decode(_request({"apply": sql, "snapshot": self}, major))


def _encode(value: object) -> dict[str, object]:
    if not is_dataclass(value) or isinstance(value, type):
        raise TypeError(f"Cannot encode {type(value).__name__} as planner JSON")
    # Visit nested tables on demand, including large partition hierarchies.
    return {f.name: v for f in fields(value) if (v := getattr(value, f.name)) is not None}


def _dump_json(value: object) -> str:
    return json.dumps(value, default=_encode, allow_nan=False, separators=(",", ":"))


@cache
def _field_types(model: type[Any]) -> dict[str, Any]:
    return {f.name: f.type for f in fields(model)}


def _decode_value(model: Any, value: Any, path: str) -> Any:
    """Read the snapshot's dataclass fields from either saved JSON or a native DDL response."""
    args = get_args(model)
    if type(None) in args:
        if value is None:
            return None
        return _decode_value(args[0], value, path)
    if model == (Index | IndexDefinition):
        model = IndexDefinition if isinstance(value, dict) and "definition" in value else Index
    if is_dataclass(model) and isinstance(model, type):
        if not isinstance(value, dict):
            raise ValueError(f"{path} must be an object")
        types = _field_types(model)
        for key in value:
            if key not in types:
                raise ValueError(f"Unknown field {path}.{key}")
        kwargs = {k: _decode_value(types[k], v, f"{path}.{k}") for k, v in value.items()}
        try:
            return model(**kwargs)
        except TypeError as exc:
            raise ValueError(f"{path}: {exc}") from exc
    origin = get_origin(model)
    if origin is list and isinstance(value, list):
        return [_decode_value(args[0], item, f"{path}[{i}]") for i, item in enumerate(value)]
    if origin is dict and isinstance(value, dict):
        return {k: _decode_value(args[1], v, f"{path}[{k!r}]") for k, v in value.items()}
    if origin is Literal:
        if any(type(value) is type(v) and value == v for v in args):
            return value
        raise ValueError(f"{path} must be one of {args!r}, got {value!r}")
    if model is float and (type(value) is int or type(value) is float and math.isfinite(value)):
        return value
    if model in (str, int, bool) and type(value) is model:
        return value
    raise ValueError(f"{path}: expected {model}, got {type(value).__name__}")
