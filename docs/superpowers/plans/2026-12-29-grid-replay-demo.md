# Grid Replay Demo Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A demo that a reader runs with one command: a normal test passes, the simulator finds a lost tile, and one seed shows the same failure again each time.

**Architecture:** Package `grid` holds the coordinator, the worker and the picture. It knows only the interface `Net`. Its tests implement `Net` with `far`, so `--sim` controls the network. Package `tcp` implements `Net` with C sockets and one `poll`, and two small programs use it for the live run.

**Tech Stack:** Goo, Bash, Bazel (`goo_script_probe`), `far` (NNG or the simulated network), POSIX sockets through `extern "C"`.

**Spec:** `docs/superpowers/specs/2026-12-29-grid-replay-demo-design.md`. A working throwaway version is in `~/Archive/goolang-session-2026-12-29/grid-spike/` (`L100_grid`, `L100_fixed`, `tcp`). Read it, but write the demo new.

## Global Constraints

- Start the branch `feat/grid-demo` from an `origin/main` that contains #648. Both change `BUILD`, `tests/probes/BUILD`, `tools/families.tsv`, `README.md` and `docs/reference/simulation.md`.
- The picture has 64 x 48 pixels, 8 shades and 256 tiles of 4 x 3 pixels.
- One message is one number of at most 53 bits, because `far` carries a `float64`.
- In the test: the first 40 tiles only, 5 workers, a limit of 200 ms for each tile (100 ms at first, see the spec), 5 ms for each tile, and worker 2 dies after 60 ms. With 256 tiles the bug showed on 409 of 500 seeds, which is not a rare failure.
- `--fault=late` is the only fault. No other fault, no reconnection, no second coordinator.
- `tcp` listens on 127.0.0.1 only. It has no authentication.
- No claim about speed or memory. The README does not say that the killed worker causes the bug.
- Goo refuses an import path with `..`. So `grid` and `tcp` do not import each other.
- `append(s, &T{})` is refused for a slice of an interface type. Assign to a variable of the interface type first.
- No installation of a tool. When a tool is missing, stop that step and report it.
- Use `--jobs=8` for Bazel while another session uses this computer. Stop only your own processes, by PID.

## Review Focus

1. **All workers are gone.** A person expects a message and a failed exit, not a program that waits for ever. (Task 4, `all_dead`)
2. **A message arrives in two parts over TCP.** The coordinator must keep the first part and must continue to serve the other workers. (Task 3, `TestSplitMessage`)
3. **A worker pauses and comes back** (laptop sleep, `SIGSTOP`). This shows the same bug over real TCP. The README must say so, and the repaired version must survive it. (Task 4, `pause`)
4. **The port is in use.** A person expects an error that names the port. (Task 4, `port_in_use`)
5. **The output is not a terminal, or is narrower than 64 columns.** In a pipe there must be no colour codes. (Task 4, `plain`)

## Files

| File | Responsibility |
|---|---|
| `demos/grid/grid/message.goo` | `Net`, event kinds, message kinds, pack and unpack |
| `demos/grid/grid/picture.goo` | `Render`, `Picture`, `Frame`, `Text` |
| `demos/grid/grid/coordinator.goo` | `Draw`, with the bug in one line |
| `demos/grid/grid/worker.goo` | `Work` |
| `demos/grid/grid/net_far_test.goo` | `Net` over `far`, for tests only |
| `demos/grid/grid/*_test.goo` | the demo test and the unit tests |
| `demos/grid/tcp/tcp.goo`, `tcp_test.goo` | `Net` over TCP, and its tests |
| `demos/grid/coord.goo`, `worker.goo` | the two live programs |
| `demos/grid/run_demo.sh`, `run_live.sh` | the two commands of the reader, and the two gates |
| `demos/grid/README.md`, `BUILD` | the text and the Bazel file groups |

---

### Task 1: Package `grid`, with the bug and the test that finds it

**Files:** create the `demos/grid/grid/` files of the table above.

**Interfaces, produced:**

```goo
const (            // what Next saw
	Quiet   = 0    // nothing within ms
	Arrived = 1    // msg came from peer
	Gone    = 2    // the connection of peer ended
)

type Net interface {
	Send(peer int, msg int)
	Next(ms int) (int, int, int) // kind, peer, msg
}

const Tiles = 256
const (
	KindReady = 1  // worker to coordinator, the tile field holds the region
	KindWork  = 2
	KindDone  = 3
	KindStop  = 4
)

func Pack(kind int, tile int, pixels int) int // kind<<44 | tile<<36 | pixels
func Unpack(msg int) (int, int, int)          // kind, tile, pixels

type Picture struct {
	Pixels []int // for each tile 12 shades of 3 bits, or -1 when the tile is missing
	Region []int // for each tile the region that drew it, or -1
}

func Render(tile int) int
func Text(p *Picture) string // 48 lines of 64 digits 0 to 7, '?' for a missing tile
func (p *Picture) Missing() int
func Draw(n Net, peers int, tiles int, limitMs int, show func(p *Picture)) *Picture // tiles 0 to tiles-1
func Work(n Net, region int, tileMs int, dieAfterMs int) // peer 0 is the coordinator, dieAfterMs 0 means never
```

`Render`: the tile starts at pixel `x = tile%16*4`, `y = tile/16*3`. Pixel (x, y) is the point `-2.2 + x*0.046875`, `-1.125 + y*0.046875`. Its shade is 0 when it does not escape in 255 iterations, else the number of bits of the iteration count, at most 7. The first pixel of the tile has the highest 3 bits.

`Draw`: each tile is free, given or done, with its worker and the time when it was given. `Gone` frees the tile of that worker at once, and `limitMs` frees it later. `Draw` returns when no tile is left, or when each worker is gone. It calls `show` after each finished tile and sends `KindStop` at the end. The line with the bug is exactly:

```goo
			left-- // THE BUG: a tile that comes two times counts two times
```

It stands before the line that marks the tile as done, so that this one-line repair is correct:

```goo
			if state[tile] != done { left-- }
```

- [ ] **Step 1: Write the unit tests** in `picture_test.goo`
  - `TestPackKeepsEachField`: `Unpack(Pack(3, 255, 68719476735))` gives `3, 255, 68719476735`, and `int(float64(m)) == m` for that message.
  - `TestRender`: the tile of the point (-0.2, 0) has 12 pixels of shade 0. Tile 0 has no pixel of shade 0. Each of the 256 results is in `0 .. 1<<36 - 1`.
  - `TestText`: a picture of 256 rendered tiles gives 48 lines of 64 characters from `0` to `7`. With tile 0 missing, it gives exactly 12 `?`, and `Missing()` is 1.
- [ ] **Step 2: Write the demo test** in `grid_test.goo`, with `farNet` in `net_far_test.goo`. `farNet` opens `ipc://grid<worker>` for each worker, and one goroutine for each worker passes the messages to one channel. `Next` selects on that channel and on `time.After`. It never gives `Gone`, because `far` does not report a dead peer.

```goo
func TestPictureIsComplete(t *testing.T) {
	picture := drawWithFar(5, 40, 200, 5, 2, 60) // workers, tiles, limitMs, tileMs, worker that dies, after ms
	for i := 0; i < 40; i++ {
		if picture.Pixels[i] < 0 {
			t.Errorf("tile %d is lost", i)
		} else if picture.Pixels[i] != Render(i) {
			t.Errorf("tile %d is wrong", i)
		}
	}
}
```

- [ ] **Step 3: Run the tests.** `bin/goo test demos/grid/grid`. Expected: compile errors, because `Draw` and the others are undefined.
- [ ] **Step 4: Implement** `message.goo`, `picture.goo`, `worker.goo` and `coordinator.goo`, with the bug.
- [ ] **Step 5: Check the four facts of the demo.** Run each in a new trace directory (`--trace-dir`).

| Command | Expected |
|---|---|
| `bin/goo test demos/grid/grid`, 10 times | 10 times `ok` |
| `bin/goo test --sim --seeds=500 demos/grid/grid` | `sim: 500 seeds: 500 pass` |
| the same with `--fault=late` | exit 1, and `tile N is lost` on some seeds, but on fewer than 100 (27 in the throwaway version) |
| the same with `--fault=late`, on a copy with the one-line repair | `sim: 500 seeds: 500 pass` |

  If row 2 fails on a seed, `limitMs` is too short. Raise it in steps of 50 ms, and write the new value and the reason in the spec. Do not weaken the test. If row 3 finds nothing in 500 seeds, stop and report it.
- [ ] **Step 6: Commit.** `feat(demos): add the grid coordinator and the test that loses a tile`

### Task 2: `run_demo.sh` and its gate

**Files:** create `demos/grid/run_demo.sh`, `demos/grid/BUILD`, `tools/teeth/sim-grid-demo/sim-grid-demo-probe.patch`. Modify `tests/probes/BUILD`, `BUILD` (`verify_core`), `tools/families.tsv`.

**Interfaces:** consumes the line `left-- // THE BUG` of Task 1. Produces `//demos/grid:packages` and `//tests/probes:sim_grid_demo_probe`.

Use `demos/replay/run_demo.sh` and its target `sim_replay_demo_probe` as the pattern, with the same exit codes: 0 good, 1 a step failed, 2 a tool is missing.

- [ ] **Step 1: Write the script.** Its steps, in this order: (0) The normal test passes 3 times, on the real transport. (1) 500 seeds with no fault all pass. (2) With `--fault=late`, some seeds pass and some fail, and the output has `is lost`. (3) Two replays of the first failed seed fail again, and `cmp` finds the traces identical. (4) On a copy, `sed` puts the repair in place of the bug line. The script fails unless exactly one line changed. Then 500 seeds with `late` all pass.
- [ ] **Step 2: Run it.** `demos/grid/run_demo.sh; echo $?`. Expected: five step lines and `0`.
- [ ] **Step 3: Prove that each step can fail.** On a copy: remove the bug (step 2 must fail), then rename the bug line (step 4 must fail). Write both outputs in the commit message.
- [ ] **Step 4: Add the gate.** Target `sim_grid_demo_probe`, family `script probe (sim grid demo)`, tag `notsan` because step 0 links the NNG objects. The control patch sets `FAR_LATE_FACTOR` in `src/runtime/sim/sim_far.c` from `100u` to `1u`, so no message is late and step 2 finds nothing.
- [ ] **Step 5: Run the family.** `./tools/family_parity.sh 'script probe (sim grid demo)' --bazel-only`. Expected: `plain=green; control bazel=red`. Then `./tools/check_control_patches.sh` and `tools/parity_test.sh` pass.
- [ ] **Step 6: Commit.** `test(demos): gate the grid demo with its own script`

### Task 3: Package `tcp`

**Files:** create `demos/grid/tcp/tcp.goo`, `demos/grid/tcp/tcp_test.goo`. Modify `demos/grid/BUILD`.

**Interfaces, produced** (`*Conns` satisfies `grid.Net`, with the same numbers for `Quiet`, `Arrived` and `Gone`):

```goo
type Conns struct // descriptors, and for each peer the bytes of a message that is not complete

func Listen(port int) !int32                         // 127.0.0.1 only
func Accept(listener int32, peers int, waitMs int) !*Conns
func Dial(port int) !*Conns                          // one peer, number 0
func FromFds(fds []int32) *Conns                     // for the tests
func (c *Conns) Send(peer int, msg int)              // 8 bytes, low byte first, MSG_NOSIGNAL
func (c *Conns) Next(ms int) (int, int, int)
func (c *Conns) Close()
```

`Next` uses one `poll` for all peers, and it never blocks in `recv` (`MSG_DONTWAIT`). It gives `Gone` one time for each peer. A failed `Send` is not an error, because `Next` reports `Gone` for that peer.

- [ ] **Step 1: Write the tests** on descriptors of `socketpair`, so no port is necessary:
  - `TestRoundTrip`: the message `Pack(3, 255, 68719476735)`, which is the number `70368744177663`, arrives unchanged, with kind 1 and the right peer.
  - `TestSplitMessage`: peer 0 sends 3 bytes, and peer 1 sends a full message. `Next` gives the message of peer 1. Then peer 0 sends the other 5 bytes, and `Next` gives its message.
  - `TestTwoMessagesInOneRead`: 16 bytes in one write give two messages in the right order.
  - `TestGoneOnce`: after the other end closes, `Next(10)` gives kind 2 one time, and then kind 0.
  - `TestQuiet`: with no data, `Next(10)` gives kind 0.
- [ ] **Step 2: Run them.** `bin/goo test demos/grid/tcp`. Expected: compile errors for the missing names.
- [ ] **Step 3: Implement `tcp.goo`.** The throwaway version has the declarations of the C functions and of `poll`.
- [ ] **Step 4: Run the tests again.** Expected: `ok`. Run them with `GOMAXPROCS=1` too.
- [ ] **Step 5: Commit.** `feat(demos): add a TCP transport for the grid with one poll loop`

### Task 4: The live picture and its gate

**Files:** create `demos/grid/coord.goo`, `demos/grid/worker.goo`, `demos/grid/run_live.sh`, `tools/teeth/grid-live/grid-live-probe.patch`. Modify `demos/grid/grid/picture.goo`, `picture_test.goo`, `demos/grid/BUILD`, `tests/probes/BUILD`, `BUILD`, `tools/families.tsv`.

**Interfaces, produced:**

- `func Frame(p *Picture) []byte`: moves the cursor to the top left, then 24 lines of 64 upper half blocks (`\u2580`) with 24-bit colours. The colour is the region colour times `(shade+1)/8`. A missing tile is black.
- Region names and colours: 0 Sydney (0,180,170), 1 Singapore (240,170,30), 2 Frankfurt (150,90,240), 3 New York (70,140,250), 4 San Francisco (110,200,80).
- `coord PORT WORKERS LIMIT_MS FILE [plain]` writes `Text` to FILE. With `WORKERS` = 0 it draws alone. Exit 0 when the picture is complete, 1 when a tile is missing, 2 for a bad argument or a port in use. The error names the port.
- `worker PORT REGION TILE_MS`.
- `run_live.sh` builds both programs. It uses the coordinator as it is, with the bug, except in the case `pause`, which uses a copy with the one-line repair.
- `run_live.sh` for a person: 5 workers, 40 ms for each tile, a limit of 500 ms, and `kill -9` of Frankfurt after one second. A free port comes from `PORT` or from the PID.
- `run_live.sh --check` for the gate: no colours, and the five cases below.

- [ ] **Step 1: Write `TestFrame`.** A full picture gives 24 lines with 64 half blocks each. Pixels of region 2 with shade 7 have the colour `150;90;240`. A missing tile has the colour `0;0;0`.
- [ ] **Step 2: Implement `Frame`**, the two programs and the script. Build the bytes with `append`, not with `+` on strings.
- [ ] **Step 3: Write the cases of `--check`.** The reference file comes from `coord` with 0 workers.

| Case | What happens | Expected |
|---|---|---|
| `kill` | Frankfurt gets `kill -9` in the middle | exit 0, file equal to the reference, Frankfurt drew at least 1 tile and fewer than each other region |
| `all_dead` | all five workers get `kill -9` | exit 1 within 5 s, and `no worker is left` |
| `pause` | Frankfurt gets `SIGSTOP` for 800 ms, repaired version | exit 0, file equal to the reference |
| `port_in_use` | a second `coord` on the same port | exit 2, and the message has the port number |
| `plain` | standard output is a pipe | no byte `0x1b` in the output |

  The script stops only its own processes, by PID, also when it fails.
- [ ] **Step 4: Run `demos/grid/run_live.sh --check` 5 times.** Expected: five times exit 0. Then look at `demos/grid/run_live.sh` in a terminal.
- [ ] **Step 5: Add the gate** `grid_live_probe`, family `script probe (grid live)`, tag `cpu:8`. The control patch makes `Draw` ignore `Gone` and the time limit, so `kill` never ends. Give the script its own limit of 60 s, so that the gate turns red and does not hang.
- [ ] **Step 6: Run the family** as in Task 2, and `tools/bazel_local.sh test --config=asan //tests/probes:grid_live_probe`.
- [ ] **Step 7: Commit.** `feat(demos): draw the grid live over TCP and survive a killed worker`

### Task 5: The text

**Files:** create `demos/grid/README.md`. Modify `README.md` (one paragraph after the demo of #648), `docs/reference/simulation.md` (one entry in the list of demos).

- [ ] **Step 1: Write the README** in this order: the message of the demo in one sentence, the live run, the test that passes, the seed that fails, the replay, the repair that the reader types, and the limits.
  - Copy the output from a real run, and say which numbers can differ in another build.
  - Name the cause: a late result counts two times. Say that the killed worker does not cause it.
  - Give the commands that show the same bug over TCP with `kill -STOP` and `kill -CONT`.
  - Include each line of the section "Limits that the README states" of the spec.
- [ ] **Step 2: Run each command of the README** by copy and paste from a clean checkout. Expected: the output that the README shows, except for the numbers that it names.
- [ ] **Step 3: Run the full gates.** `make verify-core` and `make test`. Expected: exit 0 for both.
- [ ] **Step 4: Commit.** `docs(demos): explain the grid demo`
- [ ] **Step 5: Open a pull request for review only.** The merge needs the owner's approval.
- [ ] **Step 6: Recording.** `asciinema`, `vhs` and `script` are not on this computer (checked 2026-12-29). Ask the owner which tool to use.

## Not in this plan

The first release, the video on five cloud machines, and support for lost messages.
