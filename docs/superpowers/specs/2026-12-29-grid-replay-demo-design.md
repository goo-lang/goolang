# Grid demo: replay a distributed failure from one seed

Status: draft of 2026-12-29, waits for the owner's approval. No demo code exists yet.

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
2. **The bug.** `goo test demos/grid/lost` passes. The same test with one more flag does not:

       $ goo test --sim --fault=late --seeds=500 demos/grid/lost
           grid_test.goo:47: tile 39 is lost
       sim: seed 24 program-exit
             step 465: fault late: message 1 of socket 7
             replay: goo test --sim --seeds=1 --first-seed=24 --sim-workers=8 --fault=late demos/grid/lost
       sim: 500 seeds: 473 pass, 27 program-exit

3. **The replay.** The printed command gives the same lost tile and the same trace.
4. **The repair.** `demos/grid/fixed` passes all 500 seeds.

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

The test also changed the design in four places:

- **The time limit must be longer than a normal round trip.** With 45 ms the bug appeared
  with no fault, and as often with no dead worker. Then the story "a fault causes it" is
  false. With 100 ms, no seed fails without a fault.
- **The dead worker is not the cause of the lost tile.** The late message is. The README
  must say so, and must not suggest that the kill causes the bug.
- **`far` does not report a dead peer.** A receive waits on. So the coordinator needs a time
  limit for each tile. It must not depend on a closed connection.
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
        Next(ms int) Event   // a message, a closed peer, or nothing within ms
    }

- `net_far.goo` is for the tests. One goroutine for each worker receives and passes on.
- `net_tcp.goo` is for the live run. It uses the C socket functions through `extern "C"`,
  with one `poll` for all connections. So one CPU is sufficient.

**One message is one number.** `far` carries a `float64`, which holds a whole number of 53
bits. A tile has 4 x 3 pixels with 8 shades, so a complete result has 47 bits: 3 for the
kind, 8 for the tile and 36 for the pixels. The picture has 64 x 48 pixels, 256 tiles. In
the terminal it takes 64 columns and 24 lines. No message has parts, so no code joins them.

**The coordinator** keeps a state for each tile (free, given, done), the worker that has it,
and the time limit. A closed connection frees the tile at once. A silent worker loses it at
the time limit. The picture is complete when each tile is done.

**The two versions** differ in one place: `lost` counts results, and `fixed` counts tiles.

**Files:** `demos/grid/{lost,fixed}/`, `coordinator.goo`, `worker.goo`, `run_demo.sh` (steps 2
to 4, no network), `run_live.sh` (step 1), `README.md`, `BUILD`.

**Gate:** `//tests/probes:sim_grid_demo_probe` runs `run_demo.sh`. It fails unless:

- `lost` passes each seed without a fault, and loses a tile on at least one seed with `late`;
- two replays of one seed give identical traces;
- `fixed` passes each seed with `late`.

A second probe runs the live version with one killed worker, and compares the picture with
one that a single process draws. Each probe gets a control patch that makes it red.

## Limits that the README states

- The simulator tests the coordinator and the worker. It does not test `net_tcp.goo`.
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
2. `lost`, `fixed`, `net_far.goo` and the first probe.
3. `net_tcp.goo`, the terminal picture and the second probe.
4. README, and a recording of the terminal.
5. Later, with a separate approval because it costs money: the same grid on five cloud
   machines for one recording. `net_tcp.goo` listens on 127.0.0.1 only and has no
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

The terminal in place of a web page, the size of the picture, the names `lost` and `fixed`,
`late` as the only fault, and systems engineers as the audience.
