# Bazel verify-core, stages 2 and 3 — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Move every verify-core gate that can run in a sandbox into `bazel test //:verify_core`, so that a push re-runs only the gates whose declared inputs changed, and a compiler change completes `make verify-core` in under 5 minutes with a warm cache.

**Architecture:** One gate family per PR. Each family PR adds Bazel targets, proves verdict parity with an executed red/green check (`tools/family_parity.sh`), moves the family from the Make half of `make verify-core` to the Bazel half, then deletes the Make recipes. The slow families get a structural change, not only a target: the analyser lanes become per-file actions, the whole-corpus runs become one action for each fixture with one aggregating test, and fixture gates split into a compile action and a run test (D10). Stage 3 leaves `make verify-core` as `bazel test //:verify_core --config=local` plus a short, allowlisted Make set.

**Tech Stack:** Bazel 9.2.0, rules_cc 0.2.17, rules_shell 0.6.1, toolchains_llvm 1.13.0 (LLVM 23.1.5, the default toolchain since plan step 12a), the Ubuntu 24.04 sysroot (step 12b), GNU Make, bash, python3.

**Spec:** `docs/superpowers/specs/2026-11-27-bazel-verify-core-design.md` ("the spec"), sections 6, 7 and 8. Companion data: `docs/superpowers/specs/2026-11-27-bazel-verify-core-gates.tsv` (one row per gate), `docs/superpowers/specs/2026-11-27-gate-times.tsv` (Task 0 times), `docs/superpowers/specs/2026-11-27-hermetic-sandbox-spike.md`, `docs/superpowers/specs/2026-11-28-hermetic-toolchain-spike.md`. The stage 0 and 1 plan is `docs/superpowers/plans/2026-11-27-bazel-verify-core-stages-0-1.md`.

## Before this plan

Task 1 has no prerequisite and lands first, ahead of everything below (owner, 2026-11-28): it removes the count file that breaks text merges, which a merge queue makes worse. These must be on `main` before Task 2 starts: the stage 0 PRs (A, E, C, D), Tasks 5 to 10 of the stage 0-1 plan, step 12a (the pinned LLVM toolchain), step 12b (the sysroot), and Task 10 (the cache-hit proof) re-run on that toolchain. Task 10's measured disk cache size and hit rate are inputs to Task 12 here.

Status (2026-11-30): Task 1 is PR #393 (`chore/parity-gate-list`), open, merged up to `main` with a 269-line list. The stage 0 PRs are all on `main` (D merged as #394). Of the stage 1 stack, T6 (#395), T5 (#396), T7 (#398) and T8 (#407, the flip) are on `main`. Still to land, in order: 12a, 12b, T10, T9. 12a adds `toolchains_llvm`, which is a download and needs the owner's approval; `MODULE.bazel` on `main` declares only `rules_cc` and `rules_shell`. The two spike reports this plan cites (`2026-11-27-hermetic-sandbox-spike.md`, `2026-11-28-hermetic-toolchain-spike.md`) are not committed anywhere; the sandbox spike's result is on `main` as `--config=hermetic` in `.bazelrc`.

Task 4 has one more prerequisite: the `ci` build image with Bazel in it (branch `build/podman-image-bazel`). The merge scripts run `make findings-probe` in that container with clang-tidy 18 (`sync-branch.sh`), and the image has no Bazel today (stage 1 Task 8 follow-up 1). Task 4 deletes the Make lane recipes, so it cannot land before the image can run the Bazel lanes.

Task order (review, 2026-11-29): 1, 2 (with the self-test family of Task 3 inside it), 4, 5, 6 (with the golden family), 7, 8, 9, 10, 11, 12. The golden family moves only once, onto the compile/run split.

## Measured inputs (2026-11-27, one sitting, 32 cores; rows overlap)

| Family (`kind` in the gates TSV) | Gates | Seconds | No target | Split | Has target |
|---|---|---|---|---|---|
| analyser/lint | 10 | 683 (about 430 after PR E) | 7 | 0 | 3 |
| self-test | 20 | 125 | 18 | 0 | 2 |
| whole-corpus run | 8 | 109 | 7 | 0 | 1 |
| memory-tool probe (valgrind) | 9 | 54 | 4 | 0 | 5 |
| meta-gate | 10 | 28 | 5 | 0 | 5 |
| mutation teeth + its self-test | 3 | 42 | 3 | 0 | 0 |
| fixture probe (generated source) | 65 | 7 | 28 | 37 | 0 |
| fixture probe (golden) | 47 | 5 | 2 | 0 | 45 |
| fixture probe (example) | 24 | 2 | 6 | 0 | 18 |
| all others (25 kinds) | 62 | about 60 | — | — | — |

Slowest gates: `findings-probe` 427, `analyzer-lanes-probe` 252, `source-drift-selftest` 91, `program-dump-probe` 69, `superset-probe` 22, `source-drift-probe` 21, `arc-release-probe` 20.

Consequence for the order (this plan's call, against spec 6.1's first guess): most fixture families cost almost nothing per gate. The 5-minute target depends on four families: the analyser lanes, the self-tests, the whole-corpus runs and the valgrind probes.

## Global Constraints

- One family per PR. Branch from the latest `main`. Never push to `main`.
- Commit with `git -c commit.gpgsign=false commit`. Conventional commits. Add files by name, never `git add -A`.
- `make verify-core` must be green before each push. Read the real exit status; never through a pipe.
- A new gate needs, in the SAME commit: a `--self-test` mode, an entry in `VERIFY_ALL_DEPS` (or in `//:verify_core` after Task 2), the gate list update (Task 1), and a regenerated census (`tools/probe_census.sh`, under `LC_ALL=C`).
- A self-test must not read machine state: scrub `PATH` inside it. A script that runs `git init` in a scratch directory must `unset GIT_DIR` first.
- A measurement is quoted only with all compared runs taken in one sitting.
- Do not download any binary, installer or release file without the owner's approval. A new `bazel_dep` is a download.
- C is C23. `-Werror` applies to every C change.
- Quote every glob passed to a tool (`--include='*.c'`).
- A cached PASS must mean what an uncached run would report (spec anti-goal 1). When in doubt, a target is tagged `no-cache`.
- Never retry a test until it is green. A timing-dependent verdict is a defect in the gate: fix it, or tag it `exclusive` or `cpu:N` (spec I8). No `--flaky_test_attempts`.
- A migrated script finds its inputs from `$PWD` / `$TEST_SRCDIR` only (spec 6.4 I2). `scripts/symlink_escape_lint.sh`'s baseline may only fall.
- Each migrated target declares every file it reads in `data`. The proof is a run under `--config=hermetic` (the hermetic sandbox config from stage 1 Task 7).
- A gate that writes a shared path (gates TSV column `writes_shared_path`: the repository root, `build/oot`, a fixed file) writes to `$TEST_TMPDIR` after its move, in the same family PR (spec 6.5, I5).
- A gate that reads `.git` only to find the repository root uses the runfiles root. A gate that needs history is tagged `no-cache` (spec 6.4, I6).
- Each environment variable that a gate needs is set on its target with `env`, never inherited (spec 6.4, I4).
- Kill a process only by a PID that you started. Never `pkill -f` or `killall` (shared machine).

## Review Focus

1. A gate script that another script or a workflow calls with `make <gate>`: deleting its recipe breaks that caller. Pinned in Task 2 (the deletion check of `family_parity.sh`).
2. A migrated gate that reads a file that is not in its `data`: the default sandbox lets it pass from the real tree, and the cache keeps a stale PASS. Pinned in every family task (the `--config=hermetic` run) and in Task 11 (the uncached nightly comparison).
3. A timing-dependent gate (51 in the TSV, column `timing_dependence`) that passes serially and fails under parallel load: Pinned in every family task (the family runs twice at `--local_test_jobs` equal to the core count, and its verdicts must agree).
4. A compiler change that changes no fixture's output re-runs every run test anyway, because a run test lists `goo` in `data`: Pinned in Task 6 (the comment-only edit check).
5. Two families that move in parallel PRs and both edit `//:verify_core` and `VERIFY_MAKE_DEPS`: a text merge can drop a line. Pinned in Task 2 (`verify-core-split-probe` checks that each gate is in exactly one half).
6. Work that moves from a test into a build action (Tasks 5 and 6) leaves the reach of `--nocache_test_results`, the test tags (`exclusive`, `cpu:N`), the test timeout and `TEST_TMPDIR`. Pinned in Task 5 (the timing classification) and in Task 11 (job 2 runs with no action cache).
7. A lane that loses findings: a lower count passes a ratchet. Pinned in Task 4 (cppcheck stays one whole-project action, and Step 4 requires the same cppcheck findings).

---

### Task 1: A gate list replaces the gate count

**Why:** `tools/parity-gate-count.txt` is one number. Two PRs that each add a gate both change 262 to 263. Git merges that "cleanly" to 263 when the truth is 264 (PR 387, 2026-11-28). A merge queue merges files as text too. A sorted list of names merges correctly: two different added gates are two different lines.

**Files:**
- Create: `tools/parity-gates.txt` (one Make gate name for each line, sorted under `LC_ALL=C`)
- Delete: `tools/parity-gate-count.txt`
- Modify: `tools/parity.sh`, `tools/parity_test.sh`, `tools/BUILD` (the `parity_test` data), every script that reads the count file (find them with `grep -rln 'parity-gate-count' --exclude-dir=.claude .` after a positive control on a name you know is present)

**Interfaces:**
- Produces: `tools/parity-gates.txt`. `tools/parity_test.sh` compares it with `./tools/parity.sh --list-make-gates | LC_ALL=C sort`. Later tasks add or remove a line, never a number.

- [ ] **Step 1: Write the self-test cases in `tools/parity_test.sh --self-test`:** a gate in the Makefile and not in the list fails and names the gate; a gate in the list and not in the Makefile fails and names it; a duplicate line fails; an unsorted file fails; an empty list exits 2.
- [ ] **Step 2: Run the self-test.** Expected: FAIL (the list does not exist).
- [ ] **Step 3: Implement the list check; generate the list; delete the count file.**
- [ ] **Step 4: Run `bash tools/parity_test.sh` and its self-test, and `bazel test //tools:parity_test`.** Expected: PASS.
- [ ] **Step 5: Update the "new gate" rule in CLAUDE.md** (add a line to `tools/parity-gates.txt`).
- [ ] **Step 6: Run `make verify-core`; commit** `chore(parity): track the gates as a sorted list, not a count`.

### Task 2: The split verify-core, the verdict-parity check, and the first family (self-tests)

**Why the first family is in this PR (review, 2026-11-29):** a `test_suite` with an empty `tests` list holds every non-manual test of its package. The root package has no tests, so an empty `//:verify_core` makes `bazel test` exit 4 ("no test targets"). A recipe that accepts exit 4 lets an empty suite pass later. So the suite is never empty: the split lands with the self-test family (Task 3) in it. The self-test family is the first family because most of its gates do not run `goo`, so it needs no compile/run split. The golden family moves in Task 6, onto the split, so it moves only once. (The exit-4 behaviour is from the Bazel documentation; Step 5 confirms it on the tree.)

**Files:**
- Create: `tools/families.tsv`, `tools/family_parity.sh`, `tools/verify_core_split_probe.sh`
- Modify: `BUILD` (root: `test_suite(name = "verify_core")`), `Makefile` (`verify-core` recipe, new `VERIFY_MAKE_DEPS`), `tests/probes/BUILD`

**Interfaces:**
- Produces: `tools/families.tsv`, tab-separated, columns `gate  family  bazel_target  red_control`. `red_control` is a path under `tools/teeth/<family>/` (a patch or a script) or `-` for a gate that has no red control yet. Each gate has its OWN red control: a control for one fixture turns only that fixture's gate red. A family may generate its controls with one script (for example "change one byte of this gate's own expected file"), and the row names the script with the gate as its argument. A family is "migrated" when each of its rows has a target and a red control.
- Produces: `//:verify_core`, a `test_suite` whose `tests` are the targets of the migrated families.
- Produces: `VERIFY_MAKE_DEPS` = `VERIFY_CORE_DEPS` minus the gates of the migrated families (read from `tools/families.tsv`).
- Produces: `make verify-core` runs `tools/bazel_local.sh test //:verify_core`, then the Make prerequisite list `VERIFY_MAKE_DEPS`. Both halves must pass. The recipe never reads an exit status through a pipe.
- Produces: `tools/family_parity.sh <family> [--self-test]`. For each gate of the family: (1) the Make gate and the Bazel target, run on the same tree, are both GREEN; (2) with that gate's red control applied, both are RED, and the other targets of the family stay GREEN (the control is specific to its gate); (3) it fails on an empty gate list; (4) it checks each producer's exit status before it compares (two crashed producers compare equal); (5) before a recipe is deleted, `grep` finds no caller of `make <gate>` outside the Makefile (Review Focus 1). It prints one line for each gate and a summary line; that output goes into the PR body.
- Produces: `tools/verify_core_split_probe.sh [--self-test]`, the gate `verify-core-split-probe`: each verify-core gate is in exactly one half (Review Focus 5), and `//:verify_core` holds at least one test (`bazel query 'tests(//:verify_core)'` is not empty).

- [ ] **Step 1: Write `family_parity.sh --self-test`** with stub `make` and `bazel` on a scrubbed PATH: both green and both red under the control → PASS; Bazel green under the control → FAIL; a control that also turns another gate of the family red → FAIL naming both gates; a crashed producer → FAIL; an empty family → exit 2; a caller of `make <gate>` in a script → FAIL naming the file.
- [ ] **Step 2: Write `verify_core_split_probe.sh --self-test`:** a gate in both halves fails; a gate in neither fails; an empty list exits 2; an empty `//:verify_core` fails.
- [ ] **Step 3: Run both self-tests.** Expected: FAIL.
- [ ] **Step 4: Implement both scripts, `tools/families.tsv` (one row for each gate in Task 1's `tools/parity-gates.txt` at the time of the PR, not the 258 rows of the 2026-11-27 TSV: main had 263 Make gates on 2026-11-28; family = the TSV `kind`; a gate that the TSV lacks gets its `kind` from reading its recipe, listed in the PR body; red control `-`), `//:verify_core`, and the two-half recipe.** Run both self-tests. Expected: PASS.
- [ ] **Step 5: Confirm the empty-suite behaviour once:** with `//:verify_core` empty, `bazel test //:verify_core` exits 4. Record the exit code in the PR body. Do not commit the empty suite.
- [ ] **Step 6: Migrate the self-test family: Task 3 Steps 1 to 4, in this PR.**
- [ ] **Step 7: Run `make verify-core`.** Expected: green, and the Bazel half runs the 20 self-test targets.
- [ ] **Step 8: Run twice at `--local_test_jobs=$(nproc)`; commit** `build(gates): split verify-core into a Bazel half and a Make half, and move the self-tests`. Then delete the 20 Make recipes in a second commit, and keep the red controls as `manual` teeth targets with a runner (spec 6.3).

### Task 3: The self-test family

**Runs inside the Task 2 PR** (Task 2 Step 6): it is the first family, so `//:verify_core` is never empty. Step 5 below is Task 2 Step 8.

**Why:** 20 gates, 125 s. Most read only their own scripts and fixtures, so with correct `data` a compiler change gets a cache hit for each of them.

**Files:**
- Modify: `tests/probes/BUILD` (or a new `tests/selftests/BUILD`), `tools/families.tsv`, `Makefile`

**Interfaces:**
- Consumes: `goo_script_probe(name, script, data, needs_compiler = False, args = ["--self-test"])` from `tools/goo_probe.bzl`.

- [ ] **Step 1: For each of the 20 gates, read the script and list what it reads.** Record in the PR body: the gate, `needs_compiler` (true only if it runs `goo`), and its `data`. `source-drift-selftest` (91 s) gets a note on why it is slow and whether it can be split by case.
- [ ] **Step 2: Add the targets. Run them under `--config=hermetic`.** Expected: pass. A missing input fails with "No such file"; add it to `data`, never to the mounts.
- [ ] **Step 3: Cache check.** Run the family, then edit one comment in `src/codegen/codegen.c`, then run it again. Expected: every target with `needs_compiler = False` reports `(cached)`.
- [ ] **Step 4: Red controls; `tools/family_parity.sh self-test`.** Expected: 20 rows green/green and red/red.
- [ ] **Step 5: Run twice at `--local_test_jobs=$(nproc)`; move the family; commit; delete the recipes in a second commit.**

### Task 4: The analyser lanes as per-file actions

**Why:** 683 s before PR E, about 430 s after it, and one step today: any change re-runs all three lanes over every file. As one action per translation unit and lane, an edit to one file re-analyses one file.

**Prerequisite:** the `ci` image with Bazel (see "Before this plan"). Without it, keep the Make lane recipes and skip the deletion in Step 9.

**cppcheck stays one action (review, 2026-11-29):** today the cppcheck lane is one `--project` run over the whole compile database, with one aggregate SARIF (`scripts/analyzer_lanes_probe.sh`, the "cppcheck lane" comment). A run on one file cannot do the checks that read across files (some MISRA rules, `unusedFunction`). Those findings would disappear, and a lower count passes the findings ratchet. So only the gcc and clang-tidy lanes become per-file actions. cppcheck becomes ONE action over all sources of the two targets: any source change re-runs it, as today. A later task may split it only with cppcheck's own cross-file data (`--cppcheck-build-dir`) and one aggregating action, and only if Step 4's equality still holds.

**Files:**
- Create: `tools/analysis.bzl` (an aspect over the `cc_library`/`cc_binary` targets of `//src/...`), `tools/analysis/BUILD`
- Modify: `scripts/analyzer_lanes_probe.sh`, `scripts/findings_probe.sh` (read SARIF from their `data`, do not run the lanes), `tests/probes/BUILD`, `tools/families.tsv`, `Makefile`

**Interfaces:**
- Produces: aspect `goo_analysis_aspect` with two per-file output groups, `clang_tidy_sarif` and `gcc_analyzer_sarif`, and a rule `goo_cppcheck_project` that writes one `cppcheck.sarif` over all sources (the output group `cppcheck_sarif`). Each source file of a target gives one output file per per-file lane, named after the source path with `/` replaced by `__` (the key that `analyzer_lanes_probe.sh` uses today). Each action compiles under the no-`-Werror` mode (`build:nowerror`).
- Produces: a target `//tools/analysis:all_sarif` (a filegroup of the three output groups over `//src/compiler:goo` and `//src/runtime:goo_runtime_archive`), which `findings_probe` and `analyzer_lanes_probe` take as `data`.
- Flags for each lane (review, 2026-11-28): the compile context of the pinned clang toolchain carries clang-only flags and the sysroot include paths. The aspect does not pass that context to gcc `-fanalyzer` or to cppcheck as is. Each lane gets the flag set of today's Make lane: the include directories and defines from the compilation context, plus the lane's own fixed flags. Step 4 compares each per-file lane's command line for three named files (one in `src/runtime`, one in `src/codegen`, one in `src/types`), and the one cppcheck command line, with the Make lane's command line, as well as the SARIF.
- Tool choice (this plan's call): the clang-tidy lane uses the clang-tidy of the pinned LLVM 23.1.5 release, so the workstation and CI run one clang-tidy version. cppcheck and the gcc `-fanalyzer` lane stay host tools; their versions are in the host fingerprint (stage 1 Task 7), and the findings baseline stays keyed by tool versions (`scripts/findings-baseline.<versions>.tsv`).

- [ ] **Step 1: Check that the pinned LLVM distribution contains `bin/clang-tidy`.** If it does not, stop and report; do not download a clang-tidy.
- [ ] **Step 2: Write the red test:** `bazel build //tools/analysis:all_sarif` produces one file per source file in each per-file lane, and one `cppcheck.sarif`. Count the source files of the two targets with `bazel query`, and require that count in each per-file lane. Run. Expected: FAIL (the target does not exist).
- [ ] **Step 3: Implement the aspect and the cppcheck rule.** One action per file and per-file lane; the action's inputs are the file, its headers (from the compilation context), and the tool. One cppcheck action whose inputs are all the sources, their headers and the compile database. Run. Expected: the counts match.
- [ ] **Step 4: Compare with the Make lanes in one sitting:** the merged SARIF from `tools/sarif_merge.py` over the Bazel outputs and over the Make outputs. Expected: the same findings for cppcheck and gcc, finding for finding, with the MISRA rule counts included (a finding that disappears is a FAIL, not an improvement). For clang-tidy, report the difference that the version change causes, and regenerate the clang-tidy part of the baseline from the Bazel lane.
- [ ] **Step 5: Change `findings_probe.sh` and `analyzer_lanes_probe.sh` to read the SARIF from `data`.** The stale-SARIF rule of stage 1 (Review Focus 4 there) stays: a missing lane output is a FAIL.
- [ ] **Step 6: Incremental check.** Edit one comment in `src/runtime/channels.c`; rebuild. Expected: exactly one action for each per-file lane re-runs, and the one cppcheck action re-runs (read the count from `--execution_log_json_file` or the build event output, not from wall time).
- [ ] **Step 7: Red controls** (a source file with a known cppcheck finding added; a clang-tidy finding added) and **`tools/family_parity.sh 'analyser/lint'`**.
- [ ] **Step 8: Update the other users of the clang-tidy lane in the same PR:** the CI findings job in `.github/workflows/`, and the findings check that the merge scripts run in the `ci` container (today clang-tidy 18, `make findings-probe` with `LLVM_CONFIG=/usr/bin/llvm-config-18`). List each one in the PR body. A findings baseline keyed by the old version stays until no user reads it.
- [ ] **Step 9: Move the family; commit; delete the Make lane recipes in a second commit.** Before the deletion, run the `ci` container's findings check through Bazel once and show its PASS line in the PR body.

### Task 5: The whole-corpus runs, as per-fixture actions

**Why:** 8 gates, 109 s. They depend on `goo`, so a compiler change re-runs them. Each fixture is independent, so Bazel can run them in parallel.

**Files:**
- Modify: the scripts of the family (`program-dump-probe`, `superset-probe` and the others in the TSV with kind `whole-corpus run`), `tests/probes/BUILD`, `tools/families.tsv`, `Makefile`

**Why not test sharding (review, 2026-11-28):** these gates assert totals, not only one verdict for each fixture. `scripts/superset_probe.sh` compares the full ratchet lists `tests/superset/pass-L{1,2,3}.txt` with the current result and fails when the L1 count is zero (line 170). One shard sees only part of the corpus, so it can evaluate neither check, and an empty shard that passes weakens the rule "fail on an empty work list".

**Interfaces:**
- Produces: for each gate, one build action for each fixture (a rule or macro in `tools/goo_probe.bzl`) that writes the fixture's result file (verdict, output, exit status). The action does the expensive work (compile, run, dump). Bazel runs the actions in parallel and caches each one by its own inputs.
- Produces: one test target for each gate that takes every result file as `data` and makes every check of the Make recipe, the totals included: the ratchet comparison, the non-empty work list, the counts. The Make path keeps its current loop.
- The aggregating test fails if the count of result files differs from the count of fixtures that the gate's own fixture list names (a dropped action must not pass silently).

**Timing classification (review, 2026-11-29):** a build action does not get the test tags (`exclusive`, `cpu:N`), the test timeout or `TEST_TMPDIR`, and `--nocache_test_results` does not run it again. The rules for timing-dependent gates (Global Constraints, Review Focus 3) reach only tests. So a fixture's work goes into a build action only if it does not depend on timing: a compile, a dump, or a run of a program that the gates TSV column `timing_dependence` marks as independent. A fixture whose run depends on timing (goroutines, a soak, a time limit) stays in a test: a per-fixture `sh_test`, or the gate's aggregating test runs it itself. Each build action that runs a program sets its own time limit and records a timeout as a FAIL result, not as a failed action.

- [ ] **Step 0: Classify.** For each gate, list its fixtures in the PR body as "action" or "test", with the TSV `timing_dependence` value for each. A fixture with no value is "test".
- [ ] **Step 1: Write the self-test** for each aggregating script: a full set of passing results → PASS; one failing result → FAIL naming the fixture; one result file missing → FAIL naming it; zero results → exit 2; a ratchet regression → FAIL.
- [ ] **Step 2: Implement the per-fixture actions and the aggregating test for each gate.** Measure the wall time against the Make gate in one sitting.
- [ ] **Step 3: Red controls and `tools/family_parity.sh 'whole-corpus run'`.** A red control (one broken fixture) must turn the gate's test red and name that fixture.
- [ ] **Step 4: Run twice at `--local_test_jobs=$(nproc)`; move the family; commit; delete the recipes in a second commit.**

### Task 6: The compile/run split for fixture gates (spec D10, 6.6), and the golden family

**Order (review, 2026-11-29):** the golden family moves here, directly onto the split, so it moves once. Task 2 moved the self-tests, not the golden family.

**Files:**
- Create: `tools/goo_fixture.bzl` (rule `goo_fixture_build`, macro `goo_fixture_test`), `tools/fixture_determinism_probe.sh`
- Modify: `tools/goo_probe.bzl` (the golden macros use the split), `tests/probes/BUILD`, `tools/families.tsv`, `Makefile`

**Interfaces:**
- Produces: rule `goo_fixture_build(name, src, gooflags = [])`. One action runs `goo` on the fixture and links it. Outputs: `<name>.bin` (absent when the compile fails), `<name>.compile_stderr`, `<name>.compile_exit`. Inputs: `goo`, the runtime archive, the fixture, the stdlib files it imports.
- Produces: macro `goo_fixture_test(name, build, expected = None, exit_code = None, stdout_contains = None, stderr_contains = None)`. An `sh_test` whose `data` is the outputs of `build` and the expected files. It does NOT list `goo` in `data` (spec 6.6, Review Focus 4).
- Produces: `tools/fixture_determinism_probe.sh [--self-test]`, the gate `fixture-determinism-probe`: each golden fixture's linked binary, built two times in two different output directories, is byte-identical. A fixture that fails is not split until it passes.

- [ ] **Step 1: Write `fixture_determinism_probe.sh --self-test`:** two identical fixture binaries pass; a one-byte difference fails and names the fixture; an empty list exits 2.
- [ ] **Step 2: Run the probe on all golden fixtures.** For each fixture that differs, find the bytes (`cmp -l`, `readelf --debug-dump=info`) and fix the cause in the build flags (for example a `-ffile-prefix-map` for the execroot), not in the probe. Expected after the fixes: 0 differ.
- [ ] **Step 3: Write the red test for the split:** after a full run, a comment-only edit in `src/codegen/codegen.c` must leave 100% of the `goo_fixture_test` targets `(cached)` and re-run every `goo_fixture_build`. The test first checks that the digest of `goo` changed. If it did not, the test stops with "edit did not change goo" and gives no verdict: an edit that leaves `goo` byte-identical re-runs no fixture build, and the check would fail for the wrong reason. Use an edit that adds a line (with `-g`, a new line moves the DWARF line table). Read the counts from the build event output. Expected now: FAIL (the run tests still list `goo`).
- [ ] **Step 4: Implement the rule and the macro. Put the golden family (47 gates, 45 with a target) on them, and add the 2 missing targets.** Run Step 3 again. Expected: PASS.
- [ ] **Step 5: Reject and diagnostic fixtures:** check that a fixture whose compile must fail gives `<name>.compile_exit` and `<name>.compile_stderr`, and that its test compares them. Expected: the reject fixtures of the golden family pass on the split.
- [ ] **Step 6: Red controls:** one for each gate, from one script that changes one byte of that gate's own `.expected.txt`. **Run `tools/family_parity.sh 'fixture probe (golden)'`.** Expected: 47 rows, each green/green and red/red, and each control turns only its own gate red.
- [ ] **Step 7: Run the family under `--config=hermetic`, and run it twice at `--local_test_jobs=$(nproc)`.** Expected: all pass, the same verdicts (Review Focus 2 and 3).
- [ ] **Step 8: Move the family into `//:verify_core`; commit** `build(bazel): split fixture gates into a compile action and a run test, and move the golden family`. Then delete the 47 Make recipes in a second commit, and keep the red-control script as a `manual` teeth target with a runner (spec 6.3).

### Task 7: The valgrind family on the split

**Files:**
- Modify: `tests/probes/BUILD`, `tools/families.tsv`, `Makefile`, the probe scripts of kind `memory-tool probe (valgrind)` and `memory-tool probe (golden diff)`

**Interfaces:**
- Consumes: `goo_fixture_build` (Task 6). A valgrind test takes the built binary as `data` and runs `valgrind` on it, so a compiler change that leaves the binary byte-identical leaves the valgrind verdict cached.
- Produces: each valgrind target has the tags `cpu:2` (valgrind is slow and timing-sensitive) and `requires-valgrind`; a missing valgrind FAILS (stage 0 PR D).

- [ ] **Step 1: List the 10 gates and what each runs** under valgrind (a fixture binary, or the compiler itself). A gate that runs `goo` under valgrind cannot use the split; record that.
- [ ] **Step 2: Add the targets; run under `--config=hermetic`** (valgrind is under `/usr`, which the config mounts).
- [ ] **Step 3: Red controls** (a fixture with a deliberate leak or invalid read) and **`tools/family_parity.sh`**.
- [ ] **Step 4: Run twice at `--local_test_jobs=$(nproc)`.** If a verdict differs, raise the `cpu:N` tag; never retry.
- [ ] **Step 5: Move the family; commit; delete the recipes in a second commit.**

### Task 8: The generated-source fixture family

**Why:** 65 gates (28 without a target, 37 split across targets). `tools/gen_probe_targets.py` omits every recipe it cannot parse and prints the reason; that list is this task's work list.

**Files:**
- Modify: `tools/gen_probe_targets.py`, `tests/probes/generated.bzl` (generated), `tests/probes/src/` (extracted sources), `tools/families.tsv`, `Makefile`

- [ ] **Step 1: Run `python3 tools/gen_probe_targets.py tests/probes/census.txt > /dev/null` and save the OMITTED lines.** Group them by reason.
- [ ] **Step 2: For each reason group, extend the generator only where the inference is exact.** A recipe that the generator cannot read exactly gets a hand-written target in `tests/probes/BUILD`, with a comment that names the recipe. The generator still refuses to guess.
- [ ] **Step 3: For a SPLIT gate, check that its targets together assert everything the recipe asserts.** List each assertion of the recipe and the target that holds it in the PR body.
- [ ] **Step 4: Red controls (one for each reason group) and `tools/family_parity.sh`.**
- [ ] **Step 5: Run under `--config=hermetic` and twice in parallel; move the family; commit; delete the recipes in a second commit.**

### Task 9: The remaining families

**Files:**
- Modify: `tests/probes/BUILD`, `tools/families.tsv`, `Makefile`, the scripts of the families below

The families, in this order: `fixture probe (example)` (24), `unit test binary` and `unit test (C)` (13), `script probe` and `script probe (C unit-harness)` (12), `meta-gate` (10), the concurrency families (`concurrency stress (C unit)`, `concurrency probe (script)`, `concurrency probe (deterministic sim)`, `concurrency soak (fixture)`: 9), the NNG families (`fixture probe (golden, NNG)`, `fixture probe (multi-process NNG)`: 5), and the rest. Each family is its own PR and follows the steps of Task 3.

Family-specific rules:
- Concurrency families: each target gets `exclusive` or a measured `cpu:N`. Run each family three times in parallel; the verdicts must agree.
- NNG multi-process families: they use loopback sockets. The stage 1 measurement showed that the sandbox with network off still has `lo`. A target that needs more gets `requires-network` with a reason.
- Unix-domain socket paths (review, 2026-11-28): `far-shim-probe` builds `ipc://${TMPDIR:-/tmp}/goo_far_shim_probe_$$.sock` (Makefile:4868). Under Bazel, `TMPDIR` is `$TEST_TMPDIR` inside the output base, which is far longer than the 108-byte `sun_path` limit (a 109-character worktree path already broke this gate on 2026-11-08). Each socket gate makes its socket directory with `mktemp -d /tmp/goo.XXXXXX` (a private name, so `fixed-tmp-lint` accepts it), removes it on exit, and fails with a clear message if the full socket path is 100 bytes or more. Its self-test sets a long `TMPDIR` and checks that the gate still passes.
- Model-check families (`model-check tooling`, `model-check probe`): `spin` is a host tool in the fingerprint.
- A gate that the spec lists as unable to run in a sandbox (F16, 7 gates) or that builds its own compiler on purpose (stage 1 Task 8's audit: the 6 `lexer-legacy` users) is NOT migrated. It goes into `tools/parity-allowlist.txt` with its reason.

- [ ] **Step 1 (per family): follow Task 3 Steps 1 to 5.**
- [ ] **Step 2 (last): list every gate still in `VERIFY_MAKE_DEPS`.** Each one must be in `tools/parity-allowlist.txt` with a reason. Expected: only the F16 gates, the self-building gates, and the mutation-teeth gates.
- [ ] **Step 3: Measure the Make half alone** (`make` on `VERIFY_MAKE_DEPS` only, three runs in one sitting, with `uptime`). These gates run with no cache on every push, so their median time comes off the 300 s budget of Task 12. Record it in the PR body. If it is above 150 s, report the slowest gates to the owner before Task 10.

### Task 10: Stage 3 — the end state

**Files:**
- Modify: `Makefile`, `tools/parity.sh`, `tools/parity-allowlist.txt`, `CLAUDE.md`, `.github/workflows/tests.yml`, `.githooks/pre-push` (comment only)
- Delete: the "compare two build systems" tools that no remaining gate uses (find each caller first; list them in the PR body)

**Interfaces:**
- Produces: `make verify-core` = `tools/bazel_local.sh test //:verify_core`, then `VERIFY_MAKE_DEPS` (the allowlisted Make gates only).
- Produces: `./tools/parity.sh` exits 0. Every gate without a target is in `tools/parity-allowlist.txt` with a reason.

- [ ] **Step 1: Run `./tools/parity.sh`.** Expected: exit 0. If not, the unmapped gates are a task that was not finished; go back to it.
- [ ] **Step 2: Delete each comparison tool that no gate uses.** For each tool, show the `grep` that finds no caller, with a positive control.
- [ ] **Step 3: Update CLAUDE.md "Build System"** (verify-core is Bazel plus the allowlist; `NOCACHE=1`; how to add a gate as a Bazel target).
- [ ] **Step 4: Run `make verify-core` from a clean worktree, then again.** Expected: green both times; the second run executes 0 Bazel tests (all cached).
- [ ] **Step 5: Commit** `build(gates): make verify-core a Bazel test suite`.

### Task 11: The nightly uncached comparison (spec 8)

**Files:**
- Create: `tools/verdict_compare.py`
- Modify: `.github/workflows/nightly.yml`, `docs/` (the weekly local run)

**Interfaces:**
- Produces: `tools/verdict_compare.py <cached.json> <uncached.json> [--self-test]`. It reads two build event JSON files, takes each `testResult` verdict for each target, and fails on any difference. It prints each differing target. It fails on an empty verdict list.
- Produces: nightly job 1 runs `bazel test //:verify_core --build_event_json_file=cached.json` with the CI cache. Job 2 runs the same on the same commit with no cache at any level: a new output base, `--disk_cache=`, `--noremote_accept_cached`, `--nocache_test_results`, and `--build_event_json_file=uncached.json`. Reason (review, 2026-11-29): `--nocache_test_results` alone runs the tests again but takes the build actions from the cache, and Tasks 5 and 6 move the expensive work (compile, run, dump) into build actions. `verdict_compare.py` also reads job 2's execution counts and fails if any action of job 2 was a cache hit (the positive control that job 2 was really uncached). A step runs `verdict_compare.py`. For each differing target, job 2 runs it twice more uncached. Three agreeing uncached results against a different cached one is STALE (fix the declared inputs); disagreeing uncached results are a FLAKE (fix the gate). The two labels go into the job summary separately.

- [ ] **Step 1: Write the self-test** with two fixture event files: equal verdicts pass; one differing verdict fails and names the target; an empty list exits 2; an "uncached" file that reports a cache hit fails.
- [ ] **Step 2: Run it.** Expected: FAIL. Implement. Expected: PASS.
- [ ] **Step 3: Add the two jobs and the comparison to `nightly.yml`.** Pin each action by SHA, as the other workflows do.
- [ ] **Step 4: Document the weekly local run** (`make verify-core NOCACHE=1`, compared with `verdict_compare.py`) until the host fingerprint survives two system updates with no difference.
- [ ] **Step 5: Commit** `ci: compare cached and uncached verdicts every night`.

### Task 12: Defaults, limits and the target measurement

**Files:**
- Modify: `.bazelrc`, `CLAUDE.md`, `docs/superpowers/specs/2026-11-27-bazel-verify-core-design.md` (a "Measured result" section)

- [ ] **Step 1: Make `--config=hermetic` the default for `//:verify_core`** if the CI job `bazel test (hermetic sandbox)` from stage 1 has been green on ubuntu-24.04 for each of the family PRs. If it has not, record why, and keep the symlink lint and the nightly comparison as the defence (spec 6.4).
- [ ] **Step 2: Measure `--local_test_jobs`.** In one sitting, run `//:verify_core` uncached at 8, 16, 24 and 32 jobs. Choose the fastest count at which two runs agree on every verdict. Write it in `common:local` with the measurement in a comment.
- [ ] **Step 3: Set the disk cache bound** to two full output sets, from stage 1 Task 10's measurement re-taken on the final suite.
- [ ] **Step 4: Measure the target, in one sitting, on a warm cache:** (a) a one-line edit in `src/codegen/codegen.c`, then `make verify-core`: wall time below 300 s, with the Bazel half and the Make half timed separately (the Make half was measured in Task 9 Step 3); (b) a one-line edit in one probe script: below 180 s. Record both numbers and the machine load (`uptime`).
- [ ] **Step 5: If (a) is above 300 s,** list the 10 slowest targets of that run from the build event output and report them to the owner; do not change the target.
- [ ] **Step 6: Commit** `build(bazel): set the measured defaults and record the result`.

---

## After this plan

- The hermetic C toolchain covers the build of `goo`. `goo` still links the Goo programs it compiles with the host C compiler, so the golden verdicts depend on the host linker and libc. A later plan can give `goo` the pinned toolchain for that link inside the tests.
- The TSan limit on glibc 2.44 hosts (a plain C `setjmp`/`longjmp` program fails under TSan) reaches CI when its base image moves to glibc 2.44 or later. The choice then is an upstream compiler-rt fix or a `t.Fatal` stop that does not use libc `setjmp` (an owner decision).
