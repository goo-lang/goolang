"""The gates of programs that run under --sim."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def simulator_gates():
    """Declares the targets of this subject."""
    # float32 and float64 cross extern "C" by value. CC_PROBE builds the C file: GCC, or the
    # pinned clang under a sanitizer.
    [goo_script_probe(
        name = "extern_c_float_" + name,
        size = "small",
        script = "//:scripts/extern_c_float_probe.sh",
        args = args,
        data = [
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/extern_c_float:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
        needs_cc = True,
    ) for name, args in [
        ("run", ["run"]),
        ("sim", ["sim"]),
        ("selftest", ["--self-test"]),
    ]]

    # The gates of the hybrid quantum replay plan (spec section 7), one target for
    # each mode of scripts/sim_quantum_probe.sh. Each builds its programs ONCE with
    # `goo build --sim` and runs the binary for every seed. The simulator archive
    # comes from GOO_RUNTIME_SIM, the quantum package from //goostd:files.
    _SIM_QUANTUM_DATA = [
        "//demos/hybrid_replay:demo",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_quantum:fixtures",
    ]

    _SIM_QUANTUM_ENV = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"}

    # 256 runs of a simulated program. Under ASan in CI they took 22 to 58 s in 42 runs
    # and more than 60 s in 2 (2026-12-28), so the limit of a small test is too short.
    goo_script_probe(
        name = "sim_quantum_replay_probe",
        size = "medium",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["replay"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    goo_script_probe(
        name = "sim_quantum_seed_probe",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["seed"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    # The seed reaches the scheduler's choice of the next runnable thread (ruling
    # R20). Its control keeps every draw of the stream but ignores it in the three
    # scheduler choices (runnable_pick, sim_wake_one, seeded preemption), so the
    # arrival order collapses to one value. The pick alone leaves 59 of 64 orders.
    goo_script_probe(
        name = "sim_quantum_schedule_probe",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["schedule"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    goo_script_probe(
        name = "sim_quantum_machine_probe",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["machine"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    goo_script_probe(
        name = "sim_quantum_kernel_probe",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["kernel"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    goo_script_probe(
        name = "sim_quantum_panic_probe",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["panic"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    goo_script_probe(
        name = "sim_quantum_hash_probe",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["hash"],
        data = _SIM_QUANTUM_DATA,
        env = _SIM_QUANTUM_ENV,
    )

    # The canned checks of every mode. No compiler, no runtime archive, no clock:
    # the live half of the hash check is sim_quantum_hash_probe.
    goo_script_probe(
        name = "sim_quantum_selftest",
        size = "small",
        script = "//:scripts/sim_quantum_probe.sh",
        args = ["--self-test"],
    )

    # The final fix wave of the hybrid quantum replay branch
    # (scripts/sim_regression_probe.sh). Each mode has its own target, and the
    # self-test holds the canned checks of every mode.

    # The scratch temporaries of a loop (the send temporary, the array index base,
    # and so on) are allocas in the entry block of their function.
    goo_script_probe(
        name = "alloca_in_entry_probe",
        size = "small",
        script = "//:scripts/sim_regression_probe.sh",
        args = ["alloca"],
        data = ["//tests/sim_cli:fixtures"],
    )

    # The quantum package's own tests, under `goo test` and `goo test --sim`.
    goo_script_probe(
        name = "goostd_quantum_test_probe",
        size = "small",
        script = "//:scripts/sim_regression_probe.sh",
        args = ["qtests"],
        data = [
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # A simulator stack overflow faults on the guard page under the stack.
    goo_script_probe(
        name = "sim_stack_guard_probe",
        size = "small",
        script = "//:scripts/sim_regression_probe.sh",
        args = ["guard"],
        data = [
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # Under --sim a real deadlock reads `deadlock`, a select that waits for ever
    # included, and a live program or a panic never does (#549).
    goo_script_probe(
        name = "sim_deadlock_run",
        # 24 programs on 40 seeds each. The asan job of CI needs 28 to 52 s for them,
        # and one run reached the 60 s of "small" (2026-12-25).
        size = "medium",
        script = "//:scripts/sim_deadlock_probe.sh",
        data = [
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_deadlock_selftest",
        size = "small",
        script = "//:scripts/sim_deadlock_probe.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    native.test_suite(
        name = "sim_deadlock_probe",
        tests = [
            ":sim_deadlock_run",
            ":sim_deadlock_selftest",
        ],
    )

    # --sim refuses a call of a C function, except with --sim-allow-extern. The control of
    # the gate accepts each call.
    goo_script_probe(
        name = "sim_extern_run",
        size = "small",
        script = "//:scripts/sim_extern_probe.sh",
        data = [
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_extern_selftest",
        size = "small",
        script = "//:scripts/sim_extern_probe.sh",
        args = ["--self-test"],
        data = ["//tests/sim_cli:fixtures"],
        needs_compiler = False,
    )

    native.test_suite(
        name = "sim_extern_probe",
        tests = [
            ":sim_extern_run",
            ":sim_extern_selftest",
        ],
    )

    # The short demo of --sim. Its script checks each claim of demos/replay/README.md:
    # a rare deadlock, its replay with an identical trace, and the repaired code.
    goo_script_probe(
        name = "sim_replay_demo_probe",
        size = "small",
        script = "//demos/replay:run_demo.sh",
        data = [
            "//demos/replay:packages",
            "//src/runtime:goo_runtime_sim_archive",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # The grid demo. The first script checks each claim of demos/grid/README.md about
    # the simulator: a lost tile that needs a late message, its replay with an
    # identical trace, and the repair of one line.
    goo_script_probe(
        name = "sim_grid_demo_probe",
        # medium: three runs of 500 seeds, about 20 s with three CPUs.
        size = "medium",
        script = "//demos/grid:run_demo.sh",
        # notsan: the normal test links the NNG objects, as sim_far_contract.
        # noasan: 100 s with 32 CPUs, and the nightly job runs each sim_ target 20
        # times. sim_far_world and sim_fault_probe run the same simulator under asan.
        tags = ["cpu:3", "noasan", "notsan"],
        data = [
            "//demos/grid:packages",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # The second script runs the grid as processes over TCP on the loopback of the
    # sandbox. It kills a worker, pauses one, and compares the pictures.
    goo_script_probe(
        name = "grid_live_probe",
        size = "medium",
        script = "//demos/grid:run_live.sh",
        args = ["--check"],
        tags = ["cpu:8"],
        data = [
            "//demos/grid:packages",
            "//goostd:files",
        ],
    )

    # The fluid demo: the flow and each frame have the bits that Go gives, and a frame allocates
    # nothing.
    goo_script_probe(
        name = "fluid_demo_probe",
        script = "//demos/fluid:check.sh",
        # nosan: a sanitizer lane has no valgrind, and the demo uses very little of the runtime.
        tags = ["nosan", "requires-valgrind"],
        data = [
            "//demos/fluid:expected.txt",
            "//demos/fluid:fluid.go",
            "//goostd:files",
        ],
    )

    # Package far under --sim. The contract compares the model of the network with
    # NNG, so it also builds a program for the real transport.
    goo_script_probe(
        name = "sim_far_contract",
        size = "small",
        script = "//:scripts/sim_far_probe.sh",
        args = ["contract"],
        # notsan: the reference program links the NNG objects, as stencil_parallel_probe.
        tags = ["notsan"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # lanes.RunFar with worlds of 1, 2 and 4 ranks. The control of the gate removes
    # the wait for the peer from its teardown (issue #621).
    goo_script_probe(
        name = "sim_far_world",
        # medium: 21 s here, but 48 s under asan, and CI needs 1.6 times longer.
        size = "medium",
        script = "//:scripts/sim_far_probe.sh",
        args = ["world"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # The report of a failed seed names the lost messages.
    goo_script_probe(
        name = "sim_far_report",
        size = "small",
        script = "//:scripts/sim_far_probe.sh",
        args = ["report"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_far_selftest",
        size = "small",
        script = "//:scripts/sim_far_probe.sh",
        args = ["--self-test"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
        ],
        needs_compiler = False,
    )

    native.test_suite(
        name = "sim_far_probe",
        tests = [
            ":sim_far_contract",
            ":sim_far_report",
            ":sim_far_selftest",
            ":sim_far_world",
        ],
    )

    # The files of a program under --sim. The contract compares the simulated disk with the
    # real one, so it also builds a program for the real disk. The control of the gate lets a
    # new part of a file keep old bytes.
    goo_script_probe(
        name = "sim_disk_contract",
        size = "small",
        script = "//:scripts/sim_disk_probe.sh",
        # notsan: the reference program links the NNG objects, as sim_far_contract.
        tags = ["notsan"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_disk_selftest",
        size = "small",
        script = "//:scripts/sim_disk_probe.sh",
        args = ["--self-test"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
        ],
        needs_compiler = False,
    )

    # The comparisons that both probes of the simulated computer use.
    goo_script_probe(
        name = "sim_probe_lib_selftest",
        size = "small",
        script = "//:scripts/sim_probe_lib.sh",
        args = ["--self-test"],
        data = ["//:scripts/strip_asan_notice.sh"],
        needs_compiler = False,
    )

    native.test_suite(
        name = "sim_disk_probe",
        tests = [
            ":sim_disk_contract",
            ":sim_disk_selftest",
            ":sim_probe_lib_selftest",
        ],
    )

    # A test that a power cut or a kill stops, and that starts again on its disk. The control of
    # the gate lets a power cut keep all data.
    goo_script_probe(
        name = "sim_stop_store",
        # medium: more than 60 s under asan in CI, where #811 was red.
        size = "medium",
        script = "//:scripts/sim_stop_probe.sh",
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_stop_selftest",
        size = "small",
        script = "//:scripts/sim_stop_probe.sh",
        args = ["--self-test"],
        data = [
            "//:scripts/sim_probe_lib.sh",
            "//:scripts/strip_asan_notice.sh",
        ],
        needs_compiler = False,
    )

    native.test_suite(
        name = "sim_stop_probe",
        tests = [
            ":sim_stop_selftest",
            ":sim_stop_store",
        ],
    )

    # The network faults of --fault. The control of the gate turns every fault off.
    goo_script_probe(
        name = "sim_fault_effects",
        # medium: 32 s under asan here, and CI needs 1.6 times longer.
        size = "medium",
        script = "//:scripts/sim_fault_probe.sh",
        args = ["effects"],
        data = [
            "//:scripts/strip_asan_notice.sh",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # Under ASan in CI it took 17 to 52 s in 44 runs (2026-12-28), and a small test may
    # take 60 s.
    goo_script_probe(
        name = "sim_fault_recover",
        size = "medium",
        script = "//:scripts/sim_fault_probe.sh",
        args = ["recover"],
        data = [
            "//:scripts/strip_asan_notice.sh",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_fault_report",
        size = "small",
        script = "//:scripts/sim_fault_probe.sh",
        args = ["report"],
        data = [
            "//:scripts/strip_asan_notice.sh",
            "//goostd:files",
            "//src/runtime:goo_runtime_sim_archive",
            "//tests/sim_cli:fixtures",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    goo_script_probe(
        name = "sim_fault_selftest",
        size = "small",
        script = "//:scripts/sim_fault_probe.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    native.test_suite(
        name = "sim_fault_probe",
        tests = [
            ":sim_fault_effects",
            ":sim_fault_recover",
            ":sim_fault_report",
            ":sim_fault_selftest",
        ],
    )

    goo_script_probe(
        name = "sim_regression_selftest",
        size = "small",
        script = "//:scripts/sim_regression_probe.sh",
        args = ["--self-test"],
        data = ["//tests/sim_cli:fixtures"],
        needs_compiler = False,
    )
