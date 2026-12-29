# Replay: find a rare deadlock in one second

`bank/bank.goo` moves money between two accounts. It locks the two accounts in
the order of the arguments, so two transfers in opposite directions can wait for
each other for ever. That is an old and common bug, and a normal test almost
never shows it.

The simulator of Goo runs the same test under many schedules. One seed gives one
schedule, so a seed that fails once fails every time.

## Try it

Build the compiler first (`make lexer`), then run these commands from the root of
the repository.

1. Run the normal test. It passes, except for the rare run that hangs.

       bin/goo test demos/replay/bank

2. Try 500 schedules.

       bin/goo test --sim --seeds=500 demos/replay/bank

   The output names each seed that deadlocks and gives the command that replays
   it:

       sim: seed 10 deadlock
             replay: goo test --sim --seeds=1 --first-seed=10 --sim-workers=8 demos/replay/bank
       ...
       sim: 500 seeds: 447 pass, 53 deadlock

3. Replay one of these seeds as many times as you want. It deadlocks each time,
   and `goo-sim-traces/<seed>.trace` holds the same events each time.

4. Try the repaired code. `fixed/bank.goo` locks the account with the lower id
   first.

       bin/goo test --sim --seeds=500 demos/replay/fixed

       sim: 500 seeds: 500 pass

`demos/replay/run_demo.sh` does steps 2 to 4 in about 2 seconds and checks each
result.

## What is certain, and what is not

- The gate `//tests/probes:sim_replay_demo_probe` runs `run_demo.sh`. It proves
  that some seeds pass and some deadlock, that one seed gives the same deadlock
  and the same trace two times, and that all 500 seeds pass after the repair.
- The numbers 447 and 53 and the seed 10 are from one build of the compiler. A
  different build can give different numbers.
- The normal test hung in 4 of 300 runs on a computer with 32 cores (2026-12-25).
  No gate holds this number.
- 500 seeds that pass are not a proof that the code has no deadlock. They are 500
  schedules without one.
- The simulator chooses the order of locks, channels, goroutines, timers and the
  network. It does not look for data races on plain memory.
  `docs/reference/simulation.md` has the details.

`demos/hybrid_replay` is a larger example: a parallel quantum program with a
result that depends on the schedule.
