"""Python views of EXPLAIN trees and PostgreSQL's planner decisions."""

from __future__ import annotations

from dataclasses import KW_ONLY, asdict, dataclass, field
from typing import Any, Literal

type JSONValue = str | int | float | bool | None | list[JSONValue] | dict[str, JSONValue]
type JSONObject = dict[str, JSONValue]
type PlanMode = Literal["generic", "custom"]


def _number(properties: JSONObject, name: str) -> float | None:
    value = properties.get(name)
    return value if isinstance(value, (int, float)) and not isinstance(value, bool) else None


def _text(properties: JSONObject, name: str) -> str | None:
    value = properties.get(name)
    return value if isinstance(value, str) else None


@dataclass(slots=True)
class PlanNode:
    """One EXPLAIN operation. properties retains version- and node-specific PostgreSQL fields."""

    node_type: str
    _: KW_ONLY
    children: list[PlanNode] = field(default_factory=list)
    properties: JSONObject = field(default_factory=dict)

    @property
    def relation_name(self) -> str | None:
        return _text(self.properties, "Relation Name")

    @property
    def index_name(self) -> str | None:
        return _text(self.properties, "Index Name")

    @property
    def schema(self) -> str | None:
        return _text(self.properties, "Schema")

    @property
    def alias(self) -> str | None:
        return _text(self.properties, "Alias")

    @property
    def filter(self) -> str | None:
        return _text(self.properties, "Filter")

    @property
    def index_cond(self) -> str | None:
        return _text(self.properties, "Index Cond")

    @property
    def join_type(self) -> str | None:
        return _text(self.properties, "Join Type")

    @property
    def startup_cost(self) -> float | None:
        return _number(self.properties, "Startup Cost")

    @property
    def total_cost(self) -> float | None:
        return _number(self.properties, "Total Cost")

    @property
    def plan_rows(self) -> float | None:
        return _number(self.properties, "Plan Rows")

    @property
    def plan_width(self) -> float | None:
        return _number(self.properties, "Plan Width")

    @property
    def actual_rows(self) -> float | None:
        return _number(self.properties, "Actual Rows")

    @property
    def actual_loops(self) -> float | None:
        return _number(self.properties, "Actual Loops")

    @property
    def actual_total_time(self) -> float | None:
        return _number(self.properties, "Actual Total Time")

    @classmethod
    def _decode(cls, node: dict[str, Any]) -> PlanNode:
        props = node.copy()
        node_type = props.pop("Node Type")
        # Keep an explicit empty Plans array when round-tripping observed JSON.
        children = props.pop("Plans") if props.get("Plans") else []
        return cls(node_type, children=[cls._decode(child) for child in children], properties=props)

    def to_dict(self) -> JSONObject:
        result = {**self.properties, "Node Type": self.node_type}
        if self.children:
            result["Plans"] = [child.to_dict() for child in self.children]
        return result


@dataclass(slots=True)
class Explain:
    plan: PlanNode
    _: KW_ONLY
    properties: JSONObject = field(default_factory=dict)

    @property
    def planning_time(self) -> float | None:
        return _number(self.properties, "Planning Time")

    @property
    def execution_time(self) -> float | None:
        return _number(self.properties, "Execution Time")

    @classmethod
    def _decode(cls, document: dict[str, Any]) -> Explain:
        props = document.copy()
        return cls(PlanNode._decode(props.pop("Plan")), properties=props)

    def to_dict(self) -> JSONObject:
        return {**self.properties, "Plan": self.plan.to_dict()}


@dataclass(slots=True)
class IndexDescription:
    name: str
    schema: str
    table: str
    method: str
    unique: bool
    partial: bool


@dataclass(slots=True)
class SourceSpan:
    """Half-open UTF-8 byte offsets in the submitted SQL."""

    kind: Literal[
        "projection", "filter", "group", "having", "order", "limit", "offset", "join", "relation"
    ]
    start: int
    end: int
    _: KW_ONLY
    name: str | None = None
    schema: str | None = None
    alias: str | None = None


@dataclass(slots=True, kw_only=True)
class RelationEvent:
    query_block: int = 0
    number: int
    name: str
    kind: Literal["relation"] = "relation"


@dataclass(slots=True, kw_only=True)
class SelectivityEvent:
    query_block: int = 0
    fraction: float
    operator: str | None = None
    kind: Literal["selectivity"] = "selectivity"


@dataclass(slots=True, kw_only=True)
class EstimatorColumn:
    equality_indexed: bool = False
    relation_number: int
    schema: str
    table: str
    name: str


@dataclass(slots=True, kw_only=True)
class EstimatorEvent:
    query_block: int = 0
    fraction: float
    function: str
    operator: str
    columns: list[EstimatorColumn]
    kind: Literal["estimator"] = "estimator"


@dataclass(slots=True, kw_only=True)
class _Path:
    query_block: int = 0
    group: int
    path: str
    relations: list[int]
    rows: float
    startup_cost: float
    total_cost: float
    index: str | None = None


@dataclass(slots=True, kw_only=True)
class PathEvent(_Path):
    decision: Literal["retained", "displaced", "dominated"]
    kind: Literal["path"] = "path"


@dataclass(slots=True, kw_only=True)
class ComparisonEvent(_Path):
    alternative: str
    partial: bool
    alternative_startup_cost: float
    alternative_cost: float
    order_keys: int
    alternative_order_keys: int
    required_outer: int
    alternative_required_outer: int
    alternative_index: str | None = None
    kind: Literal["comparison"] = "comparison"


type TraceEvent = RelationEvent | EstimatorEvent | SelectivityEvent | PathEvent | ComparisonEvent

_EVENTS: dict[str, type[RelationEvent | SelectivityEvent | PathEvent | ComparisonEvent]] = {
    "relation": RelationEvent,
    "selectivity": SelectivityEvent,
    "path": PathEvent,
    "comparison": ComparisonEvent,
}


def _decode_event(event: dict[str, Any]) -> TraceEvent:
    if event["kind"] == "estimator":
        return EstimatorEvent(
            **{**event, "columns": [EstimatorColumn(**c) for c in event["columns"]]}
        )
    return _EVENTS[event["kind"]](**event)


@dataclass(slots=True, kw_only=True)
class PlanResult:
    origin: Literal["observed", "simulated"]
    explain: Explain
    warnings: list[str]
    trace: list[TraceEvent]
    observed: Explain | None = None
    version: str | None = None
    mode: PlanMode | None = None
    source_spans: list[SourceSpan] = field(default_factory=list)
    trace_truncated: bool = False

    @property
    def root(self) -> PlanNode:
        return self.explain.plan

    @classmethod
    def _decode(cls, response: dict[str, Any]) -> PlanResult:
        observed = response.get("observed")
        return cls(
            origin=response["origin"],
            explain=Explain._decode(response["explain"][0]),
            warnings=response["warnings"],
            trace=[_decode_event(event) for event in response["trace"]],
            observed=Explain._decode(observed[0]) if observed else None,
            version=response.get("version"),
            mode=response.get("mode"),
            source_spans=[SourceSpan(**span) for span in response.get("source_spans", [])],
            trace_truncated=response.get("trace_truncated", False),
        )

    def to_dict(self) -> JSONObject:
        """Serialize to the same JSON-compatible response as the C and browser APIs."""
        result: JSONObject = {
            "origin": self.origin,
            "explain": [self.explain.to_dict()],
            "warnings": [*self.warnings],
            "trace": [_event_fields(e) for e in self.trace],
        }
        if self.origin == "simulated":
            result.update(
                version=self.version,
                mode=self.mode,
                observed=[self.observed.to_dict()] if self.observed else None,
                source_spans=[_event_fields(s) for s in self.source_spans],
                trace_truncated=self.trace_truncated,
            )
        return result


def _event_fields(event: TraceEvent | SourceSpan) -> JSONObject:
    return {key: value for key, value in asdict(event).items() if value is not None}
