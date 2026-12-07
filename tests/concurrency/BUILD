load("//tools:defs.bzl", "goo_cc_test")

# The C drivers of the two scheduler self-tests. The self-test links each
# driver against the runtime archive, with one runtime unit replaced by a mutant.
exports_files(
    [
        "deadlock_poll_test.c",
        "false_deadlock_test.c",
    ],
    visibility = ["//tests/probes:__pkg__"],
)

# The C drivers that sim-false-deadlock-selftest builds against the simulator.
filegroup(
    name = "sim_drivers",
    srcs = [
        "deadlock_poll_test.c",
        "false_deadlock_test.c",
    ],
    visibility = ["//tests/probes:__pkg__"],
)

# Makefile default-thread-count-test. The Make recipe links $(RUNTIME_LIB) and
# runs the binary under `timeout 10`. goo_default_thread_count is in
# concurrency.c, which //src/runtime:runtime (the eight RUNTIME_UNITS) holds.
# The test is a pure function over GOMAXPROCS and the CPU count: no thread.
#
# timeout = "short" is 60 s. Bazel has no per-target number, so the 10 s bound
# of the recipe is weaker here (recorded in the 9-2A report). A hang still
# fails the test.
goo_cc_test(
    name = "default_thread_count_test",
    size = "small",
    timeout = "short",
    srcs = ["default_thread_count_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime",
    ],
)
