# Lattice: a cubic grid against an FCC lattice

1,000 nodes send each other pulses. A node adds the energy that arrives in one tick. It
fires when the sum is at least 1,000, and then it rests for 4 ticks. A smaller sum is lost.
The program compares two sets of links between the same nodes, a block of 10 x 10 x 10:

| | Links of an inner node | Links in total |
|---|---|---|
| Grid | 6 | 2,700 |
| Face-centred cubic (FCC) | 12 | 5,130 |

The FCC links are the grid links and six more for each inner node.

`lattice.goo` has two implementations: an event loop with no goroutines, and a version with
one goroutine for each node. They must give the same log: the tick, the node, the hop count
and the origins of each firing. Energy is an integer, so the sum does not depend on the
order in which the pulses arrive.

## Run

The file is valid Go and valid Goo.

    bin/goo run bench/lattice/lattice.goo
    mkdir /tmp/lattice && cp bench/lattice/lattice.goo /tmp/lattice/main.go && go run /tmp/lattice/main.go

`lattice parity N` runs both implementations on input N, and exits with 1 when the logs
differ. Under the simulator, one seed gives one order of the goroutines:

    bin/goo build --sim -o /tmp/lattice-sim bench/lattice/lattice.goo
    GOO_SIM_SEED=7 GOO_SIM_TRACE_DIR=/tmp /tmp/lattice-sim parity 4

An odd N is an FCC input. Some of them need `GOO_SIM_STEP_LIMIT=5000000
GOO_SIM_TIME_LIMIT_NS=100000000000`, because the wave does not stop.

## Results

- **With few dead nodes, two waves meet sooner on FCC.** With no dead nodes the mean is 20%
  less. The lead becomes smaller with more dead nodes, and it is gone at 20%.
- **The grid survives dead nodes better.** With 20% dead nodes, a wave reaches nearly all
  live nodes of the grid, and 749 of 1,000 on FCC.
- **On FCC, some waves do not stop.** No wave on the grid did that.

## The energy of a comparison

An FCC node has two times as many links. When each link carries the same energy, a firing of
an inner FCC node costs two times as much, and FCC looks better than it is. The results use
the same energy for each FIRING of an inner node: 1,000 for each grid link, and 500 for each
FCC link. The grid node then needs one pulse to fire, and the FCC node needs two in the same
tick. That is so for each FCC energy from 500 to 999, so a small change of the energy does
not change the results.

The two comparisons below show why this is important. Each has 1,000 pairs of single nodes
and no dead nodes.

- **The same energy for each link (1,000):** FCC is sooner in 619 pairs and never later. That
  is not a result. One pulse is enough on both lattices, and FCC has all links of the grid,
  so its shortest path cannot be longer.
- **The same energy for each firing:** a single FCC node cannot start a wave, and 954 pairs do
  not meet. Thus the results use clusters of nodes as the start.

## Survival with dead nodes

The number is the live nodes that fire, of 1,000: the mean of 1,000 random masks, and the
worst mask. The last two columns count the waves, of 1,000, that still fire at tick 80,
where each run ends (`lastTick`).

A wave that starts at a random cluster of at most 25 nodes, the same nodes on both lattices:

| Dead nodes | Grid: mean (worst) | FCC: mean (worst) | Grid: fires at tick 80 | FCC: fires at tick 80 |
|---|---|---|---|---|
| 0% | 1000 (1000) | 999 (994) | 0 | 0 |
| 5% | 999 (998) | 996 (952) | 0 | 34 |
| 10% | 999 (997) | 986 (84) | 0 | 181 |
| 15% | 999 (994) | 944 (20) | 0 | 338 |
| 20% | 999 (993) | 749 (10) | 0 | 165 |

A flat wave that starts at one side:

| Dead nodes | Grid: mean (worst) | FCC: mean (worst) | Grid: fires at tick 80 | FCC: fires at tick 80 |
|---|---|---|---|---|
| 0% | 1000 (1000) | 1000 (1000) | 0 | 0 |
| 5% | 999 (998) | 998 (987) | 0 | 0 |
| 10% | 999 (998) | 993 (970) | 0 | 4 |
| 15% | 999 (996) | 979 (891) | 0 | 28 |
| 20% | 999 (993) | 931 (737) | 0 | 20 |

- The standard error of a mean is at most 8.
- With 15% and 20% dead nodes, the wave from the cluster dies at once on FCC in the worst
  mask.
- The waves that still fire at tick 80 run in a loop: with `lastTick` at 2,000, 700 of the
  718 from a cluster still fire. Dead nodes are not necessary for that. In the comparison
  of single nodes above, 16 of 1,000 pairs start such a wave with no dead node.
- With half of the energy (500 and 250) and no dead nodes, a wave dies near its start on
  both lattices.

## Ticks until two waves meet

A meeting is the first tick when one node has had a full sum from both origins. Each row
has 1,000 random pairs of clusters, and a new mask for each pair. The change is the mean
difference between the lattices for the same pair and mask, with its standard error.

| Dead nodes | Ticks, grid | Ticks, FCC | Change | FCC sooner / equal / later | No meeting, grid / FCC |
|---|---|---|---|---|---|
| 0% | 3.10 | 2.50 | -0.61 ± 0.03 | 493 / 417 / 90 | 0 / 0 |
| 5% | 3.31 | 2.77 | -0.54 ± 0.03 | 458 / 428 / 114 | 0 / 0 |
| 10% | 3.19 | 2.78 | -0.41 ± 0.03 | 423 / 436 / 141 | 0 / 0 |
| 15% | 3.23 | 2.98 | -0.25 ± 0.04 | 426 / 413 / 161 | 0 / 0 |
| 20% | 3.30 | 3.48 | +0.18 ± 0.07 | 403 / 371 / 219 | 0 / 7 |

- FCC is sooner by 20%, 16%, 13% and 8% for 0% to 15% dead nodes.
- With 20% dead nodes there is no lead. The mean is 5% later on FCC, but the difference is
  only 2.4 standard errors, and it depends on the meaning of "meet". When a sum that is too
  small also counts, the change is -0.02 ± 0.06. When only a firing counts, it is
  +0.23 ± 0.09, and nearly half of the pairs on the grid do not meet.
- A run with 100 pairs is too small for this table. It gave a lead of 7% at 20% dead nodes.

The pulses of the whole run, not only until the meeting:

| Dead nodes | Pulses in 80 ticks, grid | Pulses in 80 ticks, FCC |
|---|---|---|
| 0% | 5,400 | 10,280 |
| 5% | 4,873 | 15,830 |
| 10% | 4,373 | 24,311 |
| 15% | 3,900 | 32,289 |
| 20% | 3,455 | 18,317 |

- With no dead nodes, FCC sends 1.9 times as many pulses. With dead nodes the FCC mean has
  no meaning without the limit of 80 ticks, because a wave in a loop sends pulses until the
  run ends. With 10% dead nodes it is 5.6 times as many, and 151 times with 2,000 ticks.

## Limits

- The block is a cube of index numbers. The FCC lattice uses its primitive coordinates, so
  in space its block is a skewed box, and its nodes are closer to each other.
- A node at the border has fewer links, and FCC loses more there. The mean energy for each
  firing in the whole block is 5,400 on the grid and 5,130 on FCC.
- A cluster has all nodes at most two GRID steps from its centre. On FCC a ball of two steps
  has another form.
- A flat wave from the side `x = 0` gives each next grid node one pulse, and each next FCC
  node three. That direction is the worst one for the grid.
- The model has no noise and no delay on a link.

## Time

Median of 7 runs, Go 1.27.5 and `goo -O2`, Ryzen 9 5950X, 2026-12-26:

| Part | Go | Goo |
|---|---|---|
| The tables, event loop only | 3,772 ms | 3,652 ms |
| 10 inputs with both implementations | 81 ms | 2,025 ms |
| The same, and the clock runs in a goroutine and not in `main` | 87 ms | 1,166 ms |
| The same, with `GOMAXPROCS=1` | 74 ms | 518 ms |

The event loops in the second row take 3 ms to 4 ms, so nearly all of the difference is in the
version with goroutines. The likely cause is the cost of a channel handoff (#685), which is
largest with `main` and with many workers. That is not proven: there is no profile of the
runtime. In the last row Goo is still 7 times slower, and that part has no explanation
yet.

## Gate

`//tests/probes:lattice_probe`: the program prints `lattice.expected.txt`, which is the
output of the Go compiler, and under `--sim` the goroutine version has the log of the event
loop for 10 inputs on 2 schedules each. Both versions use the same lattice, masks and
clusters, so this does not test those parts. The times are not gated.
