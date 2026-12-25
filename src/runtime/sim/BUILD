load("//tools:defs.bzl", "goo_cc_library")
load("//tools/san:goo_san.bzl", "RUNTIME_SANITIZE_COPTS")

# The deterministic simulator: the scheduler, the OS seam replacement and the
# process entry. They ship in libgoo_runtime_sim.a (//src/runtime:
# goo_runtime_sim_archive), and the tests in //tests/sim link them too.
#
# A program under test links them with //src/runtime:runtime, the SAME eight
# libraries that make the runtime archive, in place of a second copy of the
# runtime sources. The sim archive leaves out goo_os_posix.o and puts sim_os.o
# in its place. In a Bazel test target goo_os_posix.o stays inside :core, and
# the static link never pulls it, because sim_os.o already defines every symbol
# that goo_os_posix.o defines. A posix mutex would write no trace, so
# sim_entry_test could not pass on it.

# Shipped code, so it takes the sanitizer copts of every //src/runtime target
# (see the comment at the top of src/runtime/BUILD).

goo_cc_library(
    name = "sim_sched",
    srcs = ["sim_sched.c"],
    hdrs = ["sim.h"],
    copts = RUNTIME_SANITIZE_COPTS,
    includes = ["."],
    visibility = [
        "//src/runtime:__pkg__",
        "//tests/sim:__pkg__",
    ],
    deps = [
        "//include:goo_os_h",
        "//include:sim_faults_h",
    ],
)

goo_cc_library(
    name = "sim_os",
    srcs = ["sim_os.c"],
    copts = RUNTIME_SANITIZE_COPTS,
    visibility = [
        "//src/runtime:__pkg__",
        "//tests/sim:__pkg__",
    ],
    deps = [
        ":sim_sched",
        "//include:runtime_h",
    ],
)

# goo_overflow_fail, which --check=overflow calls. Only the sim archive holds it.
goo_cc_library(
    name = "sim_overflow",
    srcs = ["sim_overflow.c"],
    copts = RUNTIME_SANITIZE_COPTS,
    visibility = [
        "//src/runtime:__pkg__",
        "//tests/sim:__pkg__",
    ],
    deps = [":sim_sched"],
)

# package far: a model of the network in place of //src/runtime:far_transport.
goo_cc_library(
    name = "sim_far",
    srcs = ["sim_far.c"],
    copts = RUNTIME_SANITIZE_COPTS,
    visibility = [
        "//src/runtime:__pkg__",
        "//tests/sim:__pkg__",
    ],
    deps = [
        ":sim_sched",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

# package testing/fault: the values that a test gets from the seed.
goo_cc_library(
    name = "sim_fault",
    srcs = ["sim_fault.c"],
    copts = RUNTIME_SANITIZE_COPTS,
    visibility = ["//src/runtime:__pkg__"],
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
    copts = RUNTIME_SANITIZE_COPTS,
    visibility = [
        "//src/runtime:__pkg__",
        "//tests/sim:__pkg__",
    ],
    deps = [":sim_sched"],
)

# The simulator sources as files, for sim-false-deadlock-selftest, which runs
# `make build/sim/<program>` and so compiles them with the Makefile's rules.
filegroup(
    name = "sources",
    srcs = glob(["*.c", "*.h"]),
    visibility = ["//tests/probes:__pkg__"],
)

exports_files(["sim.h", "sim_sched.c", "sim_os.c", "sim_far.c", "sim_fault.c", "sim_main.c", "sim_overflow.c"])
