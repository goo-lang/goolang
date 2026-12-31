# The goroutine scheduler

The runtime runs goroutines on a small set of OS threads (`src/runtime/concurrency.c`).
The design is `docs/superpowers/specs/2026-11-25-goroutine-parking-design.md`. The
simulator that runs the same code on one seed is `docs/reference/simulation.md`.

## A blocked goroutine parks

A goroutine that waits gives its worker thread back. It saves its context, puts a
node on the wait queue of the object, and the worker runs the next goroutine. So
`GOMAXPROCS=1` runs any number of blocked goroutines. Gated by
`//tests/probes:park_starvation_probe`, `park_scale_probe` and
`park_lost_wake_probe`, and by `//tests/sim:sim_park_probe`.

| Wait | What happens to the worker |
|---|---|
| channel send and receive, `sync.WaitGroup`, `sync.Mutex`, `time.Sleep` | the goroutine parks, the worker runs other goroutines |
| `select` with no ready case | the goroutine parks for 0.2 ms, then polls again |
| `os.ReadLine`, and a `far` send or receive | the goroutine keeps its thread, and another worker takes its run token |
| the file calls (`os.ReadFile`, `os.WriteFile`, `os.Rename`, the methods of `os.File` except `Close`, `os.ReadByte`, `os.FileSize`) | the same. At most 256 calls on a disk run at one time, and the next goroutine parks |
| other system calls (`fmt` output) and a `far` close | the goroutine keeps its thread AND its run token |

- **Run tokens.** At most `GOMAXPROCS` goroutines run at once (clamped to 16). A
  foreign call that can block releases its token (`goo_sched_enter_blocking`) and
  takes one again after the call. Spare threads serve the tokens. The process has at
  most 400 worker threads (`GOO_MAX_THREADS`), and an idle spare ends after 100 ms.
  Gated by `//tests/probes:park_handoff_probe` and `far_world_probe`.
- **File calls.** `include/goo_file.h` is the border to the operating system, and
  `src/runtime/file_posix.c` is its body. Each call gives its token away. A call on
  a disk also takes one of 256 places, because a slow disk would otherwise take each
  thread, and that ends the process. A call on a FIFO, a terminal or a socket takes
  no place: it can wait for a goroutine that needs one. So `goo_file_open` asks
  `stat` for the kind first when more than half of the places are in use. Gated by
  `//tests/unit/runtime:file_test`.
- **Reads from memory.** A read of a file on a disk first asks for data that is in
  memory now (`preadv2` with `RWF_NOWAIT`, at most 64 KiB). Then nothing waits, so the
  goroutine keeps its token and takes no place. Without this, 8 goroutines that read
  from memory spend most of their time on the scheduler lock. A loop of such reads
  never waits, so each 64th one gives the token away (`goo_sched_kept_token`). On Linux
  5.9 and 5.10 an answer of 0 bytes is not proof of the end of the file.
- **Order.** The ready queue and each wait queue are first in, first out, with one
  exception. A goroutine whose blocking call ended goes before the others in the ready
  queue, behind the ones that did the same earlier. After 8 of them in a row, the next one
  goes to the end. It still waits for the goroutine that runs now.
  `//tests/unit/runtime:ready_order_test` forces each order.
- **A goroutine can resume on another OS thread.** Do not keep the state of a
  goroutine in a `_Thread_local` variable, and do not hold a pthread mutex across a
  call that can park. State that follows the goroutine goes into `goo_goroutine_t`,
  as the defer chain and the quantum register do. `goo_os_tls()` is the state of the
  thread, so read it again after each call that can park. The golden fixture
  `park_quantum_register` pins this rule: the quantum register was thread-local, and
  goroutines measured the register of another goroutine with no error.
- **The deferred unlock.** A goroutine that parks does not release the lock of the
  wait queue. The worker releases it after the context is saved
  (`goo_worker_tls_t.park_unlock`). An earlier release lets a waker resume a context
  that is not complete.
- **Lock order:** wait-queue lock, then timer lock, then scheduler mutex.
- **Test hook.** `GOO_TEST_PARK_DELAY_NS` adds a delay before a park, to make the
  window of a lost wake wide.
- **Each value of an unbuffered channel has a number.** A sender waits until the
  count of the taken values gets to its own number (`rv_sent` and `rv_taken` in
  `goo_channel_t`). It must not wait for an empty slot: a receiver that answers on the
  same channel, or a second sender, fills the slot again before the first sender runs.
  Then the first sender waited for ever, or panicked after a `close` although its value
  arrived. Gated by the golden fixture `chan_both_directions` and by the two `live_chan_`
  programs of `//tests/probes:sim_deadlock_probe`, where the earlier code deadlocked on
  half of the seeds.

## Known limits

- **Two `select` statements on the same unbuffered channel never meet.** A `select`
  polls and does not wait on the channel. A `select` against a plain send or receive
  works.
- **A main that blocks while every other goroutine is parked hangs with no message.**
  When main blocks and no goroutine is alive, the runtime aborts with code 2
  (`sched_main_instant_check_locked`). It has no check for the shape with parked
  goroutines, because main is not a goroutine. `--sim` reports it (`deadlock`).
- **ThreadSanitizer does not see goroutine switches.** The runtime has no TSan fiber
  calls, so a program whose goroutines park is built with `-fno-sanitize=thread`
  (`_PARKS_COPTS` in `tests/concurrency/BUILD`). See `docs/SANITIZERS.md`.
