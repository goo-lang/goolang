"""The gates of goroutines, parking and deadlock detection."""

load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_script_probe")

def scheduler_gates():
    """Declares the targets of this subject."""
    # The runtime-seam gate itself: concurrency.c, channels.c and sync.c reach the
    # OS through include/goo_os.h only. The self-test below is its own gate.
    goo_script_probe(
        name = "runtime_seam_probe",
        size = "small",
        script = "//:scripts/runtime_seam_probe.sh",
        data = ["//src/runtime:probe_sources"],
        needs_compiler = False,
    )

    # Copies three runtime files into a scratch tree and mutates the copies.
    goo_script_probe(
        name = "runtime_seam_selftest",
        size = "small",
        script = "//:scripts/runtime_seam_probe.sh",
        args = ["--self-test"],
        data = ["//src/runtime:probe_sources"],
        env = {"RUNTIME_SEAM_ROOT": "."},
        needs_compiler = False,
    )

    # The two scheduler self-tests link a mutated copy of one runtime unit ahead of
    # the runtime archive, with the host compiler (CC_PROBE).
    _RUNTIME_SELFTEST_DATA = [
        # park_mutant.sh builds a runtime archive with one mutated unit.
        "//:scripts/park_mutant.sh",
        "//:scripts/strip_asan_notice.sh",
        "//include:probe_headers",
        "//src/runtime:goo_runtime_archive",
        "//src/runtime:probe_sources",
    ]

    goo_script_probe(
        name = "deadlock_poll_selftest",
        size = "small",
        script = "//:scripts/deadlock_poll_probe.sh",
        args = ["--self-test"],
        data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:deadlock_poll_test.c"],
        env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
        needs_compiler = False,
        needs_cc = True,
        tags = ["notsan"],
    )

    goo_script_probe(
        name = "false_deadlock_selftest",
        size = "small",
        script = "//:scripts/false_deadlock_probe.sh",
        args = ["--self-test"],
        data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:false_deadlock_test.c"],
        env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
        needs_compiler = False,
        needs_cc = True,
        tags = ["notsan"],
    )

    # ---------------------------------------------------------------------------
    # The goroutine parking gates (#542, design section 6 of
    # docs/superpowers/specs/2026-11-25-goroutine-parking-design.md). A goroutine
    # that blocks must not hold its worker. Each gate is a suite of the run and the
    # --self-test of one script, which turns the script red with runtime mutants.
    # The programs are built in the test, because the self-tests link them against
    # the mutant archives. The simulator half is //tests/sim:sim_park_probe.
    #
    #   park_starvation  more waiting goroutines than workers still finish
    #   park_scale       10,000 parked goroutines need GOMAXPROCS + 2 threads
    #   park_lost_wake   no wake is lost, with the park window held open
    #   park_handoff     a goroutine in a foreign call gives its token away
    #   far_world        a rank that waits for a peer does not hold a worker
    # ---------------------------------------------------------------------------
    _PARK_ENV = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"}

    # (gate, extra data, needs the compiler, CPUs at the peak)
    _PARK_GATES = [
        ("park_starvation", [], True, 8),
        ("park_scale", ["//tests/concurrency:park_scale_stress.c"], False, 2),
        ("park_lost_wake", [
            "//tests/concurrency:park_lost_wake_stress.c",
            "//tests/concurrency:park_timer_test.c",
        ], False, 4),
        ("park_handoff", [
            "//:scripts/park_readline_sticky_eof.py",
            "//goostd:files",
            "//tests/concurrency:park_handoff_stress.c",
        ], True, 2),
        ("far_world", [
            "//:scripts/far-probe.sh",
            "//goostd:files",
        ], True, 8),
    ]

    [
        goo_script_probe(
            name = "%s_%s" % (gate, half),
            args = args,
            # needs_compiler adds the runtime archive itself, and Bazel refuses a
            # label that a list names twice.
            data = [
                d
                for d in _RUNTIME_SELFTEST_DATA
                if not (compiler and d == "//src/runtime:goo_runtime_archive")
            ] + extra,
            env = _PARK_ENV,
            needs_cc = True,
            needs_compiler = compiler,
            script = "//:scripts/%s_probe.sh" % gate,
            size = "medium",
            # notsan: the host gcc links the runtime archive (the "link" category
            # of examples/BUILD).
            tags = [
                "cpu:%d" % cpus,
                "notsan",
            ],
        )
        for gate, extra, compiler, cpus in _PARK_GATES
        for half, args in [
            ("run", []),
            ("selftest", ["--self-test"]),
        ]
    ]

    [
        native.test_suite(
            name = "%s_probe" % gate,
            tests = [
                ":%s_run" % gate,
                ":%s_selftest" % gate,
            ],
        )
        for gate, _, _, _ in _PARK_GATES
    ]

    goo_script_probe(
        name = "sim_park_selftest",
        size = "small",
        script = "//:scripts/sim_park_probe.sh",
        args = ["--self-test"],
        data = _RUNTIME_SELFTEST_DATA + [
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/concurrency:park_lost_wake_stress.c",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
        needs_compiler = False,
        needs_cc = True,
        tags = [
            "cpu:1",
            "notsan",
        ],
    )

    # The mutant builder that every parking self-test trusts.
    goo_script_probe(
        name = "park_mutant_selftest",
        size = "small",
        script = "//:scripts/park_mutant.sh",
        args = ["--self-test"],
        data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:fanin_stress.c"],
        env = _PARK_ENV,
        needs_compiler = False,
        needs_cc = True,
        tags = [
            "cpu:5",
            "notsan",
        ],
    )

    # The filter that the stderr gates trust under --config=asan.
    goo_script_probe(
        name = "strip_asan_notice_selftest",
        size = "small",
        script = "//:scripts/strip_asan_notice.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    # Builds the simulator runtime with a nested `make build/sim/...`, so it reads
    # the Makefile and every runtime source it lists, and writes build/ inside the
    # runfiles tree of this one test.
    goo_script_probe(
        name = "sim_false_deadlock_selftest",
        size = "small",
        script = "//:scripts/sim_probe.sh",
        args = ["--self-test"],
        data = [
            "//:makefiles",
            "//include:probe_headers",
            "//src/parser:parser.y",
            "//src/runtime:probe_sources",
            "//tests/concurrency:sim_drivers",
            "//third_party:nng-1.12.0.tar.gz",
            "//tools:families.tsv",
            "//src/runtime/sim:sources",
            "//tests/sim:sources",
        ],
        needs_compiler = False,
        needs_cc = True,
        tags = ["notsan"],
    )

    # spin-bootstrap-probe: scripts/spin_bootstrap.sh builds SPIN from the vendored
    # tarball. This probe tests that script (the PATH step, the build step, the
    # sha256 mismatch), so it runs the script itself and builds spin in the test's
    # own temp directory: no spin comes from a build rule here (spin_bootstrap.sh
    # sets the build dir and IGNORE_PATH, see there). The script runs `make`, bison
    # and the host cc, and no nested bazel. Two targets, as the Make recipe ran the
    # script twice, the second time with --self-test; the self-test builds spin
    # twice more.
    goo_script_probe(
        name = "spin_bootstrap_run",
        script = "spin_bootstrap.sh",
        data = [
            "//:scripts/spin_bootstrap.sh",
            "//third_party:spin-6.5.2.tar.gz",
        ],
        needs_compiler = False,
        size = "small",
    )

    goo_script_probe(
        name = "spin_bootstrap_selftest",
        script = "spin_bootstrap.sh",
        args = ["--self-test"],
        data = [
            "//:scripts/spin_bootstrap.sh",
            "//third_party:spin-6.5.2.tar.gz",
        ],
        needs_compiler = False,
        size = "small",
    )

    native.test_suite(
        name = "spin_bootstrap_probe",
        tests = [
            ":spin_bootstrap_run",
            ":spin_bootstrap_selftest",
        ],
    )

    # spin-deadlock-model-probe: the model checker run on
    # tests/models/deadlock_detector.pml. The spin binary is //third_party:spin,
    # built from the vendored tarball by a build action, so CI needs no install and
    # the host spin is never read (spin_deadlock_model.sh puts it first on PATH and
    # checks that). Each row runs `spin -a` and a host cc build of pan.c, so the
    # test needs `cc` on PATH, as the needs_cc probes do. The gate and its
    # --self-test are two targets, as the Make recipe ran the script twice.
    # The parking rows (FIX=2) take the run to about 55 s on a 4-core CI runner, so
    # the 60 s limit of a small test is too close, and the size is medium.
    goo_script_probe(
        name = "spin_deadlock_model_run",
        script = "spin_deadlock_model.sh",
        data = [
            "//:scripts/spin_bootstrap.sh",
            "//:scripts/spin_deadlock_model_probe.sh",
            "//tests/models:deadlock_detector.pml",
            "//tests/models:run_deadlock_model.sh",
            "//third_party:spin",
        ],
        env = {"SPIN_BUILT": "$(rootpath //third_party:spin)"},
        needs_compiler = False,
        size = "medium",
    )

    goo_script_probe(
        name = "spin_deadlock_model_selftest",
        script = "spin_deadlock_model.sh",
        args = ["--self-test"],
        data = [
            "//:scripts/spin_bootstrap.sh",
            "//:scripts/spin_deadlock_model_probe.sh",
            "//tests/models:deadlock_detector.pml",
            "//tests/models:run_deadlock_model.sh",
            "//third_party:spin",
        ],
        env = {"SPIN_BUILT": "$(rootpath //third_party:spin)"},
        needs_compiler = False,
        size = "medium",
    )

    native.test_suite(
        name = "spin_deadlock_model_probe",
        tests = [
            ":spin_deadlock_model_run",
            ":spin_deadlock_model_selftest",
        ],
    )

    # Makefile recipes `spmd-bench-probe` and `stencil-parallel-probe` (Makefile:1034
    # and Makefile:1232 at base 7568f031, now deleted). Two timing probes. Each one
    # compiles a program that does CPU-bound work in 8 goroutines, and a serial
    # program that does the identical work, runs both, and diffs the output. Timing
    # is only REPORTED. The recipes asserted: each compile exits 0, each run exits
    # 0, and the outputs are identical. scripts/parallel_timing_probe.sh keeps all
    # three, keeps the report lines and the opt-in speedup gate
    # (SPMD_BENCH_ASSERT_SPEEDUP, LANES_BENCH_ASSERT_SPEEDUP), and adds one
    # stricter check (the output is not empty). The sources were printf text in the
    # recipes, and are now tests/probes/fixtures/<gate>/.
    # The 8-lane program runs 8 busy threads, so each target takes 8 CPUs from
    # Bazel (cpu:8). Measured 2026-12-09, 3 plain runs and 3 runs under a
    # `stress-ng --cpu 32` load, in four configs: the slowest run that passed took
    # 8.6s, so `small` (60s) holds it with a margin over 2x, and cpu:8 is enough
    # (exclusive is not needed). Sanitizer tags, and the cause of each:
    #   spmd_bench_probe: noasan. The asan-built compiler crashes at
    #     src/codegen/monomorphize.c:827 (comptime_instantiate) on `burn`, a
    #     comptime function. The same crash is the _ASAN_COMPILER case in
    #     examples/BUILD. ubsan and tsan pass (4.2s to 6.2s).
    #   stencil_parallel_probe: notsan. `import "lanes"` links the NNG objects of
    #     the runtime archive, and under tsan the host gcc link has no runtime for
    #     them. The same link cause as the `link` case in examples/BUILD.
    goo_script_probe(
        name = "spmd_bench_probe",
        script = "//:scripts/parallel_timing_probe.sh",
        size = "small",
        tags = ["cpu:8", "noasan"],
        args = [
            "spmd-bench-probe",
            "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo)",
            "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo)",
        ],
        data = [
            "//goostd:files",
            "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo",
            "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo",
        ],
    )

    goo_script_probe(
        name = "stencil_parallel_probe",
        script = "//:scripts/parallel_timing_probe.sh",
        size = "small",
        tags = ["cpu:8", "notsan"],
        args = [
            "stencil-parallel-probe",
            "$(rootpath //tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_8lane.goo)",
            "$(rootpath //tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_serial.goo)",
        ],
        data = [
            "//goostd:files",
            "//tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_8lane.goo",
            "//tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_serial.goo",
        ],
    )

    # The --self-test arm of scripts/parallel_timing_probe.sh. It runs for both gate
    # names (the name picks the opt-in variable). Stub compilers write programs
    # that run for milliseconds: a control stays green, and seven stubs that each
    # break one check turn the script red. The sources are read but never compiled.
    goo_script_probe(
        name = "parallel_timing_selftest",
        script = "//:scripts/parallel_timing_probe.sh",
        size = "small",
        args = [
            "--self-test",
            "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo)",
            "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo)",
        ],
        data = [
            "//goostd:files",
            "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo",
            "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo",
        ],
    )

    # ---------------------------------------------------------------------------
    # Task 9 group A2b: five Make gates, four families (abort expected, cwd
    # independence, stdin piped, doc/runbook).
    # ---------------------------------------------------------------------------

    # Makefile recipe `deadlock-probe` (Makefile:582 at base 4df3f213, now deleted).
    # M9: a fully-deadlocked program (main receives on an empty channel, no sender)
    # aborts with Go's message and exit 2, and does not hang. The recipe asserts, in
    # this order: the run does not hang (`timeout 10`, exit 124 is a FAIL), the exit
    # code is 2, and stderr holds "all goroutines are asleep - deadlock!" (grep -q:
    # a regex, case sensitive, written here as stderr_regex and not as a literal).
    # The runner holds all three: it runs the program under `timeout -k 5 10` and
    # fails on exit 124 (and on a 137 after the limit) before it reads the exit
    # code. The verdict is the same as the recipe's; the text says "timeout after
    # 10s" and not "hang". The compile must exit 0 in both. The red control is
    # tools/teeth/fixture-probe-abort-expected/deadlock-probe.patch: it changes the
    # abort exit code, so it proves the EXIT branch, not the hang branch.
    goo_expect_probe(
        name = "deadlock_probe",
        src = "//examples:deadlock_probe.goo",
        exit_code = 2,
        stderr_regex = "all goroutines are asleep - deadlock!",
        timeout_s = 10,
    )

    # Makefile recipes `deadlock-goroutine-probe` (Makefile:591), `cwd-link-probe`
    # (Makefile:825) and `readline-probe` (Makefile:1002), and
    # `stencil-race-runbook-probe` (Makefile:646), at base 4df3f213, now deleted.
    # The runner (tools/run_probe.sh) cannot state them: it has no way to feed
    # stdin or to run from another directory, and its stdout checks do not hold
    # "stdout is empty" (--expected compares through $(...), which drops trailing
    # newlines, and --stdout-equals demands one newline). So one script holds the
    # four, with the gate name as its first argument. The head of
    # scripts/env_probes.sh lists each recipe assertion and the function that holds
    # it, and each stricter check. The fixtures are read from examples/ by name.
    goo_script_probe(
        name = "deadlock_goroutine_probe",
        script = "//:scripts/env_probes.sh",
        size = "small",
        args = ["deadlock-goroutine-probe"],
    )

    # The runbook gate needs no compiler. Its comment in the Makefile: helgrind is
    # structurally blind to goroutine races under the M:N scheduler, so there is no
    # automated race gate. The documented manual runbook replaces it, and this probe
    # only asserts that the runbook exists and still holds its four load-bearing
    # section headings, so the doc cannot rot out from under the gate that cites it.
    goo_script_probe(
        name = "stencil_race_runbook_probe",
        script = "//:scripts/env_probes.sh",
        size = "small",
        needs_compiler = False,
        args = [
            "stencil-race-runbook-probe",
            "$(rootpath //:docs/lanes-race-runbook.md)",
        ],
        data = ["//:docs/lanes-race-runbook.md"],
    )
