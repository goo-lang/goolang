# Deterministic simulation reference

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## `--sim`: deterministic simulation

`goo run --sim`, `goo build --sim` and `goo test --sim` run a Goo program on
the deterministic simulator of the runtime scheduler
(`src/runtime/sim/README.md`). One seed gives one interleaving and one trace,
byte for byte. The compiler links `lib/libgoo_runtime_sim.a` in place of the
production runtime. The design is
`docs/superpowers/specs/2026-12-12-hybrid-quantum-replay-design.md`.

- **Flags** (`goo --help`; refused with a one-line error when `--sim` is
  absent or the value is out of range; tested by the `flag_*` rows of
  `tests/cli/cli_test.sh` in `make test`, which is not part of `make verify-core` or CI):
  `--seed=<n>` (default 1), `--trace-dir=<dir>` (default `./goo-sim-traces`,
  the trace is `<dir>/<seed>.trace`), `--sim-workers=<n>` (1..16, default 8),
  `--fault=<list>`, `--check=overflow` and `--expect=deadlock` (see below).
  `goo test --sim` adds `--seeds=<n>` (1..1,000,000) and `--first-seed=<n>`.
  `goo build --sim` refuses `--seed`, `--trace-dir`, `--sim-workers`, `--fault` and `--expect` (a
  `--sim` binary reads its seed from `GOO_SIM_SEED`, and so on). Tested by
  `sim_run_pass`, `sim_run_replays`, `sim_build_binary`, `test_sim_all_pass`
  and `flag_build_seed` (and three more `flag_build_*` rows) in `make test` (the
  CLI suite), which is not part of `make verify-core` or CI.
- **Verdicts.** The exit code is the verdict: 0 pass, 10 deadlock,
  11 invariant, 12 step limit, 13 time limit, 14 replay mismatch,
  15 table limit, 16 integer overflow (`--check=overflow`). Any other code up to 128 is the program's own exit and reads
  `program-exit`: a panic and `os.Exit(2)` are 2. The driver reads only the
  code, so an `os.Exit(10)` reads `deadlock` and an `os.Exit(16)` reads `overflow`. The replay line
  that `goo run --sim` prints names the verdict from the exit code. The line is
  paste-ready: it keeps `--trace-dir=<dir>` when the user set it and ` -- <args>`
  when the program has arguments, and it quotes each word that a shell would
  split (`sim_shell_quote`). Tested by `sim_deadlock_verdict`,
  `sim_time_limit_busy_main`, `sim_replay_line_pasteable`, `deadlock_seed` and
  `step_limit_seed` in `make test` (the CLI suite), which is not part of
  `make verify-core` or CI. Gated by `//tests/sim:sim_entry_test`.
- **A real deadlock reads `deadlock`** (exit 10, header `verdict=deadlock`), on
  every seed. Two parts find it, and the `detail=` of the header tells them apart.
  The simulator finds a run in which nothing can run and nothing sleeps. The
  runtime's detector (`detail=runtime-detector`) finds the shapes that Go's
  detector finds, and also a run in which every goroutine and main wait and the
  only activity is a `select` that polls without success
  (`sched_no_progress_check_locked` in `src/runtime/concurrency.c`). That last check
  needs to know every thread of the process, so it runs only under `--sim`. In
  production those programs hang. The time guard stays: a program that is live and
  does not end reads `time-limit`.
  Gated by `//tests/probes:sim_deadlock_probe` (`tests/sim_cli/shapes/`, 40 seeds
  for each program: 12 deadlocks, 11 live programs, 2 exits with code 2, 1 time limit).
- **`far` runs on a simulated network** (`src/runtime/sim/sim_far.c`). The two ends
  of a connection are in one process: each rank of a distributed program is a
  goroutine. A message has a random delay, 1 us to 17 ms of virtual time, and
  messages of one connection stay in order. A close loses what is in the send
  buffer, as in NNG. The rules are those of the real transport, and
  `//tests/probes:sim_far_contract` compares the two: one program
  (`tests/sim_cli/far_contract.goo`) gives the same output on both.
  `//tests/probes:sim_far_world` runs `lanes.RunFar` with 1, 2 and 4 ranks
  against the serial result. The teardown of issue #621 deadlocks on 40 % of the
  seeds with 2 ranks. On real processes that was 1 run in about 6,000.
- **`--fault=<list>` adds network faults** that the seed selects, for example
  `--fault=loss,late`. The names and the parser are in `include/sim_faults.h`. Each
  fault in the list occurs at 1 departure of a message in 64. `split` occurs only at
  a message between two ranks, and not while another split lasts.

  | Fault | Effect |
  |---|---|
  | `disconnect` | the connection breaks; what did not arrive is lost, both ends see it later, and what they send until then is lost; the two sockets connect again |
  | `late` | the message takes 100 times longer, and the messages after it wait, because a connection keeps the sequence |
  | `loss` | the message does not arrive |
  | `repeat` | the message arrives two times |
  | `split` | the ranks are in two groups for 1 ms to 537 ms; each connection between the groups breaks, and it connects again after that time |

  A rank is the goroutine that opened the socket, so a program that opens all its
  sockets in one goroutine never sees a `split`. The option always needs `--sim`: the
  normal runtime has no fault switch. The replay line has the option, and the report
  of a failed seed names the last four faults: `step 412: fault loss: message 7 of
  socket 1`. `lanes.RunFar` trusts its network, so most seeds deadlock under each
  fault except `late`: that is a property of `RunFar`, not a defect of the simulator.
  A program that numbers, confirms and repeats its messages passes under all five
  (`tests/sim_cli/far_resend.goo`). Gated by `//tests/probes:sim_fault_probe`, and by
  the `flag_fault_*` rows of `make test`.
- **`--check=overflow` stops at the first integer `+`, `-` or `*` that wraps**, also
  in `x += y`, `x++` and `x--`. The program ends with exit code 16 and one line, for
  example `overflow: counter.goo:14:9: 2147483647 + 1 does not fit int32`. The values
  are those before the wrap, and the column is the start of the expression or statement.
  - It is an option of `goo run`, `goo test` and `goo build`, and it always needs
    `--sim`. It changes the compiled code. Without it, the code is the same as before.
  - The line gives the type name that every message of the compiler uses. `int` is the
    same type as `int64` in Goo and prints as `int64`, `uint` prints as `uint64`, `byte`
    as `uint8` and `rune` as `int32`. That is a naming rule, not a conversion: the
    check uses the width that the source declares.
  - A comment `//goo:wraps` directly above a function turns the check off in it and in
    its function literals, for a hash or a random number generator. An unknown name after
    `//goo:` is an error. Code in `goostd/` has no check, but `goo test goostd/<pkg>`
    compiles that package as the program, so its functions have the check there.
  - Not checked: `-x`, a shift, a division, and a conversion such as `int8(300)`.
    Also not checked is what the type checker calculates itself: a constant
    declaration (`const c = a + a`) and an array length.
  - An operation on two typed constants is checked (`x := a + a` with
    `const a int8 = 100`). Go refuses such a program, and this compiler accepts it (#531).
  - The compiler also accepts operands of two integer types, which Go refuses. It cuts
    the wider operand to the type of the result first, and the check does not see that:
    an `int8` of 1 plus an `int64` of 256 gives 1 with no report.
  - A program that calls `os.Exit(16)` also reads `overflow`. The trace tells them
    apart: `verdict=overflow` against `verdict=exit`, and only an overflow prints the line.
  - Gated by `//tests/probes:overflow_check_probe` (one target for each mode of
    `scripts/overflow_check_probe.sh`) and `//tests/sim:sim_overflow_test`.
- **A wait for a message that nobody sent is a deadlock**, also while other
  goroutines poll in a `select`. The report of a failed seed names the cause:
  `step 137: socket 1 closed and lost 3 messages for socket 0`, then
  `at the end: socket 0 waits for a message from socket 1, which closed at step 137`.
  Gated by `//tests/probes:sim_far_report` and the `*_far_*` shapes of
  `//tests/probes:sim_deadlock_probe`.
- **`--expect=deadlock`** turns the verdict round, for a scenario that shows a
  deadlock. `goo run --sim` then exits 0 on a deadlock and 1 on a pass, and it keeps
  the exit code of any other verdict. `goo test --sim` needs a deadlock on EVERY
  seed. A deadlock ends the process, so the tests after it in the same package do
  not run: give such a scenario its own package. Gated by the same probe.
- **Open follow-up:** wrap the CLI suite (`tests/cli/cli_test.sh`) in a Bazel
  gate, so that these rows run in `verify-core`.
- **Scratch stack slots live in the entry block.** The code generator puts
  the temporaries of a loop body (the channel send temporary, the receive
  result, the array index base, and so on) in the entry block of the
  function, so a loop takes no new stack on each iteration. On main this
  matters most under `--sim` (256 KiB stack), and in a goroutine in a normal
  build too: a goroutine that did 100,000 buffered send/receive pairs died with
  "fatal error: stack overflow" (1 MiB). Gated by the golden fixture
  `examples/chan_loop_stack.goo` (`//examples:golden__chan_loop_stack`) and
  `//tests/probes:alloca_in_entry_probe` (the IR of
  `tests/sim_cli/loop_scratch.goo`). The self-test of both new probes and
  of the guard-page probe is `//tests/probes:sim_regression_selftest`.
- **The worker count is fixed at 8** under `--sim` (`--sim-workers=N` changes
  it). `GOMAXPROCS` and the CPU mask do not reach a `--sim` run. Gated by
  `//tests/probes:sim_quantum_machine_probe` (identical traces under
  `GOMAXPROCS=1`, `GOMAXPROCS=16` and `taskset -c 0`).
- **The trace.** Line 1 is a header with `workers=` and `hash=` before
  `verdict=`. A record is 56 bytes. `hash=` is a running hash over EVERY record
  ever written, not only the 65,536 records that the ring keeps. Gated by
  `//tests/probes:sim_quantum_hash_probe`.
- **One seed drives every draw:** the scheduler's pick, the seeded
  preemption, `sim_wake_one` and the quantum sampling. The seed reaches the
  schedule through the scheduler's pick, the seeded preemption and
  `sim_wake_one`. The quantum sampling draws from the same stream, but the
  quantum calls do not choose the order. Gated by
  `//tests/probes:sim_quantum_seed_probe` (the seed reaches the draws) and
  `//tests/probes:sim_quantum_schedule_probe` (the seed reaches the
  scheduler's choice). Replay is gated by `//tests/probes:sim_quantum_replay_probe`,
  which a clock outside the seam turns red.
- **`goostd/quantum`** is a Qiskit-shaped circuit API over the `qsim` C
  state-vector kernel (`include/qsim.h`, up to 20 qubits). At most 64 qsim
  states can be live at once (`GOO_QSIM_MAX_HANDLES`): a 65th concurrent `Run`
  panics with `qsim: no free handle (the table holds 64 states)`. In a
  production run the sampling seed is `GOO_SEED` (a decimal uint64; a
  malformed value ends the process with exit 64). Gated by
  `//tests/unit:qsim_test` (the kernel), `goostd/quantum/quantum_test.goo`
  (the package) and `//tests/probes:sim_quantum_panic_probe` (its panic
  messages) and `//tests/probes:goostd_quantum_test_probe` (`goo test` and
  `goo test --sim --seeds=3` of the package). The kernel gate `//tests/probes:sim_quantum_kernel_probe`
  checks the demo's scan optimum against the smallest eigenvalue of the
  Hamiltonian within 1e-6 (-1.857275).
- **The demo** `demos/hybrid_replay/` (a parallel VQE for H2, 100 seeds take
  about 13 s on the development machine) replays from one seed. See its
  README. Gated by the five `sim_quantum_*` probes above and
  `//tests/probes:sim_quantum_selftest`.

**Environment variables** that the simulator reads: `GOO_SIM_SEED`,
`GOO_SIM_TRACE_DIR` and `GOO_SIM_WORKERS` (set by the driver), and
`GOO_TEST_QUIET=1`, which the `goo test --sim` driver sets so that each test
binary prints no `ok` or `FAIL` line of its own (the driver prints one summary
line for all seeds). `GOO_SEED` is the seed of the quantum sampling in a
PRODUCTION run (see above). The program's own environment (`os.Getenv`) and
its files are input that the host decides: a replay is exact only with the
same environment and files.

**Not explored, on purpose.** No data race on plain memory is explored (only
seam calls are scheduling points). The simulated network has no faults yet: no
message is lost, repeated or changed, except by a close, and no rank stops. It
connects sockets of one process only. A URL is a name, so a bad address, a
socket file that exists and a permission error do not occur. There is no QPU, no wall
time and no speed claim. The Qiskit comparison is absent: not measured, needs
the owner's approval to install Qiskit.

**Known limits** (each is a fact, not a promise):

- Two `select` statements on the two sides of one unbuffered channel never meet
  (`docs/reference/scheduler.md`). That program is correct Go, and the runtime hangs
  on it, so `--sim` reads `deadlock`. The verdict is true for the runtime.
- Goo's `Printf` has no width or precision (`%.6f` is refused). `%f` prints 6
  decimals, as in Go. `Sprintf` has no `%q` and no `%v` for a map.
- A shim call nested in a map-index assignment target does not resolve when
  the package is imported. `goostd/quantum/quantum.go` carries a workaround
  and a comment.
- **The simulator stack is 256 KiB for every simulated thread, main
  included** (production main has 8 MiB, a goroutine 1 MiB). A deep recursion
  on main can pass in production and overflow under `--sim`. Each stack has a
  `PROT_NONE` guard page below it, so an overflow ends the run with SIGSEGV
  (exit 139, `crash-139`), never a wrong result. Gated by
  `//tests/probes:sim_stack_guard_probe`.
- `goo test` does not test an imported goostd package as an import. The demo
  gate covers `quantum` as an import.

## Fault values: `testing/fault`

`fault.Int(low, high)` gives a value from `low` to `high`, the two included. The
seed selects the value, so a run repeats exactly. In one of two calls the value
is `low`, `low+1`, `high-1` or `high`. `low > high` is a panic.

The package compiles only with `--sim`: `testing/fault needs --sim`. Put the
tests that use it in their own directory, because a plain `goo test` refuses
them.

The report of a failed seed gives the last four values. Each value is an event
in the trace, and it shares the 4,096 events of the ring with the network faults.
The trace file also keeps the last 65,536 records. A program with more draws than
that can thus remove an older fault from the report.

Limits:

- A program cannot have `testing/fault` and a package of its own that are both
  named `fault`. The compiler refuses it.
- `go fault.Int(...)` and `f := fault.Int` do not compile, as with `math`.
