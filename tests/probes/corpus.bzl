"""The gates that run a whole corpus of programs."""

load("//tools:goo_probe.bzl", "goo_corpus_results", "goo_script_probe")

def corpus_gates():
    """Declares the targets of this subject."""
    goo_script_probe(
        name = "program_dump_selftest",
        size = "small",
        script = "//:scripts/program_dump_probe.sh",
        args = ["--self-test"],
        data = ["//:scripts/program_dump_check.py"],
    )

    goo_script_probe(
        name = "superset_selftest",
        size = "small",
        script = "//:scripts/superset_probe.sh",
        args = ["--self-test"],
        # The script defaults to bin/goo, which only the Make build produces.
        env = {"GOO_BIN": "$(rootpath //tools/san:goo)"},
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
