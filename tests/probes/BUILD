load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_corpus_results", "goo_expect_probe", "goo_reject_probe", "goo_script_probe")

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

# Task 14, the four arc release gates. Each fixture imports "strings", and
# the compiler's last resolver tier is ./goostd relative to the working
# directory -- the runfiles root -- so the stdlib is DATA here, not a
# GOOROOT the macro cannot name. The same tier is what every generated
# fixture probe already relies on.
#
# tags = ["nosan"]: the sanitizer legs (.bazelrc test:san-base) instrument
# the COMPILER and install no valgrind, while these four gates measure the
# COMPILED PROGRAM under valgrind. A sanitizer leg learns nothing from them
# and, with no valgrind on that job, would only turn them red.
goo_script_probe(
    name = "arc_concat_operand_probe",
    script = "//:scripts/arc_concat_operand_probe.sh",
    data = ["//goostd:files"],
    tags = ["nosan"],
)

goo_script_probe(
    name = "arc_map_key_local_probe",
    script = "//:scripts/arc_map_key_local_probe.sh",
    data = ["//goostd:files"],
    tags = ["nosan"],
)

goo_script_probe(
    name = "arc_multi_assign_probe",
    script = "//:scripts/arc_multi_assign_probe.sh",
    data = ["//goostd:files"],
    tags = ["nosan"],
)

goo_script_probe(
    name = "arc_reassign_probe",
    script = "//:scripts/arc_reassign_probe.sh",
    data = ["//goostd:files"],
    tags = ["nosan"],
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

goo_script_probe(
    name = "ast_free_leak_probe",
    script = "//:scripts/ast_free_leak_probe.sh",
    data = _AST_FREE_LEAK_DATA,
    env = _AST_FREE_LEAK_ENV,
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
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


# The 25 printf fixture gates (family 'fixture probe (generated source:
# reject/abort/behaviour)', Task 8). They were generated from the Makefile
# recipes by tools/gen_probe_targets.py; the recipes are deleted, so the
# targets live here and the sources under fixtures/ are the only copy.
# Each gate's comment is its Makefile recipe's, kept with it.

# Index-bounds-checking Task 2: array-index READ and WRITE (arr[i], arr[i]=x)
# out of range must abort (non-zero exit + "bounds check failed"), not access
# past the fixed array. Uses a VARIABLE index — a constant OOB array index is
# a Go compile error and would not exercise the runtime check.
goo_expect_probe(
    name = "array_bounds_probe__arb_oob",
    src = "//tests/probes/fixtures:array-bounds-probe/arb_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "array_bounds_probe__awb_oob",
    src = "//tests/probes/fixtures:array-bounds-probe/awb_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
test_suite(
    name = "array_bounds_probe",
    tests = [
        ":array_bounds_probe__arb_oob",
        ":array_bounds_probe__awb_oob",
    ],
)

# math/bits Div panics on divide-by-zero (y==0) and overflow (y<=hi). Guards
# that both taken panics exit 2 (Go-conformant per Task 6; GOO_PANIC_ABORT=1
# restores the old abort()/134 for debugging) with the runtime-error message
# (the non-panic paths are in bits_div_probe).
goo_expect_probe(
    name = "bits_div_abort_probe__div_dz",
    src = "//tests/probes/fixtures:bits-div-abort-probe/div_dz.goo",
    exit_code = 2,
    stderr_contains = "integer divide by zero",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "bits_div_abort_probe__div_of",
    src = "//tests/probes/fixtures:bits-div-abort-probe/div_of.goo",
    exit_code = 2,
    stderr_contains = "integer overflow",
    stderr_ignorecase = True,
)
test_suite(
    name = "bits_div_abort_probe",
    tests = [
        ":bits_div_abort_probe__div_dz",
        ":bits_div_abort_probe__div_of",
    ],
)

# Task 2 (stdlib unblocker): `[]T(expr)` is only supported for []byte(string)
# in v1 (expression_checker.c's AST_SLICE_CONVERSION case) — any other
# element type (`[]int("x")`) must reject with the v1-scoped diagnostic,
# not reach codegen with no lowering.
goo_reject_probe(
    name = "bytesconv_reject_probe__bytesconv_reject",
    src = "//tests/probes/fixtures:bytesconv-reject-probe/bytesconv_reject.goo",
    stderr_contains = "only supported for",
)
test_suite(
    name = "bytesconv_reject_probe",
    tests = [
        ":bytesconv_reject_probe__bytesconv_reject",
    ],
)

# P2-2: a user-function call with the wrong number of arguments must be
# rejected at type-check with a clean source-located diagnostic, NOT reach
# the LLVM verifier ("Incorrect number of arguments passed to called
# function!"). Covers too-few and too-many; the OK fixture (correct arity,
# a method call, and variadic builtins) must still compile so we don't
# over-reject.
goo_reject_probe(
    name = "call_arity_probe__ca_few",
    src = "//tests/probes/fixtures:call-arity-probe/ca_few.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "call_arity_probe__ca_many",
    src = "//tests/probes/fixtures:call-arity-probe/ca_many.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "call_arity_probe__ca_method",
    src = "//tests/probes/fixtures:call-arity-probe/ca_method.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "call_arity_probe__ca_ok",
    src = "//tests/probes/fixtures:call-arity-probe/ca_ok.goo",
    accept = True,
)
test_suite(
    name = "call_arity_probe",
    tests = [
        ":call_arity_probe__ca_few",
        ":call_arity_probe__ca_many",
        ":call_arity_probe__ca_method",
        ":call_arity_probe__ca_ok",
    ],
)

# Embedding: duplicate member names (Base twice, or Base + field Base) reject.
goo_reject_probe(
    name = "embed_dup_reject_probe__embed_dup_reject",
    src = "//tests/probes/fixtures:embed-dup-reject-probe/embed_dup_reject.goo",
    stderr_contains = "duplicate field name 'Base'",
)
test_suite(
    name = "embed_dup_reject_probe",
    tests = [
        ":embed_dup_reject_probe__embed_dup_reject",
    ],
)

# Embedding: enum variant bodies share struct_field_list; embedding there is out of scope.
goo_reject_probe(
    name = "embed_enum_reject_probe__embed_enum_reject",
    src = "//tests/probes/fixtures:embed-enum-reject-probe/embed_enum_reject.goo",
    stderr_contains = "embedded fields are not supported in enum variants",
)
test_suite(
    name = "embed_enum_reject_probe",
    tests = [
        ":embed_enum_reject_probe__embed_enum_reject",
    ],
)

# P1-1: error(msg) builtin — recognition + string-arg type-check. The bad forms
# error() (wrong arity) and error(5) (non-string arg) must each be rejected by
# the type checker's `error` special-case with its OWN diagnostic, and must NOT
# reach the LLVM verifier (no invalid-IR crash).
#
# The assertions key on the special-case's specific messages ("expects exactly
# one string argument" / "argument must be a string"), not just the substring
# "error". This is deliberate: that special-case only fires when the predeclared
# `error` builtin resolves in scope (registered in type_checker.c). If the
# registration is removed, `error(...)` instead falls through to ordinary
# identifier resolution and fails with "Undefined variable 'error'" — which would
# NOT match these patterns, turning this probe RED. So the probe genuinely
# exercises the builtin registration, not just the pre-existing name match.
goo_reject_probe(
    name = "error_arity_probe__error_arity_intarg",
    src = "//tests/probes/fixtures:error-arity-probe/error_arity_intarg.goo",
    stderr_contains = "argument must be a string",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "error_arity_probe__error_arity_noargs",
    src = "//tests/probes/fixtures:error-arity-probe/error_arity_noargs.goo",
    stderr_contains = "error expects exactly one string argument",
    stderr_ignorecase = True,
)
test_suite(
    name = "error_arity_probe",
    tests = [
        ":error_arity_probe__error_arity_intarg",
        ":error_arity_probe__error_arity_noargs",
    ],
)

# Receiver-kind soundness (Go method-set rule): a pointer-receiver method is in
# the method set of *T only, not value T. So a VALUE concrete must NOT satisfy an
# interface whose method has a pointer receiver — reject it here (not an
# LLVM-verifier crash). Embedding composes: a value outer embedding a VALUE field
# whose method has a pointer receiver is likewise rejected (the promoted method
# needs an addressable owner). Over-rejection guards: a POINTER concrete, and a
# value outer embedding a value field with a VALUE-receiver method, must compile.
goo_reject_probe(
    name = "iface_recv_kind_probe__recvkind_direct",
    src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_direct.goo",
    stderr_contains = "does not implement",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "iface_recv_kind_probe__recvkind_embed",
    src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_embed.goo",
    stderr_contains = "does not implement",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "iface_recv_kind_probe__recvkind_ptr_ok",
    src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_ptr_ok.goo",
    accept = True,
)
test_suite(
    name = "iface_recv_kind_probe",
    tests = [
        ":iface_recv_kind_probe__recvkind_direct",
        ":iface_recv_kind_probe__recvkind_embed",
        ":iface_recv_kind_probe__recvkind_ptr_ok",
    ],
)

# Generic map values: Go's map values are NOT addressable. &m[k] and partial
# writes through a STRUCT or ARRAY map value (m[k].F = v, m[k][i] = v) must
# reject at compile time — without the guard the lvalue path would silently
# mutate a private box nobody reads back. Sibling of map_value_write_probe
# (examples/), which pins the two partial-write forms that ARE legal Go and
# must NOT reject: m[k][i] = v on a SLICE-valued map (the slice header aliases
# its backing array) and m[k].F = v on a POINTER-valued map (auto-deref).
goo_reject_probe(
    name = "map_addr_reject_probe__map_addr_reject",
    src = "//tests/probes/fixtures:map-addr-reject-probe/map_addr_reject.goo",
    stderr_contains = "cannot take the address of a map value",
)
goo_reject_probe(
    name = "map_addr_reject_probe__map_array_reject",
    src = "//tests/probes/fixtures:map-addr-reject-probe/map_array_reject.goo",
    stderr_contains = "cannot assign through a map value",
)
goo_reject_probe(
    name = "map_addr_reject_probe__map_field_reject",
    src = "//tests/probes/fixtures:map-addr-reject-probe/map_field_reject.goo",
    stderr_contains = "cannot assign through a map value",
)
test_suite(
    name = "map_addr_reject_probe",
    tests = [
        ":map_addr_reject_probe__map_addr_reject",
        ":map_addr_reject_probe__map_array_reject",
        ":map_addr_reject_probe__map_field_reject",
    ],
)

# Task 2 (generic map values): calling a MISSING dispatch-table entry must
# hit the existing nil-func panic (zero-guard unbox yields the {NULL,NULL}
# fat pointer), not segfault. Mirrors funcnil-abort-probe's structure — same
# panic mechanism (call_codegen.c's indirect-call guard), same assertions
# (exit 2, Go-conformant per Task 6, GOO_PANIC_ABORT=1 restores the old
# abort()/134 for debugging + "nil function" on stderr) — with the func
# value read out of a map lookup instead of a bare zero-valued var.
goo_expect_probe(
    name = "map_nilfunc_abort_probe__map_nilfunc_abort",
    src = "//tests/probes/fixtures:map-nilfunc-abort-probe/map_nilfunc_abort.goo",
    exit_code = 2,
    stderr_contains = "nil function",
)
test_suite(
    name = "map_nilfunc_abort_probe",
    tests = [
        ":map_nilfunc_abort_probe__map_nilfunc_abort",
    ],
)

# Non-string map keys (Task 3, AST_MAP_TYPE comparability gate in
# type_checker.c): a key type is admitted if it's string, an integer/uint
# width, bool, rune/byte (both integer kinds), or a pointer — anything else
# rejects with one of two distinct messages. (a) a key type that's
# comparable in Go but not yet wired into the v1 slot runtime (float, struct,
# interface, array) gets the "not yet supported in v1" deferred message.
# (b) a key type that's never comparable in Go (slice, map, func) gets the
# "not comparable" message. (c) once a map's key type is fixed, indexing it
# with a mismatched key type (a string literal against map[int]int) must
# still reject — the type_check_index_expr TYPE_MAP case, exercised
# separately from the type-declaration gate above.
goo_reject_probe(
    name = "mapkey_reject_probe__mapkey_float",
    src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_float.goo",
    stderr_contains = "not yet supported in v1",
)
goo_reject_probe(
    name = "mapkey_reject_probe__mapkey_slice",
    src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_slice.goo",
    stderr_contains = "not comparable",
)
goo_reject_probe(
    name = "mapkey_reject_probe__mapkey_wrongindex",
    src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_wrongindex.goo",
    stderr_contains = "Map key type mismatch",
)
test_suite(
    name = "mapkey_reject_probe",
    tests = [
        ":mapkey_reject_probe__mapkey_float",
        ":mapkey_reject_probe__mapkey_slice",
        ":mapkey_reject_probe__mapkey_wrongindex",
    ],
)

# P3-5: a bare `return` from an UNNAMED multi-result function `func f()
# (int, int)` is invalid in Go and MUST be rejected at type-check with a
# clean diagnostic — NOT silently miscompiled to a zeroed (0,0) aggregate.
# This is the negative guard for the P3-5 type-checker rule; the positive
# named-result behavior (incl. the aggregate single-result ABI) is covered
# by examples/named_return_probe.goo under test-golden. Two positive cases
# here also assert NO over-rejection: a NAMED multi-result and an aggregate
# single named result (`(s string)`) must still compile.
goo_fixture(
    name = "named_return_reject_probe__nrr_aggr_ok",
    src = "//tests/probes/fixtures:named-return-reject-probe/nrr_aggr_ok.goo",
    accept = True,
)
goo_fixture(
    name = "named_return_reject_probe__nrr_named_ok",
    src = "//tests/probes/fixtures:named-return-reject-probe/nrr_named_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "named_return_reject_probe__nrr_unnamed",
    src = "//tests/probes/fixtures:named-return-reject-probe/nrr_unnamed.goo",
    stderr_contains = "bare return is only allowed when the function has named results",
    stderr_ignorecase = True,
)
test_suite(
    name = "named_return_reject_probe",
    tests = [
        ":named_return_reject_probe__nrr_aggr_ok",
        ":named_return_reject_probe__nrr_named_ok",
        ":named_return_reject_probe__nrr_unnamed",
    ],
)

# panic(v) builtin: a taken panic must exit 2 (Go-conformant per Task 6;
# GOO_PANIC_ABORT=1 restores the old abort()/134 for debugging) and print
# "panic: <msg>" to stderr. Guards the runtime behavior that panic_probe
# (untaken branch) cannot.
goo_expect_probe(
    name = "panic_abort_probe__panic_abort",
    src = "//tests/probes/fixtures:panic-abort-probe/panic_abort.goo",
    exit_code = 2,
    stderr_contains = "panic: boom",
    stderr_ignorecase = True,
)
test_suite(
    name = "panic_abort_probe",
    tests = [
        ":panic_abort_probe__panic_abort",
    ],
)

# P2-4: printing an AGGREGATE nullable (?T) or error-union (!T) value must be a
# clean, source-located compile error, NOT invalid IR that crashes the LLVM
# verifier. P0-3 already rejects these at the fmt.Println unsupported-argument
# check (only string/integer/bool/float print in v1); this probe is a permanent
# regression gate so a future change can't silently start lowering an aggregate
# ?T/!T into a print and emit invalid IR. Covers both kinds; asserts non-zero
# exit, the clean diagnostic, and the ABSENCE of "Module verification failed".
#
# P2.8 T4.3: the !int case used to go through an intermediate `x := f()`
# binding, which this task now rejects EARLIER, at the binding itself
# ("error union must be handled: use try, catch, or v, err := destructuring")
# — a strictly better diagnostic (source of the mistake, not just its first
# symptom), but no longer this probe's target print-time message. Call
# fmt.Println(f()) directly (no intermediate binding) so this probe keeps
# exercising the print-time "unsupported argument type" path it was written
# for; the var-decl path has its own dedicated golden
# (erru_unhandled_bind_reject).
goo_reject_probe(
    name = "print_aggregate_probe__print_agg_erru",
    src = "//tests/probes/fixtures:print-aggregate-probe/print_agg_erru.goo",
    stderr_contains = "unsupported argument type",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "print_aggregate_probe__print_agg_null",
    src = "//tests/probes/fixtures:print-aggregate-probe/print_agg_null.goo",
    stderr_contains = "unsupported argument type",
    stderr_ignorecase = True,
)
test_suite(
    name = "print_aggregate_probe",
    tests = [
        ":print_aggregate_probe__print_agg_erru",
        ":print_aggregate_probe__print_agg_null",
    ],
)

# P2-3 (follow-up): a pointer-receiver method called on a NON-addressable
# value (e.g. a composite literal `Counter{...}.inc()`) has no storage to take
# the address of. The method-dispatch auto-address-of branch must reject this
# cleanly in codegen — a source-located diagnostic, non-zero exit — and must
# NOT degrade to a struct-value-into-pointer-param LLVM verifier crash.
#
# This is the negative counterpart to the ptr_recv_probe golden (which gates
# the four *valid* receiver/value dispatch branches). Together they regression-
# gate the whole method-dispatch path added in call_codegen.c.
goo_reject_probe(
    name = "ptr_recv_nonaddr_probe__ptr_recv_nonaddr",
    src = "//tests/probes/fixtures:ptr-recv-nonaddr-probe/ptr_recv_nonaddr.goo",
    stderr_contains = "non-addressable",
    stderr_ignorecase = True,
)
test_suite(
    name = "ptr_recv_nonaddr_probe",
    tests = [
        ":ptr_recv_nonaddr_probe__ptr_recv_nonaddr",
    ],
)

# P2-1: a `return <value>` is type-checked against a NON-error-union function
# signature. Before Phase 2 the return stub only validated the `!T` case, so
# `func f() int { return "str" }` was silently accepted and then crashed the
# LLVM verifier ("Function return type does not match operand type of return
# inst!"). Now it is a clean type error here, before codegen. The probe also
# rejects returning a value from a void function, and guards against
# over-rejection: scalar, string, nullable, and multi-return functions must all
# still compile.
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_float",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_float.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_narrow",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_narrow.goo",
    stderr_contains = "overflows",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "return_mismatch_probe__rt_mm_ok",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_str",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_str.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_void",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_void.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_width",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_width.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
test_suite(
    name = "return_mismatch_probe",
    tests = [
        ":return_mismatch_probe__rt_mm_float",
        ":return_mismatch_probe__rt_mm_narrow",
        ":return_mismatch_probe__rt_mm_ok",
        ":return_mismatch_probe__rt_mm_str",
        ":return_mismatch_probe__rt_mm_void",
        ":return_mismatch_probe__rt_mm_width",
    ],
)

# P1-3: type-check `return` against the declared !T value type. Inside a function
# returning !T, a `return <expr>` is valid iff <expr> is an error(...) construction
# (or the SAME !T forwarded whole) OR its type is compatible with T. A plain value
# of an incompatible type — e.g. `return "str"` from an !int function — must be a
# clean type error, NOT silently accepted (today the return stub accepts anything)
# and NOT an LLVM-verifier crash. A MISMATCHED error union forwarded whole — e.g.
# `return s()` where s() is !string inside an !int function — must likewise be a
# clean type error, not an "any error union accepted" pass that crashes the
# verifier with a return-operand type mismatch. The probe also guards against
# over-rejection: `return 42` and `return error("x")` from an !int function, and a
# matching !int forwarded whole, must all still compile.
goo_reject_probe(
    name = "return_type_erru_probe__rt_erru_bad",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_bad.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_type_erru_probe__rt_erru_bare",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_bare.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "return_type_erru_probe__rt_erru_ok",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "return_type_erru_probe__rt_erru_xfwd",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_xfwd.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
test_suite(
    name = "return_type_erru_probe",
    tests = [
        ":return_type_erru_probe__rt_erru_bad",
        ":return_type_erru_probe__rt_erru_bare",
        ":return_type_erru_probe__rt_erru_ok",
        ":return_type_erru_probe__rt_erru_xfwd",
    ],
)

# Select comms are now type-checked — sending the wrong element type must be
# a clean compile error, not silent slot-machinery corruption at runtime.
goo_reject_probe(
    name = "selectsend_reject_probe__selectsend_reject",
    src = "//tests/probes/fixtures:selectsend-reject-probe/selectsend_reject.goo",
    stderr_contains = "select send",
)
test_suite(
    name = "selectsend_reject_probe",
    tests = [
        ":selectsend_reject_probe__selectsend_reject",
    ],
)

# F5 follow-up: slice/substring EXPRESSIONS `base[low:high]` out of range must
# abort (non-zero exit + "slice bounds out of range"), not silently alias
# memory past the backing buffer/capacity. Sibling of bounds-probe (which
# covers single-element index reads) and slice-write-bounds-probe (single-
# element writes) — this one covers the two-bound slice-expression form.
# Covers: high>cap, low>high, negative low, and a string (no cap, so max=len).
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_highcap",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_highcap.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_lowhigh",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_lowhigh.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_neg",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_neg.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_str",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_str.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
test_suite(
    name = "slice_expr_bounds_probe",
    tests = [
        ":slice_expr_bounds_probe__sebp_highcap",
        ":slice_expr_bounds_probe__sebp_lowhigh",
        ":slice_expr_bounds_probe__sebp_neg",
        ":slice_expr_bounds_probe__sebp_str",
    ],
)

# Index-bounds-checking Task 1: a slice-index WRITE (s[i]=x) out of range must
# abort (non-zero exit + "bounds check failed"), not write past the backing
# buffer. Covers both the too-large index and the negative-index case.
goo_expect_probe(
    name = "slice_write_bounds_probe__swb_neg",
    src = "//tests/probes/fixtures:slice-write-bounds-probe/swb_neg.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_write_bounds_probe__swb_oob",
    src = "//tests/probes/fixtures:slice-write-bounds-probe/swb_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
test_suite(
    name = "slice_write_bounds_probe",
    tests = [
        ":slice_write_bounds_probe__swb_neg",
        ":slice_write_bounds_probe__swb_oob",
    ],
)

# Stdlib table enabler A, negative gate: strings are immutable, so `s[i] = x`
# must be REJECTED (rc != 0, no binary), not silently write into the string's
# backing bytes. Guards that adding the read-side TYPE_STRING index case did
# not open a write hole (codegen_emit_lvalue_address has no string case).
goo_reject_probe(
    name = "strindex_reject_probe__strindex_reject",
    src = "//tests/probes/fixtures:strindex-reject-probe/strindex_reject.goo",
    stderr_contains = "error",
    stderr_ignorecase = True,
)
test_suite(
    name = "strindex_reject_probe",
    tests = [
        ":strindex_reject_probe__strindex_reject",
    ],
)

# arc-17 soundness fix: the TYPE_STRING single-byte-read arm in
# codegen_generate_index_expr had NO bounds check at all (unlike its
# TYPE_ARRAY/TYPE_SLICE siblings, both of which called
# codegen_emit_bounds_check before their GEP) — an out-of-range `s[i]`
# silently read past the string's backing buffer instead of aborting.
# Sibling of array-bounds-probe/slice-write-bounds-probe (variable index,
# printf-generated program, same rc==2 + "bounds check failed" contract).
goo_expect_probe(
    name = "string_bounds_probe__sbp_oob",
    src = "//tests/probes/fixtures:string-bounds-probe/sbp_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
test_suite(
    name = "string_bounds_probe",
    tests = [
        ":string_bounds_probe__sbp_oob",
    ],
)

# P1-5: `try` propagates the real error in an !T function; reject `try` whose
# enclosing function does NOT return an error union. Before Phase 1 a `try` in a
# non-!T function silently emitted `unreachable` (no diagnostic, garbage IR);
# now the type checker rejects it with a clean diagnostic, NOT an LLVM-verifier
# crash. The probe also guards against over-rejection: a `try` inside an !T
# function (the legitimate propagation form) must still compile.
goo_fixture(
    name = "try_nonerru_probe__try_crossval",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_crossval.goo",
    accept = True,
)
goo_fixture(
    name = "try_nonerru_probe__try_erru_ok",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_erru_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "try_nonerru_probe__try_nonerru_int",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_nonerru_int.goo",
    stderr_contains = "try requires the enclosing function to return an error union",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "try_nonerru_probe__try_nonerru_void",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_nonerru_void.goo",
    stderr_contains = "try requires the enclosing function to return an error union",
    stderr_ignorecase = True,
)
test_suite(
    name = "try_nonerru_probe",
    tests = [
        ":try_nonerru_probe__try_crossval",
        ":try_nonerru_probe__try_erru_ok",
        ":try_nonerru_probe__try_nonerru_int",
        ":try_nonerru_probe__try_nonerru_void",
    ],
)

# Task 4 (type assertions/switches — reject-probe sweep): two static
# `x.(T)` rejections bundled into one probe (mirrors floatint-reject-probe's
# multi-sub-check-per-target shape): (a) operand isn't an interface at all;
# (b) target concrete type doesn't implement the operand's interface
# (type_interface_satisfied miss). Both diagnostics live in
# expression_checker.c / type_checker.c.
#
# A third sub-check used to live here: COMMA-OK assert-to-an-interface-
# target, narrowed by the interface-target RTTI plan's Task 1 (which lifted
# the rejection for the SINGLE-return form only — `_ = a.(Named)`, see
# examples/iface_target_assert.goo). Task 2 wired the comma-ok codegen
# primitive too (`n, ok := a.(Named)` now compiles and runs — see
# examples/iface_target_commaok.goo), so that sub-check no longer describes
# a rejection and was removed; the positive case is covered by the golden
# above instead.
goo_reject_probe(
    name = "typeassert_reject_probe__ta_impossible",
    src = "//tests/probes/fixtures:typeassert-reject-probe/ta_impossible.goo",
    stderr_contains = "impossible type assertion",
)
goo_reject_probe(
    name = "typeassert_reject_probe__ta_noniface",
    src = "//tests/probes/fixtures:typeassert-reject-probe/ta_noniface.goo",
    stderr_contains = "not an interface type",
)
test_suite(
    name = "typeassert_reject_probe",
    tests = [
        ":typeassert_reject_probe__ta_impossible",
        ":typeassert_reject_probe__ta_noniface",
    ],
)

# Task 4 (type assertions/switches — reject-probe sweep): two static
# `switch x.(type)` rejections bundled into one probe: (a) the same case
# type appearing twice across the whole switch (not just one clause); (b)
# more than one `default` clause. Both diagnostics live in
# type_check_type_switch_stmt (type_checker.c).
goo_reject_probe(
    name = "typeswitch_reject_probe__ts_dupcase",
    src = "//tests/probes/fixtures:typeswitch-reject-probe/ts_dupcase.goo",
    stderr_contains = "duplicate case type",
)
goo_reject_probe(
    name = "typeswitch_reject_probe__ts_multidefault",
    src = "//tests/probes/fixtures:typeswitch-reject-probe/ts_multidefault.goo",
    stderr_contains = "multiple defaults",
)
test_suite(
    name = "typeswitch_reject_probe",
    tests = [
        ":typeswitch_reject_probe__ts_dupcase",
        ":typeswitch_reject_probe__ts_multidefault",
    ],
)
