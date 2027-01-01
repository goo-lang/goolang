"""The gates that read or analyse the C sources of the compiler."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def source_scans_gates():
    """Declares the targets of this subject."""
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
        # A package of its own, so the glob of //src/runtime does not reach it.
        # Without this row, each gate that scans src/ ran blind to the simulator.
        "//src/runtime/sim:sources",
        "//:src_orphan_sources",
    ]

    # The same files for //tools:function_length_test.
    native.filegroup(
        name = "src_probe_sources",
        srcs = SRC_PROBE_SOURCES,
        visibility = ["//tools:__pkg__"],
    )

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

    # fixed-tmp-lint: no gate source may name a literal /tmp/<name> path. The lint
    # scans the Makefile and the .sh files under scripts/, tools/ and tests/probes/
    # from the runfiles tree, so each of those must be in `data`. The script skips
    # any directory that is absent, so a missing entry here would shrink the scan
    # without a failure.
    goo_script_probe(
        name = "fixed_tmp_lint",
        size = "small",
        script = "//:scripts/fixed_tmp_lint.sh",
        data = [
            "//:makefiles",
            "//:probe_scripts",
            "//tools:shell_scripts",
            "//tools/analysis:shell_scripts",
        ] + native.glob(["*.sh"]),
        needs_compiler = False,
    )

    # The lint must be able to go red. The self-test reads fixtures only.
    goo_script_probe(
        name = "fixed_tmp_lint_selftest",
        size = "small",
        script = "//:scripts/fixed_tmp_lint.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    # Family 7 (analyser/lint). Each whole-tree scan reads the SAME file set under
    # Bazel as under Make: the ten src/*:probe_sources, the orphan sources and the
    # headers are its data, and the script prints the file count on its PASS line
    # and FAILS on an empty set (R121). The scripts take the runfiles root first and
    # never ask git for it. The self-test half of each gate is its own target; the
    # gate's name is a test_suite over both, as for goo_check_probe.

    # MISRA C:2012 Rule 3.2: no line-splice in a // comment, over src/ and include/.
    goo_script_probe(
        name = "misra_r3_2_run",
        size = "small",
        script = "//:scripts/misra_r3_2_probe.sh",
        data = SRC_PROBE_SOURCES + ["//include:probe_headers"],
        needs_compiler = False,
    )

    goo_script_probe(
        name = "misra_r3_2_selftest",
        size = "small",
        script = "//:scripts/misra_r3_2_probe.sh",
        args = ["--self-test"],
        data = SRC_PROBE_SOURCES + ["//include:probe_headers"],
        needs_compiler = False,
    )

    native.test_suite(
        name = "misra_r3_2_probe",
        tests = [
            ":misra_r3_2_run",
            ":misra_r3_2_selftest",
        ],
    )

    # Assertion density (Holzmann, Power of Ten rule 5) against
    # scripts/assertion-density-baseline.txt.
    goo_script_probe(
        name = "assertion_density_run",
        size = "small",
        script = "//:scripts/assertion_density_probe.sh",
        data = SRC_PROBE_SOURCES + ["//:probe_scripts"],
        needs_compiler = False,
    )

    goo_script_probe(
        name = "assertion_density_selftest",
        size = "small",
        script = "//:scripts/assertion_density_probe.sh",
        args = ["--self-test"],
        data = SRC_PROBE_SOURCES + ["//:probe_scripts"],
        needs_compiler = False,
    )

    native.test_suite(
        name = "assertion_density_probe",
        tests = [
            ":assertion_density_run",
            ":assertion_density_selftest",
        ],
    )

    # The pthread return value discard count (shrink-only, MISRA Rule 17.7 slice).
    # python3 counts; no cppcheck runs here (findings_probe reads the same baseline).
    goo_script_probe(
        name = "pthread_return_run",
        size = "small",
        script = "//:scripts/pthread_return_probe.sh",
        data = SRC_PROBE_SOURCES + [
            "//:probe_scripts",
            "//tools:pthread_return_count.py",
        ],
        needs_compiler = False,
    )

    goo_script_probe(
        name = "pthread_return_selftest",
        size = "small",
        script = "//:scripts/pthread_return_probe.sh",
        args = ["--self-test"],
        data = SRC_PROBE_SOURCES + [
            "//:probe_scripts",
            "//tools:pthread_return_count.py",
        ],
        needs_compiler = False,
    )

    native.test_suite(
        name = "pthread_return_probe",
        tests = [
            ":pthread_return_run",
            ":pthread_return_selftest",
        ],
    )

    # Every path in scripts/safety-baseline.txt must still exist. The baseline
    # paths are in data, so a baseline entry for a file that is not staged is red.
    goo_script_probe(
        name = "safety_baseline_check",
        size = "small",
        script = "//:scripts/safety-scan.sh",
        args = ["--check-baseline"],
        data = SRC_PROBE_SOURCES + [
            "//include:probe_headers",
            "//:probe_scripts",
        ],
        needs_compiler = False,
    )

    # The factual claims our documents make about this codebase, re-checked
    # against the tree: goostd package classification, the shim set in goo.c, the
    # /proc/self/exe site count, and that `make install` still packages rather
    # than a bare cp. Its --self-test runs as doc_claims_selftest.
    goo_script_probe(
        name = "doc_claims_probe",
        script = "//:scripts/doc_claims_probe.sh",
        data = SRC_PROBE_SOURCES + [
            "//:makefiles",
            "//:probe_scripts",
            "//goostd:files",
            "//tests/stdlib:tables",
        ],
        needs_compiler = False,
    )

    # proof_cache_create() must not hand its argument to a shell. No self-test:
    # proof_cache_shell_probe.sh has no --self-test mode at all. The scratch
    # directory is under TEST_TMPDIR (R123); the C driver is built with the host
    # CC_PROBE like the other needs_cc probes, from the listed src/types sources.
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

    # The --self-test half of analyzer-lanes-selftest (the --self-test-from-data
    # half is analyzer_lanes_from_data_selftest above). The self-test runs the real
    # gcc -fanalyzer, clang-tidy and cppcheck lanes on synthetic C files, so it
    # needs the three tools on PATH. analyzer_lanes_selftest.sh puts the PINNED
    # clang-tidy (@llvm_toolchain_llvm, the one of tools/analysis) on PATH, and
    # `gcc` is the host compiler that CC_PROBE names: .bazelrc sets /usr/bin/gcc
    # and CI sets /usr/bin/gcc-14, as for the other needs_cc probes. cppcheck is
    # the host tool, from the test PATH. A missing tool is a FAIL (the script
    # exits 2), never a skip.
    goo_script_probe(
        name = "analyzer_lanes_run_selftest",
        script = "analyzer_lanes_selftest.sh",
        data = [
            "//:cppcheck_lane_docs",
            "//:scripts/analyzer_lanes_probe.sh",
            # include/xalloc.h and include/goo_assert.h: scan.sh passes them as
            # --include, and a missing one is a missingIncludeExplicit result that
            # replaces the MISRA results.
            "//include:probe_headers",
            "//tools:cppcheck_lane_check.py",
            "//tools:cppcheck_parts.py",
            "//tools:cppcheck_xml_to_sarif.py",
            "@llvm_toolchain_llvm//:bin/clang-tidy",
        ],
        env = {"PINNED_CLANG_TIDY": "$(rootpath @llvm_toolchain_llvm//:bin/clang-tidy)"},
        needs_compiler = False,
        size = "small",
        # cppcheck: the sanitizer and layering jobs filter "analysis" (.bazelrc).
        tags = ["analysis"],
    )

    native.test_suite(
        name = "analyzer_lanes_selftest",
        tests = [
            ":analyzer_lanes_from_data_selftest",
            ":analyzer_lanes_run_selftest",
        ],
    )

    # The self-test of findings_probe.sh: synthetic SARIF cases, plus case (g), which
    # runs the cppcheck lane on the runtime units, twice, and needs cppcheck from
    # the host PATH. Case (g) derives the compile database with
    # tools/gen_compile_commands.sh, which runs `make -Bn` (a dry run that runs no
    # recipe), so the Makefile is data.
    goo_script_probe(
        name = "findings_probe_selftest",
        script = "//:scripts/findings_probe.sh",
        args = ["--self-test"],
        data = SRC_PROBE_SOURCES + [
            "//:makefiles",
            "//:cppcheck_lane_docs",
            "//:findings_probe_files",
            "//:probe_scripts",
            "//include:probe_headers",
            # make -Bn reads tools/families.tsv, the grammar and the NNG tarball (a
            # prerequisite of the archive that the dry run plans).
            "//src/parser:parser.y",
            "//tools:cppcheck_lane_check.py",
            "//tools:cppcheck_parts.py",
            "//tools:cppcheck_xml_to_sarif.py",
            "//third_party:nng-1.12.0.tar.gz",
            "//tools:families.tsv",
            "//tools:findings_gate.py",
            "//tools:gen_compile_commands.sh",
            "//tools:lanes_stamp.py",
            "//tools:sarif_merge.py",
        ],
        # Without it the Makefile runs tools/hermetic_llvm_config.sh while it
        # parses, and that script runs a nested `bazel cquery` (the reason in the
        # comment above _COMPILE_COMMANDS_DATA in repository.bzl). Case (g) compares two cppcheck runs
        # over the same database, so the LLVM flags do not change its verdict.
        env = {"LLVM_CONFIG": "/nonexistent"},
        needs_compiler = False,
        size = "small",
        # cppcheck: the sanitizer and layering jobs filter "analysis" (.bazelrc).
        tags = ["analysis"],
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

    # The --self-test of doc-claims-probe and probe-teeth-probe: no gate ran either
    # one before. Each injects a fault into a scratch copy of the tree and requires
    # the probe to go red.
    goo_script_probe(
        name = "doc_claims_selftest",
        size = "small",
        script = "//:scripts/doc_claims_probe.sh",
        args = ["--self-test"],
        # The same tables as doc_claims_probe: mk_tree copies the ship list into
        # every control tree, and an undeclared file is absent from the sandbox.
        data = SRC_PROBE_SOURCES + [
            "//:makefiles",
            "//:probe_scripts",
            "//goostd:files",
            "//tests/stdlib:tables",
        ],
        needs_compiler = False,
    )
