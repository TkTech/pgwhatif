"""Inputs for the planner's synthetic catalog. Omitted estimates use PostgreSQL defaults."""

from dataclasses import dataclass, field
from typing import Any, Literal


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
    default_expr: str | None = None
    identity: str | None = None
    generated: str | None = None
    generation_expr: str | None = None
    collation: str | None = None


@dataclass(slots=True, kw_only=True)
class _IndexSize:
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
    """A CREATE INDEX statement for a catalog or hypothetical index."""

    definition: str
    name: str | None = None
    primary: bool | None = None
    immediate: bool | None = None
    columns: list[str] | None = None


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
    ndistinct: list[DistinctCount] = field(default_factory=list)
    dependencies: list[FunctionalDependency] = field(default_factory=list)
    inherited: bool = False


@dataclass(slots=True)
class Check:
    expression: str
    name: str | None = None
    validated: bool = True
    no_inherit: bool = False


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
    checks: list[Check] | None = None
    checks_incomplete: bool = False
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
    database_collation: str | None = None

    def index(self, name: str, *, schema: str | None = None) -> Index | IndexDefinition:
        """Look up a mutable index by its exact catalog name. Qualify ambiguous names with schema."""
        from . import describe_index, versions

        matches = []
        for relation in self.relations:
            namespace = relation.schema if relation.schema is not None else "public"
            if schema is not None and namespace != schema:
                continue
            for index in relation.indexes or ():
                index_name = index.name
                if index_name is None and isinstance(index, IndexDefinition):
                    major = self.version if self.version is not None else versions[-1]
                    index_name = describe_index(index.definition, version=major).name
                if index_name == name:
                    matches.append((namespace, index))

        if not matches:
            location = f" in schema {schema!r}" if schema is not None else ""
            raise KeyError(f"No index named {name!r}{location}")
        if len(matches) > 1:
            schemas = ", ".join(repr(namespace) for namespace, _ in matches)
            raise KeyError(f"Ambiguous index {name!r}. Matching schemas: {schemas}")
        return matches[0][1]

    def apply(self, sql: str) -> "Snapshot":
        """Return an independent snapshot after applying the DDL in order."""
        from . import _request, versions

        major = self.version if self.version is not None else versions[-1]
        if major not in versions:
            raise ValueError(f"Unsupported PostgreSQL major {major!r}. Choose one of {versions}.")
        return Snapshot.from_dict(_request({"apply": sql, "snapshot": self}, major))

    @classmethod
    def from_dict(cls, document: dict[str, Any]) -> "Snapshot":
        """Decode a materialized catalog, including nested statistics and indexes."""

        def relation(row: dict[str, Any]) -> Relation:
            data = dict(row)
            data["columns"] = []
            for col in row["columns"]:
                if (stats := col.get("inherited_stats")) is not None:
                    col = dict(col, inherited_stats=ColumnStats(**stats))
                data["columns"].append(Column(**col))
            if row.get("checks") is not None:
                data["checks"] = [Check(**c) for c in row["checks"]]
            if row.get("indexes") is not None:
                data["indexes"] = [
                    (IndexDefinition if "definition" in i else Index)(**i) for i in row["indexes"]
                ]
            for key, model in [
                ("partition_by", PartitionKey),
                ("partition_parent", PartitionParent),
            ]:
                if row.get(key) is not None:
                    data[key] = model(**row[key])
            if row.get("foreign_keys") is not None:
                data["foreign_keys"] = [ForeignKey(**fk) for fk in row["foreign_keys"]]
            if row.get("extended_statistics") is not None:
                data["extended_statistics"] = [
                    ExtendedStatistics(
                        **{
                            **s,
                            "ndistinct": [DistinctCount(**n) for n in s.get("ndistinct", [])],
                            "dependencies": [
                                FunctionalDependency(**d) for d in s.get("dependencies", [])
                            ],
                        }
                    )
                    for s in row["extended_statistics"]
                ]
            return Relation(**data)

        data = dict(document)
        data["relations"] = [relation(r) for r in document.get("relations", [])]
        return cls(**data)
