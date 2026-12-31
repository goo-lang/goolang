# Design: a release range that names the wrong release

Status: the owner approved the design on 2026-12-31, with the changes in section 11, and the code on the same day. Section 12 lists what the code does differently.

## 1. Intent

A wrong `goo_release` frees an object that the program can still read. These were the most dangerous defects of the memory model, and the search for the guilty release was manual work.

This design finds it with a binary search. The compiler numbers its releases and emits only a range of them. A tool then compiles and runs the same program some times, and prints the source line of the release that causes the failure.

The idea comes from the optimiser fuzzer of `anthropics/rattle`, which runs a program with 0, 1, 2 and more optimiser passes.

## 2. What the code shows

Read in `main` at `4e9dddad`.

| Fact | Place | Effect on the design |
|---|---|---|
| Five places build a call that releases: an object, the elements of a slice, a buffer that `append` replaced, an operand of a string `+`, and the message of an error | `arc_locals.c` (three), `expression_codegen.c`, `function_codegen.c` | One function must give all numbers |
| A map can take a key. The runtime then releases it, and codegen emits no release | `codegen_map_setter_name` | This choice also needs a number |
| All packages go into one LLVM module | `codegen.c` | One counter is sufficient, and it includes `goostd` |
| `GOO_ARC_RELEASE=0` removes the complete plan. Each other value means "all releases" | `codegen.c` | The value `1` has a meaning already |
| The compiler emits no debug information | no `DIBuilder` in `src/` | valgrind can name the function, but not the line |
| A second release of a freed object stops the program only while its count still reads 0 | `goo_release_with`, `goo_free` | valgrind must be the judge, and not only the panic |

Number of releases, counted in the IR:

| Programs | Median | 95 % | Maximum |
|---|---|---|---|
| 866 examples that compile alone | 0 | 7 | 23 |
| 100 random programs, grammar `state` | 0 | 2 | 5 |
| 100 random programs, grammar `slices` | 55 | 81 | 111 |

One step is one compile (less than 0.1 s) and one run in valgrind (0.5 s). A search in 111 releases needs 7 steps for each of its two parts, so it ends in about 10 seconds.

## 3. The interface

```
goo --arc-releases 1..17 -o prog prog.goo
goo --arc-releases list prog.goo
```

- `A..B` emits only the releases with the numbers A to B.
- `none` emits no release. `1..0` has the same meaning, and each other reversed range is an error.
- `list` prints one row for each release. A row has the number, file, line, function, local name and kind.
- The kinds are: scope exit, end of iteration, before a store, replaced buffer, slice elements, string operand, error message, goroutine box and map key.
- Any other text is an error with exit status 1. A wrong range must not compile as "all".
- Without the flag, the output is byte-identical to the output of today.

**A flag, and not the value of `GOO_ARC_RELEASE`.** `GOO_ARC_RELEASE=1` means "all" today, and it would mean "one release". Also, a flag is part of the command line. Thus each cache that uses the command as its key has the range in the key. Bazel does not give an undeclared environment variable to an action, so a variable there would have no effect and no message.

## 4. The numbers

1. A number belongs to one emitted call, and not to one local. A local with three exits has three numbers or more.
2. The numbers follow the order of emission, from 1.
3. A release that the range excludes also takes its number. Thus the numbers do not depend on the range.
4. The compiler gives the numbers before the LLVM passes, so `-O2` has the same numbers as `-O0`.
5. **An excluded release removes the call and nothing else.** The load, the `NULL` store into the slot and each `goo_retain` stay. A missing release is then always a leak, and never a new defect.
6. An excluded map key uses `goo_map_set_sv`, which does not own the key. That is also a leak.

A number is valid only for one source, one compiler and one set of flags. The tool never stores it.

## 5. The search

**Before the search**, three runs must agree with the assumption:

| Run | Must | If not |
|---|---|---|
| All releases | fail | No failure to search |
| `GOO_ARC_RELEASE=0` | pass | The cause is not ARC |
| `1..0` | pass | The plan changes something other than calls. Report this |

**Part 1: the last release that the failure needs.** Find N such that `1..N` fails and `1..N-1` passes.

**Part 2: the first release that the failure needs.** Keep N, and find M such that `M..N` fails and `M+1..N` passes.

| Result | Meaning | Report |
|---|---|---|
| M = N | One release is sufficient. It frees an object that has a reader | One row of the list |
| M < N | Two releases together do it: a double free, or a count that reached 0 too early | Both rows |

Part 2 is an addition to the first idea. A double free needs two releases, and part 1 names only the one with the larger number. That one can be the correct release (section 7). For the same reason, the report does not say which of the two is wrong. A person decides that.

A binary search needs only one end that passes and one end that fails. It then always finds a real border. If the failure is not present for each larger N, the border can be a different one than the first. The proof is thus the last pair: the tool runs N-1 and N three times each, and reports the result only if all six runs agree.

## 6. The oracle

A run fails if one of these is true:

1. valgrind reports an invalid read, an invalid write or an invalid free.
2. The runtime panics with "release of an object with reference count 0".
3. The output or the exit status differs from the run with `GOO_ARC_RELEASE=0`.
4. The run exceeds its time limit.

Rules:

- **A leak is not a failure.** A range that stops early leaks on purpose, so the tool uses `--leak-check=no`.
- **The kind of failure must stay the same.** If the first run shows an invalid read and a later step shows a different kind, the program can have two defects. The tool prints this and stops.
- An error of valgrind that also occurs with `GOO_ARC_RELEASE=0` is not a failure of a release.
- valgrind keeps freed blocks for a limited volume only. The tool increases this volume, because a reused block hides a read after a free.

A program with goroutines can change from run to run. Its search needs `--sim` with one seed for all steps. This note did not measure `--sim` in valgrind, so the first version refuses such a program unless the caller gives a seed.

## 7. Evidence and tests

**Experiment of 2026-12-31.** A throwaway script did the search on the emitted LLVM text, with no change to the compiler. It planted one wrong release in each of 20 random programs (grammar `slices`, 19 to 83 releases).

| Planted release | Programs | Failed | Search found the planted release | Note |
|---|---|---|---|---|
| A second release of the same object | 10 | 8 | 8 of 8 | The exact pair each time |
| A release directly after the object is stored | 10 | 7 | 7 of 7 | One release in 4 cases, a pair in 3 cases |
| None | 10 | 0 | | "No failure" each time |

- In the 3 cases with a pair, the larger number was the correct release. Part 1 alone would name the wrong place.
- The last proof of section 5 was correct in 15 of 15 searches. The longest search had 13 steps.
- In 5 programs, the planted release caused no failure. The experiment did not look for the reason.
- The random programs had no goroutines.

**The tests of the real tool:**

- **It must find a planted defect.** `release-decision-teeth` and `escape-teeth` hold wrong versions of the decision, as changes of the C source. A test builds the compiler with one of them, and compiles a small program with a known wrong release. The tool must print this release. One case must need two releases.
- **It must also say no.** For a correct program, the tool must report "all releases pass" with its own exit status.
- **The numbers must be stable.** Two compiles give the same list. The list for `1..0` is equal to the list for all.
- **The normal output must not change.** The IR of all examples without the flag is byte-identical before and after.

## 8. Limits

- It does not find a missing release. The leak gates do that.
- It names the call that codegen emits. A wrong release in a destructor of the runtime appears as the call that started the destructor.
- It does not say why the decision was wrong. `GOO_ARC_DEBUG` and the dump of the plan do that.

## 9. Steps

1. **One door.** Move the five places into one function. This is a pure refactoring with identical IR.
2. **Numbers, `--arc-releases` and the list.** This includes the choice of the map setter.
3. **The search**, as a new command of `tools/go_compare.py`. That tool already generates, runs and shrinks programs, and it already uses valgrind.

## 10. Alternatives

| Approach | For | Against |
|---|---|---|
| **A. A range and a search** (recommended) | Finds the exact call, and also a pair. Works for wrong output with no invalid access | A new flag, and a counter in codegen |
| B. Line numbers for each release (DWARF) | valgrind names both places in one run. Users profit too | If a count was wrong earlier, valgrind names the innocent release. Much more code, and it changes the output |
| C. Switch off one local by name | A name stays the same after an edit | No order, so no binary search. Operands and error messages have no name |
| D. No change | No cost | The manual work stays |

B is useful also after A, for other reasons. It does not replace A, because it shows where an object died, and not which release was too many.

## 11. Decisions of the owner, 2026-12-31

1. The flag `--arc-releases` is approved, and `GOO_ARC_RELEASE` keeps its meaning. It is a diagnostic flag for work on the compiler. Its documentation must say that the numbers change between compiler versions.
2. `none` is a second name for `1..0`. A different reversed range, for example `5..2`, stops with exit status 1.
3. Part 2 of the search is in the first version.
4. The code waits for the CI work.

## 12. What the code does differently

1. **The oracle has a fourth error of valgrind.** `fmt.Println` of a freed string is a system call, and valgrind reports it as "points to unaddressable byte(s)", not as an invalid read. Without this kind, the search names a correct release in the first test program.
2. **Later failures need one kind in common with the first one.** Section 6 said "the same kind". A smaller range often shows only a part of the first failure. A failure with no kind in common stops the search.
3. **The proof covers both ends.** Four ranges (`1..N-1`, `1..N`, `M..N`, `M+1..N`) run three times each.
4. **`--sim` works in valgrind** with `--max-stackframe=100000`, and only `--sim` gets this option. With the default of 2,000,000, valgrind reported invalid reads in correct programs, because the stacks of the simulator are only 256 KiB. With the option, 58 of 58 simulated examples were clean and printed the same. Without `--sim` the option is wrong: a correct program with a local array of 320 KB gave 23 false reports.
5. **Two runs with no plan come first.** They must pass and be equal. A program that prints the time gets "no answer", and not a false report about `--arc-releases`.
6. **The number of a map key** comes before the numbers inside the expressions of its key and value, although its call comes later. The search needs only that each number stays the same.
7. **The wrong compiler of the test** has the mutation `values-release-safe` only. One wrong rule is sufficient for both programs: one with a single guilty release, and one with a pair.

**Measured with the finished tool, 2026-12-31.** A compiler that is not in the repository emitted one extra release of a live local, at a random statement, in random programs of the grammar `slices` (up to 87 releases). Of 113 cases, 75 failed, and the search named the planted release in all 75: alone in 58, and as part of a pair in 17. In 36 cases the program did not fail, and a separate run of valgrind agreed. In 2 cases nothing was planted.
