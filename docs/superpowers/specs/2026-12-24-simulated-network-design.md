# Design: a time machine for Goo programs

Status: the owner approved approach A and the spike on 2026-12-24. The spike is complete (section 12). The owner approved stage 1 on the same day, with the three changes of section 12. Stages 2 and 3 are not approved.

## 1. Intent

A test must find a rare defect of a distributed Goo program and show the event that causes it. The user can then change that event and see a different result.

The reason is issue #621. A rank of `lanes.RunFar` waited for ever in about one of 6,000 runs. A delay tool and byte counts were necessary to find the cause. `--sim` could not help, because it refuses each program that imports `far`.

## 2. Goals, non-goals, anti-goals

Goals:

1. `goo run --sim` and `goo test --sim` accept `far` and `lanes.RunFar`.
2. A user can stop a run at one event, and can change one choice of a run.
3. A search uses the same changes to find a failure faster than random seeds.

Non-goals for this design:

- To find defects in NNG. The first hang of #621 was in NNG, and this design does not find it.
- To record a run in production and replay it.
- To find data races on plain memory. Only calls of the seam are scheduling points.
- To simulate files or the wall clock.

Anti-goals. The work fails if one of these is true, also when each test is green:

- The model reports a failure that the real transport cannot have.
- The model is too kind, and it does not find the second hang of #621.
- The behaviour of a production build changes.

## 3. How it works today

- The simulator runs each thread as a coroutine on one real thread. One seed drives each random draw (`sim_random_u64` in `src/runtime/sim/sim_sched.c`). The same seed gives the same trace, byte for byte.
- `far` calls go through the table `goo_far_transport_ops` (`include/far_transport.h`). NNG is the only implementation.
- The simulator archive leaves out `far_transport.o`. `sim_refuses_far` in `src/compiler/goo.c` refuses the import.
- `RunFar(p, steps, rank, world, urlBase, body)` gets its rank as an argument. `goostd/lanes/lanes.go` has no package variable.

## 4. Approaches

| | A. A model of the network | B. NNG in the simulator | C. One simulator for each rank |
|---|---|---|---|
| What | A second implementation of the table, in the simulator | Replace the thread, lock and socket layer of NNG with the seam | A coordinator puts the messages of N processes in sequence |
| For | Small. The seed controls each delivery. | Finds defects in NNG too | Real processes, and a rank can crash |
| Against | Can differ from NNG | Large, and new work for each NNG version | Two layers must agree on the sequence |

Choice: A. The owner approved it on 2026-12-24. Section 7 has the checks that keep the model honest.

## 5. Stage 1: the simulated network

New file `src/runtime/sim/sim_far.c`. It defines the six `goo_far_*` functions of `include/far_transport.h`. The simulator archive contains it in place of `far_transport.o`. `sim_refuses_far` goes away.

All ranks run in one simulated process. The test starts each rank as a goroutine:

    for r := 0; r < world; r++ {
        go run(r, world, "ipc://sim", done)
    }

A program that expects one process for each rank (it reads its rank from `os.Args`) needs such a test function. It does not run in the simulator without a change.

### Rules of the model

Each rule copies a behaviour of NNG pair sockets that our code depends on.

| Event | Rule |
|---|---|
| Send | The message goes into the send buffer. It leaves the buffer after a delay from the seed. It arrives after a second delay from the seed. |
| Full send buffer (128) | The send waits, because NNG waits. The wait is between `goo_sched_enter_blocking` and `goo_sched_exit_blocking`. |
| Full receive buffer (128) | The next message stays in the send buffer. The kernel holds more messages than this for a real socket, so the model is the strict case. |
| Sequence | Messages of one connection arrive in the sequence of the sends. |
| Receive | Waits until a message arrives. The wait is between `goo_sched_enter_blocking` and `goo_sched_exit_blocking`, as in production. |
| Local close | Each message in the send buffer is lost. A receive that waits gives "far: closed". |
| Close by the peer | A receive continues to wait. Messages that arrived stay readable. |
| `CloseAfterPeer` | Waits for the disconnect of the peer, with the limit of 10 s on the virtual clock. With no connected peer it closes at once. |
| Dial before listen | The dial tries again until a listener exists. |

A message is never lost in the middle of a connection, because an `ipc://` socket does not lose one. So the model loses one only at a close, or with `--fault`.

Faults are off by default. `--fault=<list>` turns them on: `disconnect`, `late`, `loss`, `repeat` and `split`. The rules are in `docs/reference/simulation.md`. `RunFar` does not promise to survive a fault, so they are for other programs.

Each send, delivery, loss, receive and close writes one trace record with the rank handle and the message number.

### What the user sees

    $ goo test --sim --seeds=1000 .
    FAIL seed 2211: deadlock
      event 1204  close     socket 1, 1 message lost
      event 1206  wait      receive on socket 0
    replay: goo test --sim --seed=2211 .

### Limits of stage 1

- All ranks share one table of 64 sockets, so `RunFar` runs for a world of 16 at most.
- The model compares two URLs byte by byte. It does not know that two names can be one address, and it has no errors of a file system.
- The default time limit of a run is 10 s of virtual time, and `CloseAfterPeer` also waits for 10 s. So a peer that never disconnects gives `time-limit`.

## 6. Stages 2 and 3

### Stage 2: stop at an event, change a choice

A run is one seed and a list of changes. No saved state is necessary, because the same seed gives the same run.

- `--stop-at=N` runs to event N. It prints the state of each goroutine and socket, and the other possible choices at that event.
- `--change=N:K` takes choice K at event N. The simulator still makes the random draw of that event and ignores it, so that the later draws stay the same.
- "Go back" is a new run to a smaller N. The cost is one run. A run takes milliseconds in general, and the step limit (1,000,000) bounds it.

A choice is one of: which thread runs next, a preemption, which waiter wakes, and a network delay.

### Stage 3: directed search

`goo test --sim --explore` runs the program one time and reads its choices. It then changes one choice at a time. It starts near the events that touch the same socket, channel or mutex. It keeps the changes that gave a new sequence. It stops at the first failure or at a limit. Then it removes each change that is not necessary for the failure.

The search reports how many runs it made. It never says that a program is free of defects. A line such as "1 of 4,096 futures" is correct only if the search counted all of them, so the output does not say it.

## 7. Checks that keep the model honest

1. **One set of tests, two transports.** The scenarios of `tests/runtime/far_transport_test.c` run on NNG and on the model. The two transports must agree on each result and each error text.
2. **The known defect.** With the teardown of `RunFar` from before PR #623, the search over 1,000 seeds must find a deadlock. With the present teardown, it must find none. This check is the control patch of the new gate.
3. **The same answer.** `RunFar` in the simulator gives the same bits as the serial result, for worlds 1, 2 and 4.
4. **Replay.** The same seed gives the same trace hash two times.
5. **Production.** The list of objects in the production archive does not change.

## 8. The riskiest assumption, and the spike

A `far` receive that waits keeps one thread until the message arrives, and the scheduler starts another thread for the other goroutines. Production permits 144 threads: 16 workers, and 2 for each of the 64 sockets. The simulator permits 18 (`SIM_THREADS_MAX`), and 8 workers, main and the timer use 10 of them.

In production, each rank has its own process. In the simulator, all ranks share the 18 threads. World 2 needs about 4 waiting threads, and world 4 needs about 12. These two numbers are estimates from the number of sockets.

A full table gives the verdict `limit-threads`, so it does not hide as a false deadlock. But world 4 then cannot run.

Spike, before other work: a throwaway `sim_far.c` with only send, receive and close. Two questions:

1. Does the old teardown give a deadlock within 1,000 seeds in world 2?
2. Does world 4 fit in the thread limit?

If the answer to 1 is no, stop and look at approach B. If the answer to 2 is no, raise the limit of the simulator. Each thread costs 256 KiB of stack, so 144 threads cost 36 MiB.

## 9. Sequence of the work

| Step | Content | Proof |
|---|---|---|
| 0 | The spike of section 8. Its code goes away. | The two answers |
| 1 | Stage 1 | Checks 1 to 5 of section 7 |
| 2 | Stage 2 | A change at one event turns the seed of a known failure green, and removes nothing before that event from the trace |
| 3 | Stage 3 | It finds the old hang of #621 in fewer runs than random seeds, measured for 20 start seeds |

Each step is useful if the next one never comes. Each step is one PR or a few PRs.

## 10. Left to the builder

The distribution of the delays (start with the log-uniform one of the preemption), the layout of the trace records, and the names of the internal functions.

## 11. Decisions for the owner

1. Approach A, B or C. Recommendation: A.
2. The name of the search option: `--explore`. Recommendation: keep it.
3. Priority against the other work: the kernel features (part A), and the open issues. Recommendation: do the spike after the repairs of #615 and gap 34, and decide with its two answers.

## 12. Result of the spike, 2026-12-24

The model was 150 lines of C. The program was `far_world_probe` with each rank as a goroutine. Code: `simnet-spike/` next to this file.

| Teardown of `RunFar` | World 2, 1,000 seeds | World 4, 200 seeds |
|---|---|---|
| Present (PR #623) | 0 hangs | 0 hangs |
| Before PR #623 | 431 hangs, first at seed 2 | 79 hangs, first at seed 1 |
| Present, with a plain close in the last step | 588 hangs, first at seed 1 | 134 hangs, first at seed 1 |

- Each hung run lost a message at a close, and no other run lost one. So the hangs have the cause of #621.
- Each run that completed gave the bits of the serial result.
- The same seed gave an identical trace in 8 of 8 pairs.
- 1,000 seeds take between 4 s and 14 s.

**Question 1: yes.** The simulator finds the old hang, in the first or second seed.

**Question 2: no.** All 200 runs of world 4 stopped with `limit-threads` at 18 threads. With 146 threads (production has 144, plus main and the timer), all of them run.

Three facts change stage 1:

1. **The verdict is `time-limit`, not `deadlock`.** A send pump that polls a `select` keeps the clock in motion, although nothing can progress. The check `sched_no_progress_check_locked` must also know the goroutines that wait in `far`. The model can tell it that no message is on its way.
2. **The trace loses the cause.** The hung run polls until 10 s of virtual time, and the ring keeps only the last 65,536 of 362,904 records. The close is not in the trace. A correct `deadlock` verdict repairs this also, because the run then stops at once.
3. **The thread table must grow** from 18 to 146. The stacks are one mapping of 36 MiB, and only used pages take memory.

The rate of hangs says nothing about the real rate. The model uses long delays on purpose.
