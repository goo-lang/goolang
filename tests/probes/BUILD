load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_corpus_results", "goo_script_probe")
load("//tools:goo_valgrind.bzl", "goo_valgrind_probe")

# The probe census must stay current: it decides which macro each of the 186
# probe gates gets, so a stale copy silently mis-routes probes.
#
# no-sandbox because probe_census.sh shells out to parity.sh, which shells out
# to bazel query -- a nested bazel invocation contends on the output-base lock
# inside a sandboxed test. Same reason parity_selftest.sh is tagged this way.
sh_test(
    name = "census_current",
    size = "small",
    srcs = ["census_current.sh"],
    tags = [
        "external",
        "manual",
        "no-sandbox",
    ],
)


# generated.bzl must stay current. It holds the probe targets DERIVED from the
# Makefile's own probe recipes, and its header says "do not edit" -- nothing
# enforced that, so a hand edit would have survived and the derivation would
# have become a snapshot in silence.
#
# NOT tagged manual, unlike census_current above: the generator reads Makefile
# and census.txt through awk, with no nested bazel to deadlock on the
# output-base lock. tests/probes/targets_current.sh --self-test proves it can
# go red, and make runs both.
sh_test(
    name = "targets_current",
    size = "small",
    srcs = ["targets_current.sh"],
    data = [
        "census.txt",
        "generated.bzl",
        "//:Makefile",
        "//tools:gen_probe_targets.py",
        "//tests/probes/src:all_sources",
    ],
)

load(":generated.bzl", "generated_probes")

# The fixture-shaped probes that the generator can read, emitted by
# tools/gen_probe_targets.py. It omits the others with a printed reason (see
# its header), and those are written by hand below. A count here goes stale.
generated_probes()


# Task 14, the script-backed gates. The EXEMPLAR: every other one copies this
# shape. The script is the assertion, so there is nothing to generate -- only
# the COMPILER contract to satisfy.
goo_script_probe(
    name = "exit_code_probe",
    script = "//:scripts/exit_code_probe.sh",
)

# Task 14: the script-backed gates that a sandbox can run.
goo_script_probe(
    name = "lexer_keyword_probe",
    script = "//:scripts/lexer_keyword_probe.sh",
)
goo_script_probe(
    name = "link_flags_probe",
    script = "//:scripts/link_flags_probe.sh",
)
goo_script_probe(
    name = "nil_deref_probe",
    script = "//:scripts/nil_deref_probe.sh",
)

# The two script gates from the no-compiler survey whose reads DO resolve from
# the root package: scripts/ and .github/workflows/ have no BUILD of their own.
goo_script_probe(
    name = "probe_teeth_probe",
    script = "//:scripts/probe_teeth_probe.sh",
    needs_compiler = False,
    data = ["//:probe_scripts"],
)

goo_script_probe(
    name = "workflow_targets_probe",
    script = "//:scripts/workflow_targets_probe.sh",
    needs_compiler = False,
    data = [
        "//:Makefile",
        "//:workflow_files",
    ],
)

# THE VALGRIND FAMILY (Task 7) on the compile/run split. Each gate measures a
# COMPILED PROGRAM under valgrind, so the compile is a build action and the
# test lists no compiler: a compiler change that leaves each binary
# byte-identical leaves these verdicts cached (tools/goo_valgrind.bzl).
#
# A gate that ran `goo` itself under valgrind would stay a goo_script_probe with
# the compiler in data (ruling R38). None does: the nine gates run a compiled
# fixture (eight) or a C driver that the host cc builds (ast_free_leak_probe).
#
# The control build of each probe is a second build of the SAME source with
# GOO_ARC_RELEASE=0 ("off"). Each build action gets that variable in its own
# environment and nothing else from the caller.
# The text below came from the Make recipe of this gate, deleted in Task 7.
# A concat operand that nothing else names is garbage the instant the concat
# copies it. Six of the seven records in bench/daemon/daemon.goo's return line
# are exactly that, and the fixture carries four operand shapes that must be
# REFUSED — a wrong release there is a double free, not a leak.
goo_valgrind_probe(
    name = "arc_concat_operand_probe",
    script = "//:scripts/arc_concat_operand_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "co_off": ("//examples:arc_concat_operand_probe.goo", "off", []),
        "co_on": ("//examples:arc_concat_operand_probe.goo", "on", []),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# GREEN AND GATED since 2026-08-01 (ADR 0005). It was known-red from #281, and
# the red recorded work nobody had done: a spike had shown that taking a map key
# from a local reclaimed ZERO on its own.
#
# THE SPIKE WAS RIGHT AND ITS CONCLUSION WAS WRONG. It deleted the map-key
# escape MARK and measured no change, then concluded condition 6 was the second
# blocker. The mark was never the obstacle — `release_plan_key_is_owned`
# refusing every identifier was — and condition 6 turned out not to be involved
# at all. What was actually needed was the reason SET, so that "escapes only as
# a subscript" could be told from "escapes, and also leaves the function".
# Measured: 262,205 -> 82,205 bytes, 180,000 reclaimed, valgrind clean.
goo_valgrind_probe(
    name = "arc_map_key_local_probe",
    script = "//:scripts/arc_map_key_local_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "mk_off": ("//examples:arc_map_key_local_probe.goo", "off", []),
        "mk_on": ("//examples:arc_map_key_local_probe.goo", "on", []),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# A MULTI-ASSIGN TARGET GETS NO STORE RELEASE — closed 2026-08-02.
#
# codegen_arc_release_before_store had ONE caller, the single-assign arm, so
# `a, b = x, y` wrote into two slots and freed neither previous value. Carried
# across three handoffs as "untested rather than proven absent". Measured:
# 44,999 bytes in 2,000 blocks leaked with release ON, which is what release
# OFF leaks.
#
# TWO MUTATIONS, BOTH PROVEN TO GO RED:
#   disable the pass-2 release  -> 2 blocks reclaimed, not 1,501
#   remove the self-append guard -> 5 invalid reads, WITH IDENTICAL OUTPUT and
#                                   an identical block count. Only the
#                                   memory-error check sees that one.
goo_valgrind_probe(
    name = "arc_multi_assign_probe",
    script = "//:scripts/arc_multi_assign_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "ma_off": ("//examples:arc_multi_assign_probe.goo", "off", ["-O2"]),
        "ma_on": ("//examples:arc_multi_assign_probe.goo", "on", ["-O2"]),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# The recipe once called this gate KNOWN-RED and in no gate. That was stale:
# the gate passed, was in VERIFY_ALL_DEPS, and is now in //:verify_core.
#
# A reassigned local drops its previous value and nothing frees it — 80,000
# bytes of bench/daemon/daemon.goo. The script's header carries the five-step
# plan, including the alias condition that no existing rule provides.
goo_valgrind_probe(
    name = "arc_reassign_probe",
    script = "//:scripts/arc_reassign_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "ra_off": ("//examples:arc_reassign_probe.goo", "off", []),
        "ra_on": ("//examples:arc_reassign_probe.goo", "on", []),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# The loop-scoped release, and the loop-carried store that must stop it.
#
# THREE ASSERTIONS, and the first exists because a probe that measures nothing
# also reports green:
#
#   1. RELEASE OFF MUST LEAK. If it does not, the fixture stopped allocating and
#      every later assertion is vacuous.
#   2. RELEASE ON MUST RECLAIM STRICTLY MORE THAN NOTHING. Not "zero leaked":
#      the fixture also allocates values it legitimately keeps, so a zero target
#      would be a false expectation the next change would have to weaken.
#   3. RELEASE ON MUST BE VALGRIND-CLEAN. This is the soundness half, and it is
#      the ONLY one that can see the hazard.
#
# --errors-for-leak-kinds=none IS LOAD-BEARING. valgrind counts a definite leak
# as an error by default, so --error-exitcode fires on the bytes this fixture
# legitimately keeps and the gate reports the SOUNDNESS failure for a leak. It
# did exactly that when first written. rc must mean "memory error", never
# "leaked something", because assertion 2 already owns the leak question.
#
# WHY 3 CANNOT BE DROPPED FOR A CHEAPER CHECK. With condition 6 removed, this
# probe prints BYTE-IDENTICAL output and exits 0. The defect is a read of freed
# memory whose bytes have not yet been reused, so a golden test, an exit status
# and a diff of stdout are all blind to it. Measured, not assumed: the mutation
# produced 3 "Invalid read" reports through carried() -> ToUpper -> strlen with
# stdout unchanged.
goo_valgrind_probe(
    name = "arc_loop_carried_probe",
    script = "//:scripts/arc_loop_carried_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "arc_lc_off": ("//examples:arc_loop_carried_probe.goo", "off", []),
        "arc_lc_on": ("//examples:arc_loop_carried_probe.goo", "on", []),
    },
)

# arc_release_probe: 38 builds of 22 fixtures. The key of each build is the
# name that scripts/arc_release_probe.sh passes to get_fixture_bin. "gaddr" is
# an IR check (--emit-llvm), not a program: its "binary" is the .ll text.
_ARC_RELEASE_BUILDS = {
    "arc_off": ("arc_release_probe", "off", []),
    "arc_on": ("arc_release_probe", "on", []),
    "arc_esc": ("arc_release_escape_probe", "on", []),
    "arc_sl_off": ("arc_release_slice_probe", "off", []),
    "arc_sl_on": ("arc_release_slice_probe", "on", []),
    "arc_sub": ("arc_release_subslice_probe", "on", []),
    "arc_ap_off": ("arc_release_append_probe", "off", []),
    "arc_ap_on": ("arc_release_append_probe", "on", []),
    "arc_str_off": ("arc_release_string_probe", "off", []),
    "arc_str_on": ("arc_release_string_probe", "on", []),
    "arc_substr_off": ("arc_release_substring_probe", "off", []),
    "arc_substr_on": ("arc_release_substring_probe", "on", []),
    "arc_cond_off": ("arc_release_cond_probe", "off", []),
    "arc_cond_on": ("arc_release_cond_probe", "on", []),
    "arc_sw_off": ("arc_release_switch_probe", "off", []),
    "arc_sw_on": ("arc_release_switch_probe", "on", []),
    "arc_map_off": ("arc_release_map_probe", "off", []),
    "arc_map_on": ("arc_release_map_probe", "on", []),
    "arc_mapkey": ("arc_release_mapkey_probe", "on", []),
    "arc_mko_off": ("arc_release_map_key_probe", "off", []),
    "arc_mko_on": ("arc_release_map_key_probe", "on", []),
    "arc_se_off": ("arc_release_slice_elem_probe", "off", []),
    "arc_se_on": ("arc_release_slice_elem_probe", "on", []),
    "arc_be": ("arc_release_borrowed_elem_probe", "on", []),
    "arc_spl_off": ("arc_release_split_elems_probe", "off", []),
    "arc_spl_on": ("arc_release_split_elems_probe", "on", []),
    "arc_splb": ("arc_release_split_borrowed_probe", "on", []),
    "arc_sple": ("arc_release_split_escape_probe", "on", []),
    "arc_err_off": ("arc_release_error_probe", "off", []),
    "arc_err_on": ("arc_release_error_probe", "on", []),
    "arc_unw": ("arc_release_unwrap_probe", "on", []),
    "arc_glob": ("arc_release_global_probe", "on", []),
    "arc_np_off": ("arc_release_nullable_ptr_probe", "off", []),
    "arc_np_on": ("arc_release_nullable_ptr_probe", "on", []),
    "arc_gaddr": ("arc_global_addressof_probe", "on", ["--emit-llvm"]),
    "arc_mres": ("arc_release_method_result_probe", "on", []),
    "arc_tup_off": ("arc_release_tuple_probe", "off", []),
    "arc_tup_on": ("arc_release_tuple_probe", "on", []),
}

# The text below came from the Make recipe of this gate, deleted in Task 7.
# T4 capstone: the first memory this compiler ever reclaims, proven differentially.
#
# THREE CHECKS, and the first exists so the other two mean something:
#   1. With GOO_ARC_RELEASE=0 the probe MUST LEAK. A gate that cannot report the
#      unreclaimed state cannot prove reclamation.
#   2. With the release on, the same program must free every block and be
#      valgrind-clean.
#   3. The ESCAPE probe returns its local, so the plan must refuse it and the
#      program must stay clean. Verified to have teeth: with decide() forced to
#      return RELEASE_OK, it reports `Invalid read of size 8` and exits 99.
goo_valgrind_probe(
    name = "arc_release_probe",
    script = "//:scripts/arc_release_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        key: ("//examples:%s.goo" % spec[0], spec[1], spec[2])
        for key, spec in _ARC_RELEASE_BUILDS.items()
    },
    size = "medium",
)

# One build for each use-after-free fixture (tests/arc_uaf/BUILD): the script
# reads uaf_<stem>.bin, .compile_exit and .compile_stderr (the verdict lines)
# from the directory.
goo_valgrind_probe(
    name = "arc_uaf_probe",
    script = "//:scripts/arc_uaf_probe.sh",
    data = [
        "//:scripts/prebuilt_fixture.sh",
        "//tests/arc_uaf:builds",
        "//tests/arc_uaf:fixtures",
    ],
    prebuilt_dir = "tests/arc_uaf",
    size = "large",
)

# The arena golden matrix: the ONE list of its fixtures. The Makefile variable
# ARENA_FREE_PROBE_NAMES is gone with the recipes, and a name that has no golden
# build fails the analysis of this file.
# The text below came from the Make recipe of this gate, deleted in Task 7.
# Arena leg Task 6: golden + valgrind probe matrix for `arena {}` actually
# freeing memory at block exit (see docs/superpowers/specs/2026-07-07-
# arena-6-arena-free-at-block-exit-design.md). Five examples/*.goo probes,
# each a distinct escape shape: reclaim (non-escaping, freed on
# fall-through), escape-via-return, escape-via-store-to-an-outer-local,
# escape-via-embedding-in-a-returned-composite (7b's field-taint union),
# and a 100000-iteration loop capstone (per-iteration arena reclaimed, no
# unbounded growth). Every one of these already has a sibling
# examples/*.expected.txt, so //examples:test_golden also covers them — this
# target exists as the named, scoped-to-Task-6 entry point the design doc
# asks for.
#
# arena-goto fix (2026-07-09): arena_goto_probe added to this list purely
# for arena-valgrind-probe's UAF/double-free gate below — a regression
# fence for "goto backward into an arena{} block double-frees" (a fixed
# arena depth off-by-one in codegen_emit_arena_frees_to_depth,
# statement_codegen.c, would show up here as an invalid free/UAF even
# though the probe's own output would still happen to look right). NOT a
# meaningful addition to arena-rss-probe's PROBES list (scripts/
# arena_rss_probe.sh) — see the probe file's own header comment: any
# function containing a goto currently defeats block_escape.c's arena-
# eligibility classification (no AST_GOTO_STMT/AST_LABEL_STMT case there),
# so an RSS-delta assertion on a goto-containing arena probe would measure
# that unrelated, pre-existing gap instead of this fix.
# ADR 0002 phase 1a (closure environments as an allocation site) adds two:
# arena_closure_reclaim_probe   — the PRECISION direction. A block-local
#                                 environment is reclaimed. Also carries the
#                                 RSS assertion in scripts/arena_rss_probe.sh
#                                 (4.5MB with the arena against 36.3MB without).
# arena_closure_escape_probe    — the SOUNDNESS direction, one case per escape
#                                 sink, each READING the closure after its arena
#                                 closes. This is the one that matters here: a
#                                 wrong `false` frees an environment something
#                                 still reads, and a golden diff does not always
#                                 catch that. The valgrind gate below is why both
#                                 probes are on this list rather than relying on
#                                 test-golden alone.
_ARENA_FREE_PROBE_NAMES = [
    "arena_reclaim_probe",
    "arena_escape_return_probe",
    "arena_escape_store_probe",
    "arena_embedded_escape_probe",
    "arena_loop_reclaim_probe",
    "arena_defer_escape_probe",
    "arena_chan_send_probe",
    "arena_return_probe",
    "arena_loopexit_probe",
    "arena_fmt_println_probe",
    "arena_goto_probe",
    "arena_closure_reclaim_probe",
    "arena_closure_escape_probe",
    "arena_method_recv_probe",
    "arena_named_result_probe",
    "arena_map_store_probe",
    "arena_go_method_probe",
]

# They run on the -O0 builds of the golden corpus (//examples:golden_build__*):
# the same compile as the Make recipe (no flags, no environment).
# The text below came from the Make recipe of this gate, deleted in Task 7.
# Same 5 binaries, run under the UAF/double-free gate:
#   valgrind --leak-check=no --error-exitcode=99 ./probe
# Leaks are IGNORED (--leak-check=no; the prototype's goo_alloc never
# frees, so every heap allocation is a "leak" — expected, not a bug). Only
# a genuine memory-access error trips this: exit 99 (from --error-exitcode)
# or the literal "Invalid read"/"Invalid write"/"Invalid free"/"double
# free" text in valgrind's own diagnostic is what would indicate the arena
# free-at-block-exit design has a use-after-free or double-free. If
# valgrind isn't installed, SKIP loudly rather than silently passing.
goo_valgrind_probe(
    name = "arena_valgrind_probe",
    script = "//:scripts/arena_valgrind_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    prebuilt = {
        n: "//examples:golden_build__" + n
        for n in _ARENA_FREE_PROBE_NAMES
    },
    env = {"ARENA_FREE_PROBE_NAMES": " ".join(_ARENA_FREE_PROBE_NAMES)},
)

# The --self-test of the three scripts that 7A moved out of the Makefile. Each
# runs the script on C programs with a known result (a clean one, a leaking
# one, a use-after-free one), so the gate runs themselves carry no self-test
# (ruling R45). They build C with the host CC_PROBE and run valgrind, never the
# Goo compiler.
[
    goo_script_probe(
        name = "%s_selftest" % gate,
        # arc_release builds and runs 6 children: 40 s, over the 60 s of small
        # when the machine is busy.
        size = "medium",
        script = "//:scripts/%s_probe.sh" % gate,
        args = ["--self-test"],
        data = ["//:scripts/prebuilt_fixture.sh"],
        needs_compiler = False,
        needs_cc = True,
        tags = ["nosan", "cpu:2", "requires-valgrind"],
    )
    for gate in [
        "arc_loop_carried",
        "arc_release",
        "arena_valgrind",
    ]
]

# arena-free-probe: the same 17 binaries, run plainly and diffed against
# examples/<name>.expected.txt. That IS a golden test, so the gate is the
# members of test_golden that carry these names. The Make recipe ignored the
# exit status of the program and the golden test requires exit 0 (or the
# .exit sidecar): the suite is the stricter check.
test_suite(
    name = "arena_free_probe",
    tests = ["//examples:golden__" + n for n in _ARENA_FREE_PROBE_NAMES],
)

# The generated fixture imports "strings", and the compiler's last resolver
# tier is ./goostd relative to the working directory -- the runfiles root --
# so the stdlib is DATA here, the same shape as the four arc_* gates above.
goo_script_probe(
    name = "dead_package_code_probe",
    script = "//:scripts/dead_package_code_probe.sh",
    data = ["//goostd:files"],
)

# No extra data: the four arena_*_reclaim_probe.goo fixtures this script
# reads by name are top-level examples/*.goo, so the macro's own
# //examples:all_fixtures already covers them.
goo_script_probe(
    name = "arena_rss_probe",
    script = "//:scripts/arena_rss_probe.sh",
)

goo_script_probe(
    name = "goo_test_probe",
    script = "//:scripts/goo_test_probe.sh",
    data = ["//examples:test_packages"],
)

# Its generated source imports only fmt, a C shim, and it never changes
# directory, so the macro's contract is all it needs.
goo_script_probe(
    name = "string_literal_header_probe",
    script = "//:scripts/string_literal_header_probe.sh",
)

# The three C-fixture gates. None invokes the Goo compiler: each compiles
# small C programs against one header with the C compiler the Makefile
# would use, the host gcc that .bazelrc names in --test_env=CC_PROBE (not
# Bazel's own clang toolchain; tools/goo_probe.bzl says why). tags =
# ["nosan"]: a sanitizer build of the Goo compiler changes nothing these
# gates test. The two _selftest targets are the
# second command each make gate runs, and they are the teeth.
goo_script_probe(
    name = "goo_assert_probe",
    script = "//:scripts/goo_assert_probe.sh",
    data = ["//include:goo_assert.h"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_check_probe",
    script = "//:scripts/goo_check_probe.sh",
    data = ["//tests/unit:goo_check.h"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_check_selftest",
    script = "//:scripts/goo_check_probe.sh",
    args = ["--self-test"],
    data = ["//tests/unit:goo_check.h"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_testcase_probe",
    script = "//:scripts/goo_testcase_probe.sh",
    data = ["//include:goo_assert.h", "//:scripts/testcase_report.sh"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_testcase_selftest",
    script = "//:scripts/goo_testcase_probe.sh",
    args = ["--self-test"],
    data = ["//include:goo_assert.h", "//:scripts/testcase_report.sh"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# Task 14, the five gates that read or compile src/**. Each of the ten
# src/*:probe_sources filegroups exports one package's own .c/.h files, since
# a glob does not cross a package boundary and there is no single //:c_sources
# the way //goostd:files covers the stdlib.
#
# tags = ["nosan"] on ast_free_leak_probe and proof_cache_shell_probe: both
# compile C with the host CC_PROBE, so a sanitizer build of the Goo compiler
# changes nothing they test. The other three either never touch a C compiler, or package
# the Goo compiler Bazel already built -- which the sanitizer legs exist to
# exercise, not to re-package.
SRC_PROBE_SOURCES = [
    "//src/ast:probe_sources", "//src/codegen:probe_sources",
    "//src/compiler:probe_sources", "//src/comptime:probe_sources",
    "//src/errors:probe_sources", "//src/lexer:probe_sources",
    "//src/package:probe_sources", "//src/parser:probe_sources",
    "//src/runtime:probe_sources", "//src/types:probe_sources",
    "//:src_orphan_sources",
]

# ARC header-feasibility audit rider: only goo_alloc/goo_realloc/goo_free may
# name a libc allocator, and no bare strdup may appear anywhere in src/. Pure
# source scan, no compiler needed.
goo_script_probe(
    name = "alloc_doors_probe",
    script = "//:scripts/alloc_doors_probe.sh",
    data = SRC_PROBE_SOURCES,
    needs_compiler = False,
)
goo_script_probe(
    name = "alloc_doors_selftest",
    size = "small",
    script = "//:scripts/alloc_doors_probe.sh",
    args = ["--self-test"],
    data = SRC_PROBE_SOURCES,
    needs_compiler = False,
)

# The factual claims our documents make about this codebase, re-checked
# against the tree: goostd package classification, the shim set in goo.c, the
# /proc/self/exe site count, and that `make install` still packages rather
# than a bare cp. No self-test target: doc_claims_probe.sh supports
# --self-test, but no Makefile target ever passes that flag, so there is no
# make gate to mirror here.
goo_script_probe(
    name = "doc_claims_probe",
    script = "//:scripts/doc_claims_probe.sh",
    data = SRC_PROBE_SOURCES + [
        "//:Makefile",
        "//:probe_scripts",
        "//goostd:files",
    ],
    needs_compiler = False,
)

# proof_cache_create() must not hand its argument to a shell. No self-test:
# proof_cache_shell_probe.sh has no --self-test mode at all.
goo_script_probe(
    name = "proof_cache_shell_probe",
    script = "//:scripts/proof_cache_shell_probe.sh",
    data = [
        "//src/types:probe_sources",
        "//include:probe_headers",
    ],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# ast_node_free() must free the whole tree, not only the spine. Compiles a
# small parse-and-free driver and runs it under valgrind.
_AST_FREE_LEAK_DATA = SRC_PROBE_SOURCES + [
    "//include:probe_headers",
    # parser.tab.c is named twice on purpose: parser_tab_files stages BOTH
    # generated files (the .c the script compiles and the .h it #includes),
    # while the single-file parser.tab.c label is what $(rootpath) below
    # actually expands -- a two-file filegroup cannot be that label's
    # target (measured: "not a declared prerequisite of this rule").
    "//src/parser/gen:parser_tab_files",
    "//src/parser/gen:parser.tab.c",
    "//tests/unit/ast:ast_free_leak_test.c",
]
_AST_FREE_LEAK_ENV = {"PARSER_TAB_C": "$(rootpath //src/parser/gen:parser.tab.c)"}

# Runs a C driver under valgrind. The host cc builds the driver from src/ast
# and the parser, so there is no goo fixture to split out and no goo in data
# (see tools/goo_valgrind.bzl). It carries the family tags.
# The text below came from the Make recipe of this gate, deleted in Task 7.
# ast_node_free() must free the WHOLE tree, not only the spine. The parser
# fuzzer found on 2026-08-08 that every assignment statement leaked 188 bytes
# because there was no `case AST_EXPR_STMT`, so the node reached `default:` and
# nothing freed its `expr` child.
#
# No existing gate could see it. The compiler is a batch process: it exits
# without freeing, so a leak in ast_node_free costs it nothing and no probe on
# bin/goo can detect one. This links a driver that parses AND frees in one
# process and runs it under valgrind. Skips (loudly) when valgrind is absent.
# Teeth: delete the AST_EXPR_STMT case from a SCRATCH copy of src/ast/ast.c and
# require the probe to report the leak again. A leak probe that has only ever
# passed has not shown it can report a leak.
goo_script_probe(
    name = "ast_free_leak_probe",
    script = "//:scripts/ast_free_leak_probe.sh",
    data = _AST_FREE_LEAK_DATA,
    env = _AST_FREE_LEAK_ENV,
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan", "cpu:2", "requires-valgrind"],
)
goo_script_probe(
    name = "ast_free_leak_selftest",
    size = "small",
    script = "//:scripts/ast_free_leak_probe.sh",
    args = ["--self-test"],
    data = _AST_FREE_LEAK_DATA,
    env = _AST_FREE_LEAK_ENV,
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# The FIRST automated execution of resolver tier 2: an extracted, packaged
# toolchain must compile and run a program that imports a vendored package,
# with no environment variable set and from an unrelated directory. Needs
# the compiler and the runtime archive (needs_compiler defaults True),
# scripts/package_toolchain.sh and scripts/check_stdlib_coverage.sh, and the
# stdlib it packages. No self-test target: release-package-probe has no
# make gate that passes --self-test.
#
# package_toolchain.sh stages goostd with `cp -rL`, not `cp -r`: under Bazel
# this probe's goostd data arrives as symlinks into the source tree, and
# plain -r would have packaged the symlinks rather than their content, so
# the tarball would not survive being moved off this machine. Measured
# after the fix: the extracted tarball holds 0 symlinks
# (`find <extracted> -type l | wc -l`).
goo_script_probe(
    name = "release_package_probe",
    script = "//:scripts/release_package_probe.sh",
    data = [
        "//:probe_scripts",
        "//goostd:files",
    ],
)

# NOT DECLARED HERE. 7 of the 29 script gates are not one of the targets
# above, each for a measured reason rather than an assumption, held in
# docs/superpowers/plans/2026-08-25-bazel-phase4-probes.md, task 14. All
# seven cannot run in a sandbox at all: podman_image_probe.sh exits 0 with
# no podman, so a sandboxed target would be green while asserting nothing;
# repro_build_probe.sh and archive_determinism_probe.sh each rebuild
# `git archive HEAD`, and a sandbox has no .git; far-collective, far-halo,
# far-jacobi and far-stencil-r2 share a helper that takes arguments and
# need NNG (phase 3c).
#
# Declaring these without their data would give red targets, and tagging
# them manual would give targets that never run -- both worse than
# recording the gap here.

# ---------------------------------------------------------------------------
# The self-test family (Task 3, part B1). Each target runs the gate's script
# with the same arguments as its Make recipe. A red control for each lives in
# tools/teeth/self-test/ and turns only that gate red.
# ---------------------------------------------------------------------------

# Synthetic producers only; reads no repository file but itself.
goo_script_probe(
    name = "frontend_diff_selftest",
    size = "small",
    script = "//:scripts/frontend_diff.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# Copies three runtime files into a scratch tree and mutates the copies.
goo_script_probe(
    name = "runtime_seam_selftest",
    size = "small",
    script = "//:scripts/runtime_seam_probe.sh",
    args = ["--self-test"],
    data = ["//src/runtime:probe_sources"],
    env = {"RUNTIME_SEAM_ROOT": "."},
    needs_compiler = False,
)

# Appends a fake row to a scratch copy of the extractor's output.
goo_script_probe(
    name = "diagnostics_drift_selftest",
    size = "small",
    script = "//:scripts/diagnostics_drift_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/extract_diagnostics.py",
        "//src/types:probe_sources",
    ],
    needs_compiler = False,
)

# A stub compiler on a scratch directory: the real compiler is never run.
goo_script_probe(
    name = "assert_corpus_selftest",
    size = "small",
    script = "//:scripts/assert_corpus.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# Builds a synthetic vendored tree. The real tree is not read, but the probe
# still reads the lexer's reserved words from src/lexer/token.c.
goo_script_probe(
    name = "vendor_drift_selftest",
    size = "small",
    script = "//:scripts/vendor_drift_probe.sh",
    args = ["--self-test"],
    data = [
        "//goostd:files",
        "//third_party:go_pristine",
        "//tools:goo_reserved.py",
        "//src/lexer:probe_sources",
    ],
    needs_compiler = False,
)

# Same data as targets_current, which it mirrors: the self-test copies those
# files into scratch trees and runs the generator on each.
goo_script_probe(
    name = "targets_current_selftest",
    size = "small",
    script = "targets_current.sh",
    args = ["--self-test"],
    data = [
        "census.txt",
        "generated.bzl",
        "//:Makefile",
        "//tools:gen_probe_targets.py",
        "//tests/probes/src:all_sources",
    ],
    needs_compiler = False,
)

# Stub compilers around the real one: each injection must turn the probe red.
goo_script_probe(
    name = "link_flags_selftest",
    size = "small",
    script = "//:scripts/link_flags_probe.sh",
    args = ["--self-test"],
)

goo_script_probe(
    name = "program_dump_selftest",
    size = "small",
    script = "//:scripts/program_dump_probe.sh",
    args = ["--self-test"],
    data = ["//:scripts/program_dump_check.py"],
)

goo_script_probe(
    name = "fpga_equiv_selftest",
    size = "small",
    script = "//:scripts/fpga_equiv_probe.sh",
    args = ["--self-test"],
)

goo_script_probe(
    name = "golden_selftest",
    size = "small",
    script = "//:scripts/run_golden.sh",
    args = ["--self-test"],
)

goo_script_probe(
    name = "diag_format_selftest",
    size = "small",
    script = "//:scripts/diag_format_probe.sh",
    args = ["--self-test"],
    data = ["//tests/diag_format:fixtures"],
)

goo_script_probe(
    name = "superset_selftest",
    size = "small",
    script = "//:scripts/superset_probe.sh",
    args = ["--self-test"],
    # The script defaults to bin/goo, which only the Make build produces.
    env = {"GOO_BIN": "$(rootpath //src/compiler:goo)"},
)

# These measure the COMPILED PROGRAM under valgrind, so a sanitizer leg learns
# nothing from them (see arc_concat_operand_probe above).
goo_script_probe(
    name = "arc_daemon_blocks_selftest",
    size = "small",
    script = "//:scripts/arc_daemon_blocks_probe.sh",
    args = ["--self-test"],
    data = [
        "//bench/daemon:daemon.goo",
        "//goostd:files",
    ],
    tags = ["nosan"],
)

goo_script_probe(
    name = "arc_uaf_selftest",
    size = "small",
    script = "//:scripts/arc_uaf_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/prebuilt_fixture.sh",
        "//goostd:files",
        "//tests/arc_uaf:fixtures",
    ],
    needs_compiler = True,
    needs_cc = True,
    tags = ["nosan"],
)

# The two scheduler self-tests link a mutated copy of one runtime unit ahead of
# the runtime archive, with the host compiler (CC_PROBE).
_RUNTIME_SELFTEST_DATA = [
    "//include:probe_headers",
    "//src/runtime:goo_runtime_archive",
    "//src/runtime:probe_sources",
]

goo_script_probe(
    name = "deadlock_poll_selftest",
    size = "small",
    script = "//:scripts/deadlock_poll_probe.sh",
    args = ["--self-test"],
    data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:deadlock_poll_test.c"],
    env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

goo_script_probe(
    name = "false_deadlock_selftest",
    size = "small",
    script = "//:scripts/false_deadlock_probe.sh",
    args = ["--self-test"],
    data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:false_deadlock_test.c"],
    env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# Builds the simulator runtime with a nested `make build/sim/...`, so it reads
# the Makefile and every runtime source it lists, and writes build/ inside the
# runfiles tree of this one test.
goo_script_probe(
    name = "sim_false_deadlock_selftest",
    size = "small",
    script = "//:scripts/sim_probe.sh",
    args = ["--self-test"],
    data = [
        "//:Makefile",
        "//include:probe_headers",
        "//src/parser:parser.y",
        "//src/runtime:probe_sources",
        "//tests/concurrency:sim_drivers",
        "//tools:families.tsv",
        "//tests/sim:sources",
    ],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# The analyser lanes as Bazel actions (Task 4 of the stage 2 plan). The lanes
# are build actions of //tools/analysis (tools/analysis.bzl): one gcc
# -fanalyzer and one clang-tidy action per C file, and one cppcheck action.
# These two gates read the lane outputs from `data` and run no lane, so a
# change to one file re-runs one action per per-file lane, the cppcheck
# action, and these two tests.
#
# The two gates that read the lane outputs are tagged "analysis". The Bazel CI
# job that builds the lanes has cppcheck, gcc-14 and the tool identity. The
# sanitizer and layering jobs build //... under another config and pass
# --build_tag_filters=-analysis. The self-test of the checks (synthetic files)
# needs no lane, so it has no such tag.
_ANALYSIS_DATA = [
    "//tools/analysis:all_sarif",
    "//tools/analysis:cppcheck_aux",
    "//:scripts/analyzer_lanes_probe.sh",
]

_ANALYSIS_ENV = {
    "ANALYSIS_GCC_SARIF": "$(rootpaths //tools/analysis:gcc_analyzer_sarif)",
    "ANALYSIS_TIDY_SARIF": "$(rootpaths //tools/analysis:clang_tidy_sarif)",
    "ANALYSIS_CPPCHECK_FILES": "$(rootpaths //tools/analysis:cppcheck_aux)",
}

goo_script_probe(
    name = "analyzer_lanes_probe",
    script = "//:scripts/analyzer_lanes_probe.sh",
    args = ["--from-data"],
    data = _ANALYSIS_DATA + [
        "//tools/analysis:clang_tidy_sarif",
        "//tools/analysis:gcc_analyzer_sarif",
    ],
    env = _ANALYSIS_ENV,
    needs_compiler = False,
    size = "small",
    tags = ["analysis"],
)

# The checks of --from-data on synthetic files: no lane, no tool but python3.
goo_script_probe(
    name = "analyzer_lanes_from_data_selftest",
    script = "//:scripts/analyzer_lanes_probe.sh",
    args = ["--self-test-from-data"],
    data = ["//tools:cppcheck_xml_to_sarif.py"],
    needs_compiler = False,
    size = "small",
)

# SARIF_SOURCE_MAP (tools/sarif_merge.py, mapped_source): an external
# repository's file is at ../<repo>/ in the runfiles, and the generated
# parser, which the lanes name by its Make path, is the staged copy that the
# cppcheck action wrote.
goo_script_probe(
    name = "findings_probe",
    script = "//:scripts/findings_probe.sh",
    args = ["--from-data"],
    data = _ANALYSIS_DATA + SRC_PROBE_SOURCES + [
        "//tools/analysis:analysed_inputs",
        # The bison #line directives send findings in the generated parser
        # to the grammar.
        "//src/parser:parser.y",
        "//tools/analysis:clang_tidy_sarif",
        "//tools/analysis:gcc_analyzer_sarif",
        "//include:probe_headers",
        "//:findings_probe_files",
        "//:scripts/pthread_return_probe.sh",
        "//tools:findings_gate.py",
        "//tools:probe_verdicts_to_sarif.py",
        "//tools:pthread_return_count.py",
        "//tools:sarif_merge.py",
    ],
    env = dict(_ANALYSIS_ENV, SARIF_SOURCE_MAP = "external/=../:src/parser/parser.tab=tools/analysis/cppcheck/make_paths/src/parser/parser.tab"),
    needs_compiler = False,
    size = "medium",
    tags = ["analysis"],
)


# ---------------------------------------------------------------------------
# Whole-corpus runs (Task 5). Each fixture is one build action, so Bazel runs
# them in parallel and caches each by its own inputs. The gate's test takes
# every result file as data and makes every check of the Make loop.
# ---------------------------------------------------------------------------

# program-dump-probe. The parse stage covers the golden examples and every
# reject fixture; a reject fixture may be refused by its golden message, which
# the action records as REJECTED.
goo_corpus_results(
    name = "dump_parse_results",
    srcs = [
        "//examples:all_fixtures",
        "//tests/golden/reject:files",
    ],
    always_prefixes = ["tests/golden/reject/"],
    extra_inputs = [
        "//:scripts/program_dump_check.py",
        "//examples:subpackages",
        "//tests/golden/reject:subpackages",
    ],
    out_suffixes = [".res"],
    sibling = ".expected.txt",
    script = "//:scripts/program_dump_probe.sh",
    sidecars = [".err.txt"],
    suffix = ".goo",
    tool_args = [
        "--build-one",
        "parse",
    ],
)

goo_corpus_results(
    name = "dump_typed_results",
    srcs = ["//examples:all_fixtures"],
    extra_inputs = [
        "//:scripts/program_dump_check.py",
        "//examples:subpackages",
    ],
    out_suffixes = [".res"],
    sibling = ".expected.txt",
    script = "//:scripts/program_dump_probe.sh",
    suffix = ".goo",
    tool_args = [
        "--build-one",
        "typed",
    ],
)

goo_script_probe(
    name = "program_dump_probe",
    size = "small",
    script = "//:scripts/program_dump_probe.sh",
    args = [
        "--aggregate",
        "tests/probes/dump_parse_results",
        "tests/probes/dump_typed_results",
    ],
    data = [
        ":dump_parse_results",
        ":dump_typed_results",
        "//:scripts/program_dump_check.py",
        "//tests/golden/reject:goo",
    ],
)

# superset-probe. L1 and L2 (a parse and a compile) are the actions. L3 RUNS
# the program, and a run depends on timing, so it stays in the test below.
goo_corpus_results(
    name = "superset_results",
    srcs = ["//third_party/go-test-corpus:programs"],
    # The known-hang list changes the limit of a listed program (ruling R19).
    extra_inputs = ["//:tests/superset/known-hang.txt"],
    out_suffixes = [
        ".res",
        ".bin",
    ],
    script = "//:scripts/superset_probe.sh",
    strip_prefix = "third_party/go-test-corpus/go1.27.4/",
    suffix = ".go",
    tool_args = ["--build-one"],
)

goo_script_probe(
    name = "superset_probe",
    size = "small",
    script = "//:scripts/superset_probe.sh",
    args = [
        "--aggregate",
        "tests/probes/superset_results",
    ],
    data = [
        ":superset_results",
        "//:tests/superset/pass-L1.txt",
        "//:tests/superset/pass-L2.txt",
        "//:tests/superset/pass-L3.txt",
        "//:tests/superset/known-hang.txt",
        "//third_party/go-test-corpus:files",
    ],
    needs_compiler = False,
    # Not `nosan`: measured 2026-12-01, the slowest compile of the corpus
    # (turing.go, 31 s plain) takes 33 s with the ASan compiler, under the
    # 60 s bar and the 120 s action limit (SUPERSET_BUILD_TIMEOUT).
    # The L3 phase runs 10 s-limited programs on every core (xargs -P nproc),
    # so a second test in parallel could push one over its limit.
    tags = ["exclusive"],
)

# spec-conformance. The compile of each run and reject row is an action. The
# program RUNS, and the `goo test` row, stay in the test: a run depends on
# timing (the TSV marks it "timeout 10 s per fixture").
goo_corpus_results(
    name = "spec_results",
    srcs = ["//tests/spec:goo"],
    extra_inputs = ["//tests/spec:dirs"],
    out_suffixes = [
        ".res",
        ".bin",
    ],
    script = "//:scripts/run_spec_conformance.sh",
    strip_prefix = "tests/spec/",
    suffix = ".goo",
    tool_args = ["--build-one"],
)

goo_script_probe(
    name = "spec_conformance",
    size = "small",
    script = "//:scripts/run_spec_conformance.sh",
    args = [
        "--aggregate",
        "tests/probes/spec_results",
    ],
    data = [
        ":spec_results",
        "//:docs/GO_SPEC_CONFORMANCE.md",
        "//tests/spec:all",
    ],
)

# The self-test of the aggregating script. It is not a row of the table, so
# it runs under `bazel test //...` and not in //:verify_core.
goo_script_probe(
    name = "spec_conformance_selftest",
    size = "small",
    script = "//:scripts/run_spec_conformance.sh",
    args = ["--self-test"],
    data = [
        "//:docs/GO_SPEC_CONFORMANCE.md",
        "//tests/spec:all",
    ],
    needs_compiler = False,
)

# smoke-stdlib. The compile is the action. The run stays in the test.
goo_corpus_results(
    name = "smoke_stdlib_results",
    srcs = ["//examples:stdlib_smoke.goo"],
    out_suffixes = [
        ".res",
        ".bin",
    ],
    script = "//:scripts/smoke_stdlib.sh",
    strip_prefix = "examples/",
    suffix = ".goo",
    tool_args = ["--build-one"],
)

goo_script_probe(
    name = "smoke_stdlib",
    size = "small",
    script = "//:scripts/smoke_stdlib.sh",
    args = [
        "--aggregate",
        "tests/probes/smoke_stdlib_results",
    ],
    data = [":smoke_stdlib_results"],
    needs_compiler = False,
)

goo_script_probe(
    name = "smoke_stdlib_selftest",
    size = "small",
    script = "//:scripts/smoke_stdlib.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# The 45 single-fixture golden gates (family 'fixture probe (golden)', Task 6).
# They were generated from the Makefile recipes by tools/gen_probe_targets.py.
# The recipes are deleted, so these declarations are the only source, written
# by hand: the generator no longer emits them. The sources are the examples/
# programs and their .expected.txt files.
goo_fixture(
    name = "append_probe",
    src = "//examples:append_probe.goo",
    expected = "//examples:append_probe.expected.txt",
)

goo_fixture(
    name = "baseline_probe",
    src = "//examples:baseline_probe.goo",
    expected = "//examples:baseline_probe.expected.txt",
)

goo_fixture(
    name = "block_scope_probe",
    src = "//examples:block_scope_probe.goo",
    expected = "//examples:block_scope_probe.expected.txt",
)

goo_fixture(
    name = "break_nested_probe",
    src = "//examples:break_nested.goo",
    expected = "//examples:break_nested.expected.txt",
)

goo_fixture(
    name = "break_probe",
    src = "//examples:break_probe.goo",
    expected = "//examples:break_probe.expected.txt",
)

goo_fixture(
    name = "cap_probe",
    src = "//examples:cap_probe.goo",
    expected = "//examples:cap_probe.expected.txt",
)

goo_fixture(
    name = "chan_elem_probe",
    src = "//examples:chan_elem_probe.goo",
    expected = "//examples:chan_elem_probe.expected.txt",
)

goo_fixture(
    name = "chan_padded_probe",
    src = "//examples:chan_padded_probe.goo",
    expected = "//examples:chan_padded_probe.expected.txt",
)

goo_fixture(
    name = "chan_probe",
    src = "//examples:chan_probe.goo",
    expected = "//examples:chan_probe.expected.txt",
)

goo_fixture(
    name = "chan_uint_probe",
    src = "//examples:chan_uint_probe.goo",
    expected = "//examples:chan_uint_probe.expected.txt",
)

goo_fixture(
    name = "charlit_probe",
    src = "//examples:charlit_probe.goo",
    expected = "//examples:charlit_probe.expected.txt",
)

goo_fixture(
    name = "commaok_probe",
    src = "//examples:commaok_probe.goo",
    expected = "//examples:commaok_probe.expected.txt",
)

goo_fixture(
    name = "conststr_nul_probe",
    src = "//examples:conststr_nul_probe.goo",
    expected = "//examples:conststr_nul_probe.expected.txt",
)

goo_fixture(
    name = "conststr_probe",
    src = "//examples:conststr_probe.goo",
    expected = "//examples:conststr_probe.expected.txt",
)

goo_fixture(
    name = "continue_probe",
    src = "//examples:continue_probe.goo",
    expected = "//examples:continue_probe.expected.txt",
)

goo_fixture(
    name = "conv_probe",
    src = "//examples:conv_probe.goo",
    expected = "//examples:conv_probe.expected.txt",
)

goo_fixture(
    name = "enum_probe",
    src = "//examples:enum_ctor_probe.goo",
    expected = "//examples:enum_ctor_probe.expected.txt",
)

goo_fixture(
    name = "erru_abi_probe",
    src = "//examples:erru_abi_probe.goo",
    expected = "//examples:erru_abi_probe.expected.txt",
)

goo_fixture(
    name = "erru_catch_probe",
    src = "//examples:erru_catch_probe.goo",
    expected = "//examples:erru_catch_probe.expected.txt",
)

goo_fixture(
    name = "erru_error_probe",
    src = "//examples:erru_error_probe.goo",
    expected = "//examples:erru_error_probe.expected.txt",
)

goo_fixture(
    name = "escape_probe",
    src = "//examples:escape_probe.goo",
    expected = "//examples:escape_probe.expected.txt",
    # The Make recipe had a 10 s limit (the others had none).
    timeout_s = 10,
)

goo_fixture(
    name = "escape_range_probe",
    src = "//examples:escape_range_probe.goo",
    expected = "//examples:escape_range_probe.expected.txt",
    # The Make recipe had a 10 s limit (the others had none).
    timeout_s = 10,
)

goo_fixture(
    name = "file_io_probe",
    src = "//examples:file_io_probe.goo",
    expected = "//examples:file_io_probe.expected.txt",
)

goo_fixture(
    name = "go_probe",
    src = "//examples:go_probe.goo",
    expected = "//examples:go_probe.expected.txt",
)

goo_fixture(
    name = "guard_probe",
    src = "//examples:guard_probe.goo",
    expected = "//examples:guard_probe.expected.txt",
)

goo_fixture(
    name = "hexesc_probe",
    src = "//examples:hexesc_probe.goo",
    expected = "//examples:hexesc_probe.expected.txt",
)

goo_fixture(
    name = "int64_probe",
    src = "//examples:int64_probe.goo",
    expected = "//examples:int64_probe.expected.txt",
)

goo_fixture(
    name = "lvalue_probe",
    src = "//examples:lvalue_probe.goo",
    expected = "//examples:lvalue_probe.expected.txt",
)

goo_fixture(
    name = "m10_probe",
    src = "//examples:m10_probe.goo",
    expected = "//examples:m10_probe.expected.txt",
)

goo_fixture(
    name = "map_probe",
    src = "//examples:map_probe.goo",
    expected = "//examples:map_probe.expected.txt",
)

goo_fixture(
    name = "match_probe",
    src = "//examples:match_probe.goo",
    expected = "//examples:match_probe.expected.txt",
)

goo_fixture(
    name = "methods_probe",
    src = "//examples:methods_probe.goo",
    expected = "//examples:methods_probe.expected.txt",
)

goo_fixture(
    name = "new_probe",
    src = "//examples:new_probe.goo",
    expected = "//examples:new_probe.expected.txt",
)

goo_fixture(
    name = "nullable_abi_probe",
    src = "//examples:nullable_abi_probe.goo",
    expected = "//examples:nullable_abi_probe.expected.txt",
)

goo_fixture(
    name = "nullable_assign_probe",
    src = "//examples:nullable_assign_probe.goo",
    expected = "//examples:nullable_assign_probe.expected.txt",
)

goo_fixture(
    name = "nullable_iflet_probe",
    src = "//examples:nullable_iflet_probe.goo",
    expected = "//examples:nullable_iflet_probe.expected.txt",
)

goo_fixture(
    name = "nullable_intret_probe",
    src = "//examples:nullable_intret_probe.goo",
    expected = "//examples:nullable_intret_probe.expected.txt",
)

goo_fixture(
    name = "nullable_nilcmp_probe",
    src = "//examples:nullable_nilcmp_probe.goo",
    expected = "//examples:nullable_nilcmp_probe.expected.txt",
)

goo_fixture(
    name = "nullable_width_probe",
    src = "//examples:nullable_width_probe.goo",
    expected = "//examples:nullable_width_probe.expected.txt",
)

goo_fixture(
    name = "pointer_probe",
    src = "//examples:pointer_probe.goo",
    expected = "//examples:pointer_probe.expected.txt",
)

goo_fixture(
    name = "pointer_write_probe",
    src = "//examples:pointer_write_probe.goo",
    expected = "//examples:pointer_write_probe.expected.txt",
)

goo_fixture(
    name = "select_probe",
    src = "//examples:select_probe.goo",
    expected = "//examples:select_probe.expected.txt",
)

goo_fixture(
    name = "strindex_probe",
    src = "//examples:strindex_probe.goo",
    expected = "//examples:strindex_probe.expected.txt",
)

goo_fixture(
    name = "switch_probe",
    src = "//examples:switch_probe.goo",
    expected = "//examples:switch_probe.expected.txt",
)

goo_fixture(
    name = "unbuffered_probe",
    src = "//examples:unbuffered_probe.goo",
    expected = "//examples:unbuffered_probe.expected.txt",
)

# ---------------------------------------------------------------------------
# The two golden-family gates that tools/gen_probe_targets.py refuses (it
# refuses a recipe that generates its source or passes arguments), on the
# compile/run split (tools/goo_fixture.bzl).
# ---------------------------------------------------------------------------

# osargs-probe: the Make recipe runs the binary with two arguments and compares
# the output with printf 'true\n3\nalpha'. The expected file is that value.
# Make compares through a command substitution, which drops trailing newlines;
# this test compares byte for byte, so it is the stricter of the two.
goo_fixture(
    name = "osargs_probe",
    src = "//examples:osargs_probe.goo",
    expected = "osargs_probe_args.expected.txt",
    run_args = "alpha beta",
)

# asi-gocompat-probe: one case for each committed source
# asi_gocompat/gc_<case>.goo, with its expected output in
# asi_gocompat/gc_<case>.expected.txt (the sources were extracted from the
# printf lines of the deleted Make recipe). The case list is the glob, so
# removing a source shrinks the suite only through a visible diff of that
# source, never through a forgotten line in this file. A source with no
# expected file, or an expected file with no source, stops the analysis. Each
# case is its own fixture, so a compiler edit re-runs only the cases whose
# binary changed. The suite is the gate.
_ASI_PREFIX = "asi_gocompat/gc_"
_ASI_SRCS = glob([_ASI_PREFIX + "*.goo"])
_ASI_EXPECTED = glob([_ASI_PREFIX + "*.expected.txt"])
_ASI_GOCOMPAT = sorted([s[len(_ASI_PREFIX):-len(".goo")] for s in _ASI_SRCS])
_ASI_EXPECTED_STEMS = sorted([e[len(_ASI_PREFIX):-len(".expected.txt")] for e in _ASI_EXPECTED])

[
    fail("asi_gocompat: the source gc_%s.goo has no gc_%s.expected.txt" % (stem, stem))
    for stem in _ASI_GOCOMPAT
    if stem not in _ASI_EXPECTED_STEMS
]

[
    fail("asi_gocompat: gc_%s.expected.txt has no gc_%s.goo" % (stem, stem))
    for stem in _ASI_EXPECTED_STEMS
    if stem not in _ASI_GOCOMPAT
]

[
    fail("asi_gocompat: no case source found under tests/probes/asi_gocompat")
    for _ in [0]
    if not _ASI_GOCOMPAT
]

[goo_fixture(
    name = "asi_gocompat_probe__" + stem,
    src = "asi_gocompat/gc_" + stem + ".goo",
    expected = "asi_gocompat/gc_" + stem + ".expected.txt",
) for stem in _ASI_GOCOMPAT]

test_suite(
    name = "asi_gocompat_probe",
    tests = [":asi_gocompat_probe__" + stem for stem in _ASI_GOCOMPAT],
)

# The trimmed LLVM archive tool. --gate runs the self-test, which builds a tiny
# fake upstream archive and fake pins (no LLVM, no download), and then
# --check-pins, which reads the REAL MODULE.bazel, upstream.txt and
# expected.sha256 and fails when the pins disagree.
goo_script_probe(
    name = "llvm_repack_selftest",
    size = "small",
    script = "//tools:llvm/repack.sh",
    args = [
        "--gate",
        "--pin", "$(rootpath //tools:llvm/upstream.txt)",
        "--module", "$(rootpath //:MODULE.bazel)",
        "--expected", "$(rootpath //tools:llvm/expected.sha256)",
    ],
    data = [
        "//:MODULE.bazel",
        "//tools:llvm/expected.sha256",
        "//tools:llvm/upstream.txt",
    ],
    needs_compiler = False,
)
