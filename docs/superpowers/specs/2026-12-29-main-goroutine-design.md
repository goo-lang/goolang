# Main as a goroutine

Status: design for review, 2026-12-29. Issue #685. The owner made the three decisions at the end
of this page. No scheduler code exists, and none follows before the owner approves its start.

## Problem

Generated `main` is an OS thread and not a goroutine. Two effects follow.

1. An exchange with `main` on an unbuffered channel needs the kernel. `main` waits on a condition
   variable, so each exchange is a handover between two OS threads.
2. A program whose `main` waits, while every goroutine is parked, hangs with no message. Go reports
   `all goroutines are asleep - deadlock!`.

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
and `GOMAXPROCS` goroutines can always run at the same time. The design keeps this guarantee, with a
delay of 10 to 20 ms when every worker is busy.

## Alternatives

| Option | For | Against |
|---|---|---|
| **A. `main` is a goroutine from its start, with a stack of the size of `ulimit -s`, and only in a program that can start a goroutine and declares no C function (selected)** | Full gain. Two clean modes: a program with no goroutine does not change at all. All workers stay equal | `main` can continue on another OS thread. Needs the monitor below |
| B. `main` keeps the process stack, and its thread becomes a worker at the first `go` statement | No second stack | `main` changes its kind while it runs. Each wait before the first `go` statement, the first park, the worker slots and the shutdown need special cases |
| C. `main` stays a thread and spins for some µs before it sleeps | Small. No change of behaviour, stack or simulator | Uses CPU time while it waits. Does not repair program d. No gain on one CPU. The gain is not measured |
| D. `main` is a goroutine that only the first OS thread may run | C libraries that need the first thread continue to work | With more workers, a wake of `main` needs the kernel again, so the default setting gains little |
| E. No change | No risk | Both problems stay |

Option B was the first draft of this page. It is possible: in a C test a second thread continued
`main` on the process stack, the stack grew to 7,000 KiB, and `longjmp` and `exit` worked. A review
found five errors that come only from the change of kind, so option A replaced it.

Option C is the realistic second choice. If the stop rule below ends option A, measure C.

## Design of option A

### Two modes

The compiler writes the entry function last, when it knows the whole module.

- **`main` is a thread, as today.** This is the mode if no goroutine is possible, or if the program
  declares an `extern "C"` function. No goroutine is possible if the module calls neither `goo_go`
  nor `goo_time_after`, because no other function starts one. The entry is the one of today, and
  nothing in this page applies to the program.
- **`main` is a goroutine.** This is the mode of all other programs. The C function `main` calls `goo_run_main(argc, argv, body)`. This
  function starts the scheduler, makes a goroutine for `body`, and waits for ever on a condition
  variable. The body holds what `main` holds today, with the global initialisers and `init()`.

In the second mode each line of Goo code runs on a goroutine. So there is no state in which `main` has
a goroutine object and no scheduler. The compiler decides from the functions that `main` can reach in
the IR before the optimiser. So the mode is the same at each `-O` level, and a program that only
imports `lanes` does not get the second mode. This step reads the IR and does not change it.

A C program that uses the runtime directly (the tests in `tests/concurrency`) does not call
`goo_run_main`. Its threads stay threads, and the thread form of each wait stays for them.

### The stack

The stack of `main` has the size of the soft limit of `ulimit -s`, and 64 MiB if there is no limit.
It is one `mmap` with `MAP_NORESERVE` and a guard, as for each goroutine. So memory is used only when
`main` touches it, as on the process stack. An overflow now gives the message
`fatal error: stack overflow`, which `main` does not give today.

### The monitor: one more run token while `main` needs it

At most `GOMAXPROCS` goroutines hold a run token. A new field `tokens_total` starts with that number
and replaces `gomaxprocs` in each formula of the scheduler. It can be one higher, and only for `main`.

**Grant.** A grant occurs only if `tokens_total` is equal to `GOMAXPROCS`, so there is at most one
extra token. There are three cases:

1. `main` is ready, and it did not start for one full tick of 10 ms (program a). `main` goes to the
   head of the ready queue, and `tokens_total` and `tokens_free` rise by one. Then
   `sched_kick_locked` finds or starts a thread.
2. `main` runs, and the head of the ready queue did not change for one full tick (program b). The two
   counts rise by one, and `sched_kick_locked` runs. A thread takes the token and runs the head.
3. `main` comes back from a foreign call, for example `os.ReadLine`, and no token is free.
   `tokens_total` rises by one and `main` takes the token at once, on the thread that it already has.

**End.** This part applies only if `tokens_total` is above `GOMAXPROCS`. When `main` parks, ends or
enters a foreign call, its worker gives up its token, and `tokens_total` falls by one. `tokens_free`
does not change. The worker is then a spare thread, and it ends after 100 ms as today. The rule is
also correct when another goroutine holds the extra token.

There is one kind of token and one ready queue, so no other rule changes. The thread limit rises from
144 to 145.

**The tick.** One monitor thread waits on its own condition variable with the scheduler mutex. So a
wake of it needs no second lock.

- **The condition.** The monitor must tick each 10 ms if `tokens_total` is equal to `GOMAXPROCS`, and
  `main` is ready, or `main` runs and the ready queue is not empty.
- The scheduler tests this condition at the end of each hold of its mutex that can make it true: the
  push, the pop, and the return from a foreign call. If the condition is true and the monitor sleeps
  with no time limit, the scheduler wakes it.
- A tick that finds the condition false goes to sleep with no time limit.
- A monitor that ticks needs no signal.
- "Did not change for one full tick" compares a counter that each start of a goroutine increases. A
  push reads no clock.

So a program that waits uses no CPU time. A fast exchange pays for a maximum of 100 ticks in each
second, and for a maximum of one wake for each tick.

**Yield.** `goo_yield` has no effect for `main`, as today. `goo_qsim_sample` calls it. If `main` gave
its place away there, it could keep the extra token and wait for ever. Another correct form is that a
yield ends the grant, but it costs `main` up to two ticks.

**How these rules were checked.** The first text of this part had a list of events in place of the
condition, and it had three sequences that hang. A small model found them. It tries each order of the
steps for 1 to 3 workers and up to 4 goroutines, at most 60,000 states. With the condition it finds no
hang. Without grant 1 or without grant 2 it finds one, so it can fail. The model has no time, no
deadlock report and no simulator. The SPIN model of step 2 must confirm the rules.

### The end of the program

`return` from `main` ends the process and does not wait for goroutines, as today. The body calls
`goo_main_return(status)`, a function of the OS layer:

- In production it calls `exit(status)` on the current thread, as `os.Exit` does in a goroutine today.
- Under `--sim` it calls `sim_exit_program(status)`, so the trace still says that `main` returned.

`main` never reaches `goo_goroutine_exit`. `os.Exit` and a panic do not change.

### The deadlock report

`main` is in `num_goroutines` and in the blocked set. The check runs when a goroutine parks and when a
goroutine ends. The program is dead if the ready queue is empty and the blocked set holds every
goroutine. Three kinds of goroutine are not in the blocked set: one that sleeps, one that polls in a
`select`, and one in a foreign call. So none of them gives a false report.

- This repairs program d and the known limit of `main` in `docs/reference/scheduler.md`.
- A dead `select` with no `default` still hangs in production, as today. `--sim` reports it.
- A C thread that `extern "C"` code started is not known to the check. If it calls the channel
  functions of the runtime, the report can be false. Goo has no documented way to do that.

The model `tests/models/deadlock_detector.pml` gets `main` as one more goroutine and the check at the
end of a goroutine. The model must pass before the C code changes.

### The simulator

The program runs as coroutine 0 of the simulator. Coroutine 0 calls `goo_run_main` and then waits.
Two counts of the check for no progress must change, or the check never fires:

- `threads_waiting` includes coroutine 0.
- The count of the threads outside the scheduler excludes the monitor, as it excludes the timer.

**Each seed gives another run after this change.** `main` takes part in the ready queue, so the order
of the steps changes. A seed is only valid for the release that printed it.

- No gate compares a recorded run: a search of the scripts and tests found none. The gates want a
  verdict for each seed of a range. A control that needs a defect to appear in a range can need
  another range.
- These documents depend on the order of the steps: `README.md`, `demos/replay/README.md` and
  `demos/grid/README.md`. They name seeds, step numbers, and counts such as "447 pass and 53 deadlock".
  Each number must name the release, or get a new value in the same PR.
- The time limit of 200 ms in the grid demo comes from runs with no fault. Run 3,000 seeds with no
  fault again after the change.
- The replay line gets the number of the schedule rules, for example `--schedule=2`. A compiler with
  other rules then refuses the replay and does not show another run. This part is small, and it can
  come before the rest.
- The header of the trace names the mode of `main`. A change of the program can change the mode, for
  example the first `extern "C"` declaration. This line then explains why the run is different.

### C code

Libraries for windows and OpenGL need the first thread. A program cannot call them without an
`extern "C"` declaration, and this declaration keeps `main` on the first thread. No package of the
standard library has one, so no program gets this mode by accident.

- **The rule reads the source, and not the calls.** One declaration in one package of the program is
  sufficient, also if no code calls the function.
- **The cost:** a program with C code gets no faster exchange and no deadlock report.
  `docs/reference/scheduler.md` must say so.
- **Under `--sim`** a program that gets its first `extern "C"` declaration also gets another run for
  each seed.
- Go has `runtime.LockOSThread` for this need. Such a function can remove the cost later.

## Order of the work

Each step is one PR, for review only, with its red control.

1. **Pins, no runtime change.** Programs a, b and c become fixtures with one worker, and so does
   `main_exit_probe`. More fixtures: a `T.Fatal`, a `defer` with a panic, and a quantum register in
   `main`, each in a program that also starts a goroutine.
2. **The model.** `main` and the monitor in the SPIN model.
3. **The monitor.** `tokens_total` and the grant rules, with a C test. No program uses them yet.
4. **The entry.** `goo_run_main` and the two modes. Programs a, b and c stay green. A fixture with an
   `extern "C"` function checks that `main` is on the first thread before and after a wait.
5. **The report.** Program d ends with status 2 and the message.
6. **Documents.** `scheduler.md`, `simulation.md`, and each document with a seed.

## Tests

- The fixtures of steps 1 and 5, in production with 1, 2 and 8 workers, and under `--sim` with 200 seeds.
- `//tests/concurrency/...` and `//tests/sim/...`, 20 runs each, with no cached result.
- AddressSanitizer, UndefinedBehaviorSanitizer and valgrind on the fixtures. The `T.Fatal` fixture
  must give no warning of AddressSanitizer about `longjmp`.
- A fixture for each hang that the reviews found in the drafts, with one worker:
  - `main` parks many times with no grant.
  - `main` starts while another goroutine is ready and a third one is in `os.ReadLine`.
  - `main` is ready while a goroutine that loops takes the token of the one in `os.ReadLine`.
  - `main` returns from `os.ReadLine` and calculates, while a goroutine is ready.
  - `main` samples a qubit while two goroutines loop.
- A program with a `go` statement that never runs has the same mode at `-O0` to `-O3`.
- Three red controls: without grant 1, program a must hang. Without grant 2, program b must print
  last. Without the check at the end of a goroutine, a program must hang whose last goroutine ends
  while `main` waits on a `WaitGroup`.
- The measurement above, before and after, five runs on a quiet computer.

## Stop rule

Stop after step 4 and report, if one of these is true:

- The loop in `main` with one worker is not at least 4 times faster (1,666 ms to 416 ms or less).
- The IR text or the speed of a program with no goroutine changes.
- A program that waits uses CPU time, or an exchange causes more than 100 ticks in a second.

## Decisions of the owner, 2026-12-29

1. Option A. `main` stays on the first OS thread in a program that declares an `extern "C"` function,
   so C libraries for windows and OpenGL continue to work.
2. Each seed can give a new run after this change. The change comes after the first public release.
3. The replay line shows the version of the schedule rules. A compiler with other rules refuses the
   seed with a clear message.

These decisions are about the design. The start of the scheduler code needs its own approval.

### Why `extern "C"` selects the mode

The first form of decision 1 kept `main` on the first thread in each program and let that thread run
other goroutines while `main` waits. These two parts together cause a hang. The scheduler cannot
interrupt a goroutine, and `main` cannot move. If a goroutine loops for ever on the first thread,
`main` never continues, with each number of workers. Program a ends today and in Go.

A test with the runtime of today shows it. A goroutine with the work of `main` shared one worker with
a goroutine that loops. The program did not end. With a loop that ends, it did.

| Form | C libraries | Program a | Exchange with `main` |
|---|---|---|---|
| 1. The first thread runs only `main` | safe | ends | as slow as today |
| 2. The first thread also runs other goroutines | safe | can hang | fast |
| **3. `main` stays on the first thread only in a program that declares an `extern "C"` function (selected)** | safe | ends | fast in each program with no `extern "C"`, as today in the others |
