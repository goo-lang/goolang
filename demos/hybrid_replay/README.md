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

- `exact` is the energy of the final circuit with no shot noise. In theory it
  is never below -1.857275 (the variational principle, for a correct kernel;
  no gate holds this bound). How far above -1.857275 a seed lands shows how
  good its θ is.
- `estimate` is the 500-shot value that the optimiser kept. It can fall below
  -1.857275 (a theory value), because shot noise can push it down. The optimiser keeps the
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

The smallest eigenvalue of the 4x4 Hamiltonian is -1.857275 (checked against
the scan optimum by `//tests/probes:sim_quantum_kernel_probe`, see below). The ansatz
`X(0); RY(1, theta); CX(1, 0)` reaches it at theta near -0.2235.

## What each claim rests on

| Claim | Gate |
|---|---|
| One seed gives the same output and the same trace, byte for byte | `//tests/probes:sim_quantum_replay_probe` (its control mixes a clock outside the seam into one draw) |
| The seed drives every draw: the scheduler, the seeded preemption, `sim_wake_one` and the quantum sampling | `//tests/probes:sim_quantum_seed_probe`, `//tests/probes:sim_quantum_schedule_probe` |
| The run does not depend on `GOMAXPROCS` or the CPU mask (8 workers under `--sim`) | `//tests/probes:sim_quantum_machine_probe` |
| The trace hash covers every record, not only the last 65,536 | `//tests/probes:sim_quantum_hash_probe` |
| The scan optimum equals the smallest eigenvalue of the Hamiltonian, -1.857275, within 1e-6 | `//tests/probes:sim_quantum_kernel_probe` |
| The `exact` value is never below -1.857275 | Theory (the variational principle, given a correct kernel). No gate holds it. The kernel probe above is the check that the kernel is correct |
| The circuit API and the kernel (gates, bit order, sampling) | `goostd/quantum/quantum_test.goo`, `//tests/unit:qsim_test` |
| A bad circuit argument panics with a message that names the value | `//tests/probes:sim_quantum_panic_probe` |
| The package tests pass under `goo test` and `goo test --sim` | `//tests/probes:goostd_quantum_test_probe` |
| A stack overflow ends a `--sim` run with SIGSEGV and never a wrong result | `//tests/probes:sim_stack_guard_probe` |
| The gates themselves can go red | `//tests/probes:sim_quantum_selftest` and the control patches in `tools/teeth/sim-quantum/` |

The spread numbers and the 13 s run time for 100 seeds are one measurement on
the development machine. No gate holds them. The worst seed is not stable
across builds.

## Limits and non-goals

- Under `--sim` every simulated thread, main included, has a 256 KiB stack
  (production main has 8 MiB). A deep recursion on main can pass in
  production and end in SIGSEGV (exit 139) under `--sim`. A guard page makes
  the overflow a crash, never a wrong result.
- At most 64 quantum states can be live at once. A 65th concurrent `Run`
  panics.
- The simulator explores the order of seam calls only. It does not explore
  data races on plain memory.
- No `far`, no QPU, no wall time and no speed claim.
- The Qiskit comparison is absent: not measured, needs the owner's approval
  to install Qiskit.
- The demo prints with `%f` because `Printf` has no precision. `%f` prints 6
  decimals, as in Go.
- A package that the demo imports (`quantum`) is covered as an import by the
  demo gates, not by `goo test`.
