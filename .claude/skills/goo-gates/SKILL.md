---
name: goo-gates
description: Use when adding, moving, renaming or deleting a verification gate, probe or Bazel test target in the Goo compiler, when a parity, census, families or control-patch check fails, or when running the weekly cached-versus-uncached verdict comparison.
---

# Goo verification gates

Background on the build and on `make verify-core` is in `docs/reference/build.md`.

## Add, move or delete a gate

- **The allowlist rule.** A gate stays in Make only with a written reason in
  `tools/parity-allowlist.txt` (an entry with no reason is a hard error).
  `./tools/parity.sh` exits 0 only when every Make gate has a Bazel target of
  the same name or an allowlist entry. The reasons today are, for example, a
  nested `bazel` or `make` (`flip-probe`, `flag-parity-probe`,
  `no-skip-probe`), podman, and a sanitizer build.
- **Add a gate as a Bazel target.** (1) Write the target in the
  `.bzl` file of its subject in `tests/probes/`, with the macro of its family: `goo_probe`,
  `goo_expect_probe` or `goo_reject_probe` for a fixture probe
  (`tools/goo_probe.bzl`), `goo_script_probe` for a whole shell script (same
  file), `goo_valgrind_probe` for a valgrind gate (`tools/goo_valgrind.bzl`),
  `goo_fixture` for a golden fixture (`tools/goo_fixture.bzl`). The target
  name is the gate name with underscores. (2) Write a control patch in
  `tools/teeth/<family>/<gate>.patch`. It breaks the code under test, and the
  target must turn red under it. A script that takes `apply <gate>` and
  `revert <gate>` also works. (3) Fill the row of the gate in
  `tools/families.tsv`: gate, family, `bazel_target`, `red_control`.
  (4) Add the target to the `tests` of `test_suite(name = "verify_core")` in
  the root `BUILD`. (5) Run `./tools/family_parity.sh '<family>' --bazel-only`.
  It needs the target green, then red under the control, then the other
  targets of the family green under it. (6) Delete the Make recipe, remove
  the gate from `VERIFY_ALL_DEPS` and from `tools/parity-gates.txt`, and
  regenerate the census: `LC_ALL=C ./tools/probe_census.sh >
  tests/probes/census.txt`. `tools/parity_test.sh` and
  `tests/probes/census_current.sh` fail on a stale list.
  `./tools/check_control_patches.sh` checks that every patch still applies.
- A new `VERIFY_ALL_DEPS` gate needs a line added to `tools/parity-gates.txt`
  (sorted under `LC_ALL=C`, one gate name per line). `tools/parity_test.sh`
  names each gate that differs. The list replaced a count file, which merged
  "cleanly" to a wrong number when two branches each added a gate.
- The valgrind family has no Make recipes (deleted 2026-12-02). Run one gate
  with `tools/bazel_local.sh test //tests/probes:arc_release_probe` (the same
  form for `arc_concat_operand_probe`, `arc_loop_carried_probe`,
  `arc_map_key_local_probe`, `arc_multi_assign_probe`, `arc_reassign_probe`,
  `arc_uaf_probe`, `arena_valgrind_probe`, `arena_free_probe` and
  `ast_free_leak_probe`). Each compiles its fixtures in build actions and runs
  valgrind in the test. A missing valgrind FAILS the test. Each
  `<gate>_selftest` target holds the self-test of its script, so a gate run
  carries none.
- The script-probe family has no Make recipes for 13 gates (deleted
  2026-12-08): `archive-determinism-probe`, `dead-package-code-probe`,
  `diag-format-probe`, `exit-code-probe`, `fixture-determinism-probe`,
  `goo-check-probe`, `goo-test-probe`, `goo-testcase-probe`,
  `lexer-keyword-probe`, `link-flags-probe`, `nil-deref-probe`,
  `release-package-probe` and `string-literal-header-probe`. Run one with
  `tools/bazel_local.sh test //tests/probes:<name with underscores>`. A gate
  with a self-test half has a `_selftest` target, and the gate name is a
  `test_suite`. `flip-probe` and `flag-parity-probe` (nested bazel) and
  `podman-image-probe` and `repro-build-probe` (podman) stay in Make, and each
  has an entry in `tools/parity-allowlist.txt`. The Bazel probe
  `tools/no_skip_bazel_probe.sh` proves that `archive_determinism_probe` fails
  when `ar` is missing.

## Planted defects of a unit test

A control patch proves that one gate goes red. `goo_defect_tests` (`tools/goo_defect.bzl`)
proves that a C unit test finds a list of known mistakes. Example:
`tests/unit/runtime/file_defects.bzl`.

- Each defect names a text that occurs exactly once in the source, its replacement and
  a part of the check that must fail. Read the check from the first run
  (`bazel-testlogs/.../test.log`), and do not guess it: a defect that fails for another
  reason proves nothing about that check.
- The build fails if the text occurs zero times or more than once. Then the source
  changed: write the defect again for the new code, and delete it only if the mistake
  is not possible there.
- `MISSED` means that the unit test does not find the defect. Extend the unit test.
- Keep a defect only if its mistake is likely or expensive. Each one links a program in CI.

## Red controls in CI, and quarantine

The merge queue runs `family_parity.sh <family> --bazel-only` for every
family (`tools/family_ci.py`, jobs `family parity (N of 5)` and `family parity`
in `.github/workflows/bazel.yml`). The nightly runs the same tool. A pull request
does NOT run it, so a wrong control shows only in the queue. Before you queue a
change of a gate, a control patch or a function that a control changes, run the
family by hand (see the fix path below). Only the job `family parity` has a stable
name. It gives one line for each family:

- `PASS`.
- `FAIL`: the job is red. Exit status 2 of `family_parity.sh` is always `FAIL`.
- `QUARANTINED`: each failed gate has a row in `tools/family_quarantine.tsv`.
- `BROKEN ON MAIN` (the merge queue): the same gate also fails on the base
  commit. The pull request is not blocked. Repair `main`.

**Fix path.** Repeat the failure with
`./tools/family_parity.sh '<family>' --bazel-only`. Then do one of these repairs:

- (a) The patch is stale. Refresh the patch.
- (b) The gate does not catch its defect now. Repair the gate.
- (c) The result changes between runs. Open an issue and add a row to
  `tools/family_quarantine.tsv`.

**A quarantine row** has five columns with tabs: `gate`, `issue` (`#123`),
`added`, `last_day` (a maximum of 14 days after `added`) and `reason`. It stops
only the red-control verdict: the gate's own test stays in `bazel test //...`.
After `last_day` the nightly fails and the merge queue does not. When the gate
passes again, the report tells you to remove the row. Check the file with
`python3 -I tools/family_ci.py quarantine --nightly`.

**A gate with no red control** has `-` in its row of `tools/families.tsv`. It
prints `SKIP` and never counts as a pass. The report counts these gates, names
them, and gives a warning for each one that the base commit does not have.

`tools/family_times.tsv` holds the seconds of each family, which divide the
families into the parts. A new family needs no row there, because it gets the
median time. `python3 -I tools/family_ci.py plan --parts 5` shows the parts. The
column `pieces` divides a family that is longer than one part's share: each piece
checks some of its gates (`family_parity.sh <family> --bazel-only --only GATE,...`),
and the other gates must stay green under each control as before.

## A suite that several CI jobs divide

`verify-core` and `asan` run in two jobs each. `tools/ci_shard.py` selects the
targets of a job from a query, and the job with the name of the required check
compares the tests that ran with the query. A new test needs no entry. A change of
`test:asan --test_tag_filters` in `.bazelrc` needs the same change in `SUITES` of
that file, and the check is red until then.

## Weekly comparison

**Weekly local comparison (spec 8).** Nightly CI compares cached and uncached
verdicts (`.github/workflows/nightly.yml`, jobs `verdict-cached` and
`verdict-uncached`), but CI cannot see the state of this workstation, so run
the comparison by hand once a week. Run these commands from the repository
root, in one sitting:
`tools/bazel_local.sh test //:verify_core --build_event_json_file=/tmp/cached.json`
then
`BAZEL_STARTUP=--output_base=/tmp/uncached-ob tools/bazel_local.sh test //:verify_core --disk_cache= --noremote_accept_cached --nocache_test_results --build_event_json_file=/tmp/uncached.json`
then `python3 -I tools/verdict_compare.py /tmp/cached.json /tmp/uncached.json`.
Exit 0 means that every verdict agrees and the uncached file has no cache
hit. Exit 1 names each differing label, or the cache hit. Exit 2 means that a
file gave no verdict. After the second command, run
`bazel --output_base=/tmp/uncached-ob shutdown`, then
`chmod -R u+w /tmp/uncached-ob && rm -rf /tmp/uncached-ob`. The first run on
2026-12-10 took 204 s uncached. **Stop the weekly run when the host
fingerprint (`tools/host_fingerprint.sh`) has survived two system updates
with no difference.**
