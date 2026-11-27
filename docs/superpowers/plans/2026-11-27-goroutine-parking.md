# Goroutine Parking Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A goroutine that waits on a channel, a `sync.Mutex`, a `sync.WaitGroup` or a timer holds no OS thread, and a goroutine in a foreign blocking call gives its run slot to another thread, so GOMAXPROCS limits running goroutines only.

**Architecture:** One waiter node and one wait queue for every wait site. A goroutine parks with `swapcontext`, and its WORKER unlocks the wait-list lock after the context is saved (the deferred unlock). A woken goroutine leaves the blocked set and joins the ready queue in one scheduler-mutex section. A timer thread serves `time.Sleep`, `time.After` and the select poll. Run tokens and spare threads serve foreign blocking calls.

**Tech Stack:** C23, `ucontext`, the OS seam `include/goo_os.h` (POSIX side `src/runtime/goo_os_posix.c`, simulator side `tests/sim/sim_os.c`), SPIN 6.5.2 (Promela), GNU Make, bash probes, ThreadSanitizer (clang).

**Spec:** `docs/superpowers/specs/2026-11-25-goroutine-parking-design.md`. Section 9 holds the user decisions of 2026-11-25. They are binding. The executor reads the spec section that each task names.

**Base:** worktree `.claude/worktrees/sched-park`, branch `feat/goroutine-parking`, HEAD `cded159c` (level with `origin/main` `7a81b49a`). The simulator merged in PR #347, so appendix step 2 is done.

---

## The two phases

**Phase A (Tasks A1 to A5) changes NO file under `src/runtime/` and NO file under `include/`.** It holds the SPIN model (appendix step 3), a simulator primitive that Phase B needs, and the new gates with their self-tests (appendix step 4). Each new gate is RED on the unchanged runtime. Phase A can start now.

Proof of the rule, at the end of each Phase A task:

```bash
git diff --name-only cded159c..HEAD -- src/runtime include
```

Expected: no output.

**Phase B (Tasks B1 to B10) holds every C change in the runtime** (appendix steps 5 to 10).

**PRECONDITION OF PHASE B.** Branch `fix/goroutine-stack-guard` (security audit Task 5.1, guard pages on goroutine stacks) must be merged to `origin/main` first. That branch changes the stack allocation and the reap path in `src/runtime/concurrency.c`. Task B1 merges `origin/main` into this branch. No Phase B task starts before B1 is done. Guard pages are NOT in this plan (spec risk 8 moved to that branch).

---

## Global Constraints

Each task includes these constraints. Values are verbatim from the spec or from the repo.

- C23. CFLAGS carry `-Werror -Wpedantic`. `make lexer` must exit 0 with no diagnostic. CI builds with `make CC=gcc-14` and also runs clang 18.1.3. This machine has gcc 16 and clang 23, so a host pass is weak evidence (clang 18 warns more, for example `-Wnewline-eof`).
- Every `swapcontext`, `setcontext`, `getcontext` and `makecontext` call carries the `#ifdef __clang__` / `-Wdeprecated-declarations` pragma pair (spec 3.4).
- Every new OS call goes through `include/goo_os.h` (spec 4f). `concurrency.c`, `channels.c` and `sync.c` contain no `pthread_`, `_Thread_local`, `thread_local` or `__thread` token (`runtime-seam-probe`). Every new `pthread_*` call (only in `goo_os_posix.c`) checks its return (`pthread-return-probe`).
- Lock order: wait-list lock (channel mutex, `WaitGroup` mutex, the internal lock of a `sync.Mutex`), then timer lock, then scheduler mutex (spec 4.0). A thread that holds the scheduler mutex takes no other lock. The simulator enforces this rule as the `lock-order` invariant.
- The `#ifdef GOO_PLATFORM_UNIX` guards around waits stay. Off UNIX the runtime has no goroutines (spec 4b).
- The blocked set holds list waits only: the five channel loops, the nil channel, `sync.Mutex.Lock`, `sync.WaitGroup.Wait`. Never count a sleeper, a foreign blocking call, a select under S1, or a thread waiter (main included) (spec 4d).
- The abort condition text does not change: `num_goroutines > 0 && blocked_goroutines == num_goroutines && ready_queue == NULL`. Ruling 3 stays: the poll decides and aborts with the scheduler mutex held. The main instant check stays (spec 4d).
- Decision 5: main that blocks while every goroutine is parked stays UNREPORTED. No gate may expect an abort for that shape.
- Channel wakes stay broadcasts (Ruling 1). Only `sync.Mutex` wakes one waiter, in FIFO order (spec 4b, "sync.Mutex").
- Exact messages: `fatal error: all goroutines are asleep - deadlock!` (exit 2), `fatal error: runtime: too many goroutines in blocking calls` (exit 2), `sync: unlock of unlocked mutex`, `sync: negative WaitGroup counter`, `send on closed channel`.
- Constants: `GOO_GOROUTINE_STACK_SIZE` stays 64 KB. `GOO_MAX_OS_THREADS` stays 16 and stays the clamp on GOMAXPROCS. New: `GOO_MAX_THREADS` = 144, `GOO_SPARE_IDLE_NS` = 100 ms (100000000). The select poll interval stays 200000 ns.
- No kill switch. There is no `GOO_PARK=0` (spec 8.2).
- Out of scope: select S2, wake-one on channels, main as a goroutine, preemption, growable stacks, guard pages, Windows parking, the `time.After` channel leak, a network poller.
- In Goo, `print` and `println` write to stdout. Fixtures use `fmt.Println`. A judge reads stdout and stderr as separate files and never depends on the stream that `println` uses.
- A timeout (exit 124) is FAIL, never PASS. A SPIN run that the runner calls INCONCLUSIVE (exit 2) is FAIL.
- Gate wiring. A gate enters `VERIFY_ALL_DEPS` together with its `-selftest` target, in ONE commit, with these edits in the same commit:
  - `tools/parity-gate-count.txt` increases by the number of new `VERIFY_ALL_DEPS` entries (2 for a gate and its self-test).
  - `LC_ALL=C ./tools/probe_census.sh > tests/probes/census.txt` (only a `*-probe` name adds a line).
  - `python3 tools/gen_probe_targets.py tests/probes/census.txt > tests/probes/generated.bzl`.
  - Proof: `make census-current-probe targets-current-probe` PASS, and `bash tools/parity_test.sh` PASS.
- **Phase A gates are NOT wired into `VERIFY_ALL_DEPS`.** They are RED by design, and `.githooks/pre-push` runs `make verify-core`. Each Phase A gate gets its Make targets and a Makefile comment `# Not in VERIFY_ALL_DEPS until Task Bn turns it GREEN.` The Phase B task that turns a gate GREEN wires it. Every new `scripts/*.sh` file has a real `--self-test` mechanism from its first commit, because `probe-teeth-probe` (in `verify-core`) scans `scripts/*.sh`.
- A compile in a probe takes the compiler from the Makefile: the recipe passes `CC_PROBE="$(CC)"`, and the script uses `$CC_PROBE` unquoted (it can be two words, `ccache gcc`). Never name a bare `gcc` or `clang` in a script, except where a target is pinned to clang on purpose (TSan, as `obj-header-tsan` does).
- Findings. New code adds no finding above either baseline. MISRA 15.6 (braces on every body), 10.4 (essential types of both operands) and 22.8 to 22.10 (`errno = 0` before, and a test after, an errno-setting call) fail most often.
  - Host: `make findings-probe` PASS (baseline `scripts/findings-baseline.gcc16-tidy23-cppcheck2.22.tsv`).
  - CI toolchain (baseline `scripts/findings-baseline.gcc14-tidy18-cppcheck2.13.tsv`), in the `ci` podman container (image `goolang-build:local`):
    ```bash
    podman start ci
    podman exec ci sh -c 'rm -rf /w && mkdir -p /w'
    git archive HEAD | podman exec -i ci tar -x -C /w
    podman exec -w /w ci sh -c 'PATH=/t/bin:$PATH make CCACHE= CC=gcc-14 LLVM_CONFIG=/usr/bin/llvm-config-18 src/parser/parser.tab.c && PATH=/t/bin:$PATH make CCACHE= CC=gcc-14 LLVM_CONFIG=/usr/bin/llvm-config-18 findings-probe'
    ```
    Expected: `findings-probe: PASS`. `git archive HEAD` reads the COMMIT, so commit first and measure second. If the container lacks a tool, stop and report the missing tool.
  - A new finding is fixed in code. A baseline file is never edited to adopt it.
- Assertion density only goes up. A task that adds C code under `src/` adds real `GOO_ASSERT` checks. Run `bash scripts/assertion_density_probe.sh`. When it passes, run `bash scripts/assertion_density_probe.sh --update-baseline`, then `bash scripts/assertion_density_probe.sh --self-test`, and commit `scripts/assertion-density-baseline.txt` with the code.
- `make verify-core` in this worktree fails at `far-shim-probe` with `Address invalid`. The cause is the socket path length (sun_path is 108 bytes, project memory "worktree path length"). Measure `P=$PWD/build; echo ${#P}` before you call a `far-*` gate red. `scripts/far-probe.sh` puts its sockets under `mktemp -d`, so keep `TMPDIR` shorter than 60 characters when you run `far-world-probe`.
- Commit: `git -c commit.gpgsign=false commit`, conventional subject, imperative mood. The message ends with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`. Stage explicit paths only. Never run `git stash`, `git checkout`, `git reset` or `git rebase`. Do not push. The pre-commit hook runs `make test` (it builds the compiler first, so allow some minutes).

### Standard checks for a Phase B task (SC)

Each Phase B task ends with these checks. A task names the extra gates it needs.

- **SC1, build:** `make lexer` exits 0.
- **SC2, the concurrency net (spec 3.1).** Run under bash or zsh as written (the words are literal, so zsh does not need word splitting):
  ```bash
  mkdir -p build/park-logs
  for t in go-probe default-thread-count-test mt-scheduler-stress yield-stress chan-mt-stress fanin-stress false-deadlock-probe false-deadlock-selftest deadlock-poll-probe deadlock-poll-selftest deadlock-probe deadlock-goroutine-probe select-probe selectsend-reject-probe parallel-select-soak-probe parallel-soak-probe chan-probe chan-elem-probe chan-padded-probe chan-uint-probe goo-test-probe goo-testcase-probe far-transport-test far-transport-asan far-halo-probe far-stencil-r2-probe far-collective-probe far-jacobi-probe obj-header-tsan spin-deadlock-model-probe pthread-return-probe runtime-seam-probe runtime-seam-selftest sim-sched-test sim-entry-test sim-false-deadlock-probe sim-false-deadlock-selftest probe-teeth-probe; do
    if make "$t" > "build/park-logs/$t.log" 2>&1; then echo "PASS $t"; else echo "FAIL $t"; fi
  done
  ```
  Expected: every line starts with `PASS`. Also every gate that an earlier task wired (the task lists them).
- **SC3, golden:** `make test-golden test-golden-o2` PASS.
- **SC4, findings:** host `make findings-probe` PASS, then the CI-toolchain run above PASS.
- **SC5, CI compilers:** in the `ci` container, after the archive copy above:
  ```bash
  podman exec -w /w ci sh -c 'make CCACHE= CC=gcc-14 LLVM_CONFIG=/usr/bin/llvm-config-18 lib/libgoo_runtime.a'
  podman exec -w /w ci sh -c 'rm -rf build/runtime lib/libgoo_runtime.a && make CCACHE= CC=clang-18 LLVM_CONFIG=/usr/bin/llvm-config-18 lib/libgoo_runtime.a'
  ```
  Expected: exit 0 for both commands.
- **SC6, density:** the assertion-density steps in the Global Constraints.

## Review Focus

These inputs are the most likely to hurt a user, and no spec gate names them. Each one has a test in the task that owns the code.

1. `close` on a channel while goroutines are parked on it: every parked receiver returns with the closed result, and no receiver stays parked. Test: shape `close-race` in Task A5, GREEN from Task B2.
2. `sync.Mutex` unlocked by a goroutine that did not lock it, or by main, which Go permits (G6). A double unlock still panics with `sync: unlock of unlocked mutex`. Test: shape `mutex-chain` in Task A5 and the `mutex-cross` rows in Task B4.
3. `time.Sleep(0)`, a negative duration, and a select with a timeout and no ready case at GOMAXPROCS=1: each returns, and the select returns -1 after its deadline. Test: Task B5, `park_timer_test` rows.
4. Process exit while a goroutine sleeps on a timer or waits in a foreign call: the process ends at once with main's status. Test: Task B5 (`exit-while-sleeping`) and Task B8 (`readline-gomaxprocs1`).
5. `os.ReadLine` inside a goroutine at EOF and at a read error: every return path calls `goo_sched_exit_blocking`, and `readline-probe` output does not change. Test: Task B8.

---

# PHASE A — model and gates. No file under `src/runtime/` or `include/` changes.

### Task A1: The SPIN model `FIX=2` (parking with a token pool)

**Design section:** 4d ("Changes to `deadlock_detector.pml`"), 6.5. Appendix step 3.

**Invariants to keep (from 4d and 3.2):**
- One model file. `FIX=0` and `FIX=1` behave exactly as before. Their state counts must equal the counts that the unchanged model gives.
- Rulings 1, 2 and 3 of `tests/models/README.md` hold under `FIX=2`.
- `park` is ONE atomic step: the goroutine sets `G_WAITING`, gives its token, and releases `chmx`.
- `wake_all` runs under `schmx`. For each waiter on the list: `counted = 0`, `nblocked--`, `gstate = G_READY`, `readyq++`. `G_SIGNALLED` is not used under `FIX=2`.
- `block_end` keeps `assert(counted[_pid] == 0)`. `SPURIOUS` is refused under `FIX=2`.
- `real_deadlock` keeps its text.

**Files:**
- Modify: `tests/models/deadlock_detector.pml`
- Modify: `tests/models/run_deadlock_model.sh` (accept `FIX` in 0..2)
- Modify: `scripts/spin_deadlock_model_probe.sh` (new rows, one new self-test part)
- Modify: `tests/models/README.md` (new section "`FIX=2` — parking", new rows in "Results")

**Interfaces:**
- Produces: model defines `W` (run tokens, 1..N, REQUIRED under `FIX=2`), `LOST_WAKE`, `EARLY_UNLOCK`, `WAKE_NO_PUSH`, `HOLD_WORKER`. The runner takes them through `MODEL_DEFS`, for example `MODEL_DEFS='-DW=2'`.

**Encoding decisions (the spec leaves the exact encoding to the builder, 8.2):**
- New state, only under `#if FIX == 2`: `byte tokens = W;` and `bit linked[N];`. `counted[]` keeps its `#if FIX` guard, so `FIX=2` reuses it. Everything new sits under `#if FIX == 2`, so the `FIX=1` state vector does not change.
- `#if FIX == 2 && SPURIOUS` gives `#error`. `#if FIX == 2` with no `W`, or with `W < 1` or `W > N`, gives `#error`. A missing define is then a build failure (runner exit 2, INCONCLUSIVE, FAIL), not a silent default.
- Take a token: `atomic { schmx == 0 && ((readyq > 0 && tokens > 0) || prog_exit) -> schmx = 1; readyq--; tokens--; schmx = 0 }` (guard the decrements on `!prog_exit`). The `readyq > 0` guard is what makes `WAKE_NO_PUSH` visible.
- The wait under `FIX=2`, in `do_send` and `do_recv`, with `chmx` held: `linked[_pid] = 1; wcv[_pid] = cv;` then `block_begin()`, then `park`, then wait for `gstate[_pid] == G_READY || prog_exit`, then take a token, then `lock(chmx)`, then `block_end()`, then `gstate[_pid] = G_RUNNING`.
- `wake_all(cv)` under `FIX=2`: a `d_step` under `schmx` over every `i` with `linked[i] && wcv[i] == cv`. It sets `parked_at_wake = (gstate[i] == G_WAITING)` and asserts `parked_at_wake` (a named `bit`, so pan prints `assertion violated parked_at_wake`). Then `linked[i] = 0`, the `counted` and `nblocked` updates, `gstate[i] = G_READY`, `readyq++`.
- Exit under `FIX=2`: `nlive--` and `tokens++` in one `schmx` section.
- **Main under `FIX=2 && DETECTOR == 0`** is ONE blocking guard: `atomic { schmx == 0 && nlive == 0 && readyq == 0 -> skip }`. Reason: a polling main never stops, so a stuck program is a cycle and never an invalid end state. A blocking main turns a stuck program into `invalid end state`. Under `DETECTOR == 1`, main polls as today.
- Mutants, each ONE change under `FIX=2`:
  - `LOST_WAKE`: after the predicate check, `unlock(chmx); lock(chmx);`, then link and park. Needs `W=2`: at `W=1` the waker cannot run in the gap, because the waiter still holds the only token.
  - `EARLY_UNLOCK`: `unlock(chmx)` is a separate step before the atomic `G_WAITING` and token return. Needs `W=2` for the same reason.
  - `WAKE_NO_PUSH`: `wake_all` omits `readyq++`.
  - `HOLD_WORKER`: `park` does not give the token back, and the resume does not take one.

- [ ] **Step 1: Record the reference counts on the UNCHANGED model.**

  Run: `for n in 2 3 4; do bash tests/models/run_deadlock_model.sh $n 1 1 1; done; bash tests/models/run_deadlock_model.sh 2 1 1 0`
  Expected: three `0 errors` rows and one FAIL row. Copy each verdict line, with its state count, into the task notes. These four state counts are the byte-identity check of Step 5.

- [ ] **Step 2: Write the failing probe rows** in `scripts/spin_deadlock_model_probe.sh`, function `run_gate`, after the existing four rows:
  - `check_pass "FIX=2 K=1 N=$n W=$w"` with `MODEL_DEFS="-DW=$w"` and args `$n 1 1 2`, for N in 2, 3, 4 and W in 1, 2 (six rows).
  - `check_pass "FIX=2 DETECTOR=0 N=4 W=1 (liveness)"`, `MODEL_DEFS='-DW=1'`, args `4 1 0 2`.
  - `check_fail_named "FIX=2 HOLD_WORKER N=4 W=1 (negative control for G3)" "invalid end state"`, `MODEL_DEFS='-DW=1 -DHOLD_WORKER=1'`, args `4 1 0 2`.
  - `check_fail_named "FIX=2 LOST_WAKE N=2 W=2" "invalid end state"`, `MODEL_DEFS='-DW=2 -DLOST_WAKE=1'`, args `2 1 0 2`.
  - `check_fail_named "FIX=2 EARLY_UNLOCK N=2 W=2" "assertion violated parked_at_wake"`, `MODEL_DEFS='-DW=2 -DEARLY_UNLOCK=1'`, args `2 1 1 2`.
  - `check_fail_named "FIX=2 WAKE_NO_PUSH N=2 W=1" "invalid end state"`, `MODEL_DEFS='-DW=1 -DWAKE_NO_PUSH=1'`, args `2 1 0 2`.
  - Each FIX=2 row also checks that `ROW_OUT` contains `-DW=$w` in the runner's `defs=` field, as self-test part (a) checks `-DDOUBLE_DEC=1` today.
  - The PASS line names the new rows.
  - Add self-test part (d): `MODEL_DEFS='-DW=1 -DWAKE_NO_PUSH=1' check_pass ... 2 1 0 2` must return 1. A probe that cannot see a FIX=2 mutant through `check_pass` is blind.

- [ ] **Step 3: Run the probe to verify it fails.**

  Run: `bash scripts/spin_deadlock_model_probe.sh`
  Expected: FAIL. The first FIX=2 row reports the runner's usage error (`FIX in 0..1`), which the probe reads as INCONCLUSIVE.

- [ ] **Step 4: Implement `FIX=2`** in the model and the runner, with the encoding above. Add the header text for `FIX=2`, `W` and the four mutants to the comment block at the top of the model.

- [ ] **Step 5: Run the probe and the byte-identity check.**

  Run: `bash scripts/spin_deadlock_model_probe.sh && bash scripts/spin_deadlock_model_probe.sh --self-test`
  Expected: `spin-deadlock-model-probe: PASS (...)` and the self-test PASS line.
  Run the four commands of Step 1 again. Expected: each state count equals the count that Step 1 recorded.
  Run: `make spin-deadlock-model-probe` and note the wall time. If the gate takes more than 60 s, stop and report the row times (do not drop a row).

- [ ] **Step 6: Write the README section** "`FIX=2` — parking" with the parts of the `FIX=1` section: what changes, the claim, the teeth (a table with the four mutants and their pan output), and what the model does NOT say. It must say that the handoff (4c), the timer thread, select S2 and the Mutex wake-one are outside the model. Add the FIX=2 rows, with states and wall time, to "Results".

- [ ] **Step 7: Commit.**
  ```bash
  git add tests/models/deadlock_detector.pml tests/models/run_deadlock_model.sh tests/models/README.md scripts/spin_deadlock_model_probe.sh
  git -c commit.gpgsign=false commit -m "test(model): add the FIX=2 parking protocol with a token pool" -m "Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>"
  ```

**Gates that stay green:** `spin-bootstrap-probe`, `spin-deadlock-model-probe`, `probe-teeth-probe`.

**Model: opus.** Reason: the atomic-step boundaries in Promela ARE the proof. A park step split in the wrong place, or a guard that hides a state, gives a vacuous 0-errors result that no test catches.

---

### Task A2: A timed block in the simulator

**Design section:** 4f ("What the simulator needs": a timed wait parks the coroutine with a deadline on the virtual clock). Phase B Task B5 adds the seam call `goo_cond_timedwait` over this primitive.

**Invariants to keep:**
- The same seed gives the same interleaving and the same trace, byte for byte.
- The virtual clock never wakes a sleeper early.
- A thread in a timed block is not "blocked for ever": the clock can advance to its deadline, so the simulator must not report a simulator deadlock while one exists.

**Files:**
- Modify: `tests/sim/sim.h`, `tests/sim/sim_sched.c`, `tests/sim/sim_sched_test.c`, `tests/sim/README.md`

**Interfaces:**
- Produces: `uint32_t sim_block_until(enum sim_state why, const void* on, uint64_t deadline_ns);` Returns 1 if the deadline passed with no wake, 0 if a `sim_wake_one` or `sim_wake_all` on `on` woke the thread first. `why` is one of the existing wait states (Task B5 uses `SIM_WAIT_COND`).
- Produces: `SIM_THREADS_MAX` = 18u and `SIM_WAITERS_MAX` = 18u (16 workers + main + the timer thread, which Task B5 adds).

- [ ] **Step 1: Write the failing tests** in `tests/sim/sim_sched_test.c`, after T9:
  - `T10 timed block, woken first`: thread A calls `sim_block_until(SIM_WAIT_COND, &obj, now + 10 ms)`. Thread B calls `sim_wake_all(&obj, SIM_WAIT_COND)` at about 1 ms. Assert: A gets 0, and `sim_now_ns()` at A's return is less than the deadline.
  - `T11 timed block, deadline`: thread A calls `sim_block_until(..., now + 10 ms)`, and nobody wakes it. Assert: A gets 1, and `sim_now_ns() >= deadline`. Assert: the run ends with verdict `pass`, not a simulator deadlock.
  - `T12 replay`: run T11 with the same seed twice. Assert: the two traces are byte-identical.

- [ ] **Step 2: Run to verify it fails.**
  Run: `make sim-sched-test`
  Expected: the build fails with `implicit declaration of function 'sim_block_until'` (or the link fails with `undefined reference to sim_block_until`).

- [ ] **Step 3: Implement `sim_block_until`** in `tests/sim/sim_sched.c` and declare it in `tests/sim/sim.h`. Reuse the clock-advance path of `sim_sleep_until`: a thread in a timed block has both `wait_on` and `wake_at_ns`. A wake clears the deadline. A clock advance to the deadline clears `wait_on`. Raise `SIM_THREADS_MAX` and `SIM_WAITERS_MAX` to 18u. Update the comment beside `SIM_THREADS_MAX`.

- [ ] **Step 4: Run to verify it passes.**
  Run: `make sim-sched-test sim-entry-test sim-false-deadlock-probe sim-false-deadlock-selftest`
  Expected: all PASS.

- [ ] **Step 5: Commit** (`tests/sim/sim.h tests/sim/sim_sched.c tests/sim/sim_sched_test.c tests/sim/README.md`), subject `test(sim): add a timed block on the virtual clock`.

**Gates that stay green:** `sim-sched-test`, `sim-entry-test`, `sim-false-deadlock-probe`, `sim-false-deadlock-selftest`.

**Model: sonnet.**

---

### Task A3: `park-starvation-probe` and the mutant-runtime helper

**Design section:** 6.1. Measured problem 1.3. Goal G4.

**Invariants to keep:**
- Rows GOMAXPROCS=1, 2 and 8. Each row must print `done` on stdout, print nothing on stderr, and exit 0 within `timeout 10`. A timeout (exit 124) is FAIL.
- The fixture is the measured shape: 8 goroutines, each waits on its own unbuffered channel, main sends to each, main prints `done`.

**Files:**
- Create: `examples/park_starvation.goo` (no `.expected.txt`, so the golden suites do not enrol it; `far_world_probe.goo` follows the same rule)
- Create: `scripts/park_starvation_probe.sh`
- Create: `scripts/park_mutant.sh`
- Modify: `Makefile` (targets `park-starvation-probe` and `park-starvation-selftest`, next to `false-deadlock-probe`, NOT in `VERIFY_ALL_DEPS`)

**Interfaces:**
- Produces: `scripts/park_starvation_probe.sh [--self-test]`. Environment: `COMPILER_PROBE` (default `bin/goo`), `PARK_TIMEOUT` (default 10), `GOO_RUNTIME` passes through to `bin/goo` (the compiler reads it, `src/codegen/codegen.c:1720`).
- Produces: `scripts/park_mutant.sh <src.c> <sed-expression> <expected-match-count> <out.a>`. It copies `lib/libgoo_runtime.a` to `<out.a>`, applies the sed to a SCRATCH copy of `<src.c>`, refuses (exit 2) unless the mutated line count equals `<expected-match-count>`, compiles the copy with the flags of `scripts/false_deadlock_probe.sh` (`RT_CFLAGS` there, compiler `$CC_PROBE`, default `gcc`), and replaces the archive member of the same basename (`ar rcs <out.a> <basename>.o`). It also checks that the tracked `<src.c>` did not change (sha256 before and after). Tasks B2, B4, B7, B8 and B9 use it.
- Makefile recipes pass `CC_PROBE="$(CC)"`.

- [ ] **Step 1: Write the fixture** `examples/park_starvation.goo`, in the idioms of `examples/parallel_soak_probe.goo`: 8 goroutines `func waiter(c chan int)` that each do `<-c` on their own unbuffered channel, then main sends one value to each channel in order, then `fmt.Println("done")`.

- [ ] **Step 2: Write the probe** `scripts/park_starvation_probe.sh`. `judge <binary> <gomaxprocs>` runs `GOMAXPROCS=<n> timeout $PARK_TIMEOUT <binary>` with stdout and stderr in two files. It is GREEN only when the exit is 0, stdout is exactly `done` and one newline, and stderr is empty. Exit 124 prints `FAIL (GOMAXPROCS=<n> timed out after <t> s)`. The gate compiles the fixture once and judges rows 1, 2 and 8. PASS line: `park-starvation-probe: PASS (GOMAXPROCS=1,2,8 print done)`.

- [ ] **Step 3: Write the self-test part of the probe (Phase A form).** Each part must give the stated result:
  - (a) control: the real fixture at GOMAXPROCS=8 is GREEN (the unchanged runtime prints `done` at 8, spec 1.3). Without it a broken harness turns every part red and reads as success.
  - (b) value fault: a scratch copy of the fixture that prints `don` is RED by value.
  - (c) hang fault: `judge` on a script that runs `sleep 30`, with `PARK_TIMEOUT=2`, is RED with `timed out`.
  - (d) exit fault: a scratch copy whose main ends with `panic("x")` is RED by exit status.
  - Task B2 adds part (e), the runtime mutant. Leave a comment that names Task B2.

- [ ] **Step 4: Write `scripts/park_mutant.sh` and its `--self-test`:** (a) a sed that matches 0 lines must exit 2. (b) the sed on the signature line of `goo_sched_wake_waiters` (today: `void goo_sched_wake_waiters(goo_goroutine_t** waiters) {`) with count 1 gives an archive whose `concurrency.o` member differs from the original (`ar p` both and `cmp`). (c) the tracked source is unchanged. (d) control: the identity sed `s/^//` with the line count of the file gives an archive that links `tests/concurrency/fanin_stress.c` and runs GREEN.

- [ ] **Step 5: Run to verify the gate is RED and the self-tests are GREEN.**
  Run: `make park-starvation-probe`
  Expected: `park-starvation-probe: FAIL (GOMAXPROCS=1 timed out after 10 s)`, exit status not 0.
  Run: `make park-starvation-selftest && bash scripts/park_mutant.sh --self-test`
  Expected: both PASS.

- [ ] **Step 6: Run** `make probe-teeth-probe` (PASS), and the Phase A rule command (no output).

- [ ] **Step 7: Commit** (`examples/park_starvation.goo scripts/park_starvation_probe.sh scripts/park_mutant.sh Makefile`), subject `test(park): add the starvation gate, RED on the unchanged runtime`.

**Gates that stay green:** `probe-teeth-probe`, `go-probe`, `default-thread-count-test`.

**Model: sonnet.**

---

### Task A4: `park-scale-stress`

**Design section:** 6.3.

**Invariants to keep:**
- 10,000 goroutines at GOMAXPROCS=2, in four shapes: each on its own channel, all on one channel, all on one `sync.Mutex`, all on one `sync.WaitGroup`. Main releases all and checks an exact sum.
- At the peak (all 10,000 parked), `Threads:` in `/proc/self/status` is at most GOMAXPROCS + 2 (the workers, the timer thread, main).

**Files:**
- Create: `tests/concurrency/park_scale_stress.c`
- Create: `scripts/park_scale_stress.sh`
- Modify: `Makefile` (targets `park-scale-stress` and `park-scale-selftest`, NOT in `VERIFY_ALL_DEPS`)

**Interfaces:**
- Produces: `park_scale_stress <shape> <n>`, shapes `chan-each`, `chan-one`, `mutex`, `wg`. It calls `goo_scheduler_init(goo_default_thread_count())`, so `GOMAXPROCS` in the environment sets the workers. Exit 0 prints `park_scale_stress OK <shape> n=<n> threads=<t>`. Exit 1 prints the reason: `sum`, `threads`, or `peak not reached: blocked=<b> want=<n>`.
- Compile-time faults for the self-test: `-DPARK_SCALE_FAULT_SUM` (adds 1 to the result), `-DPARK_SCALE_FAULT_THREAD` (starts one extra sleeping pthread before the peak read).
- The `sync.Mutex` and `sync.WaitGroup` shapes use the shim calls (`goo_sync_mutex_lock(&slot)`, `goo_sync_wg_add(&slot, 1)`, and so on), so the test reaches the same code that generated programs reach.

**Shape rules:**
- The peak is "the blocked set holds n goroutines": read `g_scheduler->deadlock_detector.blocked_goroutines` under `g_scheduler->scheduler_mutex`, poll each 1 ms, give up after 5 s. On the unchanged runtime the peak is never reached (at most GOMAXPROCS goroutines park, and `wg.Wait` is not counted), so the program fails by its own message before the gate timeout.
- `chan-one` uses ONE channel with capacity n, and main sends n values. Reason: with an unbuffered channel each send broadcasts to every parked receiver (Ruling 1), which is about 10^8 wake-ups for n = 10,000.
- `mutex`: main locks, starts n goroutines that each lock, add 1 to a plain counter, and unlock. Main unlocks after the peak.
- `wg`: main calls `Add(1)`, starts n goroutines that each `Wait` and then add 1 to an atomic counter. Main calls `Done` after the peak.
- Each shape ends with `goo_scheduler_wait()`, then checks the exact total (`chan-each` and `chan-one`: the sum of 0..n-1; `mutex` and `wg`: n).

- [ ] **Step 1: Write the test program** with the rules above.

- [ ] **Step 2: Write `scripts/park_scale_stress.sh`.** The gate builds the program as `chan_mt_stress` builds (`$CC_PROBE -std=c23 -D_GNU_SOURCE -Iinclude -I. ... lib/libgoo_runtime.a -lpthread -lm`), and runs the four shapes at n = 10000, `GOMAXPROCS=2`, `timeout 60`. PASS line: `park-scale-stress: PASS (4 shapes x 10000 goroutines at GOMAXPROCS=2, threads <= 4)`.

- [ ] **Step 3: Write the self-test (Phase A form):** (a) control: `chan-each 1` at GOMAXPROCS=2 is GREEN (one waiter fits in one worker). (b) the `PARK_SCALE_FAULT_SUM` build of `chan-each 1` is RED with `sum`. (c) the `PARK_SCALE_FAULT_THREAD` build of `chan-each 1` is RED with `threads`. (d) a `sleep 30` stand-in with a 2 s timeout is RED with `timed out`. Task B4 adds part (e), the park-spin runtime mutant. Leave a comment that names Task B4.

- [ ] **Step 4: Run to verify the gate is RED and the self-test is GREEN.**
  Run: `make park-scale-stress`
  Expected: FAIL, with `peak not reached` for `chan-each`.
  Run: `make park-scale-selftest`
  Expected: PASS.

- [ ] **Step 5: Run** `make probe-teeth-probe` and the Phase A rule command.

- [ ] **Step 6: Commit** (`tests/concurrency/park_scale_stress.c scripts/park_scale_stress.sh Makefile`), subject `test(park): add the 10,000-goroutine scale gate, RED on the unchanged runtime`.

**Gates that stay green:** `probe-teeth-probe`, `chan-mt-stress`.

**Model: sonnet.**

---

### Task A5: `park-lost-wake-stress`

**Design section:** 6.4. Review Focus items 1 and 2.

**Invariants to keep:**
- Shapes at GOMAXPROCS 1, 2 and 4, each with a fixed iteration count and an exact expected total.
- The rows run twice: with `GOO_TEST_PARK_DELAY_NS` unset, and with it set to 50000. The hook arrives in Task B2. The unchanged runtime ignores the variable.

**Files:**
- Create: `tests/concurrency/park_lost_wake_stress.c`
- Create: `scripts/park_lost_wake_stress.sh`
- Modify: `Makefile` (targets `park-lost-wake-stress` and `park-lost-wake-selftest`, NOT in `VERIFY_ALL_DEPS`)

**Interfaces:**
- Produces: `park_lost_wake_stress [<shape>]`. With no argument it runs every shape. This is the form that the simulator gate runs (Task B6). Shapes:
  - `pingpong-unbuf`, `pingpong-cap1`: two goroutines pass a counter back and forth, 20,000 round trips.
  - `fanin-unbuf`, `fanin-cap1`: 3 senders and 2 receivers, 10,000 values, exact sum.
  - `close-race`: 8 receivers park on an unbuffered channel, main closes it. Every receiver returns the closed result (`goo_chan_recv` returns 0), and the count of returns is 8. 500 rounds.
  - `select-s1`: 4 goroutines each `goo_select` over two channels with no default (`timeout_ns` = -1). 2 producers feed both channels. Exact sum.
  - `mutex-chain`: goroutine i locks a `sync.Mutex` (shim calls) and passes the lock to goroutine i+1 through a channel. Goroutine i+1 unlocks it. 1,000 links. This is a cross-goroutine unlock, which Go permits (G6).
- Under `GOO_SIM_BUILD` the iteration counts are smaller, in the manner of `tests/concurrency/fanin_stress.c` (the sizing comment there gives the method). Record the sim sizes in a comment.
- Compile-time fault for the self-test: `-DPARK_LOST_WAKE_FAULT_SUM`.

- [ ] **Step 1: Write the test program.**

- [ ] **Step 2: Write `scripts/park_lost_wake_stress.sh`.** The gate runs each shape at GOMAXPROCS 1, 2 and 4, each with the hook unset and with `GOO_TEST_PARK_DELAY_NS=50000`, `timeout 60` each. PASS line: `park-lost-wake-stress: PASS (7 shapes x GOMAXPROCS 1,2,4 x park delay off/on)`.

- [ ] **Step 3: Write the self-test (Phase A form):** (a) control: `pingpong-unbuf` at GOMAXPROCS=4 is GREEN (two goroutines fit in four workers). (b) the fault build is RED by value. (c) a `sleep 30` stand-in with a 2 s timeout is RED with `timed out`. Task B2 adds parts (d) `EARLY_UNLOCK` and (e) `LOST_WAKE`. Leave a comment that names Task B2.

- [ ] **Step 4: Run to verify the gate is RED and the self-test is GREEN.**
  Run: `make park-lost-wake-stress`
  Expected: FAIL. The first failing row is a `pingpong-unbuf` or `fanin-unbuf` row at GOMAXPROCS=1, by timeout.
  Run: `make park-lost-wake-selftest`
  Expected: PASS.

- [ ] **Step 5: Run** `make probe-teeth-probe` and the Phase A rule command.

- [ ] **Step 6: Commit** (`tests/concurrency/park_lost_wake_stress.c scripts/park_lost_wake_stress.sh Makefile`), subject `test(park): add the lost-wake stress gate, RED on the unchanged runtime`.

**Gates that stay green:** `probe-teeth-probe`, `fanin-stress`, `chan-mt-stress`.

**Model: sonnet.**

---

# PHASE B — the runtime. Starts only after `fix/goroutine-stack-guard` is merged to `origin/main`.

### Task B1: Merge `origin/main` after the stack-guard merge

**Design section:** constraint 3.5 and fact 3 of the plan request (guard pages moved to `fix/goroutine-stack-guard`).

**Files:** whatever the merge touches. Expected conflicts: `Makefile` (`VERIFY_ALL_DEPS`), `tools/parity-gate-count.txt`, `tests/probes/census.txt`, `tests/probes/generated.bzl`. Phase A touched no runtime file, so `src/runtime/` and `include/` must merge with no conflict.

- [ ] **Step 1: Check the precondition.**
  Run: `git fetch origin && gh pr list --head fix/goroutine-stack-guard --state merged --json number,mergeCommit`
  Expected: one merged PR. If the list is empty, STOP and report "precondition not met". Do not merge a branch that is still open.
  Run: `git log --oneline origin/main -- src/runtime/concurrency.c | head -5`, and note the stack-guard commit.

- [ ] **Step 2: Merge.**
  Run: `git merge --no-ff origin/main` (with `git -c commit.gpgsign=false` if git opens the commit).
  Resolve a parity-count conflict by recounting: `./tools/parity.sh --list-make-gates | grep -c .` gives the value. Regenerate the census and `generated.bzl` with the Global Constraints commands.

- [ ] **Step 3: Read the new stack code.** Read the merged `goo_go` and the reap branch of `scheduler_main_loop` in `src/runtime/concurrency.c`. Write down, in the task notes, the function that allocates a stack and the function that frees it. Task B2 must keep both calls.

- [ ] **Step 4: Verify.**
  Run: SC1, SC2, SC3.
  Expected: all PASS (and `far-shim-probe` only as the Global Constraints describe).
  Run: `make park-starvation-probe park-scale-stress park-lost-wake-stress`
  Expected: each FAIL as in Phase A.
  Run: `make park-starvation-selftest park-scale-selftest park-lost-wake-selftest && bash scripts/park_mutant.sh --self-test`
  Expected: all PASS.

- [ ] **Step 5: Record the base.** Write `PARK_BASE=<merge commit SHA>` in the task notes. Task B10 builds this commit for the before-and-after measurements.

**Gates that stay green:** all of `verify-core`.

**Model: sonnet.**

---

### Task B2: The park primitive, the wait queue, the thread parker, and the five channel loops

**Design section:** 4a (all), 4b ("Each wait site converted", "Channels", "Nil channel", "Main"), 4d ("The false-deadlock probe"), 6.1, risk 1. Appendix step 5 (without the idle condvar, which is Task B3).

**Invariants to keep (verbatim rules of 4a, 4b, 4d):**
- Park steps, in this order: (1) the goroutine sets `self->state = GOO_GOROUTINE_BLOCKED`; (2) it sets the worker-local `park_unlock = lk`; (3) it calls `swapcontext(&self->context, &sched_ctx)`; (4) the worker, back on its own stack, finds `park_unlock` set, calls `goo_mutex_unlock(lk)`, then sets `park_unlock = NULL`. The worker does not touch the goroutine after this point.
- `reap`, `requeue` and `park_unlock` are three exclusive dispositions. The worker asserts that at most one is set after each swap.
- The waiter checks the condition, links its node, and registers with the detector, all while it holds `lk`. The waker changes the condition and walks the list while it holds `lk`.
- A waker removes EVERY node (broadcast). Goroutine nodes leave the blocked set AND join the ready queue in ONE scheduler-mutex section. The waker does not touch a goroutine node after that step. Thread nodes: `woken = 1`, then `goo_cond_signal` on the parker, under `lk`.
- The order "remove from the set, then wake" stays.
- POSIX ownership: the worker unlocks `lk` on the thread that locked it. A goroutine that resumes on another worker locks `lk` again itself.
- A parked goroutine has no spurious return. `goo_sched_block_end` becomes an assertion for goroutines. The code keeps the conditional unregister under `GOO_NEVER`, so a wrong belief degrades into a correct count. In that branch the node must also be unlinked from its queue, because the node is on a stack frame that ends.
- A woken goroutine whose predicate is false links a NEW node and registers again. That is a new wait, not a spurious return.
- Thread waiters (main, C test threads) are never counted. The main instant check runs before a thread waits.
- The predicates, the panics and the return values of the five loops do not change. The `waiting_on_channel`, `waiting_for_send` and `state` writes stay as diagnostics.
- The `GOO_TEST_WAKE_DELAY_NS` hook moves into the worker, immediately after it pops a goroutine and before it swaps in.
- The false-deadlock self-test `sed` pattern changes in the same commit as the signature, and the self-test must still go RED.

**Files:**
- Modify: `include/runtime.h` (new types, the channel struct, the goroutine struct, the blocked-set API comment block)
- Modify: `include/goo_os.h` (`goo_worker_tls_t` fields)
- Modify: `src/runtime/concurrency.c`, `src/runtime/channels.c`
- Modify: `tests/sim/sim_os.c` only if the new TLS fields need an initial value there (the simulator copies `goo_worker_tls_t` for each coroutine)
- Modify: `scripts/false_deadlock_probe.sh`, `scripts/sim_probe.sh` (the `sed` pattern), `tests/concurrency/false_deadlock_test.c` (comments that name the hook site)
- Modify: `scripts/park_starvation_probe.sh` (self-test part (e)), `scripts/park_lost_wake_stress.sh` (self-test parts (d) and (e))
- Modify: `Makefile` (`VERIFY_ALL_DEPS` += `park-starvation-probe park-starvation-selftest`), `tools/parity-gate-count.txt` (+2), `tests/probes/census.txt`, `tests/probes/generated.bzl`
- Modify: `scripts/assertion-density-baseline.txt`

**Interfaces (produces; later tasks use these exact names):**
- `include/runtime.h`:
  ```c
  typedef struct goo_tparker { goo_cond_t* cond; } goo_tparker_t;   // one per OS thread, cond created lazily
  typedef struct goo_waiter {
      goo_goroutine_t*   g;      // non-NULL: a goroutine waits
      goo_tparker_t*     tp;     // non-NULL: an OS thread waits (main, a C test thread)
      struct goo_waiter* next;   // the link in ONE wait queue, guarded by the queue's lock
      int                woken;  // thread waiters only, written under the queue's lock
  } goo_waiter_t;
  typedef struct goo_waitq { goo_waiter_t* head; goo_waiter_t* tail; } goo_waitq_t;  // zero value = empty

  // Caller holds *lk. Links a node at the TAIL of *q and waits for ONE wake.
  // Returns with *lk held again. The caller re-checks its predicate in a while loop.
  void goo_sched_wait_on(goo_waitq_t* q, goo_mutex_t* lk);
  // Caller holds the lock that guards *q. Removes and wakes EVERY node (broadcast).
  void goo_sched_wake_waiters(goo_waitq_t* q);
  // Caller holds the lock that guards *q. Removes and wakes the HEAD node only.
  // Returns 1 if it woke a node, 0 if *q was empty.
  int  goo_sched_wake_one(goo_waitq_t* q);
  // A goroutine: registers with no queue and parks for ever. A thread: the
  // main instant check, then sleeps for ever (today's path).
  void goo_sched_park_forever(void) __attribute__((noreturn));
  ```
- `goo_sched_block_begin` and `goo_sched_block_end` become `static` in `concurrency.c` and leave `runtime.h`. `goo_goroutine::next_waiter` and `waiter_list_remove` go. `struct goo_goroutine` gains `atomic_int on_cpu` (see Step 3).
- `struct goo_channel`: `not_empty` and `not_full` go (spec 8.2 lets the builder remove them). `send_waiters` and `recv_waiters` become `goo_waitq_t`, with the same roles (spec 4b table).
- `include/goo_os.h`, `goo_worker_tls_t` gains `goo_mutex_t* park_unlock;` and `goo_tparker_t parker;`.
- `static void goo_sched_park(goo_mutex_t* lk)` in `concurrency.c`. Its signature is ONE line, exactly `static void goo_sched_park(goo_mutex_t* lk) {`, because self-test mutants `sed` it.
- Mutant sites (each statement occurs EXACTLY once in `concurrency.c`, and the self-tests check the count):
  - `tls->park_unlock = lk;` (inside `goo_sched_park`)
  - `waitq_link(q, &node);` (inside `goo_sched_wait_on`, before the goroutine and thread branches split)
  - `void goo_sched_wake_waiters(goo_waitq_t* q) {` (the signature line)
- Test hook `GOO_TEST_PARK_DELAY_NS`: when positive, `goo_sched_park` sleeps that many ns immediately before `swapcontext`, while `lk` is held. Read it once, as `goo_test_wake_delay_ns` reads its variable.

**The wait pattern (spec 4b), now inside `goo_sched_wait_on`:**
```c
// goroutine path, lk held on entry
goo_waiter_t node = { .g = self };
waitq_link(q, &node);
sched_block_begin(self);     // set insertion, under lk then the scheduler mutex
goo_sched_park(lk);          // returns without lk
goo_mutex_lock(lk);
sched_block_end(self, q, &node);   // assert: the waker cleared the bit
```
Each channel loop body becomes one `goo_sched_wait_on(&ch->send_waiters, ch->mutex);` (or `recv_waiters`). Each `goo_sched_wake_waiters(&list); goo_cond_broadcast(cond);` pair becomes one `goo_sched_wake_waiters(&list);`. The wake sites are in `goo_chan_close`, the buffered send and receive, the rendezvous send and receive, `goo_chan_try_send` and `goo_chan_try_recv`.

- [ ] **Step 1: Write the failing test: self-test part (e) of `park-starvation-probe`.** The part builds a mutant archive with `scripts/park_mutant.sh src/runtime/concurrency.c 's|^static void goo_sched_park(goo_mutex_t\* lk) {|static void goo_sched_park(goo_mutex_t* lk) { goo_mutex_unlock(lk); for (;;) { goo_platform_sleep_ns(1000000); }|' 1 $WORK/spin.a`, compiles the fixture with `GOO_RUNTIME=$WORK/spin.a`, and requires the GOMAXPROCS=2 row to be RED by timeout. A control archive built through the same pipeline with the identity sed must be GREEN at GOMAXPROCS=2.

- [ ] **Step 2: Run to verify RED.**
  Run: `make park-starvation-probe`
  Expected: FAIL at GOMAXPROCS=1 by timeout (no parking yet).
  Run: `make park-starvation-selftest`
  Expected: FAIL. Part (e) reports that `park_mutant.sh` exited 2, because the signature line does not exist yet.

- [ ] **Step 3: Implement** the interfaces above in `concurrency.c`, `channels.c`, `runtime.h` and `goo_os.h`. Points that the spec does not spell out:
  - The thread path of `goo_sched_wait_on` (`self == NULL`): run the main instant check (today's main branch of `goo_sched_block_begin`), set `node.tp = this_thread_parker()` (lazily `goo_cond_new()` into `goo_os_tls()->parker.cond`), `node.woken = 0`, link, then `while (!node.woken) goo_cond_wait(node.tp->cond, lk);`.
  - Wait-queue helpers are `static` in `concurrency.c`: `waitq_link` (tail append) and an unlink by node (for the `GOO_NEVER` branch).
  - The worker, before each swap-in: `GOO_ASSERT(g->state == GOO_GOROUTINE_READY)` and `GOO_ASSERT(atomic_load_explicit(&g->on_cpu, memory_order_relaxed) == 0)`, then `on_cpu = 1`. After the swap returns, in this order: `on_cpu = 0`, the deferred `park_unlock`, then `reap`, then `requeue`. The `on_cpu` check catches a second worker that swaps into a goroutine whose context is not yet saved (the double run of risk 1). It is stronger than the state check alone.
  - The worker asserts that at most one of `reap`, `requeue` and `park_unlock` is set after each swap.
  - Keep the merged stack allocation and stack free calls from Task B1, Step 3. Do not revert them.
  - `goo_sched_park_forever` for a goroutine: lock a `static` private mutex (created in `goo_scheduler_init`), register with no queue, park. It never returns.
  - The moved `GOO_TEST_WAKE_DELAY_NS` hook: in the worker loop, after the pop and before the swap-in.
  - The comment block in `runtime.h` about the blocked-set protocol is rewritten for the new API. The lock-order comment names the full order of spec 4.0.

- [ ] **Step 4: Update the mutant `sed` patterns** in `scripts/false_deadlock_probe.sh` and `scripts/sim_probe.sh` to the new signature line `void goo_sched_wake_waiters(goo_waitq_t* q) {`, with the inserted text `(void)q; return;`. Update the `grep -c` guard in each script to the new inserted text.

- [ ] **Step 5: Add self-test parts (d) and (e) to `park-lost-wake-stress`:**
  - (d) `EARLY_UNLOCK`: `park_mutant.sh` with `s|tls->park_unlock = lk;|goo_mutex_unlock(lk); tls->park_unlock = NULL;|` (count 1). The `pingpong-unbuf` and `fanin-unbuf` rows at GOMAXPROCS=2 with `GOO_TEST_PARK_DELAY_NS=50000` must go RED (an assertion, a crash, a wrong total, or a timeout; any non-pass that is not a build failure). The `on_cpu` assertion is the expected failure.
  - (e) `LOST_WAKE`: `park_mutant.sh` with `s|waitq_link(q, &node);|goo_mutex_unlock(lk); goo_platform_sleep_ns(1000); goo_mutex_lock(lk); waitq_link(q, \&node);|` (count 1). The same rows must go RED by timeout.
  - A control archive (identity sed) through the same pipeline must be GREEN on the same rows.

- [ ] **Step 6: Run to verify GREEN.**
  Run: `make park-starvation-probe park-starvation-selftest`
  Expected: `park-starvation-probe: PASS (GOMAXPROCS=1,2,8 print done)` and the self-test PASS line with parts (a) to (e).
  Run: `for s in pingpong-unbuf pingpong-cap1 fanin-unbuf fanin-cap1 close-race; do GOMAXPROCS=1 timeout 60 build/park_lost_wake_stress $s && echo "PASS $s"; done` (after `make park-lost-wake-stress` built the binary)
  Expected: five `PASS` lines. (`select-s1` waits for Task B5. `mutex-chain` waits for Task B4.)
  Run: `make park-lost-wake-selftest`
  Expected: PASS with parts (a) to (e).
  Run: `GOMAXPROCS=1 timeout 10 build/deadlock_probe; echo $?` after `make deadlock-probe`
  Expected: `2` (the main instant check still fires).

- [ ] **Step 7: Wire the gate.** Add `park-starvation-probe` and `park-starvation-selftest` to `VERIFY_ALL_DEPS`, next to `false-deadlock-probe`. Do the parity, census and `generated.bzl` edits of the Global Constraints.

- [ ] **Step 8: Run** SC1 to SC6. Also `make park-starvation-probe park-starvation-selftest census-current-probe targets-current-probe`.
  Expected: all PASS. `false-deadlock-selftest` and `sim-false-deadlock-selftest` must still be RED inside (their PASS line says the mutant aborted).

- [ ] **Step 9: Commit**, subject `feat(runtime): park goroutines on channel waits instead of holding a worker`.

**Gates that stay green:** all of SC2, plus `park-starvation-probe`, `park-starvation-selftest`.

**Model: opus.** Reason: the deferred unlock, the three dispositions and the "no touch after push" rule are a memory-order argument across two stacks and two threads. One statement in the wrong order is a lost wake or a run of a half-saved context, and a stress gate finds that only by luck.

---

### Task B3: The idle condvar and a FIFO ready queue

**Design section:** 4c ("The worker loop changes", change 1), "The one wake rule" (the part without tokens), risk 9, spec 8.2 (FIFO with a golden run). Appendix step 5 (the idle condvar).

**Invariants to keep:**
- An idle worker waits on `idle_cond`. It does not sleep 1 ms.
- `sched_kick_locked()` runs after every push to the ready queue. In this task its rule is: if `nidle > 0`, signal `idle_cond`. (Task B7 adds the token and thread part.)
- The idle wait is the standard condvar pattern under the scheduler mutex: the worker checks the ready queue under the mutex, and a pusher pushes and kicks under the same mutex. No wake is lost.
- `goo_scheduler_shutdown` sets `running = 0` and broadcasts `idle_cond` under the scheduler mutex, then joins.
- The detector poll and its abort do not change.

**Files:**
- Modify: `include/runtime.h` (`struct goo_scheduler`: `goo_goroutine_t* ready_tail; goo_cond_t* idle_cond; int nidle;`)
- Modify: `src/runtime/concurrency.c`
- Modify: `scripts/assertion-density-baseline.txt`

**Interfaces:**
- Produces: `static void sched_kick_locked(void)` (caller holds the scheduler mutex), `scheduler_add_goroutine` appends at the TAIL, `scheduler_get_next_goroutine` pops the HEAD.
- Every push site (new goroutine, requeue after yield, the waker in `goo_sched_wake_waiters` and `goo_sched_wake_one`) pushes and kicks in one scheduler-mutex section.

- [ ] **Step 1: Write the failing measurement.** Add a timing row to the task notes, not a gate: `make chan-mt-stress fanin-stress` and `/usr/bin/time -f '%e s' build/fanin_stress`. Record the time. Then write `tests/concurrency/park_wake_latency.c`: main and one goroutine ping-pong 2,000 times over an unbuffered channel at GOMAXPROCS=2. It exits 1 if the run takes more than 1 s. With the 1 ms idle sleep each hand-over can cost up to 1 ms.

- [ ] **Step 2: Run to verify RED.**
  Run: build it with the compile line that `make chan-mt-stress` prints, with the source changed to `tests/concurrency/park_wake_latency.c` and the output to `build/park_wake_latency`. Then `GOMAXPROCS=2 build/park_wake_latency; echo $?`.
  Expected: `1` (too slow). If it prints `0`, the 1 ms sleep is not the cost on this machine: record the time and continue, because the idle condvar is a spec requirement.

- [ ] **Step 3: Implement** the idle condvar, `sched_kick_locked`, the FIFO queue, and the shutdown broadcast.

- [ ] **Step 4: Run to verify GREEN.**
  Run: the command of Step 2.
  Expected: `0`.
  Run: SC3 (`make test-golden test-golden-o2`).
  Expected: PASS. **If any golden output changes because of the FIFO order, STOP and report the fixture names and diffs.** Do not edit an `.expected.txt` file.
  Run: `make fanin-stress` and `/usr/bin/time -f '%e s' build/fanin_stress`. Record the time beside the Step 1 time.

- [ ] **Step 5: Run** SC1 to SC6, plus `make park-starvation-probe park-starvation-selftest`.

- [ ] **Step 6: Decide on the latency test.** `tests/concurrency/park_wake_latency.c` is evidence, not a gate (a wall-clock limit is not stable on CI). Delete it before the commit, and copy its result into the commit message body.

- [ ] **Step 7: Commit** (`include/runtime.h src/runtime/concurrency.c scripts/assertion-density-baseline.txt`), subject `perf(runtime): wake idle workers with a condvar and run the ready queue in FIFO order`.

**Gates that stay green:** SC2, `park-starvation-probe`, `park-starvation-selftest`, the golden suites.

**Model: sonnet.**

---

### Task B4: `sync.Mutex` owned by the goroutine, and `sync.WaitGroup` on a wait queue

**Design section:** 4b ("sync.Mutex", "sync.WaitGroup"), 4e, 6.3, 6.8, decision 2. Appendix step 6.

**Invariants to keep (verbatim rules of 4b and 4e):**
- Lock: under `lk`, if `!locked`, set `locked = 1` and return. Otherwise use the counted wait pattern on `waiters`, with the predicate `locked`.
- Unlock: under `lk`, if `!locked`, panic with `"sync: unlock of unlocked mutex"`. Set `locked = 0`. Wake ONE waiter, in FIFO order.
- A woken waiter that loses the lock to a new caller links a new node and parks again. The next unlock wakes it.
- Main can lock a `sync.Mutex`. It uses the thread-parker path on the same queue.
- `goo_mutex_t` stays the internal lock of the runtime. Its semantics do not change.
- `goo_waitgroup_wait` uses the counted wait pattern with the predicate `counter > 0`. `goo_waitgroup_add` calls `goo_sched_wake_waiters(&wg->waiters)` where it broadcast before.
- A real `WaitGroup` deadlock and a real `Mutex` deadlock now abort with Go's message (detector reach, 6.8).
- The lazy init in `sync_shim.c` keeps its shape and its race safety (one allocation published once, acquire load on the fast path).

**Files:**
- Modify: `include/runtime.h` (`goo_gmutex_t` and its four functions, `struct goo_waitgroup`)
- Modify: `src/runtime/sync.c` (the `goo_gmutex_*` functions, the `WaitGroup`), `src/runtime/sync_shim.c` (the slot holds a `goo_gmutex_t*`)
- Modify: `tests/sim/sim_invariant_test.c` and `scripts/sim_probe.sh` (part (b) text): the teeth unlock an internal `goo_mutex_t` from a non-owner, because `sync.Mutex` has no owner now. The verdict stays `invariant`, detail `unlock-not-owner`.
- Modify: `tests/concurrency/deadlock_poll_test.c`, `scripts/deadlock_poll_probe.sh` (shape argument and two new rows)
- Modify: `tests/concurrency/false_deadlock_test.c`, `scripts/false_deadlock_probe.sh` (one row for each new counted site)
- Modify: `scripts/park_scale_stress.sh` (self-test part (e))
- Modify: `Makefile`, `tools/parity-gate-count.txt` (+2), census, `generated.bzl` (wire `park-scale-stress`, `park-scale-selftest`)
- Modify: `scripts/assertion-density-baseline.txt`

**Interfaces:**
- Consumes: `goo_waitq_t`, `goo_sched_wait_on`, `goo_sched_wake_waiters`, `goo_sched_wake_one` (Task B2).
- Produces (`include/runtime.h`, code in `sync.c`):
  ```c
  typedef struct goo_gmutex {
      goo_mutex_t* lk;        // internal, short hold
      int          locked;    // guarded by lk
      goo_waitq_t  waiters;   // guarded by lk
  } goo_gmutex_t;
  goo_gmutex_t* goo_gmutex_new(void);
  void          goo_gmutex_free(goo_gmutex_t* m);
  void          goo_gmutex_lock(goo_gmutex_t* m);
  void          goo_gmutex_unlock(goo_gmutex_t* m);   // panics on an unlocked mutex
  ```
- `struct goo_waitgroup` loses `goo_cond_t* cond` and gains `goo_waitq_t waiters`.
- Mutant site: the statement `goo_sched_wait_on(&wg->waiters, wg->mutex);` occurs EXACTLY once in `sync.c`.
- `goo_gmutex_unlock` releases `lk` before it calls `goo_panic`.

- [ ] **Step 1: Write the failing tests.**
  - `tests/concurrency/deadlock_poll_test.c` takes `argv[1]` in `chan` (today's shape, the default), `wg` (two goroutines `Wait` on a `WaitGroup` with counter 1, and nobody calls `Done`), `mutex` (main locks a `sync.Mutex` and never unlocks, two goroutines `Lock`). `scripts/deadlock_poll_probe.sh` runs the three rows. Each must exit 2 with `fatal error: all goroutines are asleep - deadlock!` on stderr and empty stdout.
  - `scripts/deadlock_poll_probe.sh --self-test` gains a mutant: `park_mutant.sh src/runtime/sync.c 's|goo_sched_wait_on(&wg->waiters, wg->mutex);|{ goo_mutex_unlock(wg->mutex); goo_platform_sleep_ns(1000000); goo_mutex_lock(wg->mutex); }|' 1 ...`. The `wg` row must then go RED by timeout (the waiters are not counted, so the program hangs).
  - `tests/concurrency/false_deadlock_test.c` gains rows `wg` and `mutex`: a live program with goroutines that hand over through each primitive, with the moved wake-delay hook at 100 ms. Each must survive (exit 0, its OK line).
  - Review Focus 2, new rows `mutex-cross` in `scripts/park_lost_wake_stress.sh`: (a) a goroutine locks, main unlocks, exit 0. (b) main locks, a goroutine unlocks, exit 0. (c) `examples/sync_unlock_unlocked.goo` still gives its golden stderr (SC3 covers it).
  - Self-test part (e) of `park-scale-stress`: the park-spin mutant of Task B2, Step 1, on the `mutex` shape at n = 100, RED by timeout. A control through the same pipeline is GREEN.

- [ ] **Step 2: Run to verify RED.**
  Run: `make deadlock-poll-probe`
  Expected: FAIL on row `wg` by timeout (today `wg.Wait` is not counted) and on row `mutex` by timeout (the waiters hold workers in `pthread_mutex_lock` and are not counted).
  Run: `make park-scale-stress`
  Expected: FAIL with `peak not reached` on shape `mutex` (or `wg`).

- [ ] **Step 3: Implement** `goo_gmutex_*`, the `WaitGroup` queue, the shim change and the `sim_invariant_test.c` change.

- [ ] **Step 4: Run to verify GREEN.**
  Run: `make deadlock-poll-probe deadlock-poll-selftest false-deadlock-probe false-deadlock-selftest park-scale-stress park-scale-selftest park-lost-wake-selftest sim-false-deadlock-selftest`
  Expected: all PASS.
  Run: `for s in mutex-chain mutex-cross; do GOMAXPROCS=1 timeout 60 build/park_lost_wake_stress $s && echo "PASS $s"; done`
  Expected: two `PASS` lines.

- [ ] **Step 5: Wire `park-scale-stress` and `park-scale-selftest`** with the Global Constraints edits.

- [ ] **Step 6: Run** SC1 to SC6, plus the gates that Task B2 wired.

- [ ] **Step 7: Commit**, subject `feat(runtime): park on sync.Mutex and sync.WaitGroup, and let any goroutine unlock a Mutex`.

**Gates that stay green:** SC2, `park-starvation-probe`, `park-starvation-selftest`, `park-scale-stress`, `park-scale-selftest`, the golden sync fixtures (`sync_probe`, `sync_wg_negative`, `sync_unlock_unlocked`).

**Model: sonnet.** The locking argument is Task B2's. This task uses its primitives with the rules above.

---

### Task B5: The timer thread, `time.Sleep`, `time.After` and select S1

**Design section:** 4b ("Sleep", "Select", step S1 only, decision 3), 4f (`goo_cond_timedwait`), 4d (sleepers are not counted). Appendix step 7.

**Invariants to keep (verbatim rules of 4b "Sleep"):**
- A goroutine puts `{deadline, g}` into a binary heap under `timer_mu`. It signals the timer thread if its deadline is the new earliest. It parks with `goo_sched_park(timer_mu)`.
- A sleeping goroutine is NOT in the blocked set.
- The timer thread is one OS thread, started lazily at the first timer. It waits on its own condvar until the earliest deadline (a timed wait on the monotonic clock). At each expiry it makes the goroutine ready under the scheduler mutex. It never runs goroutines. It takes `timer_mu`, then the scheduler mutex.
- `goo_time_sleep_ns` and the `time.After` goroutine call `goo_sched_sleep_ns`. Main keeps `nanosleep`.
- Select S1: a goroutine replaces `goo_platform_sleep_ns(200000)` with `goo_sched_sleep_ns(200000)`. Select stays outside the blocked set. Main keeps the plain sleep.
- The timer thread is not a goroutine. It never changes `num_goroutines`.

**Files:**
- Modify: `include/goo_os.h` (declare `goo_cond_timedwait`), `src/runtime/goo_os_posix.c` (implement it, monotonic clock attribute in `goo_cond_new`), `tests/sim/sim_os.c` (implement it over `sim_block_until` from Task A2)
- Modify: `include/runtime.h` (declare `goo_sched_sleep_ns`)
- Modify: `src/runtime/concurrency.c` (timer state, the timer thread, `goo_sched_sleep_ns`, the shutdown stop), `src/runtime/channels.c` (select S1), `src/runtime/time_shim.c` (two call sites)
- Create: `tests/concurrency/park_timer_test.c`
- Modify: `scripts/park_lost_wake_stress.sh` (rows `park_timer_test`), `Makefile`, `tools/parity-gate-count.txt` (+2), census, `generated.bzl` (wire `park-lost-wake-stress`, `park-lost-wake-selftest`)
- Modify: `scripts/assertion-density-baseline.txt`. (`scripts/pthread-return-baseline.txt` is shrink-only and does not change: every new `pthread_*` call checks its return.)

**Interfaces:**
- Produces (`include/goo_os.h`): `int goo_cond_timedwait(goo_cond_t* cond, goo_mutex_t* mutex, uint64_t deadline_ns);` `deadline_ns` is absolute on the `goo_platform_time_ns()` clock (CLOCK_MONOTONIC). Returns 1 on timeout, 0 on a signal or a spurious return. `goo_cond_new` sets `pthread_condattr_setclock(CLOCK_MONOTONIC)`, and every `pthread_condattr_*` return is checked.
- Produces (`include/runtime.h`): `void goo_sched_sleep_ns(uint64_t ns);` A goroutine parks on a timer. A thread calls `goo_platform_sleep_ns`. `ns == 0` returns at once.
- `goo_scheduler_init` creates `timer_mu` and the timer condvar, so the lazy start races nothing. The sleeper starts the thread under `timer_mu` the first time. If `goo_thread_create` returns NULL, the runtime prints `fatal error: runtime: failed to create new OS thread` and exits 2 (A4).

- [ ] **Step 1: Write the failing tests** in `tests/concurrency/park_timer_test.c`, shape by `argv[1]`, each with an exact check:
  - `sleepers`: 1,000 goroutines each `goo_sched_sleep_ns(10 ms)` at GOMAXPROCS=1. All finish within 2 s (they sleep together, not one after the other).
  - `sleep-zero`: `goo_time_sleep_ns(0)` and `goo_time_sleep_ns(-5)` return at once in a goroutine (Review Focus 3).
  - `select-deadline`: a goroutine at GOMAXPROCS=1 runs `goo_select` with `timeout_ns` = 20 ms on a channel that nobody feeds. It returns -1 after at least 20 ms and before 1 s, while a second goroutine keeps running (it counts to a fixed total) (Review Focus 3).
  - `after`: `goo_time_after(10 ms)` in a goroutine at GOMAXPROCS=1, received by a `goo_select` with no default. It returns the case index.
  - `sleeper-not-counted`: one goroutine sleeps 300 ms while main runs `goo_scheduler_wait()`. The program must exit 0, never 2 (a sleeper is live).
  - `exit-while-sleeping`: a goroutine sleeps 10 s, main returns 0 at once. The process ends in less than 1 s with exit 0 (Review Focus 4).
  - `scripts/park_lost_wake_stress.sh` runs these rows, plus `select-s1` at GOMAXPROCS 1, 2 and 4.

- [ ] **Step 2: Run to verify RED.**
  Run: `make park-lost-wake-stress`
  Expected: FAIL. The first failing row is `select-s1` at GOMAXPROCS=1 or `park_timer_test sleepers` (by time: today each sleeper holds the worker in `nanosleep`).

- [ ] **Step 3: Implement** the seam call on both sides, the timer, `goo_sched_sleep_ns`, the two `time_shim.c` sites and select S1. The timer thread asserts `!g->counted_blocked` for each goroutine it wakes. `goo_scheduler_shutdown` stops and joins the timer thread if it exists.

- [ ] **Step 4: Run to verify GREEN.**
  Run: `make park-lost-wake-stress park-lost-wake-selftest`
  Expected: both PASS.
  Run: `make sim-false-deadlock-probe sim-false-deadlock-selftest sim-sched-test`
  Expected: PASS (the sim build now has a timer thread on the virtual clock).
  Run: `make test-golden test-golden-o2` (the golden suites cover `time_sleep_probe` and `select_after_probe`)
  Expected: PASS.

- [ ] **Step 5: Wire `park-lost-wake-stress` and `park-lost-wake-selftest`.**

- [ ] **Step 6: Run** SC1 to SC6, plus every gate wired so far. `park-scale-stress` checks threads <= GOMAXPROCS + 2, which now includes the timer thread.

- [ ] **Step 7: Commit**, subject `feat(runtime): park sleeping goroutines on a timer thread and release the worker in select`.

**Gates that stay green:** SC2, all gates wired by B2 and B4, `park-lost-wake-stress`, `park-lost-wake-selftest`.

**Model: opus.** Reason: the sleeper parks with `timer_mu` and the WORKER unlocks it, so the timer thread must never pop an entry whose goroutine context is not saved. The lazy thread start, the monotonic attribute on every condvar, and the lock order timer-then-scheduler must all hold at once.

---

### Task B6: The park shapes under the simulator

**Design section:** 6.7.

**Invariants to keep:**
- `sim-sched-test` and `sim-false-deadlock-probe` stay green.
- The 6.4 shapes run as simulator programs at fixed seeds.
- The `EARLY_UNLOCK` mutant must fail under at least one seed of the committed seed set, and its first failing seed must replay byte for byte.

**Files:**
- Create: `scripts/sim_park_probe.sh` (gate and `--self-test`)
- Modify: `Makefile` (targets `sim-park-probe`, `sim-park-selftest`, in `VERIFY_ALL_DEPS`), `tools/parity-gate-count.txt` (+2), census, `generated.bzl`
- Modify: `tests/sim/README.md` (the new gate and its numbers)

**Interfaces:**
- Consumes: `scripts/sim_probe.sh <program> --seeds N` (unchanged), `build/sim/park_lost_wake_stress` through the existing `build/sim/%` rule, the `EARLY_UNLOCK` sed of Task B2 Step 5.
- The gate: `env -u ...` (the same variable list as the `sim-false-deadlock-probe` recipe) `GOMAXPROCS=2 bash scripts/sim_probe.sh park_lost_wake_stress --seeds 128`.
- The self-test builds a mutant SIM archive the way `scripts/sim_probe.sh --self-test` part (a) builds its mutant (read that code and reuse its build lines, with `--cc "$(CC)"`), runs seeds 1..128, and requires at least one non-pass seed with an identical replay. A control through the same pipeline must pass seeds 1..32.

- [ ] **Step 1: Write the gate and the self-test.**

- [ ] **Step 2: Run the self-test against a tree where the mutant is the tracked code**, to prove the instrument reports the failure: `bash scripts/sim_park_probe.sh --self-test`. Expected: PASS (the mutant fails on a seed, the control passes). If NO seed of 1..128 fails for the mutant, STOP and report the seed range and the verdict counts. Do not widen the seed set without the controller.

- [ ] **Step 3: Run the gate.** `make sim-park-probe`. Expected: PASS, 128 seeds. Record the wall time in `tests/sim/README.md`. If the wall time is more than 120 s, report it before you wire the gate.

- [ ] **Step 4: Wire** `sim-park-probe` and `sim-park-selftest`.

- [ ] **Step 5: Run** SC2 and every gate wired so far, plus `make probe-teeth-probe`.

- [ ] **Step 6: Commit**, subject `test(sim): run the park shapes under seeded schedules`.

**Gates that stay green:** SC2, all wired park gates.

**Model: sonnet.**

---

### Task B7: Run tokens and the handoff for foreign blocking calls

**Design section:** 4c (all), 4d ("A goroutine in a foreign call is NOT in the blocked set"), risk 3, risk 10, risk 11, anti-goal A4. Appendix step 8 (the runtime part).

**Invariants to keep (verbatim rules of 4c):**
- A worker thread runs goroutines only while it holds a token. At init the runtime starts `gomaxprocs` workers, and each one takes one token.
- `goo_sched_enter_blocking`, under the scheduler mutex: (1) the worker gives its token: `tokens_free++`, `has_token = 0`; (2) `nblocking++`; (3) `sched_kick_locked()`. A thread that is not a goroutine: no-op.
- `goo_sched_exit_blocking`, under the scheduler mutex: (1) `nblocking--`; (2) if `tokens_free > 0`, take one and return; (3) else set `requeue = self` and swap to the scheduler context. The thread is then a worker without a token.
- A caller holds no runtime lock across the call, and does not park between enter and exit.
- A worker without a token that waits longer than `GOO_SPARE_IDLE_NS` while `nthreads > gomaxprocs` retires: it decrements `nthreads`, detaches itself, and returns.
- `sched_kick_locked()` runs after every push to the ready queue and after every token release.
- I-H, asserted under the scheduler mutex after each kick: if the ready queue is not empty and a token is free, then some worker is signalled, or a new worker is started, or `nthreads` is at the bound.
- If an enter needs a new thread and `nthreads` is at the bound, the runtime prints `fatal error: runtime: too many goroutines in blocking calls` and exits 2.
- `GOO_MAX_OS_THREADS` (16) stays the clamp on tokens. `GOO_MAX_THREADS` = 144 bounds all worker threads, spares included. The timer thread is not in that count.
- `goo_scheduler_shutdown` signals the waiting workers, joins the workers that are still attached, and leaves the retired spares, which detached themselves.
- The handoff is EAGER: each call takes the scheduler mutex two times.

**A deviation from the spec (see Questions 2):** the spec has ONE `idle_cond` for workers that wait for work and for workers that wait for a token. With one condvar, a kick can wake a worker WITHOUT a token while a worker WITH a token stays asleep beside a non-empty queue, and the goroutine waits. This plan uses two condvars:
- `idle_cond`, counter `nidle`: workers that hold a token and wait for work.
- `token_cond`, counter `nspare_wait`: workers without a token that wait for one (with the `GOO_SPARE_IDLE_NS` timed wait).
- The kick rule becomes: if the ready queue is not empty and `nidle > 0`, signal `idle_cond`. Else, if the ready queue is not empty and `tokens_free > 0`: if `nspare_wait > 0`, signal `token_cond`, else if `nthreads < GOO_MAX_THREADS`, start a worker, else (only from an enter) stop with the A4 message.

**Files:**
- Modify: `include/runtime.h` (`struct goo_scheduler`: `gomaxprocs`, `tokens_free`, `nthreads`, `nblocking`, `token_cond`, `nspare_wait`; declare the two API calls). The worker slot table (`GOO_MAX_THREADS` entries, each `{ goo_thread_t* handle; int state; }`) is a `static` array in `concurrency.c`, beside the `GOO_MAX_THREADS` define, and replaces `os_threads`.
- Modify: `include/goo_os.h` (`goo_worker_tls_t`: `int has_token; int slot;`)
- Modify: `src/runtime/concurrency.c`
- Create: `tests/concurrency/park_handoff_stress.c`, `scripts/park_handoff_stress.sh`
- Modify: `Makefile` (targets `park-handoff-stress`, `park-handoff-selftest`, in `VERIFY_ALL_DEPS`), `tools/parity-gate-count.txt` (+2), census, `generated.bzl`
- Modify: `scripts/assertion-density-baseline.txt`

**Interfaces:**
- Produces (`include/runtime.h`):
  ```c
  // A goroutine calls this immediately before a call that can block in the
  // kernel or in a foreign library. A thread that is not a goroutine: no-op.
  void goo_sched_enter_blocking(void);
  // The same goroutine calls this immediately after that call returns.
  void goo_sched_exit_blocking(void);
  ```
  Each signature is ONE line, exactly `void goo_sched_enter_blocking(void) {` and `void goo_sched_exit_blocking(void) {`, because the self-tests `sed` them.
- The creator of a worker thread stores the handle in the slot table while it holds the scheduler mutex, so the new thread cannot read its slot before the handle is there.
- `goo_thread_create` NULL: `fatal error: runtime: failed to create new OS thread`, exit 2.

- [ ] **Step 1: Write the failing tests** in `tests/concurrency/park_handoff_stress.c`, shape by `argv[1]`:
  - `pipe` (GOMAXPROCS=1): goroutine A sets an atomic flag, then calls `goo_sched_enter_blocking(); read(pipe_fd, ...); goo_sched_exit_blocking();`. Main waits for the flag (poll each 1 ms), then starts goroutine B, which writes one byte to the pipe. Both finish, exit 0. Without the handoff, A holds the only worker and B never runs.
  - `bound` (GOMAXPROCS=2): 200 goroutines each block in `read` on their own pipe inside enter and exit. The process must exit 2 with stderr exactly `fatal error: runtime: too many goroutines in blocking calls` and one newline.
  - `retire` (GOMAXPROCS=2): 20 goroutines block in `read`, then main writes to every pipe and waits for all 20. Main sleeps 300 ms (three times `GOO_SPARE_IDLE_NS`). `Threads:` in `/proc/self/status` is then at most GOMAXPROCS + 2. Then `goo_scheduler_shutdown()` returns within 1 s.
  - `scripts/park_handoff_stress.sh` runs the three rows with `timeout 20` each. Self-test: (a) control GREEN. (b) the mutant `park_mutant.sh` with both signature lines turned into `{ return;` (count 2) makes the `pipe` row RED by timeout. (c) a `sleep 30` stand-in is RED by timeout.

- [ ] **Step 2: Run to verify RED.**
  Run: `make park-handoff-stress`
  Expected: FAIL. The build fails with `undefined reference to goo_sched_enter_blocking`.

- [ ] **Step 3: Implement** tokens, the two condvars, the kick rule, I-H, enter and exit, spares, retirement, the bound, and shutdown.

- [ ] **Step 4: Run to verify GREEN.**
  Run: `make park-handoff-stress park-handoff-selftest`
  Expected: both PASS.
  Run: every gate wired so far, plus `make sim-park-probe sim-false-deadlock-probe` (the simulator never calls enter or exit, but the worker loop changed).
  Expected: PASS.

- [ ] **Step 5: Wire `park-handoff-stress` and `park-handoff-selftest`.**

- [ ] **Step 6: Run** SC1 to SC6.

- [ ] **Step 7: Commit**, subject `feat(runtime): hand off the run token around foreign blocking calls`.

**Gates that stay green:** SC2, every wired park gate, `park-handoff-stress`, `park-handoff-selftest`.

**Model: opus.** Reason: tokens, two condvars, spare threads that retire and a shutdown that joins only attached workers form a state machine under one mutex. A token can be lost or a thread can be joined after it detached, and neither shows in a short test.

---

### Task B8: The handoff users: `far_transport.c`, `os.ReadLine`, and `far-world-probe`

**Design section:** 4c ("The API", rules for a caller, first users), 6.2, decision 4, Review Focus 4 and 5. Appendix step 8 (gate 6.2).

**Invariants to keep:**
- Each NNG call sits between one enter and one exit. `far_sock(h)` runs BEFORE the enter, because it takes and releases `far_mu`, and no runtime lock may be held across the call.
- `os.ReadLine`: the `read(2)` loop (since 1a28ad93; it was an `fgetc` loop) sits between one enter and one exit. Read the failure `errno` BEFORE `goo_sched_exit_blocking`, then call the exit, then build the result. Every return path calls the exit exactly once (the ENOMEM path inside the loop included). The MISRA 22.x errno rules apply.
- Rows `GOMAXPROCS=2` for worlds 1, 2, 4 and 8 are added to the existing rows. `GOMAXPROCS=1` is added for world 2.
- Self-test: a runtime in which enter and exit are no-ops makes world 2 at GOMAXPROCS=2 RED by timeout.

**Files:**
- Cherry-pick: `41ff4ea9` (adds `examples/far_world_probe.goo`, `scripts/far_world_probe.sh`, the Makefile targets, census and parity edits)
- Modify: `src/runtime/far_transport.c`, `src/runtime/io.c`
- Modify: `scripts/far_world_probe.sh` (GOMAXPROCS rows and self-test part)
- Modify: `scripts/park_handoff_stress.sh` (rows `readline-gomaxprocs1`, `exit-while-reading`)
- Create: `examples/park_readline.goo`
- Modify: `tools/parity-gate-count.txt`, `tests/probes/census.txt`, `tests/probes/generated.bzl` (conflict resolution)

- [ ] **Step 1: Take the far-world gate onto this branch.**
  Run: `git cherry-pick 41ff4ea9`
  Expected: conflicts in `tools/parity-gate-count.txt` (certain), and possibly in `Makefile` (`VERIFY_ALL_DEPS` context) and `tests/probes/census.txt`. Resolve:
  - `Makefile`: keep both sides, with `far-world-probe` and `far-world-selftest` after `far-jacobi-probe`.
  - `tools/parity-gate-count.txt`: the value of `./tools/parity.sh --list-make-gates | grep -c .` on the resolved Makefile.
  - Census and `generated.bzl`: regenerate with the Global Constraints commands.
  Then `git add` the resolved paths and `git -c commit.gpgsign=false cherry-pick --continue`.

- [ ] **Step 2: Write the failing tests.**
  - `scripts/far_world_probe.sh`: add the rows `GOMAXPROCS=2` for worlds 1, 2, 4, 8 and `GOMAXPROCS=1` for world 2 (environment prefix on `run_world`). Add self-test part: `park_mutant.sh src/runtime/concurrency.c` with the two enter and exit signature lines turned into `{ return;` (count 2), relink the fixture with `GOO_RUNTIME`, and require world 2 at GOMAXPROCS=2 to be RED by timeout. A control archive through the same pipeline is GREEN at the same row.
  - `examples/park_readline.goo`: goroutine R calls `os.ReadLine()` once. Goroutine C counts to 1,000 and sends the result to main. Main prints the count with `fmt.Println` and returns. Rows in `scripts/park_handoff_stress.sh`: `readline-gomaxprocs1`: `(sleep 10) | GOMAXPROCS=1 timeout 3 ./park_readline` prints `1000`, exit 0 (Review Focus 4 and 5: main returns while R waits in `read(2)`). `readline-eof`: `GOMAXPROCS=1 ./park_readline < /dev/null` prints `1000`, exit 0.

- [ ] **Step 3: Run to verify RED.**
  Run: `TMPDIR=/tmp make far-world-probe` (the Global Constraints explain the short `TMPDIR`)
  Expected: FAIL at a `GOMAXPROCS=2` row (world 2 or higher) or at `GOMAXPROCS=1` world 2.
  Run: `make park-handoff-stress`
  Expected: FAIL at `readline-gomaxprocs1` by timeout.

- [ ] **Step 4: Implement** the brackets in `far_transport.c` (`nng_far_send_f64`, `nng_far_recv_f64`) and in `goo_os_read_line`.

- [ ] **Step 5: Run to verify GREEN.**
  Run: `TMPDIR=/tmp make far-world-probe far-world-selftest park-handoff-stress park-handoff-selftest readline-probe far-transport-test far-transport-asan far-halo-probe far-stencil-r2-probe far-collective-probe far-jacobi-probe`
  Expected: all PASS.

- [ ] **Step 6: Run** SC1 to SC6.

- [ ] **Step 7: Commit** the runtime and probe changes (the cherry-pick is its own commit), subject `feat(runtime): hand off the worker in far send and receive and in os.ReadLine`.

**Gates that stay green:** SC2, every wired park gate, `far-world-probe`, `far-world-selftest`, `readline-probe`.

**Model: sonnet.**

---

### Task B9: ThreadSanitizer fiber points and `runtime-tsan`

**Design section:** 4g, 6.6, risk 6. Appendix step 9.

**Invariants to keep (verbatim points of 4g):**
- T1: `goo_go`, after `makecontext`: `g->tsan_fiber = __tsan_create_fiber(0)`.
- T2: the start of `scheduler_main_loop`, on each worker thread, spares included: `worker_fiber = __tsan_get_current_fiber()`.
- T3: the worker, immediately before `swapcontext(&sched_ctx, &g->context)`: `__tsan_switch_to_fiber(g->tsan_fiber, __tsan_switch_to_fiber_no_sync)`.
- T4: the worker, immediately after `swapcontext` returns, AFTER the deferred `park_unlock` and BEFORE the `reap` and `requeue` branches: `__tsan_switch_to_fiber(worker_fiber, 0)`.
- T5: the `reap` branch, after T4 and before the stack free: `__tsan_destroy_fiber(reap->tsan_fiber)`.
- The goroutine side has NO annotation before its `swapcontext` in `goo_yield`, `goo_sched_park` and `goo_goroutine_exit`.
- `goo_sched_enter_blocking` and `goo_sched_exit_blocking` switch no stack and get no annotation. The timer thread and the spares are real threads.
- If clang is absent, skip LOUDLY, in the manner of `obj-header-tsan`.
- If T4 does not satisfy TSan, the fallback is approach E (spec section 5). That is a design change: STOP and report. Do not implement approach E in this task.

**Files:**
- Modify: `include/runtime.h` (`struct goo_goroutine`: `void* tsan_fiber;`), `include/goo_os.h` (`goo_worker_tls_t`: `void* tsan_fiber;`)
- Modify: `src/runtime/concurrency.c` (the five points behind one `GOO_TSAN` macro: defined when `__SANITIZE_THREAD__` is defined, or when `__has_feature(thread_sanitizer)` is true; the `<sanitizer/tsan_interface.h>` include sits behind the same test, so a normal build sees no change)
- Create: `tests/concurrency/tsan_race_control.c`, `scripts/runtime_tsan.sh`
- Modify: `Makefile` (targets `runtime-tsan`, `runtime-tsan-selftest`, in `VERIFY_ALL_DEPS`, pinned to clang like `obj-header-tsan`), `tools/parity-gate-count.txt` (+2), census, `generated.bzl`

**Interfaces:**
- Mutant site: the T3 call occurs EXACTLY once in `concurrency.c`, on one line that starts with `__tsan_switch_to_fiber(g->tsan_fiber,` (after indentation).
- The gate builds `runtime.c platform.c goo_os_posix.c deadlock.c concurrency.c channels.c sync.c sync_shim.c time_shim.c` by name with `clang $(CFLAGS) -g -fsanitize=thread`, links `chan_mt_stress.c`, `fanin_stress.c` and `park_scale_stress.c` (n = 500, four shapes), and runs each. Each run must exit 0 and print no `WARNING: ThreadSanitizer` line.

- [ ] **Step 1: Write the failing tests.**
  - `tests/concurrency/tsan_race_control.c`: two goroutines each add 1 to one plain `int` 1,000,000 times with no lock, at GOMAXPROCS=2. Main waits with `goo_scheduler_wait()`.
  - `scripts/runtime_tsan.sh` gate as above. Self-test: (a) positive control: `tsan_race_control` must print `WARNING: ThreadSanitizer: data race`. If it prints nothing, the fiber points are wrong and the gate is blind. (b) a build with the T3 line removed (sed delete, count 1) must print a ThreadSanitizer report of any kind. (c) control: the tracked tree runs `chan_mt_stress` with no report.

- [ ] **Step 2: Run to verify RED.**
  Run: `make runtime-tsan`
  Expected: FAIL. Without fiber points TSan reports false races or stack errors for the stress programs (record the first report in the task notes). If the gate is GREEN with no fiber points, record that, and continue: the self-test part (b) then decides whether the points are needed.

- [ ] **Step 3: Implement** T1 to T5.

- [ ] **Step 4: Run to verify GREEN.**
  Run: `make runtime-tsan runtime-tsan-selftest obj-header-tsan`
  Expected: all PASS.
  If self-test part (b) prints NO report with T3 removed, STOP and report the output. The spec's second control is then false, and the controller decides the replacement. Do not invent one.

- [ ] **Step 5: Wire `runtime-tsan` and `runtime-tsan-selftest`.**

- [ ] **Step 6: Run** SC1 to SC6. SC5 also compiles `concurrency.c` with `clang-18 -fsyntax-only -fsanitize=thread` in the `ci` container (the image has no sanitizer runtime, so the link is not possible there).

- [ ] **Step 7: Commit**, subject `test(runtime): annotate goroutine switches for ThreadSanitizer and gate the runtime under it`.

**Gates that stay green:** SC2, every wired park gate, `runtime-tsan`, `runtime-tsan-selftest`, `obj-header-tsan`.

**Model: opus.** Reason: the order of T4 against the deferred unlock decides whether TSan reads the unlock as "by the wrong thread". The spec marks these points UNVERIFIED, so the implementer must judge TSan output, not only run it.

---

### Task B10: Full verification and the before-and-after measurements

**Design section:** 6.9, risk 4, appendix step 10.

**Invariants to keep:**
- The daemon block count (`bench/daemon/daemon.goo`, 2,000 requests, valgrind "in use at exit") does not change. Measure both builds in ONE sitting. Read the BLOCK count first (project `CLAUDE.md`, "Memory model").
- `findings-probe` on both toolchains, `pthread-return-probe`, `analyzer-lanes-probe`, `safety-baseline-check`, `runtime-seam-probe`.

**Files:** none, unless a check fails. A failure is a report, not a fix in this task.

- [ ] **Step 1: Host net.** Run `make verify-core`. Expected: PASS, except the known `far-shim-probe` path-length failure (Global Constraints). If `far-shim-probe` fails, measure the path length and run `make far-shim-probe` from a detached worktree at a short path to show it passes.

- [ ] **Step 2: CI toolchains.** Run the CI-toolchain findings command, then SC5. Also, in the `ci` container: `PATH=/t/bin:$PATH make CCACHE= CC=gcc-14 LLVM_CONFIG=/usr/bin/llvm-config-18 lexer warning-count-probe`. Expected: all PASS.

- [ ] **Step 3: The daemon block count, one sitting.**
  ```bash
  B=$(mktemp -d)   # keep the path short
  git worktree add --detach "$B/base" "$PARK_BASE"
  make -C "$B/base" lexer
  make lexer
  "$B/base/bin/goo" -O2 -o "$B/daemon_base" bench/daemon/daemon.goo
  ./bin/goo -O2 -o "$B/daemon_park" bench/daemon/daemon.goo
  for b in daemon_base daemon_park; do valgrind "$B/$b" 2000 2>"$B/$b.vg" >/dev/null; grep 'in use at exit' "$B/$b.vg"; done
  git worktree remove "$B/base"
  ```
  Expected: the two block counts are equal. Report both lines verbatim.

- [ ] **Step 4: Throughput, one sitting (risk 4).** Build `tests/concurrency/fanin_stress.c` and the `pingpong-unbuf` shape of `park_lost_wake_stress.c` against both runtime archives (`$B/base/lib/libgoo_runtime.a` and `lib/libgoo_runtime.a`). Run each three times with `/usr/bin/time -f '%e'` at GOMAXPROCS=4. Report the six times for each program. The spec sets no limit, so this is a report.

- [ ] **Step 5: Report** to the controller: the verify-core result, the two toolchain results, the block counts and the times. Do not push. The controller opens the PR and reads CI (`gh run view --json conclusion`).

**Gates that stay green:** all of `verify-core`.

**Model: haiku.** The task only runs commands and reports. A failure goes back to the controller, who sends a fix task to the owner tier.

---

## Self-review notes

- Spec coverage: 4a (B2), 4b channels and nil and main (B2), Mutex and WaitGroup (B4), Sleep and select S1 (B5), 4c (B7, B8), 4d model (A1), detector reach (B4), false-deadlock hook (B2), 4e (B4), 4f seam additions (A2, B2, B5), 4g (B9), 6.1 (A3, B2), 6.2 (B8), 6.3 (A4, B4), 6.4 (A5, B2, B5), 6.5 (A1), 6.6 (B9), 6.7 (B6), 6.8 (B4), 6.9 (B10), decision 4 (B8), decision 5 (Global Constraints). Risk 8 moved to `fix/goroutine-stack-guard`. Risk 9 is B3.
- Names used across tasks: `goo_waitq_t`, `goo_waiter_t`, `goo_tparker_t`, `goo_sched_wait_on`, `goo_sched_wake_waiters`, `goo_sched_wake_one`, `goo_sched_park_forever`, `goo_sched_park` (static), `goo_sched_sleep_ns`, `goo_sched_enter_blocking`, `goo_sched_exit_blocking`, `goo_cond_timedwait`, `goo_gmutex_t`, `sim_block_until`, `scripts/park_mutant.sh`.

---

## Questions for the controller

1. **Phase A gates stay out of `VERIFY_ALL_DEPS` until they are GREEN.** The pre-push hook runs `make verify-core`, so a RED gate in the net blocks every push of this branch. The Phase B task that turns each gate GREEN wires it, with the parity, census and `generated.bzl` edits in that commit. Do you accept this order? The alternative is to wire the RED gates in Phase A and not push the branch until Task B8.
2. **Two condvars for the worker pool (Task B7)**, not the spec's one `idle_cond`. With one condvar, a kick can wake a worker that has no token while a worker that has a token sleeps beside a non-empty queue. Do you accept `idle_cond` plus `token_cond`?
3. **`goo_waitq_t` (head and tail) in place of `goo_waiter_t**` (Task B2).** The tail gives the `sync.Mutex` FIFO wake in O(1). The signature of `goo_sched_wake_waiters` therefore changes to `goo_waitq_t*`, and the two `sed` patterns change with it. Do you accept?
4. **SPIN row parameters (Task A1) differ from the spec table.** The liveness, `HOLD_WORKER`, `LOST_WAKE` and `WAKE_NO_PUSH` rows run with `DETECTOR=0` and a blocking main, because a polling main never reaches an invalid end state. `LOST_WAKE` and `EARLY_UNLOCK` run at `W=2`, because at `W=1` the waker cannot run in the gap. Do you accept these parameters?
5. **Two gates that the spec does not list:** `park-handoff-stress` (Task B7: the handoff without NNG, the A4 bound message, spare retirement, and the first caller of `goo_scheduler_shutdown`), and `sim-park-probe` (Task B6: spec 6.7 as a gate). Together they add 4 entries to the parity count. Do you want both?
6. **Gate names.** The plan keeps the spec names `park-scale-stress`, `park-lost-wake-stress` and `runtime-tsan`. Names that do not end in `-probe` get no census line and no generated Bazel target. Do you want them renamed to `*-probe`?
7. **The all-on-one-channel shape uses a buffered channel of capacity n (Task A4).** With an unbuffered channel and 10,000 receivers, each send broadcasts to every receiver (Ruling 1), about 10^8 wake-ups. Do you accept that change to spec 6.3?
8. **A FIFO ready queue can change a golden output (Task B3).** The plan stops and reports in that case. Do you prefer to keep LIFO and drop risk 9's change?
9. **Project `CLAUDE.md`.** Its "Memory model" and "Key Features" text describe the scheduler (for example the worker-thread block counts). No task edits that file. Do you want a documentation task after B10?

## Controller rulings (2026-11-27)

These answer the questions above. They are binding for every task.

1. Accepted. A Phase A gate stays out of `VERIFY_ALL_DEPS` until the Phase B task that turns it GREEN. That task wires it, with the parity, census and `generated.bzl` edits in the same commit.
2. Accepted: two condvars (`idle_cond`, `token_cond`) in B7. Condition: B7 updates the `FIX=2` model so that a kick and a token release follow the two-condvar rule, and every A1 mutant row still fails.
3. Accepted: `goo_waitq_t` (head and tail) replaces `goo_waiter_t**` in B2. It is internal to the runtime.
4. Accepted: the A1 parameters (`DETECTOR=0` with a blocking main for the liveness and the three negative rows, `W=2` for `LOST_WAKE` and `EARLY_UNLOCK`). Each negative row must fail with its named pan text, or it proves nothing.
5. Yes to both extra gates (`park-handoff-probe` in B7 and `sim-park-probe` in B6).
6. Rename: every new gate name ends in `-probe`, so that the census and the generated Bazel targets include it. `park-scale-stress` becomes `park-scale-probe`, `park-lost-wake-stress` becomes `park-lost-wake-probe`, `park-handoff-stress` becomes `park-handoff-probe`, and `runtime-tsan` becomes `runtime-tsan-probe`. Their self-tests are `<name>-selftest`.
7. Accepted: the all-on-one-channel shape in A4 uses a buffered channel of capacity n. Addition: A4 also keeps an unbuffered all-on-one-channel shape with 1,000 receivers, so that the unbuffered wake path gets stress too.
8. FIFO in B3, and stop-and-report if any golden output changes.
9. Yes: a task B11 after B10 updates the scheduler and memory-model text in the project `CLAUDE.md` to match the new runtime.
10. (User, 2026-11-27.) `select` on an UNBUFFERED channel hangs on main 0e1ac6f2: exit 124 with no output at GOMAXPROCS 1 and 8, where Go prints the value. The cause is that `goo_chan_try_recv` and `goo_chan_try_send` act only when `capacity > 0`. Task B5 fixes the common case: `try_recv` takes the value of the first parked sender on an unbuffered channel and wakes it, and `try_send` gives its value to the first parked receiver and wakes it. B5 adds a golden fixture (a `select` receive against a plain send, and a `select` send against a plain receive, on unbuffered channels, expected output from `go run`) and a `select-unbuf` shape in `park-lost-wake-probe`. Limit that stays until S2: a `select` against a `select` on the same unbuffered channel cannot meet, because neither side is parked. The PR states this limit.
11. (Controller, after Task A1.) The `FIX=2` model makes the detector registration (`counted`, `nblocked`) and the park (`G_WAITING`, the token release) ONE atomic step (`register_self` inside `park`). A model step is a promise about the C code. So Task B2 must do the registration and the change to the waiting state in ONE critical section under the scheduler mutex, with no point between them where the goroutine is counted and still running. B2 adds a `GOO_ASSERT` at that point. If B2 cannot do this, B2 stops and reports, and the model goes back to two steps with an oracle that counts a goroutine that is registered and still running.
12. (Controller, after the B2 review.) Between B2 and B4, a goroutine that holds a `sync.Mutex` and parks on a channel can hang the program, because `sync.Mutex` is still an OS mutex that blocks a whole worker (review finding 1, with an interleaving at GOMAXPROCS=2). This is a known state inside the branch. The branch merges to main only as a whole, after B10, so B4 is in place first. No partial merge of Phase B to main.
13. (Controller, from the B2 review.) Task B7: the token release must happen at the deferred unlock, after `swapcontext`, and not earlier. The ruling-11 argument depends on it: until the deferred unlock, the goroutine holds its wait-list lock, so no waker can reach it.
14. (Controller, from the B7 review.) `goo_scheduler_shutdown` joins a worker that is inside a foreign call; if that call never returns, shutdown hangs with no message. No production caller of shutdown exists yet. Before any production path calls shutdown, give it a bound (stop with a message after a timeout) or skip workers in a foreign call, with a row. Also: `goo_sched_exit_blocking` may resume on another OS thread, so errno must be read before it (B8 wrappers).
15. (Owner, 2026-11-27 22:12.) Task B9 is DEFERRED. The fiber points of design 4g do not satisfy ThreadSanitizer: with T4 after the deferred `park_unlock`, TSan fails its CHECK `tsan_rtl_proc.cpp:46` (a second worker enters the fiber before the first leaves it); with T4 before it, TSan reports an unlock by a wrong thread. T3 with `no_sync` also gives a false race on `g->current` (flag 0 removes it). The work is on branch `wip/parking-b9-tsan` (9b5ab4c2), not for merge. Phase B merges after B10 WITHOUT the `runtime-tsan` gate; the existing `obj-header-tsan` gate still runs. The choice between approach E (two-phase handshake, its own SPIN model) and a TSan-only build that keeps a thread per blocked goroutine (approach D under `-fsanitize=thread`) is made when the `goo test -race` work starts.
16. (Controller, from the whole-branch review, recorded and not fixed: U1.) A rendezvous sender can panic with `send on closed channel` after a receiver took its value. The sender wakes, finds `rv_full` set again by a SECOND sender, and finds the channel closed, so the test `if (ch->rv_full)` after the wait loop reads the second sender's value as its own (channels.c about :362-374 and :559-570). The same shape exists on main for two plain senders, so the parking work did not introduce it. The fix needs a per-send ticket or a per-sender slot, which is a channel redesign and out of scope for this branch. Track it as its own task.
17. (Controller, from the whole-branch review, recorded and not fixed: U2.) `nng_far_close` calls `nng_close` while the calling goroutine still holds its run token (far_transport.c about :186-188). A close that blocks inside nng holds a token, and with GOMAXPROCS=1 it holds the only worker. No current gate shows a stall in this call, and nobody measured how long `nng_close` can block. If a later gate shows a stall, wrap the call in `goo_sched_enter_blocking` and `goo_sched_exit_blocking` as the other far calls do. Track it as its own task.
