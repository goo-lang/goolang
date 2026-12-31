# Fluid: the flow past a cylinder, with the same bits in Goo and in Go

**One source file, two compilers, equal bits. The program draws 30 frames in a
second in the terminal, and its memory does not grow.**

![Vortices separate behind a cylinder, one from each side in turn](demo.gif)

The recording shows a real run (2026-12-31). `demo.tape` makes it again.

The flow comes from the left and passes a cylinder. Behind the cylinder, vortices
separate, one from each side in turn. This is a Kármán vortex street. Orange and
blue are the two directions of rotation.

## See it run

Build the compiler first (`make lexer`). Then run this command from the root of the
repository, in a terminal with 24-bit colours, 80 columns and 24 lines:

    bin/goo run -O2 demos/fluid/fluid.go

The same file is a Go program:

    go run demos/fluid/fluid.go

Options come after `--` with `goo run`, and directly after the file with `go run`:

    bin/goo run -O2 demos/fluid/fluid.go -- -columns 120 -rows 34 -reynolds 150

| Option | Meaning | Normal value |
|---|---|---|
| `-frames N` | how many frames, 30 in a second | 900 |
| `-columns N` | width of the picture in characters, 40 to 500 | 80 |
| `-rows N` | height of the picture in lines, 12 to 200 | 23 |
| `-reynolds N` | Reynolds number of the flow | 120, or the limit if it is less |
| `-check` | no picture: print checksums of the flow and of all frames | |

Vortices separate from a Reynolds number of about 50. The largest one that the
program accepts is 10 times the diameter of the cylinder in cells, because the
method becomes unstable above that. The diameter grows with `-rows`: 23 rows give
150, and 34 rows give 220. A very large picture is slower than 30 frames in a second.

## The same bits

    demos/fluid/check.sh --go

This builds the file with Goo (`-O0` and `-O2`) and with Go. Each build does 4,800
steps on 160 x 92 cells, and prints a checksum of each bit of the flow and of each
byte of 400 frames. All of them print what `expected.txt` holds. Go made that file:

    cells 160 x 92, cylinder 15, steps 4800
    flow 1354492723918879755
    picture 16542957248388160633
    vortex pairs 6, last period 723 steps

Equal bits need one rule in the source: each product that goes into a sum is
`float64(a*b)`. Without it, Go may calculate `a*b + c` with one rounding in place
of two. It does that on ARM, and on x86-64 with `GOAMD64=v3`. The last bit of a
value is then different, and a flow like this one makes small differences larger.
On an x86-64 computer the script also builds with `GOAMD64=v3`. A test removed each
`float64()` around a product, one at a time (2026-12-31). Each removal that made Go
combine two operations changed the checksums there, except in the function
`equilibrium`. That function only calculates the start of the flow.

## Speed and memory

Time of `-check -frames 600` (7,200 steps, with the frames, but nothing goes to a
terminal). The median of five runs, in turns, on one core of the same computer
(2026-12-31, Go 1.27.5):

| Build | Time |
|---|---|
| Goo `-O2` | 1.86 s |
| Go | 1.92 s |
| Goo `-O2 --target-cpu=x86-64-v3` | 1.83 s |
| Go with `GOAMD64=v3` | 1.93 s |

So Goo and Go have about the same speed here. A run of 240,000 steps and 20,000
frames needs 4.3 MB of memory at most, as a run of 100 frames does. Go needs 3.9 MB.
The program allocates its cells and one buffer for the picture at the start, and a
frame allocates nothing.

## Is the flow correct?

The frequency of the vortices is known from experiments, as the Strouhal number:
frequency x diameter / speed. For a cylinder far from each wall, Roshko measured
[0.212 - 4.5/Re](https://en.wikipedia.org/wiki/Roshko_number), which is 0.167 for a
Reynolds number of 100. The channel of this demo is narrow (6 diameters) and short, so
its value is larger. In wider channels the program comes near to the experiment:

| Height of the channel | 6 diameters | 12 | 20 | 30 |
|---|---|---|---|---|
| Strouhal number | 0.188 | 0.172 | 0.169 | 0.168 |

These runs used a copy of the program with `diameter := 16`, because the options
always give a channel of 6 diameters. The options were `-check -reynolds 100
-columns 300 -frames 1100` and `-rows` 24, 48, 80 and 120 (2026-12-31).

## How it works

The method is Lattice Boltzmann (D2Q9, one relaxation time). Each cell holds nine
numbers, one for each direction of movement. In a step they move by one cell, and
then they go a part of the way to their equilibrium. The surface of the cylinder
sends them back. The flow comes in with 0.1 cells for each step, which is slow
enough for this method.

A character of the picture is `▀` with two colours, so a line of the terminal holds
two lines of the picture. Each frame goes into one `[]byte`, and one call of
`os.Stdout.Write` sends it.

## What is certain, and what is not

- The gate `//tests/probes:fluid_demo_probe` runs `check.sh`. It tests that Goo gives
  the bits of `expected.txt` with `-O0` and `-O2`, that the first three frames of the
  mode with a picture have the bytes that Go writes, that 6 frames need as many
  allocations as 2, and that a Reynolds number above the limit is refused. It does
  not run Go. It uses stored results of Go.
- The bits were compared on x86-64 only. The compiled code of Go for ARM has no
  combined instruction in this program (2026-12-31), but nobody ran it there.
- The speed, the memory over 20,000 frames and the Strouhal numbers are
  measurements of one day. No gate holds them.
- The program uses one core.
- The flow starts with a small movement to the side behind the cylinder. Without it,
  the two halves stay equal for a long time and no vortex separates.
- The upper and lower edges move with the flow, so they are not walls. The right edge
  copies the cells beside it, and a vortex that leaves there changes the flow a
  little.
- Goo does not calculate an expression of constants exactly yet (#721). For that
  reason `speed` is a variable in the source and not a constant.
