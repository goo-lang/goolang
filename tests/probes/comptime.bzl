"""The gates of comptime."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_reject_probe", "goo_script_probe")

def comptime_gates():
    """Declares the targets of this subject."""
    # Rationale, moved from the deleted Make recipe:
    # M11 comptime BLOCK probe: sibling to comptime-probe that exercises
    # the AST_COMPTIME_BLOCK dispatch path independently of the engine's
    # function-call capability (which comptime-probe needs and which is
    # blocked until M11-engine-recursion). This probe is the
    # immediately-achievable counterpart and is part of the standard
    # verification net per `verification_gates.md` (memory).
    #
    # comptime-block-probe: AST_COMPTIME_BLOCK ships: the binary prints "comptime block ok" and exits 0
    goo_fixture(
        name = "comptime_block_probe",
        src = "//examples:comptime_block_probe.goo",
        expected = "comptime_block_probe.expected.txt",
    )

    # Rationale, moved from the deleted Make recipe:
    # M11 comptime probe: compile + run examples/comptime_probe.goo and
    # assert the binary exits with code 55 (= fib(10)). Exit-code verification
    # is used instead of stdout-diff because fmt.Println(int_const) currently
    # misprints ints as ASCII chars — see docs/COMPTIME_AUDIT.md. Once the
    # Println bug (M9-fmt-println-int) is fixed, this gate could optionally
    # check stdout too. Was the aspirational red gate during M11; promoted
    # into the `verify` aggregate once M11 closed, so any regression that
    # breaks compile-time fib(10) evaluation now fails the standard net.
    #
    # comptime-probe: fib(10) evaluated at compile time: the binary exits 55
    goo_fixture(
        name = "comptime_probe",
        src = "//examples:comptime_probe.goo",
        exit_code = 55,
    )

    # Task 8 batch 4: eight printf gates with a regex, a literal with dots, two
    # diagnostics, a non-zero run exit, or a forbidden string. Each comment below
    # names the Makefile recipe that the target came from. The recipes are deleted
    # and their comments are kept here. A reject target also
    # checks that no binary is emitted and that stderr has no verifier noise (the
    # recipes of cvr, gen_uninferable and println_bad check the noise, the others
    # do not: stricter, and each passes on the plain tree).

    # Makefile recipe `comptime-value-reject-probe` (Makefile:820 at base 43fd0f8f, now deleted).
    # Comptime-value params: a runtime value to a comptime parameter is a clean
    # type error (not invalid IR). Recipe pattern (grep -qiE): "compile-time constant|comptime parameter".
    goo_reject_probe(
        name = "comptime_value_reject_probe__cvr",
        src = "//tests/probes/fixtures:comptime-value-reject-probe/cvr.goo",
        stderr_regex = "compile-time constant|comptime parameter",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "comptime_value_reject_probe",
        tests = [
            ":comptime_value_reject_probe__cvr",
        ],
    )

    # Makefile recipe `comptime-value-reject-matrix` (Makefile:698 at base dca90a3a,
    # now deleted). 19 comptime-param safety walls in one gate. The recipe, for each
    # case: (1) the compile exits non-zero, (2) stdout and stderr have no
    # `Module verification failed|LLVM ERROR` (grep -qiE), (3) they match the case
    # regex (grep -qE: case sensitive, and a REGEX, so the `.` of "out of bounds
    # .0:2." is a wildcard). goo_reject_probe holds (1) to (3), but it cannot give
    # the compiler a GOOROOT, and two cases import `cpkg` from the recipe's
    # throwaway GOOROOT. A local `cpkg` beside the source is no substitute: the
    # repo's own goostd/cpkg shadows it (measured 2026-12-09: package-runtime-arg
    # passed on the wrong package, and package-generic-comptime failed with
    # "Package 'cpkg' has no member 'GenFill'"). So the matrix is a script probe,
    # scripts/comptime_value_reject_matrix.sh, whose header is the assertion table.
    # The 19 sources (printf text in the recipe) and the throwaway GOOROOT are
    # tests/probes/fixtures/comptime-value-reject-matrix/.
    # Red control: tools/teeth/fixture-probe-generated-matrix/
    # comptime-value-reject-matrix.patch (the channel-send wall is down).
    goo_script_probe(
        name = "comptime_value_reject_matrix",
        script = "//:scripts/comptime_value_reject_matrix.sh",
        size = "small",
        # noasan: the asan-built compiler segfaults at src/codegen/monomorphize.c:827
        # (comptime_instantiate) on the cases whose wall is checked after the
        # instance is made (measured 2026-12-09: 5 of 19 cases, for example
        # negative-length). The same crash is the _ASAN_COMPILER case in
        # examples/BUILD. ubsan and tsan pass.
        tags = ["noasan"],
        data = ["//tests/probes/fixtures:comptime-value-reject-matrix-files"],
    )

    # The --self-test arm of scripts/comptime_value_reject_matrix.sh: a stub
    # compiler prints the sample message of each case. The control is green, and 12
    # mutations each break one check, turn the script red, and name the case.
    goo_script_probe(
        name = "comptime_value_reject_matrix_selftest",
        script = "//:scripts/comptime_value_reject_matrix.sh",
        size = "small",
        args = ["--self-test"],
        data = ["//tests/probes/fixtures:comptime-value-reject-matrix-files"],
    )
