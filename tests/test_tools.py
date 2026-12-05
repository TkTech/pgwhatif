"""Exercise the extraction and patch tools without an engine build."""

import subprocess
import sys
from pathlib import Path

import overlay as overlays
import pytest
from extraction import DECLARATION, DEFINITION, cut, isolate_globals
from fmgr import fmgr_table

TABLE = """#include "utils/fmgrtab.h"
const FmgrBuiltin fmgr_builtins[] = {
  { 1, 2, true, false, "sql_alias", uuid_eq },
  { 2, 0, false, false, "uuid_eq", gin_compare_future_type }
};
"""


def test_dispatch_selects_c_symbols():
    filtered = fmgr_table(TABLE)
    assert '"sql_alias", uuid_eq }' in filtered
    assert '"uuid_eq", pgwhatif_unsupported_builtin }' in filtered


def test_dispatch_rejects_unknown_row_layout():
    changed = TABLE.replace('"sql_alias", uuid_eq', '"sql_alias", 0, uuid_eq')
    with pytest.raises(ValueError, match="Unexpected fmgr_builtins entry"):
        fmgr_table(changed)


def test_dispatch_diff_reports_changes_by_c_symbol(tmp_path):
    old = tmp_path / "old.c"
    new = tmp_path / "new.c"
    old.write_text(TABLE)
    new.write_text(TABLE.replace('"sql_alias", uuid_eq', '"sql_alias", uuid_ne'))
    tool = Path(__file__).resolve().parents[1] / "tools/fmgr.py"
    diff = subprocess.check_output([sys.executable, tool, old, new], text=True)
    assert diff.splitlines() == ["added uuid_ne (allowed)", "removed uuid_eq (allowed)"]


def test_overlay_reapplies_to_pristine_sources(tmp_path, monkeypatch):
    source = tmp_path / "postgres"
    build = tmp_path / "build"
    source.mkdir()
    (source / "value.c").write_text("int value = 1;\n")
    patches = tmp_path / "patches"
    patches.mkdir()
    common = patches / "value.patch"
    common.write_text(
        "--- a/value.c\n+++ b/value.c\n@@ -1 +1 @@\n-int value = 1;\n+int value = 2;\n"
    )
    variant = patches / "14-16"
    variant.mkdir()
    (variant / "value.patch").write_text(
        "--- a/value.c\n+++ b/value.c\n@@ -1 +1 @@\n-int value = 2;\n+int value = 3;\n"
    )
    monkeypatch.setattr(overlays, "ROOT", tmp_path)

    for major, value in [(14, 3), (16, 3), (17, 2)]:
        overlays.overlay(source, build, major)
        assert (build / "value.c").read_text() == f"int value = {value};\n"

    common.unlink()
    overlays.overlay(source, build, 17)
    assert (build / "value.c").read_text() == (source / "value.c").read_text() == "int value = 1;\n"


def test_cut_preserves_allowed_and_private_definitions():
    ir = """define i32 @planner(i32 %x) {
  ret i32 %x
}
define internal void @helper() {
  ret void
}
define dso_local i32 @storage(ptr byval(i32) %page) #0 {
  ret i32 0
}
"""
    result = cut(ir, DEFINITION, {"planner"}.__contains__, keep_private=True)
    assert ir[: ir.index("define dso_local")] in result
    assert (
        """define i32 @storage(ptr byval(i32) %page) {
  call void @pgwhatif_unavailable(ptr @.pgwhatif_service.0)
  unreachable
}"""
        in result
    )
    assert r'c"storage\00"' in result


def test_cut_darwin_declaration_preserves_label_and_normalizes_diagnostic():
    ir = r"""declare extern_weak i32 @"\01_host_call"(ptr byval(i32)) memory(read)
declare void @pgwhatif_unavailable(ptr)
"""
    result = cut(ir, DECLARATION, {"pgwhatif_unavailable"}.__contains__)
    assert r'define i32 @"\01_host_call"(ptr byval(i32)) {' in result
    assert r'@.pgwhatif_host.0 = private constant [10 x i8] c"host_call\00"' in result
    assert result.count("declare void @pgwhatif_unavailable(ptr)") == 1


def test_isolate_globals_saves_writable_aggregates_and_excludes_constants():
    result = isolate_globals("""@TopMemoryContext = internal global ptr null
@state = private global { i32, { i64, [2 x ptr] } } zeroinitializer
@label = private constant i8 1
""")
    assert (
        "@.planner_saved_1 = private global { i32, { i64, [2 x ptr] } } zeroinitializer" in result
    )
    assert "select i1 %restore, ptr @.planner_saved_1, ptr @state" in result
    assert "select i1 %restore, ptr @state, ptr @.planner_saved_1" in result
    assert "getelementptr ({ i32, { i64, [2 x ptr] } }, ptr null, i32 1)" in result
    assert "ptr @label" not in result


def test_isolate_globals_rejects_unrecognized_memory_state():
    with pytest.raises(ValueError, match="missing PostgreSQL memory state"):
        isolate_globals("@TopMemoryContext = external global ptr")
