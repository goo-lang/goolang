"""The gates of the C headers for assertions and test cases."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def c_headers_gates():
    """Declares the targets of this subject."""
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
        name = "goo_check_run",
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

    # The Make gate runs the script twice: the main path (the _run target) and
    # `--self-test` (the _selftest target). The suite is the gate's Bazel target.
    native.test_suite(
        name = "goo_check_probe",
        tests = [
            ":goo_check_run",
            ":goo_check_selftest",
        ],
    )

    goo_script_probe(
        name = "goo_testcase_run",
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

    # The Make gate runs the script twice: the main path (the _run target) and
    # `--self-test` (the _selftest target). The suite is the gate's Bazel target.
    native.test_suite(
        name = "goo_testcase_probe",
        tests = [
            ":goo_testcase_run",
            ":goo_testcase_selftest",
        ],
    )
