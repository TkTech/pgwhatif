"""Cut backend services at LLVM function boundaries and retain the public ABI closure."""

import hashlib
import inspect
import os
import re
import subprocess
from concurrent.futures import ThreadPoolExecutor

# Whole modules used by the parser, planner and its value computations.
SUBSYSTEMS = {
    "optimizer",
    "parser",
    "nodes",
    "partitioning",
    "rewrite",
    "regex",
    "lib",
    "statistics",
}
SUPPORT = {
    "aclchk",
    "amapi",
    "attoptcache",
    "brin",
    "brin_bloom",
    "brin_inclusion",
    "brin_minmax",
    "brin_minmax_multi",
    "brin_tuple",
    "catalog",
    "catcache",
    "detoast",
    "dynahash",
    "elog",
    "evtcache",
    "execAmi",
    "execExpr",
    "execExprInterp",
    "execGrouping",
    "execIndexing",
    "execPartition",
    "execTuples",
    "execUtils",
    "explain",
    "explain_format",
    "explain_state",
    "fmgr",
    "fmgrtab",
    "genam",
    "ginarrayproc",
    "ginlogic",
    "ginutil",
    "gist",
    "gistproc",
    "gistsplit",
    "gistutil",
    "globals",
    "guc",
    "guc_tables",
    "hash",
    "hashfunc",
    "hashutil",
    "heaptuple",
    "indexam",
    "indexcmds",
    "indextuple",
    "inval",
    "lsyscache",
    "namespace",
    "nbtcompare",
    "nbtree",
    "nbtutils",
    "objectaccess",
    "opclasscmds",
    "operatorcmds",
    "partcache",
    "partition",
    "pg_inherits",
    "pg_operator",
    "plancache",
    "printtup",
    "ps_status",
    "relation",
    "relcache",
    "reloptions",
    "resowner",
    "scankey",
    "spccache",
    "spgkdtreeproc",
    "spgproc",
    "spgquadtreeproc",
    "spgutils",
    "stack_depth",
    "syscache",
    "table",
    "tableam",
    "toast_compression",
    "transam",
    "tupconvert",
    "tupdesc",
    "typcache",
}

# These functions can provide global data to the planner, but their normal
# paths enter backend services. Limit their source modules to specific calls.
LIMITED = {
    "variable": {"check_timezone", "assign_timezone", "check_datestyle", "assign_datestyle"},
    "dependency": {
        "performMultipleDeletions",
        "getObjectClass",
        "new_object_addresses",
        "free_object_addresses",
        "add_exact_object_address",
        "AcquireDeletionLock",
        "ReleaseDeletionLock",
        "CheckUsageOnTypesInSingleRelExpr",
    },
    "objectaddress": {
        "getObjectDescription",
        "get_relkind_objtype",
        "get_object_catcache_oid",
        "get_object_attnum_acl",
        "get_object_attnum_owner",
        "get_object_type",
    },
    "heap": {
        "CheckAttributeNamesTypes",
        "heap_create_with_catalog",
        "pgwhatif_store_not_null",
        "AddRelationNewConstraints",
        "AddRelationNotNullConstraints",
        "StorePartitionBound",
        "StorePartitionKey",
        "CheckAttributeType",
        "cookDefault",
        "pgwhatif_cook_check",
        "check_nested_generated",
        "check_nested_generated_walker",
        "check_virtual_generated_security",
        "check_virtual_generated_security_walker",
        "contains_user_functions_checker",
        "SystemAttributeDefinition",
        "SystemAttributeByName",
    },
    "session": {"InitializeSession"},
    # PG14–16 delegate the return-type check to the exported _ext variant.
    "functions": {"check_sql_fn_retval", "check_sql_fn_retval_ext"},
    "funcapi": {
        "get_func_arg_info",
        "get_func_result_name",
        "get_expr_result_type",
        "get_call_result_type",
        "get_func_result_type",
        "get_expr_result_tupdesc",
        "build_function_result_tupdesc_t",
        "build_function_result_tupdesc_d",
    },
    "attmap": {"build_attrmap_by_name", "make_attrmap", "free_attrmap"},
    "rls": {"check_enable_rls"},
    "tuplesort": {"tuplesort_merge_order"},
    "nodeSubplan": {"ExecInitSubPlan", "EstimateSubplanHashTableSpace"},
    "nodeAgg": {"ExecInitAgg", "hash_agg_entry_size", "hash_agg_set_limits"},
    "define": {
        "defGetString",
        "defGetTypeName",
        "defGetBoolean",
        "defGetInt32",
        "defGetInt64",
        "defGetNumeric",
    },
    "lmgr": {"LockRelationOid", "UnlockRelationOid"},
    "event_trigger": {"EventTriggerCollectAlterTableSubcmd", "trackDroppedObjectsNeeded"},
    "tablecmds": {
        "RemoveRelations",
        "AlterTable",
        "AlterTableGetLockLevel",
        "CheckTableNotInUse",
        "BuildDescForRelation",
        "DefineRelation",
        "pgwhatif_define_fk",
        "pgwhatif_define_partition_key",
    },
    "tablespace": {"GetDefaultTablespace"},
    "tablesample": {"GetTsmRoutine"},
    "system": {"tsm_system_handler"},
    "bernoulli": {"tsm_bernoulli_handler"},
    "nodeHash": {"ExecInitHash", "get_hash_memory_limit", "ExecChooseHashTableSize"},
    "nodeMemoize": {"ExecInitMemoize", "ExecEstimateCacheEntryOverheadBytes"},
    "jit": {"jit_compile_expr"},
    "postgres": {
        "set_stack_base",
        "restore_stack_base",
        "check_stack_depth",
        "stack_is_too_deep",
        "ProcessInterrupts",
    },
    "backend_progress": {
        "pgstat_progress_start_command",
        "pgstat_progress_update_param",
        "pgstat_progress_incr_param",
        "pgstat_progress_end_command",
    },
    "backend_status": {"pgstat_report_query_id"},
    "queryenvironment": {"get_visible_ENR_metadata", "get_ENR"},
    "index": {
        "ReindexIsProcessingIndex",
        "CompareIndexInfo",
        "BuildIndexInfo",
        "index_create",
        "IndexGetRelation",
        "index_check_primary_key",
        "index_constraint_create",
        "pgwhatif_write_index",
    },
    "superuser": {"superuser_arg", "superuser"},
    "amcmds": {"get_table_am_oid", "get_index_am_oid", "get_am_oid"},
    "gistget": {"gistcanreturn"},
    "spgscan": {"spgcanreturn"},
    "xact": {
        "CommandCounterIncrement",
        "GetCurrentTransactionStartTimestamp",
        "GetCurrentStatementStartTimestamp",
        "IsTransactionState",
        "IsInParallelMode",
        "GetCurrentTransactionNestLevel",
        "IsTransactionBlock",
        "IsSubTransaction",
        "GetTopTransactionIdIfAny",
        "GetCurrentTransactionIdIfAny",
        "TransactionIdIsCurrentTransactionId",
    },
    "sequence": {"DefineSequence"},
    "pg_depend": {"getIdentitySequence"},
    # EXPLAIN initializes built-in nodes, but cannot dispatch tuples or run scans.
    "execJunk": {"ExecFindJunkAttributeInTlist"},
    "execProcnode": {"ExecInitNode"},
    "execReplication": {"CheckCmdReplicaIdentity"},
    "execSRF": {"ExecInitFunctionResultSet", "ExecInitTableFunctionResult"},
    "execScan": {"ExecAssignScanProjectionInfo", "ExecAssignScanProjectionInfoWithVarno"},
    "nodeAppend": {"ExecInitAppend"},
    "nodeBitmapAnd": {"ExecInitBitmapAnd"},
    "nodeBitmapHeapscan": {"ExecInitBitmapHeapScan"},
    "nodeBitmapIndexscan": {"ExecInitBitmapIndexScan"},
    "nodeBitmapOr": {"ExecInitBitmapOr"},
    "nodeCtescan": {"ExecInitCteScan"},
    "nodeFunctionscan": {"ExecInitFunctionScan"},
    "nodeGather": {"ExecInitGather"},
    "nodeGatherMerge": {"ExecInitGatherMerge"},
    "nodeGroup": {"ExecInitGroup"},
    "nodeHashjoin": {"ExecInitHashJoin"},
    "nodeIncrementalSort": {"ExecInitIncrementalSort"},
    "nodeIndexonlyscan": {"ExecInitIndexOnlyScan"},
    "nodeIndexscan": {"ExecInitIndexScan"},
    "nodeLimit": {"ExecInitLimit"},
    "nodeLockRows": {"ExecInitLockRows"},
    "nodeMaterial": {"ExecInitMaterial"},
    "nodeMergeAppend": {"ExecInitMergeAppend"},
    "nodeMergejoin": {"ExecInitMergeJoin"},
    "nodeModifyTable": {
        "ExecInitMergeTupleSlots",
        "ExecInitModifyTable",
        "ExecInitStoredGenerated",
    },
    "nodeNestloop": {"ExecInitNestLoop"},
    "nodeProjectSet": {"ExecInitProjectSet"},
    "nodeRecursiveunion": {"ExecInitRecursiveUnion"},
    "nodeResult": {"ExecInitResult"},
    "nodeSamplescan": {"ExecInitSampleScan"},
    "nodeSeqscan": {"ExecInitSeqScan"},
    "nodeSetOp": {"EstimateSetOpHashTableSpace", "ExecInitSetOp"},
    "nodeSort": {"ExecInitSort"},
    "nodeSubqueryscan": {"ExecInitSubqueryScan"},
    "nodeTableFuncscan": {"ExecInitTableFuncScan"},
    "nodeTidrangescan": {"ExecInitTidRangeScan"},
    "nodeTidscan": {"ExecInitTidScan"},
    "nodeUnique": {"ExecInitUnique"},
    "nodeValuesscan": {"ExecInitValuesScan"},
    "nodeWindowAgg": {"ExecInitWindowAgg"},
    "nodeWorktablescan": {"ExecInitWorkTableScan"},
    "trigger": {"CopyTriggerDesc"},
    "tuplestore": {
        "tuplestore_alloc_read_pointer",
        "tuplestore_begin_heap",
        "tuplestore_set_eflags",
        "tuplestore_select_read_pointer",
        "tuplestore_rescan",
    },
    "execMain": {
        "pgwhatif_init_plan_tree",
        "ExecGetRangeTableRelation",
        "ExecGetResultRelCheckAsUser",
        "InitResultRelInfo",
        "CheckValidResultRel",
        "CheckValidResultRelNew",
        "ExecBuildAuxRowMark",
        "ExecFindRowMark",
        "EvalPlanQualInit",
        "EvalPlanQualInitExt",
        "EvalPlanQualSetPlan",
        "EvalPlanQualEnd",
    },
    "miscinit": {
        "GetUserId",
        "GetUserIdAndSecContext",
        "SetUserIdAndSecContext",
        "GetAuthenticatedUserId",
        "GetSessionUserId",
        "InSecurityRestrictedOperation",
        "InLocalUserIdChange",
    },
    "pg_constraint": {
        "RelationGetNotNullConstraints",
        "extractNotNullColumn",
        "findNotNullConstraint",
        "findNotNullConstraintAttnum",
        "AdjustNotNullInheritance",
        "ConstraintNameExists",
        "ConstraintNameIsUsed",
        "ChooseConstraintName",
        "CreateConstraintEntry",
        "get_relation_idx_constraint_oid",
        "check_functional_grouping",
        "get_primary_key_attnos",
        "get_relation_constraint_attnos",
    },
    "pg_proc": set(),
    "pg_type": {"makeArrayTypeName", "moveArrayTypeName", "RenameTypeInternal"},
}
HOST = {
    "__ctype_b_loc",
    "__ctype_tolower_loc",
    "__ctype_toupper_loc",
    "__errno_location",
    "__errno_location_js",
    "__isoc23_sscanf",
    "__isoc23_strtol",
    "__isoc23_strtoul",
    "__isoc99_sscanf",
    "__sigsetjmp",
    "_longjmp",
    "_setjmp",
    "acos",
    "acosh",
    "asin",
    "asinh",
    "atan",
    "atan2",
    "atanh",
    "atof",
    "atoi",
    "atol",
    "atoll",
    "bcmp",
    "bsearch",
    "bzero",
    "calloc",
    "cbrt",
    "ceil",
    "copysign",
    "cos",
    "cosh",
    "erf",
    "erfc",
    "exp",
    "exp2",
    "explicit_bzero",
    "expm1",
    "fabs",
    "floor",
    "fma",
    "fmod",
    "free",
    "frexp",
    "hypot",
    "isalnum",
    "isalpha",
    "isdigit",
    "islower",
    "isprint",
    "ispunct",
    "isspace",
    "isupper",
    "isxdigit",
    "ldexp",
    "lgamma",
    "log",
    "log10",
    "log1p",
    "log2",
    "longjmp",
    "malloc",
    "memchr",
    "memcmp",
    "memcpy",
    "memmove",
    "memrchr",
    "memset",
    "modf",
    "nextafter",
    "pow",
    "pthread_mutex_lock",
    "pthread_mutex_unlock",
    "qsort",
    "realloc",
    "remainder",
    "rint",
    "rintf",
    "round",
    "scalbn",
    "setjmp",
    "siglongjmp",
    "sin",
    "sincos",
    "sinh",
    "snprintf",
    "sqrt",
    "sqrtf",
    "sscanf",
    "stpcpy",
    "strcat",
    "strchr",
    "strchrnul",
    "strcmp",
    "strcpy",
    "strcspn",
    "strdup",
    "strlcat",
    "strlcpy",
    "strlen",
    "strncat",
    "strncmp",
    "strncpy",
    "strnlen",
    "strpbrk",
    "strrchr",
    "strsep",
    "strspn",
    "strstr",
    "strtod",
    "strtof",
    "strtok_r",
    "strtol",
    "strtoll",
    "strtoul",
    "strtoull",
    "tan",
    "tanh",
    "tgamma",
    "tolower",
    "toupper",
    "trunc",
    "vsnprintf",
}
PUBLIC_ABI = {"pgwhatif_abi_version", "pgwhatif_request", "pgwhatif_free"}
DARWIN_HOST = {
    "__error",
    "__bzero",
    "__sincos_stret",
    "__sincosf_stret",
    "memset_pattern4",
    "memset_pattern8",
    "memset_pattern16",
    "__strlcpy_chk",
    "__strlcat_chk",
    "__memcpy_chk",
    "__memmove_chk",
    "__memset_chk",
    "__strcpy_chk",
    "__strncpy_chk",
    "__strcat_chk",
    "__snprintf_chk",
    "__vsnprintf_chk",
    "fls",  # PostgreSQL 14 and 15 use libc to find the highest set bit on Darwin.
    "isascii",
    "sigsetjmp",
}
CORE = ("pgwhatif_compute", "pgwhatif_globals", "pgwhatif_unavailable")
DEFINITION = re.compile(
    r'^define ([^\n]*?)@("[^"]+"|[\w.$-]+)\(([^\n]*)\)([^\n]*) \{\n.*?^\}', re.M | re.S
)
# LLVM prints every definition header on one line. Only the body crosses newlines.
DECLARATION = re.compile(r'^declare ([^\n]*?)@("[^"]+"|[\w.$-]+)\(([^\n]*)\)([^\n]*)$', re.M)


def run(args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def cut(ir, pattern, allowed, *, keep_private=False):
    """Replace excluded definitions with typed, nonreturning error paths.

    Preserve function signatures for indirect calls on WASM. Keep the reason
    in the artifact so an unsupported request reports the exact dependency.
    """
    labels = []

    def body(m):
        # Clang escapes a Darwin assembly label as "\01_name" in LLVM IR.
        symbol = m[2].strip('"').removeprefix(r"\01_")
        if allowed(symbol) or (keep_private and "internal" in m[1].split()):
            return m[0]
        label = f".pgwhatif_{'host' if pattern is DECLARATION else 'service'}.{len(labels)}"
        labels.append((label, symbol))
        signature = m[0].split("@" + m[2] + "(", 1)[1]
        # Attributes following the argument list can include nested parentheses.
        depth = 1
        for i, char in enumerate(signature):  # noqa: B007 (closing delimiter offset)
            if char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
                if depth == 0:
                    break
        prefix = m[1]
        # Strip imported linkage/visibility, and original function attributes.
        prefix = re.sub(r"\b(?:dso_local|dllimport|extern_weak)\s+", "", prefix)
        return (
            f"define {prefix}@{m[2]}({signature[:i]}) {{\n"
            f"  call void @pgwhatif_unavailable(ptr @{label})\n  unreachable\n}}"
        )

    result = pattern.sub(body, ir)
    if labels:
        result += "\n" + "\n".join(
            f'@{label} = private constant [{len(name) + 1} x i8] c"{name}\\00"'
            for label, name in labels
        )
        if not re.search(r"^(?:define|declare).*?@pgwhatif_unavailable\(", result, re.M):
            result += "\ndeclare void @pgwhatif_unavailable(ptr)\n"
    return result


def isolate_globals(ir):
    declarations, instructions = [], []
    # All PostgreSQL definitions have been internalized. LLVM emits each global
    # definition on one line. Read its complete (possibly aggregate) type.
    pattern = r"^(@[\w.$-]+) = (?:internal|private) [^\n]*?\bglobal ([^\n]+)"
    for index, m in enumerate(re.finditer(pattern, ir, re.M)):
        value = m[2]
        if value[0] in "[<{":
            closing = {"[": "]", "<": ">", "{": "}"}[value[0]]
            depth = 0
            for end, ch in enumerate(value):  # noqa: B007 (closing delimiter offset)
                if ch == value[0]:
                    depth += 1
                elif ch == closing:
                    depth -= 1
                    if not depth:
                        break
            typ = value[: end + 1]
        else:
            typ = value.split(" ", 1)[0]
        name = m[1]
        backup = f"@.planner_saved_{index}"
        declarations.append(f"{backup} = private global {typ} zeroinitializer")
        instructions.extend(
            [
                f"  %src{index} = select i1 %restore, ptr {backup}, ptr {name}",
                f"  %dst{index} = select i1 %restore, ptr {name}, ptr {backup}",
                f"  call void @llvm.memcpy.p0.p0.i64(ptr %dst{index}, ptr %src{index}, "
                f"i64 ptrtoint (ptr getelementptr ({typ}, ptr null, i32 1) to i64), i1 false)",
            ]
        )
    if not any("ptr @TopMemoryContext" in line for line in instructions):
        raise ValueError("missing PostgreSQL memory state in extracted IR")
    return (
        ir
        + "\n"
        + "\n".join(
            [
                *declarations,
                "define void @pgwhatif_globals(i32 %mode) {",
                "  %restore = icmp ne i32 %mode, 0",
                *instructions,
                "  ret void",
                "}",
                "",
            ]
        )
    )


def extract(objects, archives, build, output, llvm_bin=None):
    def tool(name):
        return str(llvm_bin / name) if llvm_bin else name

    cache = build / "planner-ir"
    cache.mkdir(exist_ok=True)
    # Rebuild a cut module when the transformation or its symbol rules change.
    recipe = hashlib.sha256((inspect.getsource(cut) + DEFINITION.pattern).encode()).hexdigest()

    def prepare(obj):
        rel = obj.relative_to(build)
        if rel.parts[:2] != ("src", "backend"):
            return obj
        category, name = rel.parts[2], obj.stem
        if name not in LIMITED and (
            category in SUBSYSTEMS
            or name in SUPPORT
            or rel.parts[2:4] in {("utils", "adt"), ("utils", "mb"), ("utils", "mmgr")}
        ):
            return obj
        dest = cache / rel.with_suffix(".bc")
        stamp = dest.with_suffix(".sha")
        digest = (
            hashlib.sha256(obj.read_bytes()).hexdigest()
            + recipe
            + repr(sorted(LIMITED.get(name, set())))
        )
        if stamp.is_file() and stamp.read_text() == digest:
            return dest
        dest.parent.mkdir(parents=True, exist_ok=True)
        ir = run([tool("llvm-dis"), obj, "-o", "-"], capture_output=True).stdout.decode()
        keep = LIMITED.get(name, set())
        clean = cut(ir, DEFINITION, keep.__contains__, keep_private=bool(keep))
        run([tool("llvm-as"), "-o", dest], input=clean.encode())
        stamp.write_text(digest)
        return dest

    with ThreadPoolExecutor(max_workers=min(12, os.cpu_count() or 1)) as pool:
        modules = list(pool.map(prepare, sorted(objects)))
    # Only include archive members reached by the admitted planner modules.
    linked = cache / "linked.bc"
    run([tool("llvm-link"), *modules, *archives, "-o", linked])

    def prune(src, dest, textual=False):
        run(
            [
                tool("opt"),
                "-passes=internalize,globaldce",
                "-internalize-public-api-list=" + ",".join(CORE),
                *(["-S"] if textual else []),
                src,
                "-o",
                dest,
            ]
        )

    lean = cache / "closure.ll"
    prune(linked, lean, textual=True)
    ir = lean.read_text()
    # Runtime services have an explicit positive allowlist. A newly discovered
    # dependency (including a new upstream host call) cannot reach libc.
    darwin = "-apple-" in re.search(r'^target triple = "([^"]+)"', ir, re.M)[1]
    host = HOST | DARWIN_HOST if darwin else HOST
    ir = cut(
        ir,
        DECLARATION,
        lambda name: (
            name.startswith("llvm.")
            or name in host
            or name in {"pgwhatif_checkpoint", "pgwhatif_fail_service"}
        ),
    )
    # stdio functions have already been removed. Keep diagnostic branches
    # from depending on the caller's FILE objects.
    ir = re.sub(
        r"^@(stdin|stdout|stderr|__stdinp|__stdoutp|__stderrp) = external [^\n]*(?:global|constant) ptr[^\n]*$",
        r"@\1 = private constant ptr null",
        ir,
        flags=re.M,
    )
    external = re.findall(r'^(@(?:"[^"]+"|[\w.$-]+)) = (?:external|extern_weak) ', ir, re.M)
    if external:
        raise ValueError(f"unexpected external planner state: {external}")
    ir = isolate_globals(ir)
    ir = re.sub(r"@(malloc|calloc|realloc|free|strdup)\(", r"@pgwhatif_heap_\1(", ir)
    lean.write_text(ir)
    pruned = cache / "pruned.ll"
    prune(lean, pruned, textual=True)
    run([tool("llvm-as"), pruned, "-o", output])
    # Only diagnostic strings referenced by surviving stubs remain after globaldce.
    label = re.compile(r'^@\.pgwhatif_(?:host|service)\.[\d.]+ = .* c"([^"]+)\\00"')
    with pruned.open() as stream:
        return sorted({m[1] for line in stream if (m := label.match(line))})


def audit_native(library):
    darwin = library.suffix == ".dylib"
    common = ["llvm-nm", "--extern-only", "--format=just-symbols"]
    if not darwin:
        common.append("--dynamic")

    def symbols(selection):
        out = run([*common, selection, library], capture_output=True, text=True).stdout
        return {
            line.removeprefix("_") if darwin else line.split("@")[0]
            for line in out.splitlines()
            if line
        }

    exports = symbols("--defined-only")
    if exports != PUBLIC_ABI:
        raise ValueError(f"unexpected native planner exports: {exports ^ PUBLIC_ABI}")
    toolchain = {
        "_ITM_registerTMCloneTable",
        "_ITM_deregisterTMCloneTable",
        "__gmon_start__",
        "__stack_chk_fail",
        "__stack_chk_guard",
        # Compiler runtime for PostgreSQL's 128-bit integer arithmetic.
        "__udivti3",
        "__cxa_finalize",
    }
    imports = symbols("--undefined-only")
    if darwin:
        toolchain.update(DARWIN_HOST | {"dyld_stub_binder", "__chkstk_darwin"})
    unexpected = sorted(imports - HOST - toolchain)
    if unexpected:
        raise ValueError(f"unexpected native planner imports: {unexpected}")
