# Simulated Network, Stage 1: Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A program that imports `far` runs under `--sim`, and a message that a close loses ends the run as `deadlock` with the lost message in the trace.

**Architecture:** `src/runtime/sim/sim_far.c` defines the six `goo_far_*` functions over the coroutine scheduler and its virtual clock. A receive with no message on its way is a new wait state, `SIM_WAIT_PEER`. The deadlock check of the scheduler asks the OS seam how many threads are in that state, in the same way as it asks for the live threads.

**Tech Stack:** C23, the simulator in `src/runtime/sim/`, Bazel, bash gates, Goo test programs.

**Spec:** `docs/superpowers/specs/2026-12-24-simulated-network-design.md`, sections 5, 7 and 12.

## Global Constraints

- The behaviour of a production build does not change. `libgoo_runtime.a` keeps its list of objects.
- No random loss of a message in the middle of a connection.
- The model reports no failure that the real transport cannot have.
- The same seed gives the same trace, byte for byte. A program without `far` keeps the trace bytes that it has now.
- Error texts are equal to those of `src/runtime/far_transport.c`, character for character.
- Send buffer 128, receive buffer 128, 64 sockets, limit of `CloseAfterPeer` 10,000 ms.
- `SIM_THREADS_MAX` is 146: `GOO_MAX_THREADS` (144), main and the timer thread.
- User-facing diagnostics go through `diag_emit`, and `catalogue/diagnostics.tsv` stays equal to the source.

## Review Focus

1. Main receives on a socket directly (it is a thread and not a goroutine) while a goroutine polls a `select`. The run must be `deadlock` when no message comes. Test: `dead_far_main.goo`, Task 3.
2. A message is on its way for a long time while each other goroutine polls or waits. The run must pass. Test: `live_far_slow.goo`, Task 3.
3. A goroutine fills a buffered channel and then waits in `far`, while a `select` polls that channel. The run must pass. Test: `live_far_stale_round.goo`, Task 3.
4. A new pair of sockets uses the URL of a pair that closed, and a stale handle must not reach the new socket. Test: row `reuse` of `far_contract.goo`, Task 2.
5. 129 sends with a peer that does not read yet must wait and then continue, with no loss and no change of sequence. Test: row `backlog` of `far_contract.goo`, Task 2.

---

### Task 1: The simulator holds each thread of the scheduler, and keeps the events

**Files:**
- Modify: `src/runtime/sim/sim.h`, `src/runtime/sim/sim_sched.c`, `src/runtime/sim/README.md`
- Test: `tests/sim/sim_sched_test.c`

**Interfaces:**
- Produces: `SIM_THREADS_MAX` = `SIM_WAITERS_MAX` = `146u`. `SIM_EVENTS_MAX` = `4096u`. `void sim_trace_event(const char* what, uint64_t a, uint64_t b)`: a note that the trace keeps when the ring drops it. The header gets the field ` kept_events=N` after `retained=`, only when N is not 0. The trace body starts with those N events, oldest first, then the ring. `sim_trace_note` does not change, because `sim_quantum_probe` needs a note that the ring drops.

- [ ] **Step 1: Failing tests** in `sim_sched_test.c`, in the style of the file (one child process for each case):
  - `thread_table`: spawn 145 threads that end at once, exit 0. Spawn 146 threads, exit 15 and header `verdict=limit-threads`.
  - `kept_events`: write `sim_trace_event("mark", 7, 9)`, then 70,000 yield points. The first line after the header block ends in `mark - a=7 b=9` or its equal, the header has `kept_events=1`, and `records` is more than `retained`.
  - `no_kept_events`: the same with 10 yield points. The header does not contain `kept_events`, and the event is in the trace one time.
- [ ] **Step 2:** Run `tools/bazel_local.sh test //tests/sim:sim_sched_test`. Expected: FAIL in `thread_table`.
- [ ] **Step 3:** Set the two constants. Add a second ring, filled by `sim_trace_event`. `trace_write` writes each event whose record index is below `g_trace_count - retained` before the ring.
- [ ] **Step 4:** Run `//tests/sim/...` and `//tests/probes:sim_quantum_probe`. Expected: PASS.
- [ ] **Step 5:** Commit `feat(sim): hold 146 threads and keep the events of a long run`.

### Task 2: The model of the network

**Files:**
- Create: `src/runtime/sim/sim_far.c`, `tests/sim_cli/far_contract.goo`, `scripts/sim_far_probe.sh`
- Modify: `src/runtime/sim/BUILD`, `src/runtime/BUILD` (`goo_runtime_sim_archive`), `Makefile` (`SIM_RUNTIME_OBJS`), `src/compiler/goo.c` (remove `sim_refuses_far` and its two calls), `catalogue/diagnostics.tsv`, `tests/cli/cli_test.sh`, `tests/probes/BUILD`

**Interfaces:**
- Consumes: `sim_block`, `sim_block_until`, `sim_wake_all`, `sim_now_ns`, `sim_random_below`, `sim_trace_event`, `goo_sched_enter_blocking`, `goo_sched_exit_blocking`.
- Produces: the six functions of `include/far_transport.h`. `SIM_WAIT_PEER` in `enum sim_state`, before `SIM_SLEEP`: the state of a wait that no message on its way can end. A wait with a deadline uses the same state with `sim_block_until`. Events: `far_listen`, `far_dial`, `far_connect`, `far_lost`, `far_close`, `far_wait`. Notes: `far_send`, `far_recv`. The first number is the handle. The second is the message number, the count, or the handle of the peer.

The rules that the tests do not fix:

- Each endpoint has a send buffer (`out`) and a receive buffer (`in`, with an arrival time for each message). A receive buffer survives a change of the peer.
- Only the front message of `out` has a departure time. It gets one when it is at the front, the connection is up, and `in` of the peer has fewer than 128 messages.
- `settle(e)` processes each departure of `e` that is due. Each public function calls it for the endpoint and its peer before it decides.
- A closed peer is seen after the last arrival plus a delay. A message that departs between the close and that moment is lost. Later messages stay for the next peer.
- A delay is log-uniform from 1 µs to 16.8 ms.

- [ ] **Step 1: Failing test.** `far_contract.goo` prints one line for each row, and takes the URL prefix from `os.Args[1]`. Rows: `fifo` (5 values each way), `dial_first`, `no_peer` (128 sends with no peer return), `backlog` (300 sends to a reader that starts after 1 s), `closed_after`, `closed_during`, `peer_closed` (values that arrived stay readable), `reuse`, `in_use` (second listen on one URL), `bad_url` (`bogus://x`, the empty string), `table` (the 65th socket), `after_peer` (the last value arrives), `after_peer_alone` (returns at once), `next_dialer` (a second dialer waits for its turn). With `os.Args[2]` it does one refused act instead: `send_invalid`, `recv_invalid`, `send_closed`, `close_closed`, `after_peer_closed`.
- [ ] **Step 2:** `sim_far_probe.sh contract` builds it two times, with and without `--sim`. It compares stdout, stderr and exit code of the production run with seeds 1 to 40, for the row run and for each refused act. Run it. Expected: FAIL, `package far is not available under the simulator`.
- [ ] **Step 3:** Write `sim_far.c`. Remove the refusal and its rows, and change the two CLI tests into one that builds and runs `far_import.goo` under `--sim`.
- [ ] **Step 4:** Run the probe, `make test`, and `//tests/sim/...`. Expected: PASS.
- [ ] **Step 5:** Commit `feat(sim): a model of the far transport`.

### Task 3: A wait in `far` counts as quiet

**Files:**
- Modify: `include/goo_os.h`, `src/runtime/goo_os_posix.c`, `src/runtime/sim/sim_os.c`, `src/runtime/sim/sim.h`, `src/runtime/sim/sim_sched.c`, `src/runtime/concurrency.c`, `include/runtime.h`, `src/runtime/sim/sim_far.c`
- Test: `tests/sim_cli/shapes/*.goo`, `SHAPES_MIN` in `scripts/sim_deadlock_probe.sh`

**Interfaces:**
- Produces: `int goo_os_quiet_waits(void)`: the threads in a foreign call that only another thread of this process can end. Production returns 0. The simulator returns `sim_threads_waiting(SIM_WAIT_PEER)`, which leaves out a wait with a deadline.
- Produces: `void goo_sched_foreign_wait_begin(void)`: steps the quiet epoch. `sim_far.c` calls it one time in each receive and each full send, before the first check of the state.
- `sched_no_progress_check_locked` and the poll loop of `goo_scheduler_wait` add `goo_os_quiet_waits()` to the quiet ones.

- [ ] **Step 1: Failing tests.** `dead_far_recv.goo` (a goroutine receives, nobody sends, another polls a `select`), `dead_far_main.goo`, `dead_far_peer_closed.goo` (the peer closed, a `select` polls), `live_far_slow.goo` (200 messages, a `select` with no default polls the channel of the reader), `live_far_stale_round.goo`, `live_far_ring.goo` (three goroutines pass one value around over sockets while a `select` waits for the end).
- [ ] **Step 2:** Run `//tests/probes:sim_deadlock_probe`. Expected: FAIL, the `dead_far_` shapes give `time-limit`.
- [ ] **Step 3:** Implement the interfaces. Extend the comment NO PROGRESS with the argument for a foreign wait: it changes no channel between the epoch step and its return.
- [ ] **Step 4:** Run the probe again. Expected: PASS. Then remove the call of `goo_sched_foreign_wait_begin` by hand: `live_far_stale_round` must fail. Put it back.
- [ ] **Step 5:** Commit `feat(sim): a wait for a lost message is a deadlock`.

### Task 4: The gate for `RunFar`

**Files:**
- Create: `tests/sim_cli/far_world.goo`, `tools/teeth/sim-far/sim-far-probe.patch`
- Modify: `scripts/sim_far_probe.sh`, `tests/probes/BUILD`, `BUILD` (`verify_core`), `tools/families.tsv`, `tests/sim_cli/BUILD`

**Interfaces:**
- Consumes: `lanes.RunFar`, the contract mode of Task 2.
- Produces: gate `sim-far-probe` = `//tests/probes:sim_far_probe`, a `test_suite` of `sim_far_contract`, `sim_far_world` and `sim_far_selftest`.

- [ ] **Step 1:** `far_world.goo` runs each rank as a goroutine and compares each value and the number of rounds with the serial result, bit for bit. The mode `world` runs world 1 (20 seeds), world 2 (300 seeds) and world 4 (60 seeds). Each must exit 0. Seeds 1 to 5 run two times, and the traces must be equal.
- [ ] **Step 2: The control.** The patch puts the teardown of `lanes.go` from before PR #623 back. Under it the mode must be red, and the FAIL line must say `deadlock`. The trace of the first red seed must contain a `far_close` with a second number above 0.
- [ ] **Step 3:** Measure two distributions of the delay (all log-uniform, one in four): hangs in 1,000 seeds under the control, virtual time and wall time under the present teardown. Record the numbers in the README of the simulator. Result: one in four saves 40 % of the virtual time and finds 159 hangs in place of 402, so all delays stay log-uniform.
- [ ] **Step 4:** Run `./tools/family_parity.sh 'script probe (sim far)' --bazel-only`. Expected: green, red under the control, green.
- [ ] **Step 5:** Commit `test(sim): run RunFar worlds under the simulated network`.

### Task 5: The report names the lost messages

**Files:**
- Create: `src/compiler/sim_network_report.c`
- Modify: `include/sim_driver.h`, `src/compiler/sim_driver.c` (`print_failed_seed`), `src/compiler/goo.c` (`print_sim_replay_line`), `src/compiler/BUILD`, `src/runtime/sim/sim_far.c` (`far_wait` becomes an event)
- Test: mode `report` of `scripts/sim_far_probe.sh`

**Interfaces:**
- Produces: `void sim_print_network_report(FILE* out, const char* prefix, const char* trace_dir, uint64_t seed)`. It reads the trace and prints at most 4 losses and at most 4 waits, and nothing when there are none. The driver calls it for the verdicts `deadlock`, `step-limit` and `time-limit`.

This is not a list of the last events, as the design shows. It names the cause.

- [ ] **Step 1: Failing test.** `far_lost.goo` loses 3 messages at a close, and its reader then waits. `goo run --sim` prints a line that matches `^goo: sim: step [0-9]+: socket 1 closed and lost 3 messages for socket 0$`, and a line that matches `^goo: sim: at the end: socket 0 waits for a message from socket 1, which closed at step [0-9]+$`. `goo test --sim` prints the same two facts under the line of the seed. A deadlock with no socket prints neither.
- [ ] **Step 2:** Run it. Expected: FAIL, no such line.
- [ ] **Step 3:** Implement it.
- [ ] **Step 4:** Run the probe, `sim_deadlock_probe` and `make test`. Expected: PASS.
- [ ] **Step 5:** Commit `feat(cli): name the lost messages of a failed seed`.

### Task 6: Documentation and the complete checks

- [ ] `docs/reference/simulation.md`: what `far` does under `--sim`, how to write a test with ranks as goroutines, the limits of section 5. `src/runtime/sim/README.md`: the limits table, the new source file, the numbers of Task 4. `docs/lanes.md`: one paragraph on the test.
- [ ] Run the complete local checks, a review of the diff, and open the PR.

### Task 7: `--fault` with five network faults (second PR)

The owner approved the fault design on 2026-12-24: a command-line option first, always with `--sim`, and no fault switch in the normal runtime. This task is its first group.

**Files:**
- Create: `include/sim_faults.h` (the names and the parser of the list, for the compiler and the simulator), `scripts/sim_fault_probe.sh`, `tests/sim_cli/far_numbers.goo`, `tests/sim_cli/far_resend.goo`
- Modify: `src/runtime/sim/sim_far.c`, `sim_sched.c` (the draw, and `faults=` in the header), `sim_main.c` (`GOO_SIM_FAULTS`), `src/compiler/goo.c`, `sim_driver.c`, `sim_network_report.c`

**Rules:**
- Each fault that is on occurs at 1 departure in 64, from the seed. A run without `--fault` draws nothing, so its trace keeps its bytes.
- `loss`: the message does not arrive. `repeat`: it arrives two times. `late`: it takes 100 times longer, and the messages after it wait, because a connection keeps the sequence.
- `disconnect`: the connection breaks. What did not arrive is lost, both ends see it later, and what they send until then is lost. The two connect again.
- `split`: the ranks are in two groups for 1 ms to 537 ms. Each connection between the groups breaks, and it connects again only after that time. A rank is the goroutine that opened the socket. One split occurs at a time.
- Each fault is an event `fault_<name>` in the trace. The report of a failed seed prints the last four.

- [ ] **Step 1: Failing tests.** `sim_fault_probe.sh effects`: `far_numbers.goo` sends 400 numbers and counts those that are lost, repeated, out of sequence or late. Over 40 seeds each fault changes its own counts and no other, and a run with no fault has zeros. `recover`: `far_resend.goo` (a number, a confirmation and a time limit) gives the correct sum under each fault and under all five. `report`: the lines `fault loss: message N of socket 1`, and the option in the replay line. `make test`: the errors of the option.
- [ ] **Step 2:** Run them. Expected: FAIL.
- [ ] **Step 3:** Implement the rules.
- [ ] **Step 4:** All three modes, `sim_far_probe` and `sim_deadlock_probe` are green. The traces of `far_world` without `--fault` are equal to those before this task.
- [ ] **Step 5:** The control patch (`sim_fault_draw` is always false), the families row, the documents, and the PR.
