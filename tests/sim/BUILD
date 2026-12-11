load("@rules_cc//cc:defs.bzl", "cc_binary")
load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "PRELUDE_COPTS", "PRELUDE_DEPS", "goo_cc_library", "goo_cc_test")

# The simulator's own sources and drivers, for sim-false-deadlock-selftest. The
# self-test runs `make build/sim/<program>`, which compiles them with the runtime.
filegroup(
    name = "sources",
    srcs = glob(["*.c", "*.h"]),
    visibility = ["//tests/probes:__pkg__"],
)

# ---------------------------------------------------------------------------
# sim-sched-test and sim-entry-test (Task 9, family 2).
#
# The scheduler, the OS seam replacement and the process entry are three
# libraries, as the Makefile's SIM_OBJS are three objects. A program under test
# links them with //src/runtime:runtime, the SAME eight libraries that make the
# runtime archive, in place of a second copy of the runtime sources. The
# Makefile's sim archive leaves out goo_os_posix.o and puts sim_os.o in its
# place. Here goo_os_posix.o stays inside :core, and the static link never pulls
# it, because sim_os.o already defines every symbol that goo_os_posix.o defines.
# A posix mutex would write no trace, so sim_entry_test could not pass on it.
# ---------------------------------------------------------------------------

goo_cc_library(
    name = "sim_sched",
    srcs = ["sim_sched.c"],
    hdrs = ["sim.h"],
    includes = ["."],
    deps = ["//include:goo_os_h"],
)

goo_cc_library(
    name = "sim_os",
    srcs = ["sim_os.c"],
    deps = [
        ":sim_sched",
        "//include:runtime_h",
    ],
)

# main of every simulated program. Its own main runs the program under test as
# coroutine 0; the program's main is renamed with -Dmain=goo_sim_program_main.
goo_cc_library(
    name = "sim_main",
    srcs = ["sim_main.c"],
    deps = [":sim_sched"],
)

# Makefile sim-sched-test: tests/sim/sim_sched.c and sim_sched_test.c, no
# runtime archive. The test forks for each case.
goo_cc_test(
    name = "sim_sched_test_bin",
    srcs = ["sim_sched_test.c"],
    tags = ["manual"],
    deps = [":sim_sched"],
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
exports_files(["sim_entry_test.sh", "sim_false_deadlock_probe.sh"])
