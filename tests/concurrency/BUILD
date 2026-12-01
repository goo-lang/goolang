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
