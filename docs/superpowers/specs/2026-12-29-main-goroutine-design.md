# Main as a goroutine

Status: design for review, 2026-12-29. Issue #685. No scheduler code exists for it, and none
follows before the owner approves this page.

## Problem

Generated `main` is an OS thread and not a goroutine. Three effects follow.

1. An exchange with `main` on an unbuffered channel needs the kernel. `main` waits on a condition
   variable, so each exchange is a handover between two OS threads.
2. A program whose `main` waits, while every goroutine is parked, hangs with no message. Go reports
   `all goroutines are asleep - deadlock!`.
3. Each wait function of the runtime has two forms, one for a goroutine and one for a thread.

Measured on 2026-12-29, 100,000 items to an echo goroutine and back, `-O 2`, time in ms:

| `GOMAXPROCS` | Loop in `main` | Loop in a goroutine | Go |
|---|---|---|---|
| 1 | 1,666 | 255 | about 25 |
| 2 | 2,578 | 462 | about 25 |
| 8 | 3,485 | 1,056 | about 25 |

## What this change gives, and what it does not

The column "Loop in a goroutine" is the best result that this change can give. The gain is a factor
of 3 to 6.5. The program is then still 10 to 40 times slower than Go. Two more causes stay, and each
one is its own change with its own approval:

- **The wake of an idle worker.** With 8 workers, a send wakes an idle worker although the sender
  parks a moment later: 719,731 `futex` calls against 8 with one worker.
- **The signal mask.** `swapcontext` calls `rt_sigprocmask` at each switch. On this computer a
  switch takes about 500 ns, and the system call takes about 380 ns of it. The loop makes 4 switches
  for each item, so the system call is about 150 of the 255 ms.

Neither of these two helps a loop in `main` while `main` is a thread. So this change is first.

## Behaviour that must stay

These four programs were run with Goo and with Go 1.27, with `GOMAXPROCS` 1, 2 and 8.

| Program | Goo today | Go | A simple change would |
|---|---|---|---|
| a. A goroutine loops for ever. `main` sleeps 20 ms and returns | ends | ends | hang with one worker: the loop never gives the worker back |
| b. `main` calculates for a second. A goroutine wakes after 5 ms and prints | prints first | prints first | print last with one worker |
| c. `main` calls itself 10,000 times and uses about 6 MB of stack | works | works | overflow: a goroutine stack has 1 MiB |
| d. A goroutine waits on one channel and `main` on another | hangs, no message | reports a deadlock | report it |

Programs a, b and c are the reason that this is not a small change. The scheduler of Goo is
cooperative, and Go interrupts a goroutine after 10 ms. Today `main` has its own OS thread, so `main`
and `GOMAXPROCS` goroutines can always run at the same time. The design keeps this guarantee.

## Alternatives

| Option | For | Against |
|---|---|---|
| **A. `main` is a goroutine on the process stack (recommended)** | Full gain. Keeps the stack of `main` (`ulimit -s`, it grows on demand). A program with no `go` statement does not change | `main` can continue on another OS thread. Needs the guard below |
| B. `main` is a goroutine on a new stack | The same code path as each goroutine | A fixed size for the stack, also for a program with no `go` statement. Each program starts a scheduler |
| C. `main` stays a thread and spins for some µs before it sleeps | Small. No change of behaviour, stack or simulator | Uses CPU time while it waits. Does not repair program d. No gain on one CPU. The gain is not measured |
| D. `main` is a goroutine that only the first OS thread may run | C libraries that need the first thread continue to work | With more workers, a wake of `main` needs the kernel again, so the default setting gains little |
| E. No change | No risk | Problems 1 to 3 stay |

Option C is the realistic second choice. If the stop rule below ends option A, measure C.

## Design of option A

### The object

The runtime has one static `goo_goroutine_t` for `main`. The entry code of `main` calls
`goo_os_args_init` first, before the global initialisers. A new entry function takes its place. It
sets `goo_os_tls()->current` to this object, and then it stores the arguments.

From that point the defer chain and the quantum register of `main` are in the object and not in the
thread state. So they have one address for the whole run. `testing.c` depends on that: `T.Fatal`
compares the address of the defer state.

A C program that uses the runtime directly (the tests in `tests/concurrency`) does not call the entry
function. Its threads stay threads, and the thread form of each wait stays for them.

### The stack

`main` keeps the process stack. `main` starts as today: no scheduler, no second thread. The first
`go` statement starts the scheduler, and there the first OS thread becomes a worker:

1. The runtime maps one more goroutine stack, for the worker loop of this thread.
2. `main` continues to run on the process stack.
3. When `main` parks the first time, the switch goes to the worker loop on the new stack.
4. Any worker can continue `main` later. Its frames are still on the process stack.

A C test shows that step 4 is legal on Linux: a second thread continued the context of the first one,
the process stack grew to 7,000 KiB, `longjmp` worked, and `exit` ran the `atexit` functions. At
9,000 KiB, above `ulimit -s`, it stopped with `SIGSEGV`, as today.

The first OS thread never retires, because the end of the first thread is not the end of a process.

### The guarantee for `main`: one more run token

There are `GOMAXPROCS` ordinary tokens, as today, and one token that only `main` can use.

- **Normal case.** The worker that parks a goroutine takes `main` from the ready queue with its
  ordinary token. No kernel call. This is the case that becomes fast.
- **`main` is ready and every worker is busy (program a).** After 10 ms a spare thread takes the
  token of `main` and runs `main`.
- **`main` runs with an ordinary token and a goroutine waits for one (program b).** After 10 ms the
  runtime changes the token of `main` to the special one. The ordinary token is free, and a worker
  takes it.

10 ms is the time after which Go interrupts a goroutine. The timer thread does this check. It makes no
kernel call at each wake: a push of `main` with no free token writes a time into a variable. The timer
thread ticks each 10 ms while such a push occurred since the last tick, and then sleeps again. So a
program that waits uses no CPU time.

### The end of the program

`return` from `main` ends the process and does not wait for goroutines, as today. `main` can be on
another OS thread at that point. So the generated code calls a new function `goo_main_return(status)`,
which calls `exit(status)`. It does not go back into the start code of the C library. `os.Exit`, a
panic and a stack overflow do not change.

### The deadlock report

`main` is in `num_goroutines` and in the blocked set. The check runs when a goroutine parks and the
ready queue is empty. The program is dead if the blocked set holds every goroutine. Three kinds of
goroutine are not in the blocked set: one that sleeps, one that polls in a `select`, and one in a
foreign call. So none of them gives a false report.
This repairs program d and the known limit "A main that blocks while every other goroutine is parked"
in `docs/reference/scheduler.md`. The model `tests/models/deadlock_detector.pml` gets `main` as one
more goroutine, and it must pass before the C code changes.

### The simulator

The program runs as coroutine 0 of the simulator, with a stack of 256 KiB, and that stays. The first
`go` statement makes coroutine 0 a worker, as in production.

**Each seed gives another run after this change.** `main` takes part in the ready queue, so the order
of the steps changes. A seed is only valid for the release that printed it.

- No gate compares a recorded run: a search of the scripts and tests found none. The gates want a
  verdict for each seed of a range. A control that needs a defect to appear in a range can need
  another range.
- Some documents name a seed, for example the replay demo and the grid demo. Each of them must name
  the release, or get a new seed in the same PR.
- The replay line gets the number of the schedule rules, for example `--schedule=2`. A compiler with
  other rules then refuses the replay and does not show another run. This part is small, and it can
  come before the rest.

### C code

A C function that `main` calls through `extern "C"` can run on another OS thread after `main` waited.
Goroutines have this property today, and `main` does not. Libraries for windows and OpenGL need the
first thread. Go has `runtime.LockOSThread` for them. This change adds the limit to
`docs/reference/scheduler.md`. A lock function is a later feature.

## Order of the work

Each step is one PR, for review only, with its red control.

1. **Pins, no runtime change.** Programs a, b and c become fixtures with one worker, and so does
   `main_exit_probe`. More fixtures: a `defer`, a `T.Fatal` and a quantum register that start before
   the first `go` statement and end after it.
2. **The object.** `main` has its goroutine object from the start and still waits as a thread.
3. **The model.** `main` in the SPIN model, with the special token.
4. **The change.** The first thread becomes a worker, with the guard. Programs a, b and c stay green.
5. **The report.** Program d ends with status 2 and the message.
6. **Documents.** `scheduler.md`, `simulation.md`, and each document with a seed.

## Tests

- The fixtures of steps 1 and 5, in production with 1, 2 and 8 workers, and under `--sim` with 200 seeds.
- `//tests/concurrency/...` and `//tests/sim/...`, 20 runs each, with no cached result.
- AddressSanitizer, UndefinedBehaviorSanitizer and valgrind on the fixtures.
- Two red controls: without the guard, program a must hang and program b must print last.
- The measurement above, before and after, five runs on a quiet computer.

## Stop rule

Stop after step 4 and report, if one of these is true:

- The loop in `main` with one worker is not at least 4 times faster (1,666 ms to 416 ms or less).
- A program with no `go` statement starts slower, or uses more memory.
- The guard needs more than one tick of the timer thread each 10 ms.

## Decisions for the owner

1. Is option A correct, or must `main` stay on the first OS thread (option D)?
2. Is a new schedule for each seed acceptable, and must it come after the first public release? The
   recommendation is yes to both: the demos then keep their seeds until the release exists.
3. May the replay line get the number of the schedule rules?
