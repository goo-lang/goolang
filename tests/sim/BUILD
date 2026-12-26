load("@rules_cc//cc:defs.bzl", "cc_binary")
load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "PRELUDE_COPTS", "PRELUDE_DEPS", "goo_cc_test")

# The simulator's own sources and drivers, for sim-false-deadlock-selftest. The
# self-test runs `make build/sim/<program>`, which compiles them with the runtime.
filegroup(
    name = "sources",
    srcs = glob(["*.c"]),
    visibility = ["//tests/probes:__pkg__"],
)

# ---------------------------------------------------------------------------
# sim-sched-test and sim-entry-test (Task 9, family 2).
#
# The scheduler, the OS seam replacement and the process entry moved to
# //src/runtime/sim, where they ship in the sim runtime archive. These aliases
# keep the old labels. See //src/runtime/sim:BUILD for how a program under test
# links them.
# ---------------------------------------------------------------------------

alias(
    name = "sim_sched",
    actual = "//src/runtime/sim:sim_sched",
)

alias(
    name = "sim_os",
    actual = "//src/runtime/sim:sim_os",
)

alias(
    name = "sim_main",
    actual = "//src/runtime/sim:sim_main",
)

# Makefile sim-sched-test: src/runtime/sim/sim_sched.c and sim_sched_test.c, no
# runtime archive (see the deps below). The test forks for each case.
goo_cc_test(
    name = "sim_sched_test_bin",
    srcs = ["sim_sched_test.c"],
    # The trace header names the worker count, so the scheduler calls the seam
    # (goo_os_fixed_worker_count) and the test links sim_os and the runtime as
    # sim_entry_prog does. linkstatic: a shared lib would resolve the seam in
    # the runtime's posix object.
    linkstatic = True,
    tags = ["manual"],
    deps = [
        ":sim_os",
        ":sim_sched",
        "//include:goo_os_h",
        "//src/runtime",
    ],
)

# The trace directory is a fresh /tmp/goo.XXXXXX directory. The Makefile uses
# build/sim/sched_test_traces, a fixed path, and sim_sched_test refuses a path
# of 192 bytes or more, which Bazel's TEST_TMPDIR exceeds.
sh_test(
    name = "sim_sched_test",
    size = "small",
    srcs = ["//tools:with_short_tmpdir.sh"],
    # One real thread. Each case forks one child at a time (13 clone calls in
    # one run, measured 2026-12-07), so one CPU is the peak.
    tags = ["cpu:1"],
    args = [
        "--",
        "$(rootpath :sim_sched_test_bin)",
        "@TMP@/sched_test_traces",
    ],
    data = [":sim_sched_test_bin"],
)

# goo_overflow_fail (--check=overflow): the report line, the exit code and the
# trace header. Linked as sim_sched_test_bin, with sim_overflow.
goo_cc_test(
    name = "sim_overflow_test_bin",
    srcs = ["sim_overflow_test.c"],
    linkstatic = True,
    tags = ["manual"],
    deps = [
        ":sim_os",
        ":sim_sched",
        "//include:goo_os_h",
        "//src/runtime",
        "//src/runtime/sim:sim_overflow",
    ],
)

sh_test(
    name = "sim_overflow_test",
    size = "small",
    srcs = ["//tools:with_short_tmpdir.sh"],
    # One real thread, and one forked child at a time.
    tags = ["cpu:1"],
    args = [
        "--",
        "$(rootpath :sim_overflow_test_bin)",
        "@TMP@/overflow_test_traces",
    ],
    data = [":sim_overflow_test_bin"],
)

# Makefile sim-entry-test: the program under test, built like the Makefile's
# build/sim/% rule: -Dmain=goo_sim_program_main, sim_main, the sim runtime.
# linkstatic: a shared libcore.so would resolve the seam inside the .so and
# ignore sim_os.o in the executable.
cc_binary(
    name = "sim_entry_prog",
    srcs = ["sim_entry_test.c"],
    copts = PRELUDE_COPTS + ["-Dmain=goo_sim_program_main"],
    linkstatic = True,
    tags = ["manual"],
    deps = PRELUDE_DEPS + [
        ":sim_main",
        ":sim_os",
        ":sim_sched",
        "//include:goo_os_h",
        "//include:runtime_h",
        "//src/runtime",
    ],
)

# The script is the unchanged tests/sim/sim_entry_test.sh. Its work directory
# is a fresh /tmp/goo.XXXXXX directory, as above.
sh_test(
    name = "sim_entry_test",
    size = "small",
    srcs = ["//tools:with_short_tmpdir.sh"],
    # Every simulated thread is a ucontext coroutine on ONE real thread (no
    # clone call in a measured run, 2026-12-07), so one CPU is the peak.
    tags = ["cpu:1"],
    args = [
        "--",
        "$(rootpath :sim_entry_test.sh)",
        "$(rootpath :sim_entry_prog)",
        "@TMP@/entry_test",
    ],
    data = [
        ":sim_entry_prog",
        ":sim_entry_test.sh",
    ],
)

# ---------------------------------------------------------------------------
# sim-false-deadlock-probe (Task 9, family 5): the simulator gate. The
# corrected runtime must pass 256 seeds of false_deadlock_test with the wake
# hook unset, under the default seeded-preemption model.
#
# The program is built like the Makefile's build/sim/% rule for
# tests/concurrency: -DGOO_SIM_BUILD (compiles out the hook refusal), the main
# renamed, sim_main, the three sim libraries and the runtime.
# ---------------------------------------------------------------------------
cc_binary(
    name = "false_deadlock_sim_prog",
    srcs = ["//tests/concurrency:false_deadlock_test.c"],
    copts = PRELUDE_COPTS + [
        "-DGOO_SIM_BUILD",
        "-Dmain=goo_sim_program_main",
    ],
    linkstatic = True,
    tags = ["manual"],
    deps = PRELUDE_DEPS + [
        ":sim_main",
        ":sim_os",
        ":sim_sched",
        "//include:goo_os_h",
        "//include:runtime_h",
        "//src/runtime",
    ],
)

# scripts/sim_probe.sh runs unchanged. The seed count is the recipe's: 256.
sh_test(
    name = "sim_false_deadlock_probe",
    size = "small",
    srcs = ["//tools:with_short_tmpdir.sh"],
    # Every simulated thread is a ucontext coroutine on ONE real thread, so one
    # CPU is the peak (as sim_entry_test, measured 2026-12-07).
    tags = ["cpu:1"],
    args = [
        "--",
        "$(rootpath :sim_false_deadlock_probe.sh)",
        "@TMP@",
        "$(rootpath //:scripts/sim_probe.sh)",
        "$(rootpath :false_deadlock_sim_prog)",
        "256",
    ],
    data = [
        ":false_deadlock_sim_prog",
        ":sim_false_deadlock_probe.sh",
        "//:scripts/sim_probe.sh",
    ],
)

# sim-park-probe: the park shapes under the simulator (design 6.7 of
# docs/superpowers/specs/2026-11-25-goroutine-parking-design.md). One seed runs
# every shape of park_lost_wake_stress.c. The self-test half is
# //tests/probes:sim_park_selftest.
cc_binary(
    name = "park_lost_wake_sim_prog",
    srcs = ["//tests/concurrency:park_lost_wake_stress.c"],
    copts = PRELUDE_COPTS + [
        "-DGOO_SIM_BUILD",
        "-Dmain=goo_sim_program_main",
    ],
    linkstatic = True,
    tags = ["manual"],
    deps = PRELUDE_DEPS + [
        ":sim_main",
        ":sim_os",
        ":sim_sched",
        "//include:goo_os_h",
        "//include:runtime_h",
        "//src/runtime",
    ],
)

sh_test(
    name = "sim_park_run",
    size = "small",
    srcs = ["//tools:with_short_tmpdir.sh"],
    args = [
        "--",
        "$(rootpath :sim_false_deadlock_probe.sh)",
        "@TMP@",
        "$(rootpath //:scripts/sim_probe.sh)",
        "$(rootpath :park_lost_wake_sim_prog)",
        "128",
        "park_lost_wake_stress",
    ],
    data = [
        ":park_lost_wake_sim_prog",
        ":sim_false_deadlock_probe.sh",
        "//:scripts/sim_probe.sh",
    ],
    # More goroutines than run tokens, so most of them park.
    env = {"GOMAXPROCS": "2"},
    tags = ["cpu:1"],
)

test_suite(
    name = "sim_park_probe",
    tests = [
        ":sim_park_run",
        "//tests/probes:sim_park_selftest",
    ],
)

exports_files(["sim_entry_test.sh", "sim_false_deadlock_probe.sh"])
