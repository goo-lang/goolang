# Grid demo: replay a distributed failure from one seed

Status: approved and built 2026-12-29 in `demos/grid/`. Changed after the approval: the two
versions `lost` and `fixed` are now one package and a one-line repair (see "Design").

## Why

The owner wants people to notice Goo. A reader must be able to run the demo on one
computer with one command, and must see something that the standard Go tools do not do.

The message of the demo: **a normal test passes, the simulator finds the lost tile in
seconds, and one seed shows the same failure again each time.**

Audience (a proposal, not yet confirmed): systems engineers who write concurrent or
distributed code.

## What the reader sees

`demos/grid/` holds a coordinator that gives the tiles of a picture to five workers.

1. **The picture.** `demos/grid/run_live.sh` starts one coordinator and five workers as
   processes on this computer, over TCP. The picture appears in the terminal, and each
   region has its own colour. The script kills the Frankfurt worker. Its open tile goes
   to another worker, and the picture is still complete.
2. **The bug.** `goo test demos/grid/grid` passes. The same test with one more flag does not:

       $ goo test --sim --fault=late --seeds=500 demos/grid/grid
           grid_test.goo:47: tile 39 is lost
       sim: seed 24 program-exit
             step 465: fault late: message 1 of socket 7
             replay: goo test --sim --seeds=1 --first-seed=24 --sim-workers=8 --fault=late demos/grid/grid
       sim: 500 seeds: 473 pass, 27 program-exit

3. **The replay.** The printed command gives the same lost tile and the same trace.
4. **The repair.** The reader changes one line of `coordinator.goo`, and all 500 seeds pass.

The bug is a common one. A result comes late, after the coordinator gave the tile to
another worker. Both results count, so the coordinator stops one tile too early.

## Evidence: the throwaway test of 2026-12-29

About 190 lines of Goo, 40 tiles, 5 workers, one worker that dies after 60 ms, and a time
limit of 100 ms for each tile. Measured with the build of 9a9047fc:

| Run | Result |
|---|---|
| Normal test, version with the bug | 30 of 30 runs pass |
| `--sim`, version with the bug, no fault | 500 of 500 seeds pass |
| `--sim --fault=late`, version with the bug | 27 of 500 seeds lose a tile |
| `--sim --fault=late`, repaired version | 500 of 500 seeds pass |
| Seed 24, two replays (older build, 65541685) | the same failure, traces identical byte for byte |

Over TCP with real processes, a worker got `kill -9` in the middle of its work. The picture
was complete and correct in both of these runs. The other four workers drew its share.

The bug is real, and not a product of the simulator. Over TCP, a worker that paused for 350 ms
(`kill -STOP`, then `kill -CONT`, time limit 200 ms) lost a tile in 4 of 4 runs. The repaired
version lost none in 4 runs.

The test also changed the design in five places:

- **The time limit must be longer than a normal round trip.** With 45 ms the bug appeared
  with no fault, and as often with no dead worker. Then the story "a fault causes it" is
  false. With 100 ms, no seed of 500 failed without a fault, but that was luck. The red
  control of the gate showed it: with late messages that are not late, seed 207 still lost a
  tile. More seeds gave 2 failures of 3,000 at 100 ms, 0 of 6,000 at 150 ms and 0 of 7,000 at
  200 ms. So the demo uses 200 ms. With `late`, 17 of 500 seeds lose a tile.
- **The dead worker is not the cause of the lost tile.** The late message is. The README
  must say so, and must not suggest that the kill causes the bug.
- **`far` does not report a dead peer.** A receive waits on. So the coordinator needs a time
  limit for each tile. It must not depend on a closed connection.
- **The test must draw a small picture.** With 256 tiles the bug showed on 409 of 500 seeds, and
  with 40 tiles on 27. The rare failure is the better demo, so the test draws 40 tiles.
- **A blocked C call holds its thread.** With `GOMAXPROCS=1` and one blocking `recv` for each
  worker, one worker drew all 40 tiles. A small cloud machine has one CPU, so this matters.

## Approaches

| Approach | For | Against |
|---|---|---|
| A. `far` for the live run and the simulation | One transport | Not tested between machines, and one number for each message |
| **B. One interface, with `far` under `--sim` and TCP live (chosen)** | The coordinator is the same code in both. The simulator controls delays and faults | The TCP code itself is not simulated |
| C. Go channels under `--sim`, TCP live | Least code | No network delays and no faults, so the bug does not appear |

## Design

**One interface.** The coordinator and the worker know only this:

    type Net interface {
        Send(peer int, msg int)
        Next(ms int) (int, int, int)   // kind (quiet, arrived, gone), peer, message
    }

- `net_far_test.goo` is for the tests. One goroutine for each worker receives and passes on.
- Package `tcp` is for the live run. It uses the C socket functions through `extern "C"`,
  with one `poll` for all connections. So one CPU is sufficient.

**One message is one number.** `far` carries a `float64`, which holds a whole number of 53
bits. A tile has 4 x 3 pixels with 8 shades, so a complete result has 47 bits: 3 for the
kind, 8 for the tile and 36 for the pixels. The picture has 64 x 48 pixels, 256 tiles. In
the terminal it takes 64 columns and 24 lines. No message has parts, so no code joins them.

**The coordinator** keeps a state for each tile (free, given, done), the worker that has it,
and the time limit. A closed connection frees the tile at once. A silent worker loses it at
the time limit. The picture is complete when each tile is done.

**One package, and a one-line repair.** The coordinator counts results, and the repair counts
tiles: `if state[tile] != done { left-- }`. Two directories `lost` and `fixed` were the first
idea. Goo refuses an import path with `..`, so they needed a second copy of all shared code.
The live run uses the version with the bug: it works, also after `kill -9`, and that is the point.

**Files:** `demos/grid/grid/` (coordinator, worker, picture, tests), `demos/grid/tcp/`, the programs
`coord.goo` and `worker.goo`, `run_demo.sh` (steps 2 to 4), `run_live.sh` (step 1), `README.md`, `BUILD`.

**Gate:** `//tests/probes:sim_grid_demo_probe` runs `run_demo.sh`. It fails unless:

- the test passes each seed without a fault, and loses a tile on some seeds with `late`;
- two replays of one seed give identical traces;
- the repaired copy passes each seed with `late`.

A second probe runs the live version with one killed worker, and compares the picture with
one that a single process draws. Each probe gets a control patch that makes it red.

## Limits that the README states

- The simulator tests the coordinator and the worker. It does not test package `tcp`.
- The replay repeats a simulated failure, not an event from a real network.
- 500 seeds that pass are not a proof.
- Only `late` is supported. With `loss`, `disconnect` and `split` the repaired test version
  hung on 3 % to 11 % of 200 seeds (time limit 60 ms), because nothing sends a lost message again and no worker
  connects again.
- Go has separate projects for simulation, for example gosim and detsim. The claim is that
  Goo has it in its own toolchain, not that only Goo has it.
- The coordinator is a single point of failure.

## Not in this demo

Shortest path, portals, WebAssembly, a public web page, a comparison of memory with Go, and
a claim about speed. The recorded measurements show equal or higher memory use for Goo.

## Order of work

1. The owner decides on the first release (#649) and the short replay demo (#648). Without a
   release a reader must build the compiler, and few people will do that.
2. Package `grid` and the first probe.
3. Package `tcp`, the terminal picture and the second probe.
4. README, and a recording of the terminal.
5. Later, with a separate approval because it costs money: the same grid on five cloud
   machines for one recording. Package `tcp` listens on 127.0.0.1 only and has no
   authentication, so this step needs its own short design.

The sources of the throwaway test are in
`~/Archive/goolang-session-2026-12-29/grid-spike/` on the owner's computer.

## Compiler facts to work around

Seen on 2026-12-29. None of them blocks the demo.

| Fact | Build | Way round |
|---|---|---|
| `append(links, &T{})` is refused for a slice of an interface type | newest | assign to a variable of the interface type first |
| `p.List[0]` is refused for a variable of another package | newest | a function in that package |
| `goo test` without `--sim` ended with SIGSEGV for the grid test, 10 of 10 runs | 65541685 only | use a newer build, which passed 10 of 10 |

## Decisions of the author, for the owner to check

The terminal in place of a web page, the size of the picture, `late` as the only fault, and systems engineers as the audience.
