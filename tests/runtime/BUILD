load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "goo_cc_test")
load("//tools:goo_fixture.bzl", "goo_fixture_build")

# Makefile far-transport-test. The Make recipe links $(RUNTIME_LIB), which holds
# far_transport.o and NNG. Here the test links //src/runtime:far_transport (the
# cc_library that goo_runtime_archive names) and takes NNG from it.
#
# The test asserts with assert(), so it must not see NDEBUG: .bazelrc builds in
# dbg mode, and the source refuses an NDEBUG build with #error.
goo_cc_test(
    name = "far_transport_test_bin",
    srcs = ["far_transport_test.c"],
    # The checks of the close order replace these two calls. --wrap rewrites
    # only references that the static link resolves, so linkstatic is required.
    linkopts = [
        "-Wl,--wrap=nng_close",
        "-Wl,--wrap=nng_recv_aio",
        "-Wl,--wrap=nng_sleep_aio",
    ],
    linkstatic = True,
    tags = ["manual"],
    # @nng//:nng directly: the test includes nng/nng.h itself, and
    # --config=layering refuses a header that comes only through a dep.
    deps = [
        "//include:runtime_h",
        "//src/runtime:far_transport",
        "@nng//:nng",
    ],
)

# The socket directory is made by with_short_tmpdir.sh: `mktemp -d
# /tmp/goo.XXXXXX`, removed on exit. Bazel's TEST_TMPDIR is longer than the
# 108-byte sun_path limit. The script runs the binary twice, the second time
# with TMPDIR at 120 bytes or more, and both runs must pass.
sh_test(
    name = "far_transport_test",
    size = "small",
    srcs = ["far_transport_test.sh"],
    # Threads: the closer thread and NNG's pool (31 clone calls in one run).
    # Measured CPU time is under 0.01 s over 0.2 s of wall time, spent on a
    # usleep and socket waits, so two CPUs (main and closer) is the peak.
    tags = ["cpu:2"],
    args = [
        "$(rootpath //tools:with_short_tmpdir.sh)",
        "$(rootpath :far_transport_test_bin)",
    ],
    data = [
        ":far_transport_test_bin",
        "//tools:with_short_tmpdir.sh",
    ],
)

# ---------------------------------------------------------------------------
# The NNG multi-process gates (Task 9, family 6): far-halo-probe,
# far-stencil-r2-probe, far-collective-probe, far-shim-probe. far-jacobi-probe
# STAYS IN MAKE: it failed once in six runs, a 30 s rank timeout under load
# (task-9-6a-report.md), and a verdict that changes is a defect in the gate.
#
# Each fixture is built ONCE by goo_fixture_build, which links
# //src/runtime:goo_runtime_archive, the archive that already holds the vendored
# NNG (src/runtime/BUILD). There is no second NNG copy.
#
# SOCKETS. The Unix-domain sun_path holds 107 bytes, and Bazel's TEST_TMPDIR is
# 151 bytes in the default sandbox. scripts/far-probe.sh and far_shim_test.sh
# make `mktemp -d /tmp/gfar.XXXXXX` and REFUSE a longer path (FAIL, never a
# skip). far_refusal_check.sh is the red control of that refusal.
#
# NOTSAN (R132). Each of these four tests fails at LINK time under
# --config=tsan: the NNG objects in the runtime archive call __tsan_*, and the
# host gcc links the Goo program with no tsan runtime. This is the "link"
# category of examples/BUILD (_LINK), not a sanitizer finding. Under asan and
# ubsan the pinned clang links the program (tools/san), so the tests run there.
#
# THREADS (measured 2026-12-08, strace of one rank): 47 clone calls for each of
# the 2 ranks (NNG pool plus the lane workers). The CPU use of a rank was 114%
# of one CPU, so about 2.3 CPUs for the world: cpu:4. far-shim is one process
# with 30 clone calls (NNG pool, as far_transport_test): cpu:2.
# TIMEOUT. far-probe.sh gives each rank `timeout 30`. The three rank gates
# run it once, so the worst case is 30 s. Class "moderate" (300 s) keeps room
# for the near run, the refusal control and a loaded host.
# ---------------------------------------------------------------------------

[
    goo_fixture_build(
        name = "far_%s_build" % n,
        src = "//examples:far_%s_probe.goo" % n,
        tags = ["manual"],
    )
    for n in [
        "collective",
        "halo",
        "shim",
        "stencil_r2",
    ]
]

[
    sh_test(
        name = "far_%s_probe" % n,
        size = "small",
        timeout = "moderate",
        srcs = ["far_probe_test.sh"],
        args = [
            "--compile-exit",
            "$(rootpath :far_%s_build.compile_exit)" % n,
            "--compile-stderr",
            "$(rootpath :far_%s_build.compile_stderr)" % n,
            "--bin",
            "$(rootpath :far_%s_build.bin)" % n,
            "--probe",
            "$(rootpath //:scripts/far-probe.sh)",
            "--refusal-check",
            "$(rootpath :far_refusal_check.sh)",
            "--world",
            "2",
            "--runs",
            str(runs),
        ] + near,
        data = [
            ":far_%s_build.bin" % n,
            ":far_%s_build.compile_exit" % n,
            ":far_%s_build.compile_stderr" % n,
            ":far_refusal_check.sh",
            "//:scripts/far-probe.sh",
        ],
        tags = [
            "cpu:4",
            # link category of examples/BUILD _LINK (R132)
            "notsan",
        ],
    )
    for n, runs, near in [
        ("collective", 1, ["--near"]),
        ("halo", 1, ["--near"]),
        ("stencil_r2", 1, ["--near"]),
    ]
]

# Makefile far-shim-probe: the golden run, with its own socket as argv[1].
sh_test(
    name = "far_shim_probe",
    size = "small",
    timeout = "short",
    srcs = ["far_shim_test.sh"],
    args = [
        "--refusal-check",
        "$(rootpath :far_refusal_check.sh)",
        "$(rootpath //tools:run_fixture_test.sh)",
        "--bin",
        "$(rootpath :far_shim_build.bin)",
        "--compile-stderr",
        "$(rootpath :far_shim_build.compile_stderr)",
        "--compile-exit",
        "$(rootpath :far_shim_build.compile_exit)",
        "--timeout",
        "30",
        "--expected",
        "$(rootpath //examples:far_shim_probe.expected.txt)",
    ],
    data = [
        ":far_refusal_check.sh",
        ":far_shim_build.bin",
        ":far_shim_build.compile_exit",
        ":far_shim_build.compile_stderr",
        "//examples:far_shim_probe.expected.txt",
        "//tools:run_fixture_test.sh",
    ],
    tags = [
        "cpu:2",
        # link category of examples/BUILD _LINK (R132)
        "notsan",
    ],
)
