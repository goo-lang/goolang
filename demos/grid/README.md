# Grid: replay a distributed failure from one seed

**A normal test passes, the simulator finds the lost tile in seconds, and one
seed shows the same failure again each time.**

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

Run the printed command as many times as you want. It loses the same tile each
time, and `goo-sim-traces/72.trace` holds the same events each time.

    bin/goo test --sim --seeds=1 --first-seed=72 --fault=late demos/grid/grid

## Repair it

A result comes so late that the coordinator already gave the tile to another
worker. Then both workers send a result for the same tile. The coordinator counts
results, so it counts this tile two times and stops one tile too early.

In `demos/grid/grid/coordinator.goo`, find the line with `THE BUG`:

    left-- // THE BUG: a tile that comes two times counts two times

Put this line in its place, so that the coordinator counts tiles:

    if state[tile] != done { left-- }

All 500 seeds pass now, also with late messages:

    $ bin/goo test --sim --seeds=500 --fault=late demos/grid/grid
    sim: 500 seeds: 500 pass

`demos/grid/run_demo.sh` does all these steps on a copy, in about 20 seconds, and
checks each result. It needs 1.2 GB in `/var/tmp` while it runs. Your own runs of
500 seeds write 400 MB of traces to `goo-sim-traces`. You can delete that
directory.

## The bug is real

The killed worker does not cause the lost tile. A late result does, and that
occurs over TCP too, for example when a computer sleeps and wakes up. This command
pauses the Frankfurt worker with `kill -STOP`, and later continues it with
`kill -CONT`:

    demos/grid/run_live.sh --pause

One tile of the picture stays black:

    Sydney 56, Singapore 58, Frankfurt 26, New York 58, San Francisco 57
    missing tiles: 1

The script had to stop a worker at the right moment to show that. The simulator
found the bug with no such help.

## How it works

The coordinator and the worker know the network only as an interface with two
methods, `Send` and `Next` (`grid/message.goo`). The test connects them with the
package `far`, and `--sim` puts a simulated network below it. The live programs
connect them with the package `tcp`, which calls the C socket functions.

## What is certain, and what is not

- The gate `//tests/probes:sim_grid_demo_probe` runs `run_demo.sh`, and
  `//tests/probes:grid_live_probe` runs `run_live.sh --check`. They fail when a
  result of this page is no longer true, except for the numbers.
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
  time limit of the simulator.
- When the coordinator dies, the picture is lost.
- The regions are only names and colours. All processes run on your computer, and
  the coordinator listens on 127.0.0.1 only, because it does not ask a worker who
  it is.
- Go has separate projects for such tests, for example gosim and detsim. In Goo
  the simulator is a flag of `goo test`.

`demos/replay` is a shorter example, with a deadlock between two locks.
