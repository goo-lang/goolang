# Hybrid replay: a parallel VQE for H2

This demo finds the ground-state energy of the H2 molecule (2-qubit tapered
form, STO-3G, 0.735 Angstrom) with a variational loop. In each of 30 rounds,
8 goroutines evaluate the energy at 8 angles with 500 shots each. The
optimiser keeps the first 4 results to arrive. The answer differs between
seeds for two reasons. Each energy carries 500-shot noise, and the goroutine
order changes at every scheduling point (go statements, channel operations
and goroutine exit), so the first 4 arrivals depend on the seed. The two
yields around each quantum sample add scheduling points, but the spread does
not need them. `goo run --sim --seed=S` replays one seed exactly.

## Command

    demos/hybrid_replay/run_demo.sh 100

The script runs seeds 1 to 100, prints the spread, then replays the worst
seed (the highest energy) twice and compares the two traces and the two
outputs. It exits 0 only when both are identical.

## Output

The demo prints one line:

    final θ=-0.100000 estimate=-1.858971 exact=-1.851055

- `exact` is the energy of the final circuit with no shot noise. It is never
  below -1.857275 (the variational principle). How far above -1.857275 a seed
  lands shows how good its θ is.
- `estimate` is the 500-shot value that the optimiser kept. It can fall below
  -1.857275, because shot noise can push it down. The optimiser keeps the
  lowest of 4 noisy values, which biases the estimate low. Neither is a
  defect.

## Expected shape of the run_demo.sh output

    exact: seeds=100 min=-1.857049 max=-1.826282 mean=-1.853099
    estimate: seeds=100 min=-1.878955 max=-1.834797 mean=-1.860262
    worst seed (highest exact): 6
    replay traces: identical
    replay outputs: identical

The worst seed is the one with the highest `exact` energy. The numbers above
come from one run. The spread (max greater than min) and the two "identical"
lines are the stable parts. The worst seed number holds only for one compiler
and runtime build, so do not rely on it.

## The exact optimum

The smallest eigenvalue of the 4x4 Hamiltonian is -1.857275. The ansatz
`X(0); RY(1, theta); CX(1, 0)` reaches it at theta near -0.2235.
