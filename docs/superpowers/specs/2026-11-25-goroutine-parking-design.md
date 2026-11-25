# Goroutine parking and worker handoff — design

Date: 2026-11-25. Status: DRAFT for review. Branch: `feat/goroutine-parking`,
worktree `.claude/worktrees/sched-park`, base `origin/main` at `8716231f`.

All line numbers in this document refer to `8716231f`. The author read each
cited line. This document changes no code.

---

## 1. Intent and the measured problem

### 1.1 Intent

A goroutine that waits must not hold an OS thread. GOMAXPROCS must limit the
goroutines that RUN, not the goroutines that WAIT. This is the Go model, and
the user chose it (the hybrid, section 4).

### 1.2 What the runtime does today

- Each goroutine has its own 64 KB stack (`GOO_GOROUTINE_STACK_SIZE`,
  `src/runtime/concurrency.c:24`). `goo_go` allocates it with `goo_alloc`
  and builds a `ucontext_t` with `makecontext` (`concurrency.c:219-275`).
- `goo_scheduler_init` starts `num_threads` pthread workers
  (`concurrency.c:90-121`). `goo_default_thread_count` reads GOMAXPROCS and
  clamps it to `[1, GOO_MAX_OS_THREADS]`, which is 16 (`concurrency.c:27`,
  `:69-87`).
- A worker pops a goroutine from `ready_queue` and runs it with `swapcontext`
  (`concurrency.c:566-628`). The queue is LIFO: `scheduler_add_goroutine`
  pushes at the head and `scheduler_get_next_goroutine` pops the head
  (`concurrency.c:630-650`). An idle worker sleeps 1 ms and polls again
  (`concurrency.c:619`).
- `goo_yield` already saves a goroutine and gives the worker back. It sets
  `t_requeue`, and the worker re-enqueues the goroutine only after
  `swapcontext` saved the context (`concurrency.c:277-298`, `:608-614`).
- A goroutine that WAITS keeps its worker:
  - The five channel wait loops call `pthread_cond_wait` on the worker
    thread: `channels.c:303` (buffered send), `:350` (rendezvous slot free),
    `:375` (rendezvous value consumed), `:450` (buffered receive), `:503`
    (rendezvous receive).
  - `goo_select` polls every case and calls `goo_platform_sleep_ns(200000)`
    between polls (`channels.c:679-716`). The worker sleeps in `nanosleep`.
  - `goo_chan_nil_block` sleeps in a 1 s loop for ever (`channels.c:180-189`).
  - `goo_waitgroup_wait` calls `pthread_cond_wait` (`sync.c:124-136`).
  - `sync.Mutex.Lock` calls `pthread_mutex_lock` through
    `goo_sync_mutex_lock` (`sync_shim.c:70-73`, `sync.c:38-46`).
  - `time.Sleep` calls `nanosleep` through `goo_time_sleep_ns`
    (`time_shim.c:15-18`). The `time.After` goroutine does the same
    (`time_shim.c:55-64`).
  - `far.RecvF64` calls a blocking `nng_recv` (`far_transport.c:151`), and
    `far.SendF64` calls `nng_send` (`far_transport.c:140`).

### 1.3 The measured failure (2026-11-25, from the caller's measurement)

When more goroutines wait at the same time than there are workers, no worker
is free to run the goroutine that would release them. The program hangs. It
prints no "all goroutines are asleep" message.

- A Go program with 8 goroutines, each one waiting on its own channel, and
  main sending to each, hangs at GOMAXPROCS=2 and 4. It prints `done` at 8.
  Go prints `done` at GOMAXPROCS=2.
- `lanes.RunFar` (`goostd/lanes/lanes.go:758`) starts a send pump and a
  receive pump for each boundary. World 2 hangs at GOMAXPROCS<=3, and
  world 4 hangs at GOMAXPROCS<=5. Each limit is exactly the number of
  goroutines that block at the same time in one rank.

### 1.4 Why the detector says nothing

Generated `main` does not call `goo_scheduler_wait`. P3.3 removed that call
(`src/codegen/function_codegen.c:1667-1676`). The poll loop that holds the
abort (`concurrency.c:149-216`) therefore runs only in the C stress tests.
In a generated program, main waits in `pthread_cond_wait`. The only main
check is the instant check in `goo_sched_block_begin`, and it aborts only
when no goroutine exists (`concurrency.c:379-388`). The comment at
`concurrency.c:345-350` names this gap as structural.

---

## 2. Goals, non-goals, anti-goals

### 2.1 Goals

- G1. A goroutine that waits on a channel (send, receive, select), on a
  `sync.Mutex`, on a `sync.WaitGroup`, or in `time.Sleep` PARKS. It holds no
  OS thread while it waits.
- G2. A goroutine in a real blocking foreign call (today: `nng_recv` and
  `nng_send` in `far_transport.c`) HANDS OFF its run slot. Another thread can
  then run ready goroutines.
- G3. GOMAXPROCS limits running goroutines. It does not limit waiting
  goroutines.
- G4. The 8-goroutine program prints `done` at GOMAXPROCS=1 and 2.
  `far-world-probe` passes at GOMAXPROCS=2 for worlds 1, 2, 4 and 8.
- G5. The deadlock detector stays sound. Its SPIN model covers the new
  protocol.
- G6. `sync.Mutex` becomes goroutine-owned (section 4e). A Go-legal unlock
  from a different goroutine becomes defined behaviour.

### 2.2 Non-goals

- Growable stacks or segmented stacks. The 64 KB fixed stack stays.
- A network poller for general I/O (epoll, kqueue, io_uring).
- Work stealing, per-worker run queues, or a P-local queue. One global ready
  queue stays.
- A change to GOMAXPROCS semantics beyond "it limits running goroutines".
  The parse rules and the clamp in `goo_default_thread_count` stay.
- Preemption. A goroutine in a CPU loop still holds its worker until it
  calls a runtime wait, `goo_yield`, or exits.
- A replacement for `ucontext` (for example a hand-written context switch).
- Wake-one on channels. Channel wakes stay broadcasts (README "Ruling 1").
  Section 4b gives the reason and the later path.
- Main as a goroutine. Main stays on the process main thread (section 4b).
- Parking on Windows. The `ucontext` path is POSIX only today, and it stays
  POSIX only.
- A fix for the `time.After` channel leak (`time_shim.c:44-48` documents it).

### 2.3 Anti-goals (each one is a defect, not a trade-off)

- A1. A lost wake-up. A parked goroutine whose wake condition became true
  must always become ready.
- A2. A detector that aborts a live program. Every abort must be a real
  deadlock (the claim of `tests/models/deadlock_detector.pml`).
- A3. A regression in ARC release behaviour. The ARC probes and the daemon
  block count (`CLAUDE.md`, "Memory model") must not move.
- A4. A silent failure. If the runtime cannot hand off (thread limit), it
  must stop with a clear message. It must not hang without a message.

---

## 3. Constraints

### 3.1 Concurrency gates in `verify-core` that must stay green

The author took this list from `VERIFY_ALL_DEPS` (`Makefile:3254`):

| Gate | What it pins |
|---|---|
| `go-probe` | `go f(args)` runs and is observable |
| `default-thread-count-test` | the GOMAXPROCS / NCPU resolver |
| `mt-scheduler-stress` | the M:N scheduler at 4 threads |
| `yield-stress` | `goo_yield` at 4 threads |
| `chan-mt-stress` | channel send and receive at 4 threads |
| `fanin-stress` | no lost wake-up on multi-sender rendezvous fan-in |
| `false-deadlock-probe`, `false-deadlock-selftest` | the detector does not abort a live program; the self-test mutates `goo_sched_wake_waiters` by `sed` on its signature line |
| `deadlock-poll-probe`, `deadlock-poll-selftest` | the poll loop aborts a real deadlock with exit 2 |
| `deadlock-probe` | main alone on an empty channel aborts with exit 2 |
| `deadlock-goroutine-probe` | main exit abandons a blocked goroutine with exit 0 |
| `select-probe`, `selectsend-reject-probe`, `parallel-select-soak-probe` | select |
| `parallel-soak-probe` | 64-goroutine fan-in |
| `chan-probe`, `chan-elem-probe`, `chan-padded-probe`, `chan-uint-probe` | channel element handling |
| `goo-test-probe`, `goo-testcase-probe` | `goo test`, which uses `longjmp` out of `t.Fatal` (`src/runtime/testing.c`) |
| `far-transport-test`, `far-transport-asan`, `far-shim-probe`, `far-halo-probe`, `far-stencil-r2-probe`, `far-collective-probe`, `far-jacobi-probe` | the far transport |
| `obj-header-tsan` | ARC count races under ThreadSanitizer. It compiles `concurrency.c` and `sync.c` with `-fsanitize=thread` (`Makefile:5198-5215`) |
| `spin-bootstrap-probe`, `spin-deadlock-model-probe` | the SPIN model (section 3.2) |
| `pthread-return-probe` | a shrink-only ratchet on unchecked `pthread_*` returns. Every new `pthread_*` call must check its return |

`far-world-probe` and `far-world-selftest` are NOT on `main` at `8716231f`.
They are on `origin/test/far-world-probe` (commit `41ff4ea9`). Gate G4 needs
that branch merged first.

### 3.2 The SPIN model

`tests/models/deadlock_detector.pml` holds two protocols in one file
(`FIX=0`, `FIX=1`). The README rule is "one file, a second file would
drift". `spin-deadlock-model-probe` requires 0 errors for `FIX=1` at `K=1`,
N=2, 3 and 4, and requires `FIX=0` to fail on `assert(rd)` by name. The
three rulings in `tests/models/README.md` ("The C-level fix") bind this
design:

- Ruling 1. Every wake is a broadcast.
- Ruling 2. The waker needs a waiter LIST, not a waiter count.
- Ruling 3. The poll decides and aborts with the scheduler mutex held.

### 3.3 The analyser findings baselines

`findings-probe` compares against two committed baselines, one for each
toolchain: `scripts/findings-baseline.gcc14-tidy18-cppcheck2.13.tsv` and
`scripts/findings-baseline.gcc16-tidy23-cppcheck2.22.tsv`. New runtime code
must add no finding on either toolchain. `analyzer-lanes-probe` (the gcc
analyser lane) and `safety-baseline-check` also apply.

### 3.4 The build

- `-Werror` and `-Wpedantic` are on (`CLAUDE.md`, "Build System"). CI uses
  gcc-14 and clang 18.1.3. clang 18 warns more than the host clang.
- C23. `swapcontext` is deprecated on some platforms, and every call site
  already carries the `-Wdeprecated-declarations` pragma pair
  (`concurrency.c:253-268`, `:287-296`). New call sites need the same pair.

### 3.5 The simulator branch

`worktree-sim-scheduler` (head `3777d66e`) is NOT merged. It is 36 commits
ahead of `origin/main` and 233 commits behind. Its runtime diff
(`git diff origin/main...worktree-sim-scheduler -- src/runtime include`):

- A new seam header `include/goo_os.h` and a POSIX file
  `src/runtime/goo_os_posix.c`. The seam holds `goo_mutex_*`, a new
  `goo_cond_*` (new, signal, broadcast, wait), `goo_thread_create`,
  `goo_thread_join`, `goo_thread_detach`, `goo_platform_*_ns`, and
  `goo_os_tls()`.
- `goo_os_tls()` returns a `goo_worker_tls_t` with `sched_ctx`, `current`,
  `reap` and `requeue`. These replace the four `_Thread_local` variables in
  `concurrency.c:50-57`.
- `channels.c` and `sync.c` call `goo_cond_*` in place of `pthread_cond_*`.
- `g_scheduler->os_threads` becomes `goo_thread_t**`.
- A grep gate, `runtime-seam-probe`, refuses a direct `pthread_` call or a
  `thread_local` outside the seam. The branch also adds `sim-sched-test`,
  `sim-entry-test`, `sim-false-deadlock-probe` and its self-test.

Every new OS call in this design must go through that seam (section 4f).

---

## 4. The design

### 4.0 Overview

The design has four parts:

1. One WAITER NODE type and one wait-list discipline for every wait site.
2. One PARK primitive for goroutines, and one THREAD PARKER for callers that
   are not goroutines (main, and the threads of the C tests).
3. RUN TOKENS. GOMAXPROCS tokens give the right to run goroutines. A foreign
   blocking call gives its token back, and a spare thread can take it.
4. A TIMER THREAD for `time.Sleep`, the `time.After` goroutine, and the
   select poll interval.

The lock order is: wait-list lock (channel mutex, `WaitGroup` mutex, the
internal lock of a `sync.Mutex`), then timer lock, then scheduler mutex.
The existing order "channel, then scheduler" (`include/runtime.h:687-689`)
is a subset of this order.

### 4a. The park primitive

#### The waiter node

```c
typedef struct goo_waiter {
    goo_goroutine_t*   g;      // non-NULL: a goroutine waits
    goo_tparker_t*     tp;     // non-NULL: an OS thread waits (main, C test thread)
    struct goo_waiter* next;   // the link in ONE wait list
    struct goo_select* sel;    // non-NULL only for a select case (4b)
    int                woken;  // thread waiters only, written under the list lock
} goo_waiter_t;
```

Exactly one of `g` and `tp` is non-NULL. The node lives on the stack of the
waiter. A parked goroutine keeps its stack, so the node stays valid while
the goroutine is on a list. The wait-list lock guards `next` and `woken`.

The node replaces `goo_goroutine::next_waiter` (`include/runtime.h:800`).
The comment there says "a goroutine waits on one condvar at a time, so one
link is enough". Select breaks that rule, because one goroutine waits on
several lists. A node for each case gives each list its own link.
`counted_blocked` stays on the goroutine, because the blocked set is a set
of goroutines, not of nodes.

#### The park call

```c
// Caller: a goroutine. It holds *lk. Its node is on a list that *lk guards.
// If the wait is counted, it called goo_sched_block_begin under *lk.
// Effect: saves the context, gives the worker back, and the WORKER unlocks
// *lk after the context is saved. Returns when a waker made it ready.
// Returns WITHOUT *lk held.
void goo_sched_park(goo_mutex_t* lk);
```

The steps, in this order:

1. The goroutine sets `self->state = GOO_GOROUTINE_BLOCKED`.
2. The goroutine sets the worker-local `park_unlock = lk`. (This is a new
   field in `goo_worker_tls_t` on the simulator branch, or a fourth
   `_Thread_local` on `main`.)
3. The goroutine calls `swapcontext(&self->context, &sched_ctx)`.
4. The worker, back on its own stack, finds `park_unlock` set. It calls
   `goo_mutex_unlock(lk)`, then sets `park_unlock = NULL`. The worker does
   not touch the goroutine after this point.

`reap`, `requeue` and `park_unlock` are three exclusive dispositions. The
worker asserts that at most one is set after each swap.

#### Why no wake-up is lost

The classic race is: the waiter checks the condition and decides to park,
the waker runs and finds nobody, and then the waiter parks for ever. This
protocol closes that race with the lock:

- The waiter checks the condition, links its node, and registers with the
  detector, all while it holds `lk`.
- The waker changes the condition and walks the list while it holds `lk`.
- The waiter releases `lk` only in step 4, after its context is saved.

Thus a waker that changed the condition before the check is seen by the
check. A waker that changes it after the check finds the node on the list.
No third order exists.

#### Why no worker runs a half-saved context

A waker can find the node only while it holds `lk`. The worker releases `lk`
only after `swapcontext` returned on the worker side. So every goroutine that
a waker makes ready has a complete saved context. This is the `t_requeue`
argument (`concurrency.c:41-57`) applied to the park path.

#### POSIX mutex ownership

The goroutine locked `lk` on worker thread W. The worker code that unlocks
`lk` runs on the same thread W, because `swapcontext` does not change the OS
thread. The unlock is therefore legal for a `PTHREAD_MUTEX_DEFAULT` mutex.
After the wake the goroutine can run on a different worker W2. There it
locks `lk` again itself. It never unlocks a mutex that a different thread
locked.

#### How a waker makes a goroutine ready

The waker holds `lk`. It calls the replacement for `goo_sched_wake_waiters`:

```c
// Caller holds the list lock. Removes EVERY node on *list (broadcast).
// Goroutine nodes: leave the blocked set AND join the ready queue, in ONE
// scheduler-mutex section. Thread nodes: woken = 1, then goo_cond_signal.
void goo_sched_wake_waiters(goo_waiter_t** list);
```

For each node, in one walk:

1. Read `next`, `g`, `tp` and `sel` into locals. Unlink the node.
2. If `sel` is not NULL, do a compare-and-swap of `sel->done` from 0 to 1.
   If the swap fails, a different waker already won this select. Skip the
   node and touch nothing else.
3. If `g` is not NULL: under the scheduler mutex, clear `g->counted_blocked`,
   decrement `blocked_goroutines`, set `g->state = GOO_GOROUTINE_READY`,
   append `g` to the ready queue, and call `sched_kick_locked()` (4c).
   The waker does not touch the node after this step. The node is on the
   stack of `g`, and `g` can now run.
4. If `tp` is not NULL: set `node->woken = 1`, then `goo_cond_signal` on the
   parker. The thread cannot leave its wait until it gets `lk` again, so the
   node stays valid.

The removal from the blocked set and the push to the ready queue occur in
ONE scheduler-mutex section. Thus the detector never sees a goroutine that
is out of the set and also out of the ready queue. (That window would only
lower the count, which can only prevent an abort. One section is still
simpler to prove.)

Ruling 1 holds: the walk wakes the whole list. Ruling 2 holds: the list
names each waiter. The protocol keeps the order "remove from the set, then
wake" (`concurrency.c:404-408`).

#### The thread parker (callers that are not goroutines)

```c
typedef struct goo_tparker { goo_cond_t* cond; } goo_tparker_t;  // one per OS thread
```

A thread that is not a goroutine (main, or a thread of a C test) waits like
this, with `lk` held:

```c
node.tp = this_thread_parker(); node.woken = 0; link(&node);
while (!node.woken) goo_cond_wait(node.tp->cond, lk);
```

This is the standard condvar pattern under `lk`, so it loses no wake-up. A
spurious return re-checks `woken`. Only the owner thread waits on its own
condvar, so the condvar can pair with a different `lk` at each wait, which
POSIX permits when the waits do not overlap. The parker is lazily created,
once for each thread, through the seam.

Thread waiters are never counted. That matches today: main "is never a
member of the set and never joins a waiter list" (`concurrency.c:379-381`).

### 4b. Each wait site converted

The pattern is the same at every counted site:

```c
lock(lk);
while (!predicate) {
    goo_waiter_t node = { .g = self };
    link(&list, &node);
    goo_sched_block_begin(self);     // set insertion, under lk then sched mutex
    goo_sched_park(lk);              // returns without lk
    lock(lk);
    goo_sched_block_end(self);       // assert: the waker cleared the bit
}
```

When `self == NULL`, the caller is a thread, and it uses the thread-parker
loop from 4a in place of the last four lines.

`goo_sched_block_end` becomes an assertion for goroutines. A park returns
only after a waker made the goroutine ready, and the waker cleared the bit.
A parked goroutine has no spurious return. This is the model's `FIX=1`
`SPURIOUS=0` case, which proves `assert(counted[_pid] == 0)` in `block_end`
(`deadlock_detector.pml:209-218`). The code keeps the conditional unregister
under `GOO_NEVER`, so a wrong belief degrades into a correct count. (A
woken goroutine can still find its predicate false, because a broadcast
woke several waiters. It then links a NEW node and registers again. That is
a new wait, not a spurious return.)

#### Channels: what replaces the condvar

The two condvars `not_empty` and `not_full` (`include/runtime.h:823-824`)
go. Two wait lists take their place, and they keep their names:

- `recv_waiters` takes the role of `not_empty`.
- `send_waiters` takes the role of `not_full`. It holds both predicate
  classes: "the slot is free" and "my value was consumed". Broadcast keeps
  both classes safe (`channels.c:480-489`, `:516-521`).

Each `goo_sched_wake_waiters(&list); pthread_cond_broadcast(...)` pair
becomes one `goo_sched_wake_waiters(&list)` call. The wake sites are:
`channels.c:98-101` (close, both lists), `:336-337`, `:369-370`, `:491-492`,
`:522-523`, `:562-563` (`goo_chan_try_send`) and `:594-595`
(`goo_chan_try_recv`).

The five loops:

| Loop | Lines today | List | Predicate kept |
|---|---|---|---|
| Buffered send | `channels.c:287-313` | `send_waiters` | `length >= capacity && !closed` |
| Rendezvous, slot free | `:348-352` | `send_waiters` | `rv_full && !closed` |
| Rendezvous, value consumed | `:373-377` | `send_waiters` | `rv_full && !closed` |
| Buffered receive | `:439-460` | `recv_waiters` | `length == 0 && !closed` |
| Rendezvous receive | `:501-505` | `recv_waiters` | `!rv_full && !closed` |

The predicates, the panics and the return values do not change. Only the
three wait lines inside each loop change. The `waiting_on_channel`,
`waiting_for_send` and `state` writes in the buffered loops
(`channels.c:294-299`, `:441-446`) stay as diagnostics.

The `#ifdef GOO_PLATFORM_UNIX` guards around the waits stay. Off UNIX the
runtime has no goroutines, as today.

#### Nil channel

`goo_chan_nil_block` (`channels.c:180-189`):

- A goroutine registers with no list and parks on a private lock for ever.
  It holds no worker. It stays in the blocked set, which is the truth about
  it (`channels.c:181-184`).
- Main keeps today's path: the instant check, then the sleep loop. Main
  holds only the main thread.

#### Select

Today a blocking select polls and sleeps 200 µs on the worker
(`channels.c:714`). The detector never counts it. The design has two steps.

**Step S1, in this series (recommended).** A goroutine replaces the
`goo_platform_sleep_ns(200000)` with `goo_sched_sleep_ns(200000)`, the
timer-based park from "Sleep" below. The goroutine gives its worker back
between polls. The semantics do not change, and select stays outside the
blocked set, as today. Main keeps the plain sleep. This removes the worker
starvation from select with a two-line change.

**Step S2, a later series.** A full parking select, in the Go shape:

1. Collect the distinct channels of the active cases, sorted by address.
   Lock all of them in that order.
2. Try each case with variants of `goo_chan_try_send` and
   `goo_chan_try_recv` that assume the lock is held. If one is ready, do it,
   unlock all, and return its index.
3. If `timeout_ns == 0`, unlock all and return -1.
4. Make one `goo_select` record `{ int done; }` on the stack. Link one node
   for each case on the right list (`recv_waiters` for a receive,
   `send_waiters` for a send). Each node points to the record. Register
   once with the detector. If `timeout_ns > 0`, add a timer that wakes the
   record through the same compare-and-swap.
5. Park. The park must release ALL the locks, so `park_unlock` takes a short
   array of locks in this case.
6. On the wake: lock all again, unlink every own node that is still on a
   list, unlock all, and go back to step 2.

The compare-and-swap on `done` makes sure that exactly one waker makes the
goroutine ready and clears its bit. A waker that loses the swap unlinks its
node and touches no count. S2 needs a model row (4d), and it changes the
detector's reach: a select deadlock then aborts, as in Go.

The current `goo_chan_try_send` and `goo_chan_try_recv` use
`goo_mutex_try_lock` (`channels.c:540`, `:579`). A contended lock reads as
"not ready". A non-blocking select can therefore choose `default` while a
case is ready. This is existing behaviour, outside this design. S2 removes
it for select, because S2 locks the channels before it tries them.

#### sync.Mutex

Section 4e gives the reason. The new type, used only by `sync_shim.c`:

```c
typedef struct goo_gmutex {
    goo_mutex_t*  lk;        // internal, short-hold
    int           locked;    // guarded by lk
    goo_waiter_t* waiters;   // guarded by lk
} goo_gmutex_t;
```

- Lock: under `lk`, if `!locked`, set `locked = 1` and return. Otherwise use
  the counted wait pattern on `waiters`, with the predicate `locked`.
- Unlock: under `lk`, if `!locked`, panic with
  `"sync: unlock of unlocked mutex"` (today's message, `sync_shim.c:94-97`).
  Set `locked = 0`. Wake ONE waiter, in FIFO order.
- Wake-one is safe here, and Ruling 1 does not forbid it. Ruling 1 exists
  because `pthread_cond_signal` does not tell the caller WHICH thread woke.
  With an own list, the waker chooses the node, so it clears exactly the bit
  of the goroutine that it wakes. A mutex has one predicate class, so
  wake-one cannot strand a second class. A woken waiter that loses the lock
  to a new caller links a new node and parks again. The next unlock wakes
  it. No wake-up is lost.
- Main can lock a `sync.Mutex`. It uses the thread-parker loop on the same
  list.
- `goo_mutex_t` stays the internal lock of the runtime (channel, scheduler,
  `WaitGroup`). Its semantics do not change.

#### sync.WaitGroup

`goo_waitgroup_t` (`include/runtime.h:761-765`) loses `cond` and gets
`goo_waiter_t* waiters`.

- `goo_waitgroup_wait` (`sync.c:124-136`) uses the counted wait pattern with
  the predicate `counter > 0`.
- `goo_waitgroup_add` (`sync.c:97-118`) calls
  `goo_sched_wake_waiters(&wg->waiters)` where it calls
  `pthread_cond_broadcast` today (`sync.c:113`).
- New detector reach: today `wg.Wait` is not counted at all, so a
  goroutine stuck in `wg.Wait` never lets the detector abort. After the
  change it is counted. A real `WaitGroup` deadlock then aborts, which is
  Go's behaviour. Gate 6.8 tests this.

#### Sleep

```c
void goo_sched_sleep_ns(uint64_t ns);   // goroutine: park on a timer. Thread: nanosleep.
```

- A goroutine puts `{deadline, g}` into a binary heap under `timer_mu`. It
  signals the timer thread if its deadline is the new earliest. It parks
  with `goo_sched_park(timer_mu)`.
- A sleeping goroutine is NOT in the blocked set. The timer will wake it,
  so it is live. This matches Go: a sleeping goroutine prevents the
  "all goroutines are asleep" abort.
- The timer thread is one OS thread. The runtime starts it lazily, at the
  first timer. It waits on its own condvar until the earliest deadline
  (a timed wait on the monotonic clock). At each expiry it makes the
  goroutine ready under the scheduler mutex. It never runs goroutines. It
  takes `timer_mu`, then the scheduler mutex, which matches the lock order.
- `goo_time_sleep_ns` (`time_shim.c:15-18`) and the `time.After` goroutine
  (`time_shim.c:58`) call `goo_sched_sleep_ns`.
- Main keeps `nanosleep`. Main holds no worker.

#### Main

Main is not a goroutine. It runs on the process main thread, and it stays
there. Main does not use a channel condvar after the change, because the
channel condvars go. Main uses its own thread parker (4a): it links a
thread node on the same list, and it waits on its own condvar with the list
lock. A waker sets `woken` and signals that condvar while it holds the list
lock.

Main holds the main thread only. It never holds a worker, so main can wait
without any effect on GOMAXPROCS. That is why the 8-goroutine program needs
no change for main.

The C stress tests call channel operations from their own `main` and from
goroutines. Both paths work through the same lists.

### 4c. The handoff for foreign blocking calls

#### The API

```c
// A goroutine calls this immediately before a call that can block in the
// kernel or in a foreign library. A thread that is not a goroutine: no-op.
void goo_sched_enter_blocking(void);
// The same goroutine calls this immediately after that call returns.
void goo_sched_exit_blocking(void);
```

Rules for a caller:

- Do not hold a runtime lock across the call. `far_sock` releases `far_mu`
  before it returns (`far_transport.c:70-79`), so `far_transport.c`
  complies.
- Do not park between enter and exit.
- The first users are `nng_far_send_f64` (`far_transport.c:139-146`) and
  `nng_far_recv_f64` (`far_transport.c:148-165`). Each NNG call sits between
  one enter and one exit.

#### Run tokens

The scheduler gets these fields, all guarded by the scheduler mutex:

| Field | Meaning |
|---|---|
| `gomaxprocs` | the number of run tokens, fixed at init |
| `tokens_free` | tokens that no thread holds |
| `nthreads` | worker threads that exist |
| `nidle` | worker threads in `idle_cond` wait |
| `nblocking` | goroutines between enter and exit |
| `idle_cond` | the condvar that idle workers wait on (seam `goo_cond_t`) |

A worker thread runs goroutines only while it holds a token. At init, the
runtime starts `gomaxprocs` workers, and each one takes one token.

The worker loop changes in two ways:

1. An idle worker waits on `idle_cond`. It does not sleep 1 ms
   (`concurrency.c:619`). Without this change every wake costs up to 1 ms,
   because the woken goroutine waits in the ready queue for a worker to
   poll.
2. A worker without a token waits on `idle_cond` for a token. If it waits
   longer than `GOO_SPARE_IDLE_NS` and `nthreads > gomaxprocs`, it retires:
   it decrements `nthreads`, detaches itself, and returns.

#### The one wake rule

`sched_kick_locked()` runs after every push to the ready queue and after
every token release:

- If `nidle > 0`, signal `idle_cond`.
- Else, if `tokens_free > 0` and the ready queue is not empty and
  `nthreads < GOO_MAX_THREADS`, start a new worker thread.

This gives the invariant I-H, which the code asserts under the scheduler
mutex after each kick:

> If the ready queue is not empty and a token is free, then some worker is
> signalled, or a new worker is started, or `nthreads` is at the bound.

#### Enter and exit

`goo_sched_enter_blocking`, under the scheduler mutex:

1. The worker gives its token: `tokens_free++`, `has_token = 0`.
2. `nblocking++`.
3. `sched_kick_locked()`.

The goroutine then makes the foreign call on the same OS thread.

`goo_sched_exit_blocking`, under the scheduler mutex:

1. `nblocking--`.
2. If `tokens_free > 0`, take one and return. The goroutine continues on
   this thread.
3. Else, release the mutex and yield: set `requeue = self` and swap to the
   scheduler context. The thread is now a worker without a token, and it
   waits for a token or retires.

A goroutine in a foreign call is NOT in the blocked set. The call can
return, so the goroutine is live. The detector needs no change for this.

#### The bound

- `GOO_MAX_OS_THREADS` (16) stays the clamp on GOMAXPROCS, so it stays the
  clamp on tokens.
- A new `GOO_MAX_THREADS` bounds all worker threads, including the spares.
  The proposed value is `GOO_MAX_OS_THREADS + 2 * FAR_MAX_SOCKETS`, which is
  16 + 128 = 144. `FAR_MAX_SOCKETS` is 64 (`far_transport.c:15`), and each
  socket has at most one send call and one receive call at the same time.
- If an enter needs a new thread and `nthreads` is at the bound, the runtime
  stops with `fatal error: runtime: too many goroutines in blocking calls`
  and exit 2. Anti-goal A4 forbids a silent hang. Go stops in the same way
  at its thread limit.
- The thread list becomes dynamic. `goo_scheduler_shutdown`
  (`concurrency.c:123-141`) today joins `num_threads` entries. It must
  signal `idle_cond`, join the workers that are still attached, and leave
  the retired spares, which detached themselves.

#### Eager or lazy handoff

This design is EAGER: each call takes the scheduler mutex two times. Go is
LAZY: the call only marks the thread, and a monitor thread takes the token
back after about 20 µs. The far transport sends one message for each
float64 value (`far_transport.c:3-5`), so the cost of a mutex pair is small
next to the cost of an NNG call. The eager form needs no monitor thread.
The lazy form stays a later option.

### 4d. The deadlock detector after the change

#### What "blocked" means

The blocked set is the set of goroutines that parked on a wait list and that
no waker released. These waits join the set: the five channel loops, the
nil channel, `sync.Mutex.Lock`, `sync.WaitGroup.Wait`, and (after S2)
select.

These states are NOT in the set: running, ready, a sleep on a timer, a
foreign blocking call, select under S1, and every thread waiter, main
included.

#### The abort condition

The text of the abort condition does not change (`concurrency.c:198-201`):

```
num_goroutines > 0
&& blocked_goroutines == num_goroutines
&& ready_queue == NULL
```

The set definition carries the new cases. A sleeper, a goroutine in a
foreign call, or a goroutine under S1 is live and not counted, so the
equality cannot hold while one exists. Ruling 3 stays: the poll decides and
aborts with the scheduler mutex held (`concurrency.c:179-210`).

The main instant check (`concurrency.c:379-388`) stays. With no goroutine
alive, nothing can wake main. Timers belong to goroutines, so a pending timer
implies a live goroutine.

One new rule: the timer thread and the spare threads are not goroutines.
They never change `num_goroutines`.

#### What changes in the visible window

Today a woken goroutine is invisible to the detector between the broadcast
and its return from `pthread_cond_wait`. The model calls that state
`G_SIGNALLED`, and it is the reason the model exists. After the change, the
woken goroutine is in the ready queue, which the detector reads. The
dangerous window becomes visible.

#### Changes to `deadlock_detector.pml`

Add a third protocol, `FIX=2` (park), to the same file, as the README rule
requires. `FIX=0` and `FIX=1` stay byte-identical, so their rows still
reproduce. The changed transitions under `FIX=2`:

1. **New parameter `W`, the number of run tokens (1..N).** A goroutine must
   take a token to leave `G_READY` (`readyq--` and `tokens--` in one atomic
   step). It gives the token back when it parks or exits. Today the model
   lets every goroutine run at any time (README "What it abstracts away",
   item 4). The starvation is invisible under that abstraction, so `FIX=2`
   must model the pool.
2. **`cond_wait_park` becomes `park`.** In one atomic step, the goroutine
   sets `G_WAITING`, gives its token, and releases `chmx`. (In the C, step 4
   of 4a releases the lock after the context is saved. The model has no
   context, so "save, give token, unlock" is one step.) The goroutine then
   waits for `gstate[_pid] == G_READY`, takes a token, and locks `chmx`.
3. **`cond_broadcast` becomes `wake_all`.** Under `schmx`, for each waiter on
   the list: `counted = 0`, `nblocked--`, `gstate = G_READY`, `readyq++`.
   `G_SIGNALLED` is not used under `FIX=2`, because the C has no state that
   the detector cannot see.
4. **`block_end`** keeps `assert(counted[_pid] == 0)`. `SPURIOUS` is refused
   under `FIX=2`, because a park has no spurious return.
5. **`real_deadlock`** keeps its text. `G_READY` already counts as "not
   waiting" (`deadlock_detector.pml:497`).

New teeth, each one change to `FIX=2`, each must make `pan` report an error:

| Mutant | The one change | Expected failure |
|---|---|---|
| `LOST_WAKE` | the goroutine checks the predicate, unlocks `chmx`, then links and parks | invalid end state (a goroutine parks for ever) |
| `EARLY_UNLOCK` | the goroutine releases `chmx` one step before `G_WAITING` and the token return | an assertion that a woken goroutine was parked (`gstate == G_WAITING` at the wake) fails |
| `WAKE_NO_PUSH` | the waker clears `counted` but omits `readyq++` | invalid end state |
| `HOLD_WORKER` | `park` does not give the token back | invalid end state at `W < N`: the measured starvation, by name |

Rows for `spin-deadlock-model-probe`:

- `FIX=2`, `K=1`, N=2, 3, 4, `W=1` and `W=2`: 0 errors, full search.
- `FIX=2`, `DETECTOR=0`, N=4, `W=1`: 0 errors and no invalid end state.
  This is the liveness row: every run completes with one token.
- `FIX=2 HOLD_WORKER=1`, N=4, `W=1`: must fail with an invalid end state.
  This is the negative control for G3.
- Each mutant in the table: must fail, by its named assertion or by an
  invalid end state.

The README needs a new section, "`FIX=2` — parking", with the same parts as
the `FIX=1` section: what changes, the claim, the teeth, and what the model
does NOT say. It must say that handoff (4c), the timer thread and select S2
are outside the model. Select S2 and the mutex wake-one get their own model
rows when they land.

#### The false-deadlock probe

`GOO_TEST_WAKE_DELAY_NS` today sleeps at the start of `goo_sched_block_end`
(`concurrency.c:441-499`). That is "between the wake and the unregister".
After the change, the equivalent window is "between the push to the ready
queue and the moment a worker runs the goroutine". Move the hook into the
worker, immediately after it pops a goroutine and before it swaps in. The
probe's self-test edits the signature line of `goo_sched_wake_waiters` with
`sed`. If the signature changes from `goo_goroutine_t**` to
`goo_waiter_t**`, the same commit must update that `sed` pattern, and the
self-test must still go RED.

### 4e. sync.Mutex: goroutine-owned in the same change

**Recommendation: make `sync.Mutex` goroutine-owned in this change.** It is
not a separate item. The reasons:

1. The user decision puts the Mutex wait in the PARK list. A goroutine that
   waits in `pthread_mutex_lock` holds its worker. If GOMAXPROCS goroutines
   wait on one `sync.Mutex` while its holder is in the ready queue, no worker
   can run the holder. That is the measured starvation again, through a
   different wait. A parking Mutex is therefore required for G3.
2. Parking makes the current Mutex worse, not only incomplete. Today a
   goroutine that holds a `sync.Mutex` keeps its OS thread while it waits on
   a channel. After the change it parks and can resume on a different
   worker. Its `Unlock` then runs on a thread that did not lock the pthread
   mutex. That is undefined behaviour for `PTHREAD_MUTEX_DEFAULT`, and
   parking makes it a common case, not a corner case.
3. The parking Mutex has no OS owner. Any goroutine, or main, can unlock it,
   which is Go-legal. The undefined behaviour goes away by construction.
4. The "unlock of unlocked mutex" check becomes exact. Today it reads
   `locked` with no lock (`sync_shim.c:86-97`). After the change it reads
   `locked` under `lk`.

The cost: the slot in `sync_shim.c` holds a `goo_gmutex_t*` in place of a
`goo_mutex_t*`. The lazy-init code (`sync_shim.c:42-54`) keeps its shape.
`goo_mutex_t` itself does not change, so the channel and scheduler internals
are not touched.

The alternative is a separate later item. It keeps this change smaller, but
it leaves G3 false for every program that contends a `sync.Mutex`, and it
turns the undefined behaviour from rare to common. The author recommends
against it.

### 4f. The simulator seam

#### Does this design conflict with `worktree-sim-scheduler`?

The two changes touch the same lines of `concurrency.c`, `channels.c`,
`sync.c` and `include/runtime.h`. The simulator diff is mechanical: it
renames calls (`pthread_cond_*` to `goo_cond_*`, `t_current` to
`goo_os_tls()->current`). This design changes the logic of the same lines.
A text conflict is certain. A design conflict does not exist, under the
conditions below.

What the simulator needs from this design:

- Every new OS call goes through the seam: the idle condvar, the thread
  parker condvar, the timer condvar, and the creation and detach of spare
  threads and the timer thread. `runtime-seam-probe` enforces this.
- Two seam additions: `goo_cond_timedwait(cond, mutex, deadline_ns)` for the
  timer thread and for spare retirement, and a `park_unlock` field (or a
  small lock array, for select S2) in `goo_worker_tls_t`. In the simulator,
  a timed wait parks the coroutine with a deadline on the virtual clock, as
  `goo_platform_sleep_ns` already does.
- The park itself is a `swapcontext` from a goroutine to its worker. The
  simulator spec already allows a goroutine switch inside a worker
  coroutine (`2026-09-03-deterministic-simulation-design.md`, section 4).
- Atomics for `sel->done` are not seam calls. They add no scheduling point.
  The simulator then cannot preempt between the compare-and-swap and the
  push. That is acceptable, because both run under the list lock.

#### Merge order

**Recommendation: merge `worktree-sim-scheduler` first, then build this
design on the seam.**

- For: the simulator becomes a gate for this design. Seeded schedules can
  explore the park and wake races that a stress test reaches only by luck.
  `sim-false-deadlock-probe` then covers the new accounting.
- For: rebasing a logic change over a rename is cheap. The reverse means
  that the seam must be derived again over new code, and the spike numbers
  of the simulator must be measured again.
- Against: the simulator branch is 233 commits behind `main`. It must merge
  `main` first, and that merge is work on the critical path.
- Against: the simulator seam does not yet have `goo_cond_timedwait`. The
  seam owner must add it, which is an interface change on a branch that a
  different track owns.

If the simulator merge is late, the alternative is to build this design on
`main` with every new OS call already in a seam-shaped wrapper (one name for
each call, in one file). The later seam merge is then a rename of those
wrappers.

### 4g. ThreadSanitizer fiber points

Goroutines switch stacks with `swapcontext`. TSan must know each switch. The
points:

| # | Where | Call |
|---|---|---|
| T1 | `goo_go`, after `makecontext` (`concurrency.c:265`) | `g->tsan_fiber = __tsan_create_fiber(0)` |
| T2 | the start of `scheduler_main_loop`, on each worker thread, spares included | `worker_fiber = __tsan_get_current_fiber()` |
| T3 | the worker, immediately before `swapcontext(&sched_ctx, &g->context)` (`concurrency.c:591`) | `__tsan_switch_to_fiber(g->tsan_fiber, __tsan_switch_to_fiber_no_sync)` |
| T4 | the worker, immediately after `swapcontext` returns, AFTER the deferred `park_unlock` and BEFORE the `reap` and `requeue` branches (`concurrency.c:599-614`) | `__tsan_switch_to_fiber(worker_fiber, 0)` |
| T5 | the `reap` branch, after T4 and before `goo_free(reap->stack)` (`concurrency.c:603-607`) | `__tsan_destroy_fiber(reap->tsan_fiber)` |

Notes on these points:

- The goroutine side has NO annotation before its `swapcontext` in
  `goo_yield`, `goo_sched_park` and `goo_goroutine_exit`. The worker side
  annotates at T4 for all three. The reason is the deferred unlock: the
  goroutine locked `lk` in its own fiber. TSan treats each fiber as a
  thread, so an unlock in the worker fiber reads as "unlock by a wrong
  thread". At T4 the deferred unlock still runs in the goroutine fiber, so
  the owner matches.
- T3 uses `no_sync`, so two goroutines that run one after the other on one
  worker get no false happens-before edge from the switch. T4 uses sync
  (flag 0), so the worker sees the `reap` and `requeue` values that the
  goroutine wrote.
- `goo_sched_enter_blocking` and `goo_sched_exit_blocking` switch no stack.
  They need no fiber annotation. The timer thread and the spares are real
  threads, which TSan sees without help.
- Known limit: every goroutine passes through the global scheduler mutex.
  TSan sees that mutex as synchronisation, so it can hide some real races
  between goroutines. The later `-race` work must decide whether to wrap the
  scheduler-internal locks in `AnnotateIgnoreSyncBegin` and
  `AnnotateIgnoreSyncEnd`. This design does not block that choice.
- UNVERIFIED: the author did not run TSan with these points. Gate 6.6
  measures it. If T4 does not work, the fallback is a two-phase handshake
  that unlocks `lk` in the goroutine before the swap (section 5, approach E).

---

## 5. Approaches considered

### A. The hybrid, as chosen: own wait lists, park by `swapcontext`, eager handoff for foreign calls

- Pro: GOMAXPROCS limits running goroutines only. 10,000 parked goroutines
  cost 10,000 stacks and no threads.
- Pro: the waker names each waiter, so the detector accounting is exact.
  Wake-one becomes possible where one predicate class exists (Mutex).
- Pro: the woken goroutine sits in the ready queue, which the detector
  reads. The window that the SPIN model exists for becomes visible.
- Pro: the deferred unlock reuses the `t_requeue` argument, which the
  runtime already relies on.
- Con: the largest change of the options. It touches every wait site and
  the worker loop.
- Con: each park and each wake costs a `swapcontext`. glibc `swapcontext`
  saves and restores the signal mask with a system call, so one round trip
  costs system calls that a condvar wake does not always cost.
- Con: the SPIN model needs a third protocol with a worker pool.

### B. A condvar for each goroutine (a thread waits on its own condvar)

Each goroutine gets its own condvar. A waiter waits on it on the worker
thread, and the waker signals exactly that condvar.

- Pro: the waker knows whom it wakes, so wake-one is exact.
- Pro: small change. No context switch logic. TSan needs no fiber points.
- Con: the waiter still holds its worker thread. It does NOT fix the
  measured starvation. To fix it, the runtime must also start a thread for
  each waiting goroutine (approach D).
- Verdict: rejected as the park primitive. Section 4 uses the same idea
  only for thread waiters (main and C test threads), where it is right,
  because those threads are not workers.

### C. Futex-based parking

A goroutine parks on a futex word. The waker does `FUTEX_WAKE`.

- Pro: cheaper than a condvar. No mutex coupling.
- Con: a futex blocks an OS thread, exactly like a condvar. It is a faster
  thread parker, not a way to give the worker back. It does not fix the
  starvation alone.
- Con: Linux only. `platform.c` also has a Windows branch, and macOS needs
  a different call.
- Con: outside the simulator seam, and TSan does not model futex
  synchronisation without annotations.
- Verdict: rejected. The thread parker and the idle wait use seam condvars.
  A futex can later replace the condvar inside the POSIX seam file without
  any change to this design.

### D. Hand off on every wait (no parking)

Keep `pthread_cond_wait`, and wrap each wait with enter and exit (4c). A
waiting goroutine keeps its thread, and a spare thread takes its token.

- Pro: a very small diff. The SPIN model and all five loops stay as they
  are. It fixes the 8-goroutine case and `far-world` quickly.
- Con: one OS thread for each waiting goroutine. The 10,000-goroutine
  stress needs 10,000 threads, each with a default 8 MB virtual stack.
  The thread bound then fails, or memory fails.
- Con: GOMAXPROCS then limits nothing that matters.
- Verdict: rejected as the design. It is the realistic STOPGAP if parking
  takes too long, because it fixes `far-world` with no change to the model.

### E. Two-phase park handshake (unlock before the swap)

The goroutine sets `park_state = PARKING` with an atomic store, unlocks
`lk`, then swaps. The waker does a compare-and-swap from `PARKED` to
`READY`, or from `PARKING` to `WAKE_PENDING`. The worker, after the swap,
does a compare-and-swap from `PARKING` to `PARKED`. If that fails, the worker
re-enqueues the goroutine itself.

- Pro: each lock is unlocked by the fiber that locked it. TSan needs no
  special order.
- Pro: shorter lock hold.
- Con: an atomic state machine with three parties. It is harder to prove,
  and it needs its own model.
- Verdict: the fallback if gate 6.6 shows that T4 does not satisfy TSan.

### The choice

Section 4 uses approach A. It is the only approach that meets G1, G2 and G3
together with bounded threads. B and C are thread parkers, not worker
releases. D meets G4 but fails G3 and the 10,000-goroutine gate. E is
approach A with a different lock handshake, and it stays the fallback.

---

## 6. Gates that prove it

Each new gate needs a `--self-test` and a parity-count bump in the same
commit (project memory "Adding a goolang gate").

### 6.1 `park-starvation-probe`

- The fixture: the 8-goroutine program (each goroutine waits on its own
  channel, main sends to each, main prints `done`).
- Rows: GOMAXPROCS=1, 2 and 8. Each must print `done` and exit 0 within
  `timeout 10`. A timeout (exit 124) is FAIL, never PASS.
- Self-test: link a mutated runtime in which `goo_sched_park` spins with
  `goo_platform_sleep_ns` and never gives the worker back (the mutation
  shape of `false_deadlock_probe.sh`). The GOMAXPROCS=2 row must go RED
  by timeout. A control row with the real runtime must stay GREEN.

### 6.2 `far-world-probe` at GOMAXPROCS=2

- Rows: `GOMAXPROCS=2` for worlds 1, 2, 4 and 8, in addition to the existing
  rows. Add `GOMAXPROCS=1` for world 2.
- Self-test: a mutated runtime in which `goo_sched_enter_blocking` is a
  no-op. World 2 at GOMAXPROCS=2 must go RED by timeout. That proves the
  rows see the handoff, and not only the channel parking.
- Precondition: merge `origin/test/far-world-probe` first (3.1).

### 6.3 `park-scale-stress`

- 10,000 goroutines at GOMAXPROCS=2, in four shapes: each on its own
  channel, all on one channel, all on one `sync.Mutex`, all on one
  `sync.WaitGroup`. Main releases all and checks an exact sum.
- The gate also reads `Threads:` in `/proc/self/status` at the peak. The
  count must be at most `GOMAXPROCS + 2` (the workers, the timer thread and
  main). That proves that the waits did not take threads.
- Self-test: the same park mutation as 6.1 must go RED by timeout. A wrong
  sum fault must go RED by value. A thread-count fault (start one extra
  thread) must go RED by the thread check.

### 6.4 `park-lost-wake-stress`

- Ping-pong and fan-in at GOMAXPROCS 1, 2 and 4: unbuffered and capacity 1,
  several senders and receivers, `close` that races with waiters, select
  under S1, and Mutex hand-over chains. Each run has a fixed iteration count
  and an exact expected total.
- A test hook, `GOO_TEST_PARK_DELAY_NS`, sleeps inside `goo_sched_park`
  immediately before `swapcontext`, while `lk` is held. With the correct
  protocol the delay only slows the waker.
- Self-test, two mutants: `EARLY_UNLOCK` (unlock `lk` before the swap) must
  crash on the worker assertion `g->state == GOO_GOROUTINE_READY` before the
  swap-in, or hang. `LOST_WAKE` (link the node after a relock) must hang.
  Both must go RED within the timeout.
- The existing `fanin-stress`, `chan-mt-stress`, `yield-stress` and
  `mt-scheduler-stress` stay, unchanged.

### 6.5 The SPIN model

- The rows in 4d, inside `spin-deadlock-model-probe`. An inconclusive run
  (runner exit 2) is never a pass, as today.
- The teeth are the four mutants of 4d plus `HOLD_WORKER` as the negative
  control. Each must fail by name.

### 6.6 `runtime-tsan`

- Build the runtime with clang `-fsanitize=thread` and the fiber points of
  4g. Run `chan_mt_stress`, `fanin_stress` and the 6.3 shapes at a reduced
  size. TSan must report no race.
- Self-test (positive control): a fixture in which two goroutines increment
  one plain `int` with no lock. TSan must report it. If TSan reports
  nothing for that fixture, the fiber points are wrong, and the gate is
  blind. A second control: remove T3. TSan must then report a stack or
  fiber error.
- `obj-header-tsan` stays green.
- If clang is absent, skip LOUDLY, in the manner of `obj-header-tsan`.

### 6.7 The simulator (after the merge)

- `sim-sched-test` and `sim-false-deadlock-probe` stay green.
- Add the 6.4 shapes as simulator programs at fixed seeds.
- Self-test: the `EARLY_UNLOCK` mutant must fail under at least one seed of
  the committed seed set.

### 6.8 Detector reach for the new counted sites

- Extend `deadlock-poll-probe` with two rows: two goroutines park for ever
  on a `WaitGroup`, and two goroutines park for ever on a `sync.Mutex`. Each
  row must exit 2 with Go's message.
- Extend `false-deadlock-probe` with one row for each new counted site, with
  the moved wake-delay hook. Each row must survive.
- Self-test: a mutant that does not register the `WaitGroup` wait must make
  the first row RED (the program then hangs, so the timeout reports FAIL).

### 6.9 ARC and the existing net

- Every `arc-*` probe, `release-decision-test`, `escape-teeth` and the golden
  suites at `-O0` and `-O2`.
- Measure the daemon block count (`bench/daemon/daemon.goo`, 2,000 requests)
  before and after, in ONE sitting. The count must not change.
- `findings-probe` on both toolchains, `pthread-return-probe`,
  `analyzer-lanes-probe` and `safety-baseline-check`.
- After the simulator merge: `runtime-seam-probe`.

---

## 7. Risks, ranked

| Rank | Risk | Effect | Mitigation |
|---|---|---|---|
| 1 | A park or wake path that misses the deferred unlock, sets two dispositions, or touches a node after the push | a lost wake-up, a double run, or a use after free | one park primitive for every site. An assertion on the dispositions after each swap. An assertion on `state` before each swap-in. The `FIX=2` model with its mutants. Gates 6.4 and 6.7 |
| 2 | A new counted site with no waker that removes it under the scheduler mutex, or a sleeper or blocking call that is counted by mistake | the detector aborts a live program (A2) | count only list waits. Never count sleepers, blocking calls or threads. One false-deadlock row and one poll row for each site (6.8) |
| 3 | A free token with no thread to take it | the starvation comes back at a GOMAXPROCS boundary | one wake rule (`sched_kick_locked`) on every push and every token release. The I-H assertion. Gate 6.2 at GOMAXPROCS 1 and 2 |
| 4 | Lower throughput: two `swapcontext` system calls on each round trip, the broadcast herd on a channel with many waiters, and wake latency | slower channel programs | the idle condvar replaces the 1 ms sleep. Measure ping-pong and fan-in before and after, in one sitting. Wake-one for each predicate class and a faster context switch stay later options |
| 5 | The `sync.Mutex` semantics change: barging, fairness, main as a Mutex user, a held Mutex across a blocking call | a changed golden result, or a new hang | FIFO wake-one. The golden sync fixtures (`sync_wg_negative` and the others). The Mutex shape in 6.3 |
| 6 | The TSan fiber points do not work with the deferred unlock | the `-race` work is blocked | gate 6.6 with a positive control. The approach E fallback |
| 7 | Text conflicts with `worktree-sim-scheduler` and changes to the shared `include/runtime.h` | lost seam coverage, or a broken simulator | merge the simulator first (4f). Agree the two seam additions with the simulator owner before any code |
| 8 | A 64 KB stack with no guard page overflows into the heap | silent memory corruption. More goroutines live at the same time make it more likely | optional: allocate stacks with `mmap` and one `PROT_NONE` guard page. This is not a growable stack, so it is not a non-goal |
| 9 | The LIFO ready queue starves old goroutines under heavy wake traffic | unfair progress, timeouts in soak gates | change to FIFO. Run the golden suites, because some outputs can depend on today's order |
| 10 | The thread bound is reached | a fatal stop | the bound covers the far maximum (144). The message names the cause |
| 11 | Main returns while spares wait in `nng_recv` or the timer thread waits | a hang at exit, or a crash in teardown | `exit()` ends all threads, which is Go parity. `goo_scheduler_shutdown` handles detached spares (4c) |

---

## 8. Open questions

### 8.1 Questions only the user can answer

1. **Blocking reads.** `os.ReadLine` reads `stdin` with `fgetc`
   (`src/runtime/io.c:217`). A goroutine that reads `stdin` holds its worker
   today, like `nng_recv`. Do you want the handoff around it in this change?
   The user decision names only NNG. Recommendation: yes. It is two lines,
   and a goroutine that reads `stdin` is a common Go pattern.
2. **The main-thread detector gap.** After this change, a real deadlock with
   main blocked and all goroutines parked still hangs with no message
   (`concurrency.c:345-350`). One fix: main waits with a timed wait and runs
   the poll check, with "main is waiting" as one more term. That turns a
   hang into exit 2, which is Go parity. Recommendation: a separate later
   change with its own model rows, because a false abort is anti-goal A2.
   Do you want it in this series instead?
3. **Select scope.** Is S1 (the worker-releasing poll) enough for this
   series, with S2 (the full parking select) later? Recommendation: yes.
   S2 has the most new locking, and S1 already removes the starvation.
4. **Merge order.** Do you accept "merge `worktree-sim-scheduler` first"?
   That makes the simulator merge, and its 233-commit catch-up with `main`,
   a precondition of this work.

### 8.2 Questions the builder can settle

- The value of `GOO_SPARE_IDLE_NS` (proposed: 100 ms), and the value of
  `GOO_MAX_THREADS` (proposed: 144).
- FIFO or LIFO for the ready queue (recommended: FIFO, with a golden run).
- Guard pages on goroutine stacks.
- The name and the file of `goo_gmutex_t`, and whether `not_empty` and
  `not_full` leave `struct goo_channel` or stay as unused fields for one
  release.
- The exact Promela encoding of the token pool, inside the rules of 4d.
- Whether the mutex wake-one gets a small separate Promela model, or only
  the stress gates.
- Where the moved `GOO_TEST_WAKE_DELAY_NS` hook sits, inside the rule of 4d.
- No kill switch: the author recommends against a `GOO_PARK=0` fallback. The
  condvar path and the own wait lists cannot share the channel struct
  without two full copies of every wait site.

---

## Appendix: the order of work

1. Merge `origin/test/far-world-probe` into `main` (gate 6.2 needs it).
2. Merge `worktree-sim-scheduler` into `main`, with the two seam additions
   (4f).
3. Model first: add `FIX=2` and its teeth to `deadlock_detector.pml`, and
   the rows to `spin-deadlock-model-probe`. The `HOLD_WORKER` row must fail
   and the `FIX=2` rows must pass before any C change.
4. Write gates 6.1, 6.3 and 6.4 with their self-tests. They must be RED on
   the unchanged runtime.
5. The waiter node, `goo_sched_park`, the thread parker, the idle condvar,
   and the five channel loops.
6. `sync.Mutex` (4e) and `sync.WaitGroup`.
7. The timer thread, `time.Sleep`, `time.After` and select S1.
8. Run tokens and the handoff (4c), then `far_transport.c`. Gate 6.2.
9. The TSan fiber points and gate 6.6.
10. The full `make verify-core` on gcc-14 and clang 18, and the findings
    baselines on both toolchains.

## 9. Decisions (user, 2026-11-25 14:40)

1. Merge order: the simulator branch (`worktree-sim-scheduler`) merges to `main` FIRST, following its merge notes. Parking builds on its seam (`goo_os_tls()`, `goo_worker_tls_t`) and is tested under seeded schedules.
2. `sync.Mutex` becomes goroutine-owned (parkable) IN THIS CHANGE, which also removes the cross-goroutine unlock undefined behaviour.
3. Select: S1 in this change (the blocking select gives its worker back between polls); S2 (full parking select with a node per case) is a later change. Note for S2: after a select wins on one case, its nodes on the other case lists are on a stack frame that is about to end; they must be unlinked under each list lock before the select returns.
4. `os.ReadLine` (`fgetc` on stdin, `io.c:217`) gets the handoff in this change.
5. Main blocking while every goroutine is parked stays unreported in this change; a later change reports it.
