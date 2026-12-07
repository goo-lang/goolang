load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "goo_cc_test")

# Makefile far-transport-test. The Make recipe links $(RUNTIME_LIB), which holds
# far_transport.o and NNG. Here the test links //src/runtime:far_transport (the
# cc_library that goo_runtime_archive names) and takes NNG from it.
#
# The test asserts with assert(), so it must not see NDEBUG: .bazelrc builds in
# dbg mode, and the source refuses an NDEBUG build with #error.
goo_cc_test(
    name = "far_transport_test_bin",
    srcs = ["far_transport_test.c"],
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
