# Reproducible hybrid quantum-classical runs — design (milestone 1)

Status: agreed in conversation on 2026-12-12, section by section, with the
owner. Written for review before the implementation plan.

## 1. Intent

Scientists run hybrid quantum-classical algorithms (VQE, QAOA) on
supercomputers. Today a bad run cannot be reproduced: the measurements are
random, and the parallel classical side changes its order from run to run.
Qiskit can seed its simulator's random numbers; neither Qiskit nor CUDA-Q can
replay the parallel classical side of a hybrid program.

Goo will make a complete hybrid run replay exactly from ONE seed: the
measurement results, the goroutine schedule, and the final answer, byte for
byte. That is the result meant to surprise this audience.

The comparison for this work is Qiskit (Python) and CUDA-Q (C++), not Go.
This is the owner's recorded exception (2026-12-12) to the rule that Goo
compares itself only with Go.

## 2. Goals, non-goals, anti-goals

Goals (milestone 1):
- G1. `goo run --sim --seed S prog.goo` and `goo test --sim --seeds N [dir]`
  run an ordinary Goo program on the deterministic simulator of the runtime.
- G2. One seed controls BOTH the scheduler and the quantum measurements. The
  same seed gives a byte-identical trace and the same program output, ON ANY
  x86-64 machine (owner, 2026-12-12): a failed run on a supercomputer node
  replays on a laptop. Section 5.7 says what this costs.
- G3. A library package, `quantum`, with a state-vector simulator good to about
  20 qubits, written so that a Go programmer reads it as ordinary Go.
- G4. The demo of section 6 runs and its claims are gated (Rule 0).

The goal after milestone 1 (design room only, no code now):
- G5. Replay of a REAL QPU run: a live run records each shot result the QPU
  returns; an offline run replays the program with those recorded shots. The
  recorded shots must enter through the same call that supplies simulated
  shots (section 5.4), so G5 adds a source, not a second path.

Non-goals (milestone 1):
- Real QPU access, IBM credentials, network, libcurl in user programs (that is
  QPU project 1, PR #362).
- Simulated time for user code: `time.Sleep`, `time.After`, timers. A program
  that uses them is out of scope for `--sim` in milestone 1.
- `far` (NNG) transport: the sim archive leaves out `far_transport.o`.
- Data races on plain memory. The scheduler switches only at synchronisation
  points (channel operations, locks, goroutine start, the seam calls), so a race
  with no synchronisation between the two accesses is not explored. The demo
  shows an ORDER-dependent result, not a data race.
- Compile-time checks of circuits (`comptime` circuits, `@qpu func`).
- Speed against Qiskit Aer or CUDA-Q. Goo has no GPU code generation and no
  vectorisation (ADR 0007); a speed claim would lose. Make none.

Anti-goals (a failure even if it works):
- A replay claim that a gate does not check. Every claim in the README, the
  demo text and the PR maps to a gate, or is labelled "external, not gated".
- A second source of randomness in the quantum package that the seed does not
  control (for example the OS, the clock, or the address of an allocation).
- Hidden nondeterminism that makes replay pass by luck: a replay gate must be
  able to go red (positive control, section 7).
- An API that a Go reader finds harder to read than the Qiskit form.

## 3. Constraints

- C23, `-Werror`, the grammar tripwire (no grammar change is planned).
- Bazel is the build of record. The sim runtime archive is a Make target today
  (`Makefile:1702`, `SIM_RUNTIME_LIB`, test use only). Milestone 1 needs it as
  a Bazel target that `make lexer` copies next to `lib/libgoo_runtime.a`, and in
  the release package.
- `goo` finds its runtime archive through `$GOO_RUNTIME`, then
  `<exe>/../lib/libgoo_runtime.a`, then the working directory
  (`src/codegen/codegen.c:1946-1986`). The sim archive needs the same search
  with its own name and its own override variable.
- The simulator runs the program's main as coroutine 0 and expects the program
  entry under the name `goo_sim_program_main` (`tests/sim/sim_main.c:35,76`).
  It reads `GOO_SIM_SEED` (default 1) and `GOO_SIM_TRACE_DIR`.
- The simulator exposes `sim_random_below(n)`, seeded (`tests/sim/sim.h:87`).
- `goo` has no `-race` flag today. Decision 2b plans `goo test` with `-race` by
  default; `--sim` and `-race` are mutually exclusive (one real thread, no
  ThreadSanitizer).
- `src/runtime/testing.c` reads the real clock for test durations
  (`CLOCK_MONOTONIC` directly, not through the seam). Under `--sim` that clock
  must not reach the output, or two runs of one seed print different text.
- The worker count comes from the host: `goo_scheduler_init(
  goo_default_thread_count())` (`src/runtime/concurrency.c:361`), which reads
  `GOMAXPROCS` or the online CPU count, capped at 16.
- Goo has NO complex number type (no `complex128` in `src/` or `include/`),
  and the `math` shim has only `Abs`, `Exp`, `Log`, `Max`, `Min`, `Pow` and
  `Sqrt` (`src/types/shim_signatures.c`): no `Sin`, `Cos` or `Pi`.
- Simulator limits (`tests/sim/sim.h`): a 256 KiB stack per simulated thread
  (`SIM_STACK_BYTES`), so a state vector lives on the heap; a trace ring of
  65,536 entries (`SIM_TRACE_ENTRIES`), so a long run keeps only its last
  entries; default limits of 1,000,000 steps and 10 s of virtual time.
- Gates follow the repository rules: a Bazel target, a control patch in
  `tools/teeth/<family>/`, a `tools/families.tsv` row, the `//:verify_core`
  suite, and `family_parity`.

## 4. Approaches considered

A. **Simulation link mode (chosen).** Compile as usual; link against a shipped
   sim runtime archive; name the entry `goo_sim_program_main`. The quantum
   package draws its random numbers through one runtime call that the sim build
   routes to the seeded generator. Reuses the proven engine and its byte-for-byte
   replay check. Cost: the sim archive becomes a shipped file; everything runs
   on one thread, so a 20-qubit simulation is slower than a parallel one.

B. Record and replay on the normal runtime (real threads, record each decision
   at a synchronisation point). Rejected for milestone 1: a faithful recording of
   a real multi-thread schedule is the problem `rr` solves, several times the
   size of A, and it does not reuse the simulator.

C. A seeded library only. Rejected: that is what Qiskit already offers, so it
   gives no result that surprises anyone.

The owner picked A on 2026-12-12.

## 5. The design

### 5.1 The command line

- `goo run --sim [--seed S] [--trace-dir D] prog.goo` — one run. Default seed 1.
- `goo test --sim --seeds N [--first-seed K] [dir]` — runs the package's tests
  once per seed, one process per seed, and prints one line per seed and a count
  by verdict, in the shape of `scripts/sim_probe.sh`.
- A failing seed prints a one-line replay command, paste-ready (the diagnostics
  rule: a help line is paste-ready or absent).
- `goo build --sim -o X` produces a binary that runs under the simulator, for a
  person who wants to run seeds by hand.

### 5.2 The link

- `--sim` selects the sim runtime archive in place of the normal one.
- Code generation names the program entry `goo_sim_program_main` when `--sim`
  is set, so the archive's own `main` (from `sim_main.c`) runs it. The builder
  decides whether this is a rename in the LLVM module or a link-time alias; it
  must not change the IR of a build without `--sim`.

### 5.3 The quantum package

- Home: `goostd/quantum`, a Goo-authored package like `math/rand`. Its API is
  Go-shaped. The minimum:
  ```go
  c := quantum.NewCircuit(n)            // n qubits, all |0>
  c.H(q); c.X(q); c.RX(q, θ); c.RY(q, θ); c.RZ(q, θ); c.CX(ctrl, tgt); c.CZ(a, b)
  c.MeasureAll()
  counts := quantum.Run(c, shots)       // map[string]int, bitstring -> count
  e := quantum.Expectation(c, obs, shots)
  ```
  The exact names and the observable type are left to the builder, under one
  rule: a Qiskit user must recognise each operation by name.
- The circuit is a plain value (a list of operations), so that `comptime`
  circuits or `@qpu func` can produce the same value later.
- The state-vector kernel (Claude's call, 2026-12-12): a C shim in the runtime
  archive, with amplitudes as pairs of doubles, target about 20 qubits (16 MB
  of state, heap-allocated). Reason: Goo has no complex type and no trig in
  its `math` shim (section 3), so a Goo kernel would need both first. The
  user-facing API stays Go-shaped Goo; only the kernel is C. It runs on the
  calling goroutine and starts no threads of its own. The circuit's methods
  are Goo source in `goostd/quantum`; the kernel entry points reach it the way
  any runtime shim does. If the demo needs `math.Sin`, `math.Cos` and
  `math.Pi`, add them to the `math` shim in the same work. A real
  `complex128` is a separate Go-compatibility item, not this milestone.

### 5.4 One seed for everything

- One runtime call supplies every random number the quantum package uses, for
  example `goo_rand_u64()`. In the sim build it draws from the simulator's
  seeded generator, so each draw is a step in the same sequence as the
  scheduling decisions. In a normal build it draws from a seeded generator
  owned by the runtime.
- Shot sampling uses only that call. No other randomness source is allowed in
  the package (anti-goal).
- G5 hook: the same call, or a layer just above it, is where recorded QPU shots
  will enter later. Design the call so that a later "shot source" can replace
  the generator for the quantum package without a change to user code.

### 5.5 What replay means

- The trace of a seed is the simulator's existing trace, plus ONE record for
  each `quantum.Run` (or `Expectation`) call, never one for each shot
  (Claude's call: a VQE draws hundreds of thousands of shots, which would
  overflow the ring). The record holds the call's position in the random
  sequence and a hash of its result counts. The builder decides the exact
  record layout.
- Because the ring keeps only the last 65,536 entries, the trace header also
  carries a running hash over EVERY entry of the run (Claude's call). The
  replay check compares that hash too, so it covers the whole run and not
  only its end.
- Replay = run the same binary with the same seed; the trace must be
  byte-identical and the exit code the same, as `scripts/sim_probe.sh` checks
  today.
- The program's stdout under `--sim` must also be identical between two runs of
  one seed. The test-duration clock in `testing.c` must not print real time
  under `--sim`.

### 5.6 Scheduling points in the quantum package

- `quantum.Run` and `quantum.Expectation` are scheduling points before and
  after their work (Claude's call). The kernel itself calls no seam function,
  so without these points the order of the goroutines would change only at
  channel operations, and the demo's spread could come from shot noise alone.
- A gate (section 7) proves that the order in which results arrive really
  varies between seeds.

### 5.7 The same trace on any machine

- Under `--sim`, the worker count is FIXED, not read from the host: 8 by
  default, settable with a flag. It enters the trace header. `GOMAXPROCS` and
  the CPU count do not change a `--sim` run.
- Cost, stated: the simulated schedule is not the shape of the real cluster
  node. That is accepted (owner, 2026-12-12), because replay on another machine
  is the point of the work and of goal G5.
- Other machine-dependent inputs follow the same rule: under `--sim` nothing
  that the host decides (the clock, the CPU count, the path in `argv[0]`,
  printed addresses, map iteration order if it is seeded from the host) may
  reach the trace or stdout.

### 5.8 The nondeterminism audit

- The first task of the plan is an audit (Claude's call): list every source
  in the runtime and in the stdlib shims that the host or the clock decides,
  for example `testing.c`'s clock, map iteration order, `%p`, `argv[0]`, and
  `time.Now`.
- For each source, under `--sim`, either route it through the seed or refuse
  it with a diagnostic that names it. The list goes in the plan, with one row
  for each source and its decision.
- The replay gate is the net for any source the audit misses.

## 6. The demo

- Program: a small parallel VQE, for example the ground-state energy of H₂ on 4
  qubits. 8 goroutines evaluate candidate parameters on the simulator; the
  results return on a channel; the optimiser uses them in the order they arrive.
  So the final energy depends on both the schedule and the shot noise.
- Step 1: run 1,000 seeds and show the spread of the final energy.
- Step 2: take the seed with the worst answer and replay it twice; the traces
  and the answers are byte-identical.
- Step 3: the same program in Qiskit with Python threads, `seed_simulator`
  set: the bad run does not repeat. This step is MEASURED and labelled
  "external, not gated". It needs Qiskit installed, which the owner's rule of
  2026-11-25 forbids without fresh approval: ask before step 3.

## 7. Gates (each claim maps to one)

- The replay gate: for each of N seeds of the demo, two runs give a
  byte-identical trace, the same stdout and the same exit code. Its control
  patch adds one unseeded random source to the quantum package (for example the
  clock), and the gate must go red.
- The one-seed gate: changing only the seed changes the quantum results (the
  draws are really seeded, not constant). Its control makes the draw constant.
- The schedule gate: over N seeds of the demo, the order in which results
  arrive on the channel takes more than one value. Its control removes the
  scheduling points of 5.6, and the gate must go red (or prove that it cannot,
  in which case the demo's claim narrows to shot noise and the text says so).
- The machine gate: one seed run with different `GOMAXPROCS` values and with
  the CPU count masked (for example `taskset`) gives a byte-identical trace.
  Its control lets the host count reach the worker count again.
- The whole-run hash: a control that changes one entry early in a run that
  overflows the ring must turn the replay gate red.
- The kernel gate: the state-vector simulator against known results (Bell
  state counts within a statistical bound for a fixed seed; exact amplitudes for
  small circuits; the H₂ ground energy within a stated tolerance).
- The link gate: `goo build --sim` output runs under the simulator; a build
  without `--sim` has unchanged IR (the differential gate already compares IR).
- The sim archive is built, shipped by `make lexer`, and in the release package
  (`release-package-probe`).

## 8. Left to the builder

- The rename-or-alias choice for the entry point (5.2).
- The exact API names (5.3), under the Qiskit-recognition rule.
- The exact layout of the quantum trace record and of the running hash (5.5).
- Whether the trace ring grows; the running hash makes it unnecessary.
- The name and the search order of the sim archive override variable.
- How `goo test --sim` collects per-seed results (reuse of `sim_probe.sh`
  logic in C, or a driver script).

## 9. Calls Claude made (check these while reading)

After the builder check of 2026-12-12, Claude decided these; the owner
accepted the recommendations in one reply:

- The kernel is a C shim with pairs of doubles (5.3).
- One trace record for each `Run` call, plus a running hash of the whole run
  (5.5).
- `quantum.Run` is a scheduling point before and after its work (5.6).
- A nondeterminism audit is the plan's first task (5.8).
- The fixed `--sim` worker count defaults to 8 (5.7). The owner decided the
  principle (replay on any machine); the number is Claude's.

## 10. Open questions for the owner (none blocks the plan)

- Q1. Step 3 of the demo needs Qiskit installed: approve when the demo is ready.
- Q2. Roadmap: decision 6 puts QPU project 1 after Go compatibility. This
  milestone has no QPU access, but it is quantum work. Confirm where it goes in
  the order.
