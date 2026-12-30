# Grid: replay a distributed failure from one seed

**A normal test passes, the simulator finds the lost tile in seconds, and one
seed shows the same failure again each time.**

![The live picture, the lost tile in the simulator, its replay and the repair](demo.gif)

The recording shows real runs with the first 100 seeds (2026-12-29). `demo.tape`
makes it again.

A coordinator gives the 256 tiles of a picture to five workers. A worker that is
silent for too long loses its tile to another worker. The coordinator has a bug
that is common in such programs, and it is one line long.

## See it run

Build the compiler first (`make lexer`). Then run the commands from the root of
the repository.

    demos/grid/run_live.sh

This starts one coordinator and five workers as processes on your computer. They
speak TCP. The picture appears in the terminal, and each worker has the name and
the colour of a region. After 128 tiles the script kills the Frankfurt worker
with `kill -9`. Another worker draws its open tile, and the picture is complete:

    Sydney 58, Singapore 57, Frankfurt 26, New York 57, San Francisco 58
    the picture is complete

So the program looks correct. Its normal test, with one dead worker, passes too:

    $ bin/goo test demos/grid/grid
    ok

## Find the bug

The same test runs in the simulator of Goo. There, one seed decides the order of
the goroutines and the delay of each message. With no fault, 500 seeds pass:

    $ bin/goo test --sim --seeds=500 demos/grid/grid
    sim: 500 seeds: 500 pass

Now let some messages come late:

    $ bin/goo test --sim --seeds=500 --fault=late demos/grid/grid
    --- FAIL: TestPictureIsComplete (0.43s)
        grid_test.goo:14: tile 31 is lost
    sim: seed 72 program-exit
          step 12901: fault late: message 6 of socket 9
          step 18271: fault late: message 8 of socket 0
          replay: goo test --sim --seeds=1 --first-seed=72 --sim-workers=8 --fault=late demos/grid/grid
    ...
    sim: 500 seeds: 483 pass, 17 program-exit

## Replay it

Run the replay command as many times as you want. It loses the same tile each time,
and `goo-sim-traces/72.trace` holds the same events each time. The output prints it
with `goo`, so put `bin/` before it when `goo` is not in your `PATH`:

    bin/goo test --sim --seeds=1 --first-seed=72 --fault=late demos/grid/grid

## The bug is real

The killed worker does not cause the lost tile. A late result does. A result comes
so late that the coordinator already gave the tile to another worker. Then both
workers send a result for the same tile. The coordinator counts results, so it
counts this tile two times and stops one tile too early.

That occurs over TCP too, for example when a computer sleeps and wakes up. This
command pauses the Frankfurt worker with `kill -STOP` for longer than the time
limit of a tile, and later continues it with `kill -CONT`:

    demos/grid/run_live.sh --pause

One tile of the picture stays black:

    Sydney 56, Singapore 58, Frankfurt 26, New York 58, San Francisco 57
    missing tiles: 1

## Repair it

In `demos/grid/grid/coordinator.goo`, find the line with `THE BUG`:

    left-- // THE BUG: a tile that comes two times counts two times

Put this line in its place, so that the coordinator counts tiles:

    if state[tile] != done { left-- }

All 500 seeds pass now, also with late messages:

    $ bin/goo test --sim --seeds=500 --fault=late demos/grid/grid
    sim: 500 seeds: 500 pass

`demos/grid/run_live.sh --pause` gives a complete picture now. To get the bug back,
undo your change:

    git checkout demos/grid/grid/coordinator.goo

`demos/grid/run_demo.sh` does the steps with the simulator on a copy and checks
each result. It needs 20 s with three free CPUs, up to 60 s with one, and 1.2 GB in
`/var/tmp` while it runs. Your own runs of 500 seeds write 400 MB of traces to
`goo-sim-traces`. You can delete that directory.

## How it works

The coordinator and the worker know the network only as an interface with two
methods, `Send` and `Next` (`grid/message.goo`). The test connects them with the
package `far`, and `--sim` puts a simulated network below it. The live programs
connect them with the package `tcp`, which calls the C socket functions.

## What is certain, and what is not

- The gate `//tests/probes:sim_grid_demo_probe` runs `run_demo.sh`. It proves that
  the normal test and 500 seeds with no fault pass, that some seeds with late
  messages lose a tile, that one seed gives the same loss and the same trace two
  times, and that all 500 seeds pass after the repair.
- The gate `//tests/probes:grid_live_probe` runs `run_live.sh --check`. It proves
  that the picture over TCP is complete after `kill -9`, that a paused worker makes
  the coordinator lose a tile, and that the repaired coordinator loses none. It
  counts the characters of the picture, but it does not look at the picture.
- The seed 72, the tile 31 and the numbers 483 and 17 are from one build of the
  compiler (2026-12-29). A different build can give different ones.
- The simulator tests the coordinator and the worker. It does not test the package
  `tcp`.
- The replay repeats a simulated failure. It cannot repeat an event from a real
  network.
- 500 seeds that pass are not a proof. The first version of the test had a time
  limit of 100 ms, and 500 seeds passed with no fault. More seeds gave 2 failures
  of 3000: the limit was too near to a normal answer. It is 200 ms now.
- The repaired version is correct for late messages, and not for lost ones.
  Nothing sends a message again, and no worker connects again. With
  `--fault=loss`, `disconnect` or `split`, 10 to 17 of 200 seeds wait until the
  time limit of the simulator (2026-12-29). No gate holds these numbers.
- When the coordinator dies, the picture is lost.
- The regions are only names and colours. All processes run on your computer, and
  the coordinator listens on 127.0.0.1 only, because it does not ask a worker who
  it is.
- Go can do a part of this. `testing/synctest` gives a test a fake clock, but no
  seed that selects the schedule, and no network. Separate projects, for example
  gosim and detsim, simulate more. In Goo the simulator is a flag of `goo test`.

`demos/replay` is a shorter example, with a deadlock between two locks.
