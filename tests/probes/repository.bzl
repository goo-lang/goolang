"""The gates that check the files, the scripts and the other gates of the repository."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def repository_gates():
    """Declares the targets of this subject."""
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
            "//:makefiles",
            "//:workflow_files",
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
            "//:makefiles",
            "//tools:gen_probe_targets.py",
        ],
        needs_compiler = False,
    )

    goo_script_probe(
        name = "golden_selftest",
        size = "small",
        script = "//:scripts/run_golden.sh",
        args = ["--self-test"],
    )

    # tools/run_fixture_test.sh --self-test: fake binaries and hand-written build
    # outputs, so no compiler runs. Each check of the runner is shown to fail.
    goo_script_probe(
        name = "run_fixture_test_selftest",
        script = "//tools:run_fixture_test.sh",
        args = ["--self-test"],
        needs_compiler = False,
        size = "small",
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

    # The Make recipe runs `--self-test`, then the main path. The self-test feeds
    # synthetic files and a synthetic tree. The main path builds the golden-family
    # fixtures twice, in two directories of different length, and compares the
    # binaries. It reads tools/families.tsv, tests/probes/BUILD and each .bzl
    # file beside it to find the fixtures, so all of them are data. GOO is the compiler: the script
    # changes directory before it runs it, so the script makes the path absolute.
    goo_script_probe(
        name = "fixture_determinism_selftest",
        size = "small",
        script = "//tools:fixture_determinism_probe.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    goo_script_probe(
        name = "fixture_determinism_run",
        size = "medium",
        script = "//tools:fixture_determinism_probe.sh",
        data = [
            "BUILD",
            "//goostd:files",
            "//third_party:nng-1.12.0.tar.gz",
            "//tools:families.tsv",
        ] + native.glob([
            "*.bzl",
            "asi_gocompat/*.goo",
        ]),
        env = {"GOO": "$(rootpath //tools/san:goo)"},
    )

    native.test_suite(
        name = "fixture_determinism_probe",
        tests = [
            ":fixture_determinism_run",
            ":fixture_determinism_selftest",
        ],
    )

    # ---------------------------------------------------------------------------
    # The meta-gate family (Task 9, family 4): gates that read the Makefile, the
    # workflows and other repository files. None runs the compiler.
    # ---------------------------------------------------------------------------

    # The main half of diagnostics-drift-probe. diagnostics_drift_selftest above
    # runs the --self-test half only, so it never compared the catalogue.
    goo_script_probe(
        name = "diagnostics_drift_probe",
        size = "small",
        script = "//:scripts/diagnostics_drift_probe.sh",
        data = [
            "//:catalogue/diagnostics.tsv",
            "//:scripts/extract_diagnostics.py",
            "//src/types:probe_sources",
        ],
        needs_compiler = False,
    )

    # compile-commands-current-probe: the Make recipe runs the gate and then its
    # --self-test, so the gate is a suite of both. The gate reads the Makefile
    # through `make -Bn lexer-legacy`, a DRY RUN that prints recipes and runs none.
    # Every file the Makefile names as a prerequisite or reads while it parses is
    # data, because a missing prerequisite is a make error.
    #
    # LLVM_CONFIG is set because the Makefile otherwise runs
    # tools/hermetic_llvm_config.sh, which runs a nested `bazel cquery`, while it
    # parses (Makefile `ifeq ($(origin LLVM_CONFIG),undefined)`). A path that does
    # not exist makes the Makefile build without LLVM flags, which the probe's
    # checks (an entry count and unique files) do not read.
    _COMPILE_COMMANDS_DATA = [
        "//:makefiles",
        "//:MODULE.bazel",
        "//src/ast:probe_sources",
        "//src/codegen:probe_sources",
        "//src/comptime:probe_sources",
        "//src/compiler:probe_sources",
        "//src/compiler:version.bzl",
        "//src/errors:probe_sources",
        "//src/lexer:probe_sources",
        "//src/package:probe_sources",
        "//src/parser:parser.y",
        "//src/parser:probe_sources",
        "//src/runtime:probe_sources",
        "//src/types:probe_sources",
        "//third_party:nng-1.12.0.tar.gz",
        "//third_party/llvm:components.txt",
        "//tools:families.tsv",
        "//tools:gen_compile_commands.sh",
    ]

    goo_script_probe(
        name = "compile_commands_current_run",
        size = "small",
        script = "//:scripts/compile_commands_current_probe.sh",
        data = _COMPILE_COMMANDS_DATA,
        env = {"LLVM_CONFIG": "/nonexistent"},
        needs_compiler = False,
    )

    goo_script_probe(
        name = "compile_commands_current_selftest",
        size = "small",
        script = "//:scripts/compile_commands_current_probe.sh",
        args = ["--self-test"],
        data = _COMPILE_COMMANDS_DATA,
        env = {"LLVM_CONFIG": "/nonexistent"},
        needs_compiler = False,
    )

    native.test_suite(
        name = "compile_commands_current_probe",
        tests = [
            ":compile_commands_current_run",
            ":compile_commands_current_selftest",
        ],
    )

    goo_script_probe(
        name = "probe_teeth_selftest",
        size = "small",
        script = "//:scripts/probe_teeth_probe.sh",
        args = ["--self-test"],
        data = ["//:probe_scripts"],
        needs_compiler = False,
    )

    # The --self-test arm of scripts/env_probes.sh, for all four gates. A stub
    # compiler (or a copy of the doc) that is right stays green, and each of 25
    # mutations breaks one check, must turn the script red, and must name that
    # check in its message.
    goo_script_probe(
        name = "env_probes_selftest",
        script = "//:scripts/env_probes.sh",
        size = "small",
        args = ["--self-test"],
        data = ["//:docs/lanes-race-runbook.md"],
    )
