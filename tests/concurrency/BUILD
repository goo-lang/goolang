load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "goo_cc_test")
load("//tools:goo_fixture.bzl", "goo_fixture_build")
load("//tools/san:goo_san.bzl", "PARKING_TEST_COPTS")

# The C drivers of the two scheduler self-tests. The self-test links each
# driver against the runtime archive, with one runtime unit replaced by a mutant.
exports_files(
    [
        "deadlock_poll_test.c",
        "false_deadlock_test.c",
    ],
    # //tests/sim builds false_deadlock_test.c against the simulator
    # (sim_false_deadlock_probe).
    visibility = [
        "//tests/probes:__pkg__",
        "//tests/sim:__pkg__",
    ],
)

exports_files(["judge.sh", "soak_run.sh"])

# The C drivers of the parking gates (//tests/probes:park_*), which the scripts
# compile with the host compiler. //tests/sim builds the first one against the
# simulator (sim_park_run).
exports_files(
    [
        "park_lost_wake_stress.c",
        "park_handoff_stress.c",
        "park_scale_stress.c",
        "park_timer_test.c",
        "fanin_stress.c",
    ],
    visibility = [
        "//tests/probes:__pkg__",
        "//tests/sim:__pkg__",
    ],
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
        "//include:goo_os_h",
        "//include:runtime_h",
        "//src/runtime",
    ],
)

# ---------------------------------------------------------------------------
# The concurrency families (Task 9, family 5).
#
# Each C program below is linked against //src/runtime:runtime, the SAME eight
# libraries that make the runtime archive. The Make recipes link
# $(RUNTIME_LIB) with the host cc. A program is a cc_binary (manual), and the
# gate is an sh_test that runs it through judge.sh, because the recipes wrap
# `timeout N` and two of them grep output, which a bare cc_test cannot do.
#
# THREADS. Each program calls goo_scheduler_init(4): four workers and the main
# thread, so five. The tag cpu:5 tells Bazel to reserve five CPUs for the test.
# Timeout: the explicit `timeout N` of judge.sh is the recipe's own N. The Bazel
# timeout class "moderate" (300 s) holds that N with margin, so the verdict of
# a hang is the judge's HANG line, not a Bazel kill.
# ---------------------------------------------------------------------------

_STRESS_DEPS = [
    "//include:runtime_h",
    "//src/runtime",
]

# A goroutine that parks can resume on another OS thread. ThreadSanitizer keeps
# one shadow call stack for each OS thread, and it learns of a swapcontext only
# through its fiber API, which the runtime does not call (Task B9 of the parking
# plan, deferred by the owner on 2026-11-27). An instrumented program whose
# goroutines park then corrupts that shadow stack: fanin_stress died in
# sanitizer_stackdepot.cpp:39 or hung in 6 of 6 runs, and the same source
# without -fsanitize=thread passed 6 of 6 (2026-12-22). So these programs are
# not instrumented. They still run under --config=tsan with its interceptors.
# PARKING_TEST_COPTS is the ASan half of the same problem.
_PARKS_COPTS = ["-fno-sanitize=thread"] + PARKING_TEST_COPTS

# The counted wait sites that the two detector gates cover, one test for each.
_WAIT_SHAPES = [
    "chan",
    "wg",
    "mutex",
]

# Makefile mt-scheduler-stress (recipe line 737): `timeout 60`, exit 0.
goo_cc_test(
    name = "mt_scheduler_stress_bin",
    srcs = ["mt_scheduler_stress.c"],
    tags = ["manual"],
    deps = _STRESS_DEPS,
)

sh_test(
    name = "mt_scheduler_stress",
    size = "small",
    timeout = "moderate",
    srcs = ["judge.sh"],
    args = [
        "--timeout",
        "60",
        "--rc",
        "0",
        "--",
        "$(rootpath :mt_scheduler_stress_bin)",
    ],
    data = [":mt_scheduler_stress_bin"],
    tags = ["cpu:5"],
)

# yield-stress is NOT here. Under --config=tsan its binary dies with SIGSEGV inside
# the tsan runtime (sanitizer_stackdepot.cpp:39, hash()), with no tsan report:
# goo_yield migrates a swapcontext stack between threads, which tsan cannot
# follow. A finding under R104, so the gate stays in Make for this PR.

# Makefile chan-mt-stress (line 753): `timeout 60`, exit 0.
goo_cc_test(
    name = "chan_mt_stress_bin",
    srcs = ["chan_mt_stress.c"],
    copts = _PARKS_COPTS,
    tags = ["manual"],
    deps = _STRESS_DEPS,
)

sh_test(
    name = "chan_mt_stress",
    size = "small",
    timeout = "moderate",
    srcs = ["judge.sh"],
    args = [
        "--timeout",
        "60",
        "--rc",
        "0",
        "--",
        "$(rootpath :chan_mt_stress_bin)",
    ],
    data = [":chan_mt_stress_bin"],
    tags = ["cpu:5"],
)

# Makefile fanin-stress (line 764): the unbuffered fan-in lost-wakeup
# regression (2026-07-10 review finding). `timeout 120`, exit 0. The
# send_waiters queue serves two sender wait-predicates; a wake of one waiter
# could strand a slot-waiter for ever. The gates TSV says this gate needs
# `clang -fblocks`: that note is stale, the recipe uses $(CC) and the Makefile
# says (line 49-53) that no user of the blocks build remains.
goo_cc_test(
    name = "fanin_stress_bin",
    srcs = ["fanin_stress.c"],
    copts = _PARKS_COPTS,
    tags = ["manual"],
    deps = _STRESS_DEPS,
)

sh_test(
    name = "fanin_stress",
    size = "small",
    timeout = "moderate",
    srcs = ["judge.sh"],
    args = [
        "--timeout",
        "120",
        "--rc",
        "0",
        "--",
        "$(rootpath :fanin_stress_bin)",
    ],
    data = [":fanin_stress_bin"],
    tags = ["cpu:5"],
)

# Makefile deadlock-poll-probe (line 794), main path. Two goroutines park for
# ever on an unbuffered channel; main polls in goo_scheduler_wait; the process
# must leave through goo_deadlock_abort: exit 2, EMPTY stdout (a woken parker
# prints there), and Go's message on stderr. `timeout 10`: a threshold raised
# past the timeout makes the program hang, and the judge reports HANG.
# The self-test half is //tests/probes:deadlock_poll_selftest.
goo_cc_test(
    name = "deadlock_poll_test_bin",
    srcs = ["deadlock_poll_test.c"],
    copts = _PARKS_COPTS,
    tags = ["manual"],
    deps = _STRESS_DEPS,
)

[
    sh_test(
        name = "deadlock_poll_%s" % shape,
        size = "small",
        srcs = ["judge.sh"],
        args = [
            "--timeout",
            "10",
            "--rc",
            "2",
            "--stdout-empty",
            "--stderr-grep",
            "'all goroutines are asleep - deadlock!'",
            "--",
            "$(rootpath :deadlock_poll_test_bin)",
            shape,
        ],
        data = [":deadlock_poll_test_bin"],
        tags = ["cpu:5"],
    )
    for shape in _WAIT_SHAPES
]

test_suite(
    name = "deadlock_poll_probe",
    tests = [":deadlock_poll_%s" % shape for shape in _WAIT_SHAPES],
)

# Makefile false-deadlock-probe (line 782), main path. The detector must NOT
# abort a LIVE program. GOO_TEST_WAKE_DELAY_NS holds the wake-to-unregister
# window open for 100 ms, which is 200 polls of the detector's 0.5 ms loop.
# Exit 0 and the OK line on stdout; `timeout 60`. The floor of 10 ms is the
# probe's own (the program refuses an unset hook too). The self-test half is
# //tests/probes:false_deadlock_selftest.
goo_cc_test(
    name = "false_deadlock_test_bin",
    srcs = ["false_deadlock_test.c"],
    copts = _PARKS_COPTS,
    tags = ["manual"],
    deps = _STRESS_DEPS + ["//include:goo_os_h"],
)

[
    sh_test(
        name = "false_deadlock_%s" % shape,
        size = "small",
        timeout = "moderate",
        srcs = ["judge.sh"],
        args = [
            "--timeout",
            "60",
            "--rc",
            "0",
            "--env",
            "GOO_TEST_WAKE_DELAY_NS=100000000",
            "--min-wake-delay-ns",
            "10000000",
            "--stdout-grep",
            "'^false-deadlock-probe OK'",
            "--",
            "$(rootpath :false_deadlock_test_bin)",
            shape,
        ],
        data = [":false_deadlock_test_bin"],
        tags = ["cpu:5"],
    )
    for shape in _WAIT_SHAPES
]

test_suite(
    name = "false_deadlock_probe",
    tests = [":false_deadlock_%s" % shape for shape in _WAIT_SHAPES],
)

# ---------------------------------------------------------------------------
# The two soak gates. The recipe compiles one .goo program and runs the binary
# PARALLEL_SOAK_ITERS (50) times, `timeout 10` each, exit 0 and stdout "64".
# The build is one action (goo_fixture_build); soak_run.sh runs the 50
# iterations. A smaller count is a weaker check, so the count is the recipe's.
#
# THREADS. The program starts the default worker count: GOMAXPROCS, else the
# online CPU count, clamped to 16 (concurrency.c:88). The tag is capped at 8.
# ---------------------------------------------------------------------------

goo_fixture_build(
    name = "parallel_soak_build",
    src = "//examples:parallel_soak_probe.goo",
    tags = ["manual"],
)

goo_fixture_build(
    name = "parallel_select_soak_build",
    src = "//examples:parallel_select_soak_probe.goo",
    tags = ["manual"],
)

# Makefile parallel-soak-probe (line 1979): 64-goroutine channel fan-in.
sh_test(
    name = "parallel_soak_probe",
    size = "small",
    timeout = "long",
    srcs = ["soak_run.sh"],
    args = [
        "--compile-exit",
        "$(rootpath :parallel_soak_build.compile_exit)",
        "--compile-stderr",
        "$(rootpath :parallel_soak_build.compile_stderr)",
        "--iters",
        "50",
        "--timeout",
        "10",
        "--expect",
        "64",
        "--bin",
        "$(rootpath :parallel_soak_build.bin)",
    ],
    data = [
        ":parallel_soak_build.bin",
        ":parallel_soak_build.compile_exit",
        ":parallel_soak_build.compile_stderr",
    ],
    tags = ["cpu:8"],
)

# Makefile parallel-select-soak-probe (line 1992): 32+32 goroutines feeding two
# channels, 64 blocking selects.
sh_test(
    name = "parallel_select_soak_probe",
    size = "small",
    timeout = "long",
    srcs = ["soak_run.sh"],
    args = [
        "--compile-exit",
        "$(rootpath :parallel_select_soak_build.compile_exit)",
        "--compile-stderr",
        "$(rootpath :parallel_select_soak_build.compile_stderr)",
        "--iters",
        "50",
        "--timeout",
        "10",
        "--expect",
        "64",
        "--bin",
        "$(rootpath :parallel_select_soak_build.bin)",
    ],
    data = [
        ":parallel_select_soak_build.bin",
        ":parallel_select_soak_build.compile_exit",
        ":parallel_select_soak_build.compile_stderr",
    ],
    tags = ["cpu:8"],
)
