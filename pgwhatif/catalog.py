"""Inputs for the planner's synthetic catalog. Omitted estimates use PostgreSQL defaults."""

from dataclasses import dataclass, field
from typing import Literal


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
    nullable: bool | None = None
    inherited_stats: ColumnStats | None = None


@dataclass(slots=True, kw_only=True)
class _IndexSize:
    rows: float | None = None
    pages: int | None = None
    tree_height: int | None = None


@dataclass(slots=True)
class IndexDefinition(_IndexSize):
    """A CREATE INDEX statement for a catalog or hypothetical index."""

    definition: str
    name: str | None = None
    primary: bool | None = None
    immediate: bool | None = None


@dataclass(slots=True)
class Index(_IndexSize):
    """An existing index on named columns. Use IndexDefinition for expression or partial indexes."""

    name: str
    columns: list[str]
    method: str | None = None
    unique: bool | None = None
    primary: bool | None = None
    immediate: bool | None = None


@dataclass(slots=True)
class PartitionKey:
    strategy: Literal["range", "list", "hash"]
    columns: list[str]


@dataclass(slots=True)
class PartitionParent:
    name: str
    bounds: str
    schema: str | None = None


@dataclass(slots=True)
class ForeignKey:
    columns: list[str]
    ref_relation: str
    ref_columns: list[str]
    ref_schema: str | None = None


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
    ndistinct: list[DistinctCount] = field(default_factory=list)
    dependencies: list[FunctionalDependency] = field(default_factory=list)
    inherited: bool = False


@dataclass(slots=True)
class Relation:
    name: str
    columns: list[Column]
    schema: str | None = None
    rows: float | None = None
    pages: int | None = None
    all_visible_pages: int | None = None
    catalog_tuples: float | None = None
    catalog_pages: int | None = None
    indexes: list[Index | IndexDefinition] | None = None
    partition_by: PartitionKey | None = None
    partition_parent: PartitionParent | None = None
    foreign_keys: list[ForeignKey] | None = None
    extended_statistics: list[ExtendedStatistics] | None = None


@dataclass(slots=True, kw_only=True)
class Snapshot:
    relations: list[Relation] = field(default_factory=list)
    version: int | None = None
    format: Literal[1] = 1
    search_path: list[str] | None = None
    settings: dict[str, str] | None = None
    as_of_unix_ms: int | None = None
