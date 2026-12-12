# Hybrid replay: a parallel VQE for H2

This demo finds the ground-state energy of the H2 molecule (2-qubit tapered
form, STO-3G, 0.735 Angstrom) with a variational loop. In each of 30 rounds,
8 goroutines evaluate the energy at 8 angles with 500 shots each. The
optimiser keeps the first 4 results to arrive. The answer differs between
seeds because the first 4 arrivals of 8 goroutines depend on the schedule,
and each energy carries 500-shot noise. `goo run --sim --seed=S` replays one
seed exactly.

## Command

    demos/hybrid_replay/run_demo.sh 100

The script runs seeds 1 to 100, prints the spread, then replays the worst
seed (the highest energy) twice and compares the two traces and the two
outputs. It exits 0 only when both are identical.

## Expected shape of the output

    seeds=100 min=-1.878955 max=-1.834797 mean=-1.860262 worst_seed=13
    spread: yes
    replay traces: identical
    replay outputs: identical

The numbers above come from one run. The spread (max greater than min), the
worst seed and the two "identical" lines are the stable parts.

## The exact optimum

The smallest eigenvalue of the 4x4 Hamiltonian is -1.857275. The ansatz
`X(0); RY(1, theta); CX(1, 0)` reaches it at theta near -0.2235. A noisy
energy can fall below -1.857275, because the 500-shot estimate has noise.
