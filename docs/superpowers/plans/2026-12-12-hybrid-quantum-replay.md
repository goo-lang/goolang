# Reproducible hybrid quantum-classical runs (milestone 1) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `goo run --sim` and `goo test --sim --seeds N` run an ordinary Goo program, including a parallel VQE that uses a new `quantum` package, on the deterministic simulator, so that one seed replays the whole hybrid run byte for byte on any x86-64 machine.

**Architecture:** The existing simulator (one real thread, a seeded scheduler at each seam call, a virtual clock, a trace) moves into `src/runtime/sim/` and ships as `lib/libgoo_runtime_sim.a`. `--sim` links that archive in place of `libgoo_runtime.a` and renames the program's `main`. A C state-vector kernel (`qsim`) draws every random number through one new seam call, so the scheduler and the measurements share one seeded sequence; `goostd/quantum` is the Go-shaped API over it.

**Tech Stack:** C23 runtime and compiler, LLVM 23.1.5 (hermetic), Bazel (build of record), Goo for `goostd/quantum` and the demo, bash for probes.

**Spec:** `docs/superpowers/specs/2026-12-12-hybrid-quantum-replay-design.md` (approved 2026-12-12). Read it with this plan; its section numbers are cited below as "spec 5.4" and so on.

## Global Constraints

- Work on a branch off `origin/main` (`git worktree add --no-track`), never on `main`. Commit only on that branch; push and PR only when the owner says so.
- C23, `-Werror -Wpedantic`. Grammar unchanged: `./scripts/grammar-tripwire.sh` PASS before and after (no task touches `parser.y`).
- New C code adds NO finding to `//tests/probes:findings_probe` (shrink-only per tool, rule and file; a new file is allowed 0). Check each C task with that target before its commit.
- `//tests/probes:assertion_density_probe` must not fall. Raise the count only with REAL invariants (`GOO_ASSERT` on a bound or a state that the code relies on), never a line added to move the number (owner rule, 2026-12-12). Update the baseline with `--update-baseline` in the same commit when the count rises.
- Every new script that a gate runs has a `--self-test` that itself runs as a gate (`probe_teeth_probe`; K failed on this on 2026-12-12). No exemption: `scripts/probe-teeth-baseline.txt` is shrink-only.
- No `pwd -P`, `realpath`, `readlink -f` or `git rev-parse --show-toplevel` in a script that Bazel runs, unless the line carries `# escape-ok: <reason>` and the reason is true (`symlink-escape-lint`).
- Each new gate: a Bazel target (`tests/probes/BUILD`, macro of its family), a control patch in `tools/teeth/<family>/<gate>.patch` that turns it red, a `tools/families.tsv` row, an entry in `//:verify_core` (root `BUILD`), then `./tools/family_parity.sh '<family>' --bazel-only` green. Regenerate the census with `LC_ALL=C ./tools/probe_census.sh > tests/probes/census.txt`, and run `./tools/check_control_patches.sh`.
- One seed controls everything. No randomness source in the sim build that the seed does not control (spec 2, anti-goals).
- Under `--sim` the worker count is fixed: default 8, `--sim-workers=W` with 1 <= W <= 16. It enters the trace header (spec 5.7).
- No Qiskit install, no QPU access, no network (spec 6, Q1). The Qiskit comparison is NOT in this plan.
- Never `pkill -f`; stop only processes you started, by PID.
- Before the branch is done: `make lexer`, `make verify-core` (both halves), and `./tools/family_parity.sh` for every family a task touched.

## Review Focus

1. A `--sim` program that uses a runtime part the sim archive leaves out (the `far` transport): the user expects one `goo: error:` line that names `--sim` and the package, not a raw linker "undefined symbol". Test: Task 3, step 1, case `sim_far_refused`.
2. A program that deadlocks or never ends under `--sim`: the user expects a verdict line and a paste-ready replay command, never a hang. Test: Task 4, step 1, cases `deadlock_seed` and `step_limit_seed`.
3. `quantum.NewCircuit(0)`, `NewCircuit(21)`, a gate on qubit `n`, `CX(q, q)`: the user expects a Go panic with a message that names the bad value, never memory corruption. Test: Task 6, step 1, `TestBadQubitPanics`, and Task 5, step 1, the C refusal cases.
4. Bad flag values: `--seeds=0`, `--seed=abc`, `--sim-workers=17`, `--seed` without `--sim`, `--seeds` with `goo run`: one diagnostic each, exit 1, nothing compiled. Test: Task 3, step 1, cases `flag_*`.
5. A program that prints `os.Args[0]`, or a test that fails (`--- FAIL: Name (0.00s)` prints a duration): two runs of one seed must still print the same bytes. Test: Task 4, step 1, case `argv0_stable`, and Task 2, step 1, `testing_duration_virtual`.

---

## The nondeterminism audit (spec 5.8)

Done while writing this plan, by a search of `src/runtime/*.c` for clocks, environment reads, CPU counts, random calls and address printing. Task 2 applies each decision. The replay gate (Task 8) is the net for anything this table misses.

| Source | Where | Under `--sim` | Decision |
|---|---|---|---|
| Test duration clock | `src/runtime/testing.c:67`, `clock_gettime(CLOCK_MONOTONIC)` directly, printed at `:158` | real time reaches stdout | Route through `goo_platform_time_ns()` (seam): virtual under `--sim`, unchanged otherwise |
| Worker count | `src/runtime/concurrency.c:361` -> `goo_default_thread_count()` (`GOMAXPROCS`, `sysconf`) | host decides the schedule | New seam call `goo_os_fixed_worker_count()`; sim returns the fixed count |
| `qir` package seed | `src/runtime/qir_sim.c`, `getenv("GOO_QIR_SEED")` | second random source | Draw through `goo_os_random_u64()` when the sim archive is linked (keep `GOO_QIR_SEED` for the normal build) |
| `time.Sleep`, `time.Now` | `src/runtime/time_shim.c` -> `goo_platform_sleep_ns`, `goo_platform_wall_time_ns` | already in the seam; virtual in `tests/sim/sim_os.c:444-455` | Keep. Task 8's replay gate covers a fixture that sleeps |
| `os.Args[0]` | runtime copies `argv[0]` | path differs by machine | `goo test --sim` and `goo run --sim` exec the binary with `argv[0]` = its basename |
| `sysconf(_SC_PAGESIZE)` | `concurrency.c` | stack sizing only, never printed | Keep (no output, no ordering effect) |
| `GOO_ARC_POISON`, `GOO_PANIC_ABORT`, `GOO_TEST_WAKE_DELAY_NS` | `runtime.c`, `concurrency.c` | debug switches | Keep; the driver passes the environment through unchanged and the trace header does not depend on them |
| `os.Getenv` | the program reads the process environment | program input that the host decides | Keep. The driver sets only the `GOO_SIM_*` variables in the child, and passes the rest through. A program that reads a host variable (`HOME`, `PATH`) is not replayable on another host. A replay on one host and one environment is exact |
| File input (`os.ReadFile`, `os.Open`) | the program reads files | program input that the host decides | Keep. The bytes of a file are input as the arguments are. A replay needs the same files. The trace does not record them |
| Map iteration order, `%p` | none found in `src/runtime` | — | Task 8 replay fixture iterates a map and prints it; a difference turns the gate red |

---

### Task 1: Move the simulator into `src/runtime/sim/` and ship the sim archive

The simulator becomes a shipped runtime part. `src/` holds what ships (CLAUDE.md invariant), so the sources move. This task changes no behaviour.

**Files:**
- Move (git mv): `tests/sim/sim.h`, `sim_sched.c`, `sim_os.c`, `sim_main.c` -> `src/runtime/sim/`
- Modify: `tests/sim/BUILD` (the libraries become aliases of, or deps on, `//src/runtime/sim:*`), `src/runtime/BUILD` or new `src/runtime/sim/BUILD`, the `Makefile` sim rules (`Makefile:1695-1730`), `tools/bazel_lexer.sh:93`, `scripts/release_package_probe.sh:125`, the release packaging script it checks, `tests/sim/README.md` (paths), every control patch that names a moved path
- Keep in `tests/sim/`: the tests (`sim_sched_test.c`, `sim_entry_test.*`, `sim_invariant_test.c`, `sim_false_deadlock_probe.sh`, `evidence/`)

**Interfaces:**
- Produces: Bazel target `//src/runtime:goo_runtime_sim_archive` -> `libgoo_runtime_sim.a` = the production runtime objects minus `goo_os_posix` and `far_transport`, plus `sim_sched`, `sim_os`, `sim_main` (same set as `Makefile` `SIM_RUNTIME_OBJS` plus `sim_main.o`). `make lexer` installs it at `lib/libgoo_runtime_sim.a` with the same `install_if_differ` rule.

- [ ] **Step 1: Write the failing test.** Extend `scripts/release_package_probe.sh`: the release package must contain `lib/libgoo_runtime_sim.a`, and its victim loop (`:125`) gains that path (removing it must turn the probe red).
- [ ] **Step 2: Run it.** `tools/bazel_local.sh test //tests/probes:release_package_probe` — Expected: FAIL, the archive is missing.
- [ ] **Step 3: Move the sources and add the target.** `git mv` the four files; fix includes (`-Itests/sim` becomes `-Isrc/runtime/sim`); add `goo_runtime_sim_archive`; add the copy line to `tools/bazel_lexer.sh` and the file to the release package.
- [ ] **Step 4: Run.** `make lexer && ls -l lib/libgoo_runtime_sim.a`; `tools/bazel_local.sh test //tests/sim/... //tests/probes:release_package_probe //tests/probes:sim_false_deadlock_selftest --config=hermetic`; `./tools/check_control_patches.sh`; `./tools/family_parity.sh 'unit test binary' --bazel-only`; `./tools/family_parity.sh 'concurrency probe (deterministic sim)' --bazel-only`; `make runtime-seam-probe symlink-escape-lint`. Expected: all PASS, every patch applies.
- [ ] **Step 5: Commit** `refactor(runtime): move the simulator into src/runtime/sim and ship its archive`.

### Task 2: Seam calls for one seed, the trace note, the fixed worker count, and the audit fixes

**Files:**
- Modify: `include/goo_os.h`, `src/runtime/goo_os_posix.c`, `src/runtime/sim/sim_os.c`, `src/runtime/sim/sim.h`, `src/runtime/sim/sim_sched.c`, `src/runtime/sim/sim_main.c`, `src/runtime/concurrency.c:361`, `src/runtime/testing.c:67`, `src/runtime/qir_sim.c`
- Test: `tests/sim/sim_sched_test.c` (new cases T10-T13), `tests/unit/` or the existing default-thread-count `cc_test` (posix half)

**Interfaces:**
- Produces (seam, `include/goo_os.h`):
  - `uint64_t goo_os_random_u64(void);` — posix: SplitMix64 over a C11 `_Atomic uint64_t` counter (`atomic_fetch_add` of the golden gamma `0x9e3779b97f4a7c15`, then the mix), seeded once from `GOO_SEED` (decimal uint64, default 1), so concurrent callers need no lock. sim: `sim_random_u64()`.
  - `void goo_os_trace_note(const char* what, uint64_t a, uint64_t b);` — posix: no-op. sim: `sim_trace_note(what, a, b)`.
  - `int goo_os_fixed_worker_count(void);` — posix: returns 0 ("not fixed"). sim: the value of `GOO_SIM_WORKERS` read by `sim_main.c` (default 8; outside 1..16 is a usage exit 64, as `GOO_SIM_PREEMPT_PPM` is).
- Produces (`src/runtime/sim/sim.h`): `uint64_t sim_random_u64(void);` (the same xorshift64* stream as `sim_random_below`, so each draw is a step in the scheduling sequence), `void sim_trace_note(const char* what, uint64_t a, uint64_t b);` (one trace record), `uint64_t sim_trace_hash(void);`.
- Trace header gains ` workers=<n> hash=<16 lowercase hex>`. The hash is FNV-1a 64 over the 40 bytes of EVERY record at the moment it is recorded (not over the ring), so it covers records that the ring later drops.
- `concurrency.c:361`: `int fixed = goo_os_fixed_worker_count(); goo_scheduler_init(fixed > 0 ? fixed : goo_default_thread_count());`

- [ ] **Step 1: Write the failing tests** in `tests/sim/sim_sched_test.c`:
  - `T10_random_u64_replays`: two `sim_init` runs with seed 7 give the same first 1,000 `sim_random_u64()` values; seed 8 differs in at least one.
  - `T11_hash_covers_dropped_records`: record `SIM_TRACE_ENTRIES + 10` notes; change only note 0 (`a` = 1 instead of 0) in a second run; the two `sim_trace_hash()` values differ although the ring contents are equal.
  - `T12_header_names_workers_and_hash`: the header line contains ` workers=8 ` and ` hash=` followed by 16 hex digits.
  - `T13_fixed_workers_ignores_gomaxprocs`: with `GOMAXPROCS=3` and `GOO_SIM_WORKERS` unset, `goo_os_fixed_worker_count()` returns 8.
  - `testing_duration_virtual` (in `sim_entry_test.sh`): a failing `goo test` package run twice on the sim archive with one seed prints byte-identical stdout, including the `--- FAIL: Name (…s)` line.
  - posix: `goo_os_fixed_worker_count()` returns 0; `goo_os_random_u64()` with `GOO_SEED=7` gives the same first value in two processes.
- [ ] **Step 2: Run.** `tools/bazel_local.sh test //tests/sim:sim_sched_test //tests/sim:sim_entry_test` — Expected: FAIL (functions undefined).
- [ ] **Step 3: Implement** the seam calls, the hash, the header fields, the worker-count read in `sim_main.c`, `concurrency.c:361`, `testing.c` through `goo_platform_time_ns()`, and `qir_sim.c` drawing through `goo_os_random_u64()` when built into the sim archive (`GOO_SIM_BUILD`; keep `GOO_QIR_SEED` otherwise). Update every parser of the trace header (`scripts/sim_probe.sh`, `tests/sim/sim_entry_test.sh`) if one reads fields by position.
- [ ] **Step 4: Run.** The Step 2 targets, then `//tests/sim/... //tests/probes:findings_probe //tests/probes:assertion_density_probe --config=hermetic`, `bash scripts/sim_probe.sh --self-test`, `make runtime-seam-probe`. Expected: PASS.
- [ ] **Step 5: Commit** `feat(runtime): one seeded random stream, a trace note and a fixed worker count in the seam`.

### Task 3: `--sim` on the command line, and the link

**Files:**
- Modify: `src/compiler/goo.c` (`parse_arguments`, the `CompilerOptions` struct, `print_usage`, the run path at `:1830-1870`), `include/codegen.h` (field), `src/codegen/codegen.c` (`goo_runtime_archive_path` at `:1950`, the link at `:2127` and `:2203`, the `main` lookup at `:692`)
- Test: `tests/cli/cli_test.sh` (the CLI discipline suite), new fixtures under `tests/sim_cli/`

**Interfaces:**
- Consumes: `lib/libgoo_runtime_sim.a` (Task 1); `GOO_SIM_SEED`, `GOO_SIM_TRACE_DIR`, `GOO_SIM_WORKERS` read by `sim_main.c` (Task 2).
- Produces (`CompilerOptions`): `bool sim; uint64_t sim_seed; bool sim_seed_set; uint64_t sim_seeds; uint64_t sim_first_seed; char* sim_trace_dir; int sim_workers;`
- Produces (`CodeGenerator`): `int sim_link;` — 1 selects the sim archive and renames the module's `main` to `goo_sim_program_main` before the object is written. With 0, the IR is byte-identical to today's.
- Produces (`codegen.c`): `static const char* goo_archive_path(const char* env_name, const char* file_name);` with the existing search order (`$env`, `<exe>/../lib/<file>`, the repository root, `lib/<file>`); `goo_runtime_archive_path()` = `goo_archive_path("GOO_RUNTIME", "libgoo_runtime.a")`; the sim path = `goo_archive_path("GOO_RUNTIME_SIM", "libgoo_runtime_sim.a")`.
- Flags: `--sim`; `--seed=<uint64>` (default 1); `--seeds=<N>` (`goo test` only, 1..1,000,000); `--first-seed=<K>` (`goo test` only, default 1); `--trace-dir=<D>` (default `./goo-sim-traces`, created if missing, shorter than 256 bytes); `--sim-workers=<W>` (1..16, default 8). Each of `--seed`, `--seeds`, `--first-seed`, `--trace-dir`, `--sim-workers` without `--sim` is an error that names `--sim`.
- `goo run --sim`: one run with `GOO_SIM_SEED`, `GOO_SIM_TRACE_DIR`, `GOO_SIM_WORKERS` set and `argv[0]` = the binary's basename; goo's exit code = the program's verdict code (the `sim_verdict` values, 0 for pass). On a non-pass, ONE stderr line after the program's output: `goo: sim: seed <s> ended <verdict>; replay: goo run --sim --seed=<s> --sim-workers=<w> <file>`.

- [ ] **Step 1: Write the failing tests** in `tests/cli/cli_test.sh`:
  - `sim_run_pass`: `goo run --sim --seed=3 tests/sim_cli/chan_fanin.goo` exits 0 and prints the same stdout as `goo run` of the same file; `goo-sim-traces/3.trace` exists and its header has `seed=3` and `workers=8`.
  - `sim_run_replays`: two such runs give byte-identical traces (`cmp`).
  - `sim_build_binary`: `goo build --sim -o X tests/sim_cli/chan_fanin.goo`, then `GOO_SIM_SEED=3 GOO_SIM_TRACE_DIR=D GOO_SIM_WORKERS=8 ./X` gives the same trace as `sim_run_pass` (spec 5.1).
  - `sim_ir_unchanged`: `--emit-llvm` with and without `--sim` differ ONLY in the name `main` -> `goo_sim_program_main` (a `sed` of that one name makes them equal).
  - `sim_far_refused`: a program that imports `far` with `--sim` exits 1 with one line `goo: error: --sim: package far is not available under the simulator` and no linker output.
  - `flag_seeds_zero`, `flag_seed_not_number`, `flag_workers_17`, `flag_seed_without_sim`, `flag_seeds_with_run`: each exits 1 with one `goo: error:` line that names the flag.
  - `sim_deadlock_verdict`: `tests/sim_cli/deadlock.goo` (main receives on a channel nobody sends on) exits 2 or 10 (the deadlock verdicts) and its stderr has the `replay:` line.
- [ ] **Step 2: Run.** `make test` — Expected: the new cases FAIL.
- [ ] **Step 3: Implement** the flags, `goo_archive_path`, `sim_link`, the rename (an `LLVMSetValueName` on the `main` function, or an alias; spec 5.2 leaves this choice to you, under the `sim_ir_unchanged` test), and the run path. Check the link order: `crt1.o` needs `main`, which only `sim_main.o` inside the archive defines; if the linker does not pull it, link `sim_main.o` as a separate object shipped next to the archive. Refuse `far` at the import, before codegen.
- [ ] **Step 4: Run.** `make lexer && make test`; `tools/bazel_local.sh test //tests/probes:diag_format_probe //tests/probes:diagnostics_drift_probe //tests/probes:findings_probe //tests/probes:assertion_density_probe //tests/probes:exit_code_probe --config=hermetic`; `./tools/compiler_differential.sh` per CLAUDE.md. Expected: PASS. Add each new diagnostic string to `catalogue/diagnostics.tsv`.
- [ ] **Step 5: Commit** `feat(cli): run and build a program on the deterministic simulator with --sim`.

### Task 4: `goo test --sim --seeds N`

**Files:**
- Create: `src/compiler/sim_driver.c`, `include/sim_driver.h`
- Modify: `src/compiler/goo.c` (the `GOO_MODE_TEST` path), `src/compiler/BUILD`, `Makefile` (`GOO_OBJS`)
- Test: `tests/cli/cli_test.sh`, fixtures `tests/sim_cli/pkg_pass/`, `tests/sim_cli/pkg_order/`, `tests/sim_cli/pkg_args/`

**Interfaces:**
- Consumes: the test binary that `goo test` already builds, linked with `sim_link = 1` (Task 3).
- Produces: `typedef struct { uint64_t seeds; uint64_t first_seed; const char* trace_dir; int workers; const char* replay_hint_dir; } SimDriverOptions;` and `int sim_driver_run_seeds(const char* binary, const SimDriverOptions* opt);` — returns goo's exit code.
- Behaviour: one process per seed, fork/execv (no shell), `argv[0]` = the basename, exit status read with no pipe. Each non-pass seed runs a second time; its trace must be byte-identical and its exit code equal, else the verdict is `replay-mismatch`. Verdict names are the existing labels of `scripts/sim_probe.sh` (`pass`, `runtime-deadlock-abort`, `deadlock`, `invariant`, `step-limit`, `time-limit`, `replay-mismatch`, `limit-threads`, `program-exit`, `crash-<n>`).
- Output: one line per NON-pass seed, `sim: seed <s> <verdict>`, then `      replay: goo test --sim --seeds=1 --first-seed=<s> --sim-workers=<w> <dir>`; at the end one line `sim: <N> seeds: <count> pass[, <count> <verdict>...]` in the order of the verdict list above. Exit 0 when every seed passes, 1 when any seed fails, 14 when any seed reads `replay-mismatch`, 2 on a driver failure. A passing run prints the package's usual `ok` only once, after the summary.

- [ ] **Step 1: Write the failing tests** in `tests/cli/cli_test.sh`:
  - `test_sim_all_pass`: `goo test --sim --seeds=50 tests/sim_cli/pkg_pass` exits 0, prints `sim: 50 seeds: 50 pass` and `ok`.
  - `test_sim_order_bug`: `tests/sim_cli/pkg_order` has a test that fails only when two goroutines' channel sends arrive in one order. `--seeds=200` exits 1, prints at least one `replay:` line, and running that exact replay line exits 1 with the same seed in its output.
  - `deadlock_seed`: a test that deadlocks on some seeds prints `runtime-deadlock-abort` or `deadlock` for those seeds and does not hang (the Bazel test timeout is the hang detector).
  - `step_limit_seed`: a test that loops on a channel forever ends with `step-limit`.
  - `argv0_stable`: `tests/sim_cli/pkg_args` prints `os.Args[0]`; the stdout of seed 5 is identical when the test binary is built in two different directories.
- [ ] **Step 2: Run.** `make test` — Expected: FAIL.
- [ ] **Step 3: Implement** `sim_driver.c` and wire it into the `--sim` test path.
- [ ] **Step 4: Run.** `make lexer && make test`; `tools/bazel_local.sh test //tests/probes:goo_test_probe //tests/probes:findings_probe //tests/probes:assertion_density_probe --config=hermetic`. Expected: PASS.
- [ ] **Step 5: Commit** `feat(test): run a package's tests over many simulator seeds and replay each failure`.

### Task 5: The `qsim` state-vector kernel and its shim

**Files:**
- Create: `src/runtime/qsim.c`, `include/qsim.h`, `tests/unit/qsim_test.c` (a `cc_test` in `//:verify_core`)
- Modify: `src/runtime/BUILD` (add `qsim` to both archives), `src/types/shim_signatures.c` (rows), `include/shim_signatures.h` (one params array if needed), `src/codegen/runtime_integration.c` (declarations, as `goo_math_sqrt` at `:446`), `src/codegen/call_codegen.c` (dispatch, as `math.Sqrt` at `:2107`), and `math.Sin`, `math.Cos` rows and bodies (`goo_math_sin`, `goo_math_cos` in `src/runtime/runtime.c`)

**Interfaces:**
- Consumes: `goo_os_random_u64()`, `goo_os_trace_note()` (Task 2); `goo_yield()` (`src/runtime/concurrency.c:416`); `goo_panic`.
- Produces (C, `include/qsim.h`), all `int64_t` because the shim table passes Goo `int` as `SHIM_PARAM_INT64`:
  - `int64_t goo_qsim_new(int64_t nqubits);` — returns a handle >= 1. `GOO_QSIM_MAX_QUBITS` = 20, `GOO_QSIM_MAX_HANDLES` = 64; a full table or `nqubits` outside 1..20 is `goo_panic` with the value in the message. State = `2^n` amplitudes as pairs of `double` (re, im), heap-allocated, |0…0>. The handle table is guarded by a `goo_mutex_t` from the seam.
  - `void goo_qsim_free(int64_t h);`
  - `void goo_qsim_gate(int64_t h, int64_t op, int64_t a, int64_t b, double theta);` — op codes: 0 H, 1 X, 2 Y, 3 Z, 4 S, 5 RX, 6 RY, 7 RZ, 8 CX (a = control, b = target), 9 CZ, 10 SDG (S†, for the Y-basis change). Matrices as Qiskit defines them (`RX(θ) = exp(-iθX/2)`, and so on). A bad handle, op, qubit, or `a == b` for ops 8-9 is `goo_panic`.
  - `int64_t goo_qsim_sample(int64_t h, int64_t shots);` — `goo_yield()` first; builds the cumulative probabilities over basis index ascending; for each shot draws `u = (goo_os_random_u64() >> 11) * 0x1.0p-53` and takes the first index whose cumulative value exceeds `u` (clamp to the last index); keeps the histogram sorted by basis index; calls `goo_os_trace_note("qsim.sample", <draws made before this call>, <FNV-1a 64 of the (index, count) pairs>)`; `goo_yield()` last; returns the number of distinct outcomes. `shots` outside 1..10,000,000 is `goo_panic`.
  - `int64_t goo_qsim_outcome(int64_t h, int64_t i);`, `int64_t goo_qsim_count(int64_t h, int64_t i);` — the i-th entry of the last histogram.
  - `double goo_qsim_prob(int64_t h, int64_t basis);` — the exact probability, no draw.
  - The goal G5 hook (spec 5.4): every shot is drawn in ONE static function, `static void qsim_sample_into(const qsim_state_t* st, int64_t shots, qsim_hist_t* out)`. Replay of recorded QPU shots later replaces the source inside this function only. No other function in `qsim.c` calls `goo_os_random_u64()`.
- Produces (shim package `qsim`, not documented for users): `New(int) int`, `Free(int)`, `Gate(int, int, int, int, float64)`, `Sample(int, int) int`, `Outcome(int, int) int`, `Count(int, int) int`, `Prob(int, int) float64`. Every row is `non_retaining = 1` (scalars only; say so in the row comment). Also `math.Sin(float64) float64` and `math.Cos(float64) float64`. No `math.Pi`: a constant does not fit the table; the demo declares its own.
- Bit order: qubit 0 is the least significant bit of the basis index (Qiskit's convention).

- [ ] **Step 1: Write the failing tests** in `tests/unit/qsim_test.c`:
  - `bell_exact`: H(0), CX(0,1) on 2 qubits: `prob(0) = prob(3) = 0.5` and `prob(1) = prob(2) = 0` within 1e-12.
  - `rotations_match_closed_form`: RY(θ) on 1 qubit for θ in {0.1, 1.0, 2.5}: `prob(1) = sin²(θ/2)` within 1e-12; RX likewise; RZ leaves probabilities unchanged and `H RZ(θ) H` gives `prob(1) = sin²(θ/2)`.
  - `ghz_20_qubits`: H(0) then CX(i, i+1) for i in 0..18: `prob(0) = prob(2^20 - 1) = 0.5`.
  - `sample_is_seeded`: with the posix stream seeded by `GOO_SEED=7`, two fresh processes give the same Bell histogram for 1,000 shots; `GOO_SEED=8` gives a different one; the counts of 0 and 3 sum to 1,000 and each is within 1000·0.5 ± 4·√250.
  - `refusals`: `new(0)`, `new(21)`, a gate on qubit 2 of a 2-qubit state, `CX(1,1)`, op 11, `sample(h, 0)`: each panics (run each in a forked child and require the panic exit and the value in the message).
- [ ] **Step 2: Run.** `tools/bazel_local.sh test //tests/unit:qsim_test` — Expected: FAIL (undefined).
- [ ] **Step 3: Implement** the kernel, the shim rows, the declarations and the dispatch. Put `GOO_ASSERT`s only on real invariants (a handle in range after the lookup, the probability sum within 1e-9 of 1 after each gate in a debug build, an index below `2^n`).
- [ ] **Step 4: Run.** The Step 2 target plus `//tests/probes:findings_probe //tests/probes:assertion_density_probe //tests/probes:stdlib_api_ratchet //tests/probes:stdlib_smoke_coverage`, `bash scripts/check_stdlib_coverage.sh`. Expected: PASS. A new finding is fixed in the code, never suppressed.
- [ ] **Step 5: Commit** `feat(runtime): a seeded state-vector simulator for up to 20 qubits`.

### Task 6: `goostd/quantum`

**Files:**
- Create: `goostd/quantum/quantum.go`, `goostd/quantum/quantum_test.goo`
- Modify: wherever `goostd/rand` is registered (`goostd/BUILD`, the release package's goostd list, any probe list that enumerates goostd packages); mirror `rand` in each

**Interfaces:**
- Consumes: the `qsim` shim (Task 5).
- Produces (Go syntax, Goo-authored):
  - `type Circuit struct` (unexported fields: qubit count, an op list) and `func NewCircuit(n int) *Circuit`
  - methods `H(q int)`, `X(q int)`, `Y(q int)`, `Z(q int)`, `S(q int)`, `RX(q int, theta float64)`, `RY(q int, theta float64)`, `RZ(q int, theta float64)`, `CX(ctrl, tgt int)`, `CZ(a, b int)`, `NumQubits() int`
  - `func Run(c *Circuit, shots int) map[string]int` — measures every qubit; keys are bitstrings with qubit n-1 first (Qiskit order); builds a fresh `qsim` state, applies the ops, samples, frees the handle
  - `type Term struct { Coeff float64; Paulis string }` — `Paulis` has one letter of `I`, `X`, `Y`, `Z` per qubit, qubit n-1 first
  - `func Expectation(c *Circuit, h []Term, shots int) float64` — for each term, a copy of the circuit plus the basis change (`H` for X; op 10 `SDG` then `H` for Y), then `Run`, then the parity average; the sum of `Coeff` times each average
  - `func ExactExpectation(c *Circuit, h []Term) float64` — the same through `qsim.Prob`, with no draw
- Every argument is checked in Goo first, with a panic message that names the value: `quantum: qubit 5 out of range [0,4)`, `quantum: NewCircuit(21): at most 20 qubits`, `quantum: CX(1, 1): control and target are the same qubit`, `quantum: Run: shots 0, want at least 1`, `quantum: term "ZZZ" has 3 letters, circuit has 2 qubits`.
- The state is never shared between goroutines: each `Run` makes and frees its own handle, so goroutines can call `Run` at the same time.

- [ ] **Step 1: Write the failing tests** in `goostd/quantum/quantum_test.goo`:
  - `TestBellCounts`: `Run` of the Bell circuit with 2,000 shots has only the keys `"00"` and `"11"`, and they sum to 2,000.
  - `TestBitOrder`: `X(0)` on 3 qubits gives the single key `"001"`.
  - `TestExactExpectationZ`: `ExactExpectation` of `RY(0, θ)` with `{1, "Z"}` equals `cos(θ)` within 1e-12 for θ in {0, 0.7, 3.0}.
  - `TestExpectationNearExact`: `Expectation` with 20,000 shots is within 0.03 of `ExactExpectation` for a 2-qubit circuit and a 3-term Hamiltonian.
  - `TestBadQubitPanics`, `TestTooManyQubitsPanics`, `TestSameQubitPanics`, `TestZeroShotsPanics`, `TestTermLengthPanics`: each uses `defer` and a recover-free check that the panic message contains the value. If Goo has no way to observe a panic inside a test, run each case as a separate program in Task 8's kernel gate and assert its stderr instead (Goo rejects `recover()` by design).
- [ ] **Step 2: Run.** `bin/goo test goostd/quantum` — Expected: FAIL.
- [ ] **Step 3: Implement** `quantum.go`.
- [ ] **Step 4: Run.** `bin/goo test goostd/quantum`, then `bin/goo test --sim --seeds=20 goostd/quantum`. Expected: `ok` both times; the second prints `sim: 20 seeds: 20 pass`.
- [ ] **Step 5: Commit** `feat(goostd): a quantum package with a Qiskit-shaped circuit API`.

### Task 7: The demo, a parallel VQE for H₂

**Files:**
- Create: `demos/hybrid_replay/vqe_h2.goo`, `demos/hybrid_replay/README.md`, `demos/hybrid_replay/run_demo.sh`

**Interfaces:**
- Consumes: `quantum` (Task 6), `goo run --sim` (Task 3).
- The Hamiltonian (Claude's call: the standard 2-qubit tapered form of H₂ in STO-3G at 0.735 Å, not the 4-qubit Jordan-Wigner form; the spec said "for example 4 qubits", and 2 qubits keep the demo small): `Term`s `{-1.052373245772859, "II"}`, `{0.39793742484318045, "IZ"}`, `{-0.39793742484318045, "ZI"}`, `{-0.01128010425623538, "ZZ"}`, `{0.18093119978423156, "XX"}`. Do NOT trust these numbers from this plan alone: Task 8's kernel gate computes the smallest eigenvalue of this 4x4 matrix numerically and checks the demo's exact optimum against it.
- The ansatz: one parameter θ, `X(0); RY(1, θ); CX(1, 0)`. Its exact minimum over θ must equal the smallest eigenvalue within 1e-6 (Task 8 checks).
- The optimiser: 30 rounds. Each round, 8 goroutines evaluate θ = centre + step·k for k in -4..3 with `Expectation` at 500 shots, and send `(θ, energy)` on one channel. The optimiser takes the FIRST 4 results that arrive, moves the centre to the best of those 4, and halves the step every 10 rounds. Taking the first arrivals makes the answer depend on the schedule as well as the shot noise (spec 6).
- Output: one line, `final θ=<%.6f> energy=<%.6f>`, and nothing else on stdout.
- `run_demo.sh <seeds>`: runs `goo run --sim --seed=s` for s in 1..seeds, prints the spread (min, max, mean of the energy), the worst seed, then replays the worst seed twice and `cmp`s the two traces and the two outputs. It exits 0 only when both replays are identical.

- [ ] **Step 1: Write the demo and the script.** (The demo is the test subject; Task 8 gates it.)
- [ ] **Step 2: Run** `demos/hybrid_replay/run_demo.sh 100`. Expected: exit 0, a spread with max > min, both replays identical.
- [ ] **Step 3: Commit** `feat(demos): a parallel VQE for H2 that replays from one seed`.

### Task 8: The gates of spec section 7

**Files:**
- Create: `scripts/sim_quantum_probe.sh` (modes `replay`, `seed`, `schedule`, `machine`, `kernel`, and `--self-test`), fixture `tests/sim_quantum/replay_mix.goo` (goroutines, a channel, a mutex, a `time.Sleep`, a map that it ranges over and prints, and a `quantum.Run`)
- Modify: `tests/probes/BUILD`, `tools/families.tsv`, root `BUILD` (`//:verify_core`), `tests/probes/census.txt`
- Create: control patches `tools/teeth/<family>/sim-quantum-replay-probe.patch`, `-seed-probe`, `-schedule-probe`, `-machine-probe`, `-kernel-probe`, and `tools/teeth/self-test/sim-quantum-selftest.patch`

**Interfaces:**
- Consumes: everything above. The script takes the compiler through `GOO_COMPILER` as other script probes do, and builds each binary once in a scratch directory.
- Gates and their controls (each control must turn ITS gate red and leave the other gates green under `family_parity`):

| Gate (Bazel target) | Passes when | Control patch |
|---|---|---|
| `sim_quantum_replay_probe` | for seeds 1..64 of `replay_mix.goo` and of the demo, two runs give byte-identical traces (header hash included), stdout and exit code | `qsim.c` mixes `goo_platform_wall_time_ns()` into one draw |
| `sim_quantum_seed_probe` | seeds 1..16 of the demo give at least 2 different outputs, AND the `qsim.sample` trace notes differ between seed 1 and seed 2 | `goo_os_random_u64()` in the sim returns a constant |
| `sim_quantum_schedule_probe` | over seeds 1..64 of `tests/sim_quantum/order.goo` (8 goroutines send their index once, quantum calls between), the arrival order takes at least 2 values | remove the two `goo_yield()` calls from `goo_qsim_sample`. If the gate stays green under that control, the yields are not what reorders the goroutines: stop and report, and the demo's README must then say that the spread is shot noise and schedule order from channel operations only |
| `sim_quantum_machine_probe` | one seed of the demo under `GOMAXPROCS=1`, `GOMAXPROCS=16` and `taskset -c 0` gives byte-identical traces | the sim's `goo_os_fixed_worker_count()` returns 0, so the host count leaks back |
| `sim_quantum_kernel_probe` | the demo's exact optimum (`ExactExpectation` scanned over θ in steps of 1e-4, then refined) equals the smallest eigenvalue of the Hamiltonian matrix (computed in the script's helper by `python3 -I` with no third-party module, a 4x4 Jacobi rotation) within 1e-6; and each Task 6 panic case, when it cannot run in-test, prints its message | change the `RY` matrix sign in `qsim.c` |
| whole-run hash (part of `sim_quantum_selftest`) | a run whose ring overflows, with one early record changed, gives a different header hash | the hash covers only the ring |

- `--self-test` feeds each mode canned traces and canned outputs (no compiler, no machine state, per the 2026-12-12 K lesson): a matching pair must pass, a pair that differs in one byte (or in the header hash only) must fail, with exact exit codes and messages.

- [ ] **Step 1: Write `--self-test` first** and its target `sim_quantum_selftest`; run it; it fails because the modes do not exist.
- [ ] **Step 2: Implement the modes.** Run each target: `tools/bazel_local.sh test //tests/probes:sim_quantum_replay_probe … --config=hermetic`. Expected: PASS.
- [ ] **Step 3: Write the control patches**, fill the `families.tsv` rows, add the targets to `//:verify_core`, regenerate the census, run `./tools/family_parity.sh '<family>' --bazel-only` for each family touched, `./tools/check_control_patches.sh`, `//tests/probes:probe_teeth_probe`, `make symlink-escape-lint`. Expected: all green, each control red on its own gate only.
- [ ] **Step 4: Commit** `test(sim): gate replay, the one seed, the schedule, the machine and the kernel`.

### Task 9: Documentation and the full gate run

**Files:**
- Modify: `CLAUDE.md` (a section "`--sim`: deterministic simulation" after "`goo test`", with the flags, the verdicts, the fixed worker count, what is not explored, and the gates), `src/runtime/sim/README.md` (moved from `tests/sim/`, paths updated), `goostd/quantum` package comment, `demos/hybrid_replay/README.md` (every claim names its gate; the Qiskit comparison is absent, marked "not measured, needs the owner's approval to install Qiskit")

- [ ] **Step 1: Write the docs.** Every claim maps to a gate (Rule 0). State the non-goals plainly: no data races on plain memory, no `far`, no QPU.
- [ ] **Step 2: Run** `make lexer`, `make verify-core` (both halves, `NOCACHE=1` for the Bazel half once), and `tools/bazel_local.sh test //tests/probes:doc_claims_probe` if it exists for CLAUDE.md. Expected: both halves exit 0.
- [ ] **Step 3: Commit** `docs: record --sim, the quantum package and the replay demo`.
