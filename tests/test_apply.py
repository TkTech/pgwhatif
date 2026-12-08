import json
from dataclasses import asdict

import pytest

from pgwhatif import Column, IndexDefinition, PlanError, Relation, Snapshot, plan


def test_index_lookup(major):
    definition = IndexDefinition('CREATE INDEX "By.Id" ON public.orders(id)')
    base = Snapshot(
        version=major, relations=[Relation("orders", [Column("id", "int")], indexes=[definition])]
    )
    assert base.index("By.Id") is definition
    folded = IndexDefinition("CREATE INDEX By_Id ON public.orders(id)")
    base.relations[0].indexes.append(folded)
    assert base.index("by_id") is folded
    with pytest.raises(KeyError, match="No index"):
        base.index("By_Id")
    proposed = base.apply(
        'CREATE TABLE archive.orders(id int); CREATE INDEX "By.Id" ON archive.orders(id)'
    )
    with pytest.raises(KeyError, match="public.*archive"):
        proposed.index("By.Id")
    with pytest.raises(KeyError, match="No index"):
        proposed.index("by.id", schema="archive")
    proposed.index("By.Id", schema="public").pages = 12
    assert proposed.index("By.Id", schema="public").pages == 12
    assert definition.pages is None


def test_apply_round_trip(major):
    original = Snapshot(version=major).apply(
        'CREATE TABLE sales."Orders" (id bigint PRIMARY KEY, v int DEFAULT 4 NOT NULL)'
    )
    ddl = 'CREATE INDEX "by V" ON sales."Orders" (v);'
    proposed = original.apply(ddl)
    restored = Snapshot.from_dict(json.loads(json.dumps(asdict(proposed))))
    assert restored == proposed and len(original.relations[0].indexes) == 1
    result = plan('INSERT INTO sales."Orders" (id) VALUES (1)', snapshot=restored)
    assert result.root.children[0].properties["Output"] == ["'1'::bigint", "4"]
    with pytest.raises(PlanError, match="statement 2.*constraint"):
        proposed.apply('DROP INDEX sales."by V"; DROP INDEX sales."Orders_pkey"')
    assert proposed.apply('DROP INDEX sales."by V"') == original


def test_partition_indexes_follow_the_parent(major):
    snapshot = Snapshot(version=major).apply("""
        CREATE TABLE events (n int, label text) PARTITION BY RANGE(n);
        CREATE TABLE recent PARTITION OF events FOR VALUES FROM (1) TO (10);
        CREATE TABLE archive PARTITION OF events DEFAULT;
        CREATE INDEX already_here ON public.recent(n);
        CREATE INDEX by_day ON public.events(n)
    """)
    with pytest.raises(PlanError, match="partition key"):
        snapshot.apply("CREATE UNIQUE INDEX by_label ON public.events(label)")
    for name in ("already_here", "archive_n_idx"):
        assert snapshot.index(name).parent_index == "by_day"
    with pytest.raises(PlanError, match="belongs to"):
        snapshot.apply("DROP INDEX public.archive_n_idx")
    assert all(not r.indexes for r in snapshot.apply("DROP INDEX public.by_day").relations)


def test_schema_expressions_and_foreign_keys(apply, check):
    snapshot = apply(
        {},
        """
        CREATE TABLE public.parent (id int PRIMARY KEY);
        CREATE TABLE public.child (
            id integer REFERENCES public.parent(id),
            price integer DEFAULT (1 + 4),
            total integer GENERATED ALWAYS AS (price * 2) STORED,
            CHECK (price > 0)
        )
    """,
    )
    child = snapshot["relations"][1]
    assert child["foreign_keys"][0]["ref_columns"] == ["id"]
    assert child["checks"][0]["expression"] == "price > 0"
    result = check("INSERT INTO child(id) VALUES(3)", snapshot)
    assert result["explain"][0]["Plan"]["Plans"][0]["Output"] == ["3", "5", "NULL::integer"]


@pytest.mark.parametrize(
    ("clause", "reason"),
    [
        ("CREATE TABLE t () INHERITS (p)", "inheritance"),
        ("CREATE TABLE t (LIKE p INCLUDING ALL)", "LIKE"),
        ("CREATE TABLE IF NOT EXISTS p (a text)", "IF NOT EXISTS"),
        ("CREATE TEMP TABLE t (a int)", "plain CREATE TABLE"),
        ("CREATE TABLE t (a int, UNIQUE(a, a))", "appears twice"),
        ("CREATE TABLE t (a int) WITH (parallel_workers=0)", "options"),
        ("CREATE TABLE t (a int) TABLESPACE pg_default", "tablespace"),
        ("CREATE TABLE t AS SELECT 1 AS a", "snapshot edits accept"),
        ("CREATE TABLE t (a int UNIQUE DEFERRABLE)", "deferrable"),
        ("CREATE TABLE t (a text COLLATE missing)", "collation"),
    ],
)
def test_unsupported_ddl(apply, clause, reason):
    with pytest.raises(PlanError, match=reason):
        apply({}, clause)


def test_captured_serial_default_is_lazy(major):
    snapshot = Snapshot.from_dict(
        {
            "version": major,
            "relations": [
                {
                    "name": "orders",
                    "columns": [
                        {
                            "name": "id",
                            "type": "int",
                            "default_expr": "nextval('orders_id_seq'::regclass)",
                        }
                    ],
                }
            ],
        }
    ).apply("CREATE INDEX by_id ON public.orders(id)")
    for sql in ["SELECT id FROM orders", "INSERT INTO orders(id) VALUES (1)"]:
        assert plan(sql, snapshot=snapshot).root
    with pytest.raises(PlanError, match="default for orders.id"):
        plan("INSERT INTO orders DEFAULT VALUES", snapshot=snapshot)


def test_foreign_key_protects_unique_index(major):
    snapshot = Snapshot(version=major).apply("""
        CREATE TABLE p (id int);
        CREATE UNIQUE INDEX u ON public.p(id);
        CREATE TABLE c (parent_id int REFERENCES p(id))
    """)
    with pytest.raises(PlanError, match="foreign key"):
        snapshot.apply("DROP INDEX public.u")


def test_edits_respect_search_path_and_settings(major):
    base = Snapshot(version=major, settings={"constraint_exclusion": "on"}).apply(
        "CREATE TABLE t (v int CHECK(v > 0))"
    )
    assert plan("SELECT * FROM t WHERE v < 0", snapshot=base).root.node_type == "Result"
    base.settings = {"search_path": "private, public"}
    with pytest.raises(PlanError, match="schema-qualify"):
        base.apply("CREATE TABLE shadow (v int)")
    assert base.apply("CREATE TABLE private.shadow (v int)").relations[-1].schema == "private"


def test_uncaptured_check_is_required_only_for_constraint_exclusion(check):
    snapshot = {
        "relations": [
            {"name": "t", "columns": [{"name": "v", "type": "int"}], "checks_incomplete": True}
        ]
    }
    assert (
        check("SELECT * FROM t WHERE v = 1", snapshot)["explain"][0]["Plan"]["Node Type"]
        == "Seq Scan"
    )
    with pytest.raises(PlanError, match="uncaptured CHECK constraints on t"):
        check(
            "SELECT * FROM t WHERE v = 1", {**snapshot, "settings": {"constraint_exclusion": "on"}}
        )


def test_captured_index_dependency_survives_partial_catalog(apply):
    indexes = [
        {
            "name": name,
            "columns": ["id"],
            "unique": True,
            "constraint": False,
            "referenced_by_fk": used,
        }
        for name, used in [("required", True), ("redundant", False)]
    ]
    parent = {"name": "p", "columns": [{"name": "id", "type": "int"}], "indexes": indexes}
    with pytest.raises(PlanError, match="foreign key"):
        apply({"relations": [parent]}, "DROP INDEX public.required")
    child = {
        "name": "c",
        "columns": parent["columns"],
        "foreign_keys": [
            {"columns": ["id"], "ref_relation": "p", "ref_columns": ["id"], "ref_index": "required"}
        ],
    }
    edited = apply({"relations": [parent, child]}, "DROP INDEX public.redundant")
    assert [i["name"] for i in edited["relations"][0]["indexes"]] == ["required"]


def test_partition_inherits_an_uncaptured_sequence_default(apply, check):
    parent = {
        "name": "p",
        "columns": [
            {"name": "k", "type": "int", "default_expr": "nextval('absent_seq'::regclass)"}
        ],
        "partition_by": {"strategy": "range", "columns": ["k"]},
    }
    edited = apply(
        {"relations": [parent]},
        "CREATE TABLE public.leaf PARTITION OF public.p FOR VALUES FROM (0) TO (10)",
    )
    assert (
        check("SELECT * FROM p WHERE k = 7", edited)["explain"][0]["Plan"]["Relation Name"]
        == "leaf"
    )
