# Claude Code Memory File

This file contains information about the project structure, tooling, and common commands to help Claude understand how to work with this codebase.

## Project Overview

This is the Goo programming language compiler project - a Go-compatible language with additional features like error unions (`!T`), nullable types (`?T`), comptime metaprogramming, and opt-in arena memory regions.

## Task Management

This project uses `task-master` CLI for task management and project coordination.

**Status disclaimer (P5.9):** task-master statuses are historical planning
state, NOT the v1 definition of done. The 2026-07-08 audit found tasks
marked `done` whose own test files fail to parse (#12 pattern matching,
#14 GPU, #15 WASM). The v1 DoD is the roadmap's exit gates: a claim counts
only if a probe in `make verify-core` passes on it
(docs/2026-07-08-v1-roadmap.md).

### Task Master Commands

#### Project Setup & Configuration
- `task-master init [--name=<name>] [--description=<desc>] [-y]` - Initialize a new project with Task Master structure
- `task-master models` - View current AI model configuration and available models
- `task-master models --setup` - Run interactive setup to configure AI models
- `task-master models --set-main <model_id>` - Set the primary model for task generation
- `task-master models --set-research <model_id>` - Set the model for research operations
- `task-master models --set-fallback <model_id>` - Set the fallback model (optional)

#### Task Generation
- `task-master parse-prd --input=<file.txt> [--num-tasks=10]` - Generate tasks from a PRD document
- `task-master generate` - Create individual task files from tasks.json

#### Task Management
- `task-master list [--status=<status>] [--with-subtasks]` - List all tasks with their status
- `task-master set-status --id=<id> --status=<status>` - Update task status (pending, done, in-progress, review, deferred, cancelled)
- `task-master sync-readme [--with-subtasks] [--status=<status>]` - Export tasks to README.md with professional formatting
- `task-master update --from=<id> --prompt="<context>"` - Update multiple tasks based on new requirements
- `task-master update-task --id=<id> --prompt="<context>"` - Update a single specific task with new information
- `task-master update-subtask --id=<parentId.subtaskId> --prompt="<context>"` - Append additional information to a subtask
- `task-master add-task --prompt="<text>" [--dependencies=<ids>] [--priority=<priority>]` - Add a new task using AI
- `task-master remove-task --id=<id> [-y]` - Permanently remove a task or subtask

#### Subtask Management
- `task-master add-subtask --parent=<id> --title="<title>" [--description="<desc>"]` - Add a new subtask to a parent task
- `task-master add-subtask --parent=<id> --task-id=<id>` - Convert an existing task into a subtask
- `task-master remove-subtask --id=<parentId.subtaskId> [--convert]` - Remove a subtask (optionally convert to standalone task)
- `task-master clear-subtasks --id=<id>` - Remove all subtasks from specified tasks
- `task-master clear-subtasks --all` - Remove subtasks from all tasks

#### Task Analysis & Breakdown
- `task-master analyze-complexity [--research] [--threshold=5]` - Analyze tasks and generate expansion recommendations
- `task-master complexity-report [--file=<path>]` - Display the complexity analysis report
- `task-master expand --id=<id> [--num=5] [--research] [--prompt="<context>"]` - Break down tasks into detailed subtasks
- `task-master expand --all [--force] [--research]` - Expand all pending tasks with subtasks

#### Task Navigation & Viewing
- `task-master next` - Show the next task to work on based on dependencies
- `task-master show <id>` - Display detailed information about a specific task

#### Dependency Management
- `task-master add-dependency --id=<id> --depends-on=<id>` - Add a dependency to a task
- `task-master remove-dependency --id=<id> --depends-on=<id>` - Remove a dependency from a task
- `task-master validate-dependencies` - Identify invalid dependencies without fixing them
- `task-master fix-dependencies` - Fix invalid dependencies automatically

### Quick Start Workflow
1. `task-master next` - Find the next task to work on
2. `task-master set-status --id=<id> --status=in-progress` - Mark task as in progress
3. Work on the task
4. `task-master set-status --id=<id> --status=done` - Mark task as completed

## Build System

`make` is the entry point, and Bazel is the build of record (spec D5,
docs/superpowers/specs/2026-11-27-bazel-verify-core-design.md):

- `make lexer` - Build the main compiler. It is a WRAPPER over Bazel:
  `tools/bazel_lexer.sh` runs `tools/bazel_local.sh build
  //src/compiler:goo //src/runtime:goo_runtime_archive` (`--config=local`:
  the host fingerprint and the shared disk cache), then copies each output to
  `bin/goo` and `lib/libgoo_runtime.a` only when `cmp -s` reports a
  difference, so a second `make lexer` keeps both mtimes. Every gate that
  uses `bin/goo` therefore tests the Bazel binary. Gated by `flip-probe`.
- **Bazel, through bazelisk, is REQUIRED** for `make lexer`, `make test` and
  `make verify-core`, on every machine, CI and the git hooks included. Without
  `bazel` on PATH, `make lexer` fails with one line:
  `bazel_local: bazel not found; install bazelisk`.
- **The toolchain is downloaded and pinned (plan step 12a).** Bazel compiles
  and links with clang and lld from LLVM 23.1.5 (`toolchains_llvm` 1.13.0,
  the archive pinned by sha256 in `MODULE.bazel` and registered there), and
  `bin/goo` links the LLVM C API of the SAME download
  (`//third_party/llvm:llvm_c` selects `@llvm_hermetic`, whose 67 static
  archives come from the downloaded `llvm-config --link-static --libs` over
  `third_party/llvm/components.txt`). The default build never runs the host
  `llvm-config`.
- **The sysroot is downloaded and pinned (plan step 12b).** Compiles and links
  read no host header or library. `@llvm_sysroot`
  (`third_party/llvm/sysroot.bzl`) extracts 13 Ubuntu 24.04 (noble) `.deb`
  files from `https://snapshot.ubuntu.com/ubuntu/20261101T000000Z/` (14 MiB,
  81 MB extracted): glibc 2.39, the gcc 13 C++ headers and `libstdc++.a`,
  zlib, zstd. Each file is pinned by sha256 in
  `third_party/llvm/sysroot_lock.bzl`, which only `tools/sysroot_lock.py`
  writes. **The signature check:** before that tool writes a pin, `gpgv`
  verifies each suite's `InRelease` (noble, noble-updates, noble-security)
  against the committed `third_party/llvm/ubuntu-archive-keyring.gpg`
  (the Ubuntu archive keys 790B C727 7767 219C 42C8 6F93 3B4F E6AC C0B2 1F32
  and F6EC B376 2474 EDA9 D21B 7022 8719 20D1 991B C93C, equal to
  https://wiki.ubuntu.com/SecurityTeam/FAQ), and each `Packages.xz` must match
  the signed sha256. A missing `gpgv` is an error, never a skip.
  `bazel test //tools:sysroot_lock_selftest` checks the check (good fixture,
  hash mismatch, bad signature, no gpgv). To move the pin: `python3 -I
  tools/sysroot_lock.py fetch TS DIR`, then `lock TS KEYRING DIR`. libstdc++,
  libgcc, zlib and zstd are linked STATICALLY (linkopts of
  `@llvm_hermetic//:llvm_c`); libc, libm and the loader stay dynamic.
  `bin/goo` is 66 MB, NEEDS only libm, libc and ld-linux, and
  **requires glibc 2.38 or later at run time**.
  `--config=host_cc` does not use the sysroot. The Make legacy build and the
  C-fixture probes still use the host gcc and its libraries.
- **The first fetch is 2 GB.** `LLVM-23.1.5-Linux-X64.tar.xz` is
  2,014,093,084 bytes and extracts to about 12 GB in Bazel's shared
  repository contents cache (`~/.cache/bazel/_bazel_$USER/cache/repos`), one
  copy for each machine. CI keeps it with setup-bazel `repository-cache: true`.
- `--config=host_cc` is the ONE opt-out, for comparison runs only: the host
  gcc toolchain and the host `llvm-config` (`@llvm_host`, which reads
  `GOO_LLVM_CONFIG` or PATH), with its own output directory
  (`bazel-out/k8-dbg-host_cc`). `BAZEL_CC=host make lexer` selects it.
- **`CC` does not reach Bazel.** `CC` is the compiler of the Make rules
  (`lexer-legacy`, `debug`, the coverage build, the unit tests). When a person
  sets `CC` for make, `tools/bazel_local.sh` adds no flag and prints one note
  line. Under `BAZEL_CC=host`, `CC=gcc-14` becomes
  `--repo_env=CC=/usr/bin/gcc-14` (a closed map: `gcc`, `gcc-14`, `clang`;
  any other `CC` is an error that names it). Other Make variables that reach
  Bazel: `WERROR=` becomes `--config=nowerror`. `GOO_VERSION=x` becomes
  `--//src/compiler:version=x`. `NOCACHE=1` adds `--nocache_test_results`.
  CCACHE is not used by Bazel.
- **Remove a worktree's Bazel output base with the worktree.** Each
  worktree has its own output base under `~/.cache/bazel` (several GB, and a
  server that holds memory). Run `bazel clean --expunge` in the worktree
  BEFORE `git worktree remove`, because the command needs the worktree to find
  its base. Then run `bazel shutdown` if the server still runs. A worktree
  removed first leaves the base behind, and Bazel never collects it.
  `tools/cache_hit_proof.sh` shows that two worktrees share test results
  through the disk cache: it runs the whole suite in two scratch worktrees and
  requires every test in the second run to be a cache hit. It is run by hand
  and in CI, and it is not a `verify-core` gate.
- **The Make rules use the same LLVM.** The Makefile's default `LLVM_CONFIG`
  is `build/hermetic/llvm-config`, a link to the downloaded `llvm-config`
  that `tools/hermetic_llvm_config.sh` makes (with `build/hermetic/clang`)
  when the link is missing or reports a version that is not `MODULE.bazel`'s
  `llvm_version`. `make LLVM_CONFIG=<path>` keeps another LLVM for a
  comparison run; the podman build and the CodeQL job pass their own.
- The C-fixture probes under Bazel (`needs_cc` in `tools/goo_probe.bzl`)
  compile with the HOST gcc of `--test_env=CC_PROBE` (`.bazelrc`:
  `/usr/bin/gcc`; CI: `/usr/bin/gcc-14`), as the Makefile does.
- The version has ONE source: `src/compiler/version.bzl`. The Makefile reads
  it, Bazel takes it as the default of `//src/compiler:version`, and
  `src/compiler/goo.c` has no fallback literal. `make GOO_VERSION=0.2.0 lexer`
  stamps 0.2.0.
- `make lexer-legacy` - the previous Make compile rules. It writes
  `build/legacy/bin/goo` and `build/legacy/lib/libgoo_runtime.a`
  (`$(LEGACY_DIR)`, which follows BUILDDIR), NEVER `bin/` or `lib/`. It stays
  until the gate-family migration ends. The gates that build their own
  compiler on purpose use it, and each one says that it measures A build, not
  THE build: `warning-count-probe`, `make debug` (for
  `scripts/assert_corpus.sh`), the podman build of `repro-build-probe`,
  `tools/gen_compile_commands.sh` (so the analyser lanes), `tools/flag_parity.sh`
  and `tools/compiler_differential.sh`. The audit of every script that calls
  `make` is docs/superpowers/plans/2026-11-27-make-callers-audit.md. It is
  also the rollback path. For a legacy build that matches the shipped one in
  the compiler too, use `make CC=build/hermetic/clang
  BUILDDIR=build/diffclang lexer-legacy` (a build directory with no gcc
  objects: Make does not rebuild an object when only CC changes), then
  `MAKE_GOO=build/diffclang/legacy/bin/goo tools/compiler_differential.sh`.
  The differential needs it: with gcc, 5 of 543 fixtures differ in
  instruction order.
- `tools/flag_parity.sh` (`flag-parity-probe`) compares within one compiler
  family: the legacy Make rules against `--config=host_cc` (gcc and gcc), then
  host_cc against the default clang toolchain (one build system, the flags
  each toolchain adds by itself in `tools/flag-parity-toolchain-allow.txt`).
- `make debug` - a GOO_DEBUG compiler in `build/debug/legacy/bin/goo`; it
  does not touch `bin/goo`.
- `make test` - `test-cli`, the CLI discipline suite (`tests/cli/cli_test.sh`). The in-process
  `bin/test_runner` unit suite was REMOVED on 2026-08-17: its 77 tests all
  exercised frameworks that never linked into `bin/goo` (constraint inference,
  concept generics, HKT, concept declaration), and it never invoked the
  compiler. `make test-reference` and `make test-flow` went the same way. The
  real unit suites (param/block/local escape, release decision, obj header,
  arena routing, diagnostic, JSON writer, default thread count, far transport,
  goostd resolver, sim scheduler, sim entry) are Bazel `cc_test` targets, all in
  `//:verify_core` (`bazel test //:verify_core`), and their Make recipes are
  gone. The AST free-leak probe is a Bazel target too.
- `make clean` - Clean build artifacts
- `WERROR` - CFLAGS carries `-Werror` through `WERROR ?= -Werror`, so a C
  warning stops the build. `make WERROR=` drops it in both builds: the
  legacy rules lose `-Werror` from CFLAGS, and `make lexer` passes
  `--config=nowerror` to Bazel. CFLAGS also carries `-Wpedantic`. CI and
  `verify-core` use the default. A different compiler version may warn where
  CI's does not (a newer gcc adds warnings; a clang warns where gcc does not,
  for example `-Wnewline-eof`): build with `make WERROR=` to drop the flag. Three gates build with `WERROR=` inside them because they
  count or tolerate warnings: `warning-count-probe`, the mutation-teeth
  scripts (`release_decision_teeth.sh`, `escape_teeth.sh`,
  `escape_arm_coverage.sh`) and the gcc analyser lane
  (`analyzer_lanes_probe.sh`). `FUZZ_CFLAGS` is its own flag set and does not
  use CFLAGS, so it has no `-Werror`.
- The golden fixture suites run on Bazel, on the compile/run split
  (`tools/goo_fixture.bzl`): `bazel test //examples:test_golden` (-O0),
  `//examples:test_golden_o2` (-O2), `//examples:test_golden_poison` (-O0 with
  `GOO_ARC_POISON=1`) and `//tests/golden/reject:test_golden_reject`. There is
  one test for each fixture (`//examples:golden__<stem>`), and Bazel runs them
  in parallel, so there is no `GOLDEN_JOBS`. The `make test-golden*` recipes
  are gone. `scripts/run_golden.sh` stays as a local runner for any compiler
  (`COMPILER=`, `GOLDEN_JOBS=<n>`), and the `golden-selftest` gate runs its
  `--self-test`. A fixture that fails
  under a sanitizer carries the `nosan` tag with a reason in `examples/BUILD`
  or `tests/golden/reject/BUILD`.
- `make verify-core` - Full probe net, no CompCert required. Authoritative
  ccomp-free gate; safe for pre-push on a Linux machine that has the required
  tools and allows unprivileged user namespaces (the hermetic sandbox).
  It has two halves, run in order. `verify-core-bazel` runs
  `tools/bazel_local.sh test //:verify_core`, the Bazel suite. Then
  `verify-core-make` runs `VERIFY_MAKE_DEPS`, the gates that stay in Make
  (the three mutation harnesses first, `-j3`, then the rest in sequence). A
  gate is in the Bazel half when its row in `tools/families.tsv` has both a
  `bazel_target` and a `red_control`. Every other gate is in the Make half.
  `verify-core-split-probe` proves that each gate is in exactly one half.
  `NOCACHE=1 make verify-core` adds `--nocache_test_results` to the Bazel half,
  for an uncached comparison run. A second run with no change executes 0 Bazel
  tests, because every result is cached.
  **Measured defaults (plan Task 12, 2026-12-10, numbers in the spec section
  "Measured result").** `verify-core-bazel` passes `--config=hermetic`, so a
  test sees only what its target declares. On a host that blocks unprivileged
  user namespaces (Ubuntu 24.04 AppArmor) `linux-sandbox` cannot start and the
  run FAILS rather than falling back: allow them with `sudo sysctl -w
  kernel.apparmor_restrict_unprivileged_userns=0` (CI does this in each job
  that runs the target). `common:local` in `.bazelrc` sets
  `--experimental_disk_cache_gc_max_size=1G`
  (two measured output sets of 390,789,471 bytes, rounded up). A bare
  `bazel test` and a `bazel_local.sh` call that names no `--config=hermetic`
  still use the default sandbox.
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
  A missing tool FAILS the gate: `verify`, `verify-core` and `verify-nightly`
  export `GOO_PROBE_NO_SKIP=1`, which turns every would-be SKIPPED into a FAIL
  (`no-skip-probe` proves it for the 15 gates that once skipped). Required
  tools: valgrind, clang, go, cmake, bison, python3, cppcheck, clang-tidy.
  The `llvm-config` is the downloaded one (no host LLVM is needed).
- **The allowlist rule.** A gate stays in Make only with a written reason in
  `tools/parity-allowlist.txt` (an entry with no reason is a hard error).
  `./tools/parity.sh` exits 0 only when every Make gate has a Bazel target of
  the same name or an allowlist entry. The reasons today are, for example, a
  nested `bazel` or `make` (`flip-probe`, `flag-parity-probe`,
  `no-skip-probe`), podman, CompCert, and a sanitizer build.
- **Add a gate as a Bazel target.** (1) Write the target in
  `tests/probes/BUILD` with the macro of its family: `goo_probe`,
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
- `make verify-nightly` - `verify` minus the CompCert pilot: `verify-core` plus
  the podman reproducible-build gates. Run daily by `.github/workflows/nightly.yml`.
- `make verify` - `verify-core` plus the CompCert bootstrap pilot
  (`v2-bootstrap-pilot`) plus the podman reproducible-build gates
  (`repro-build-probe`, `podman-image-probe`); requires an opam CompCert
  switch and podman.

Note: `bin/goo` links only the reachable set (`GOO_OBJS`, P5.6). Since the
2026-08-17 quarantine, `OBJS` and `GOO_OBJS` are nearly the same set — the
unlinked frameworks that `OBJS` used to carry (constraint inference, concept
generics, HKT, flow analysis, reference manager, resource manager, proof
generation, the macro system, the whole `src/ide` tree) are in `attic/src/`.

**The invariant to hold: `src/` contains what SHIPS, or what a GATE
exercises — nothing else.** Seven files sit in `src/` under the second half of
that rule and link into no binary: `types/proof_smt.c`,
`types/proof_obligations.c`, `types/proof_reporting.c`, `types/contracts.c`,
`types/dependent_types.c`, `types/symbolic_expression.c` (compiled by name in
`scripts/proof_cache_shell_probe.sh`) and `errors/ergonomic_errors.c`
(`scripts/ast_free_leak_probe.sh`). Both probes are in `verify-core`. Do not
remove those seven without moving the probes first.

**Program dump (Phase 0 front-end migration).** `bin/goo --emit-ast-json
<file>` emits the parsed program as JSON (parse stage, no type ids).
`bin/goo --emit-program <file>` emits the same tree after type checking,
with type ids and a release plan (typed stage). Format:
docs/superpowers/specs/2026-09-04-program-dump-format.md. Gated in
`verify-core` by `program-dump-probe` (every golden fixture, both stages,
determinism plus structure) and `program-dump-selftest` (teeth: a per-run
nonce must break the determinism check, a dropped `pos` and a dropped
typed-stage `type` id must both be refused). `scripts/frontend_diff.sh`
diffs two producers of the dump over the same fixtures — the gate every
later front-end swap is measured by — and is itself gated by
`frontend-diff-selftest` until a second producer exists. The type
checker's diagnostic strings live in `catalogue/diagnostics.tsv`, kept
equal to the source by `//tests/probes:diagnostics_drift_probe`, because the Haskell
front end matches reject fixtures on verbatim stderr text.

## `goo test`

`goo test [dir]` (default `.`) runs one package's tests. It compiles the
directory as the entry package WITH its test files, discovers the tests,
synthesizes an entry point, runs the result, and exits on its verdict.

- **A test file** is `*_test.go` or `*_test.goo` in the package directory.
  Every other command excludes them, so `goo build .` is unaffected.
- **A test** is `func TestXxx(t *testing.T)` in a test file: the name begins
  with `Test` followed by a character that is not a lowercase letter (Go's
  rule, so `Testify` is an ordinary function), exactly one `*testing.T`
  parameter, no results. A `Test`-named function of any other shape is a
  **compile error**, never a silent skip.
- **Discovery scans test files only.** A `func TestHelper(x int)` in an
  ordinary package file stays an ordinary function, so the same source cannot
  compile under `goo build` and fail under `goo test`.
- **`_testmain.goo`** is generated in memory and parsed as one more file of the
  package — never written to disk. `goo test --emit-testmain .` prints it. Each
  test is passed to `testing.Run` as a VALUE, which is what lets the runtime own
  the call frame and `longjmp` out of `t.Fatal`.
- **`testing.T` methods:** `Error`, `Errorf`, `Log`, `Logf`, `Fail`, `Fatal`,
  `Fatalf`, `FailNow`. The `Fatal` family stops that test only; the run
  continues with the next one. The `Fatal` family must be called from the
  goroutine that runs the test: from any other goroutine it is a panic (exit
  2), because the `longjmp` would land on the stack of the test's thread. A test that `Fatal`
  stops still runs its deferred calls, as in Go (`goo_defer_unwind_to`, called
  before the `longjmp`).
- **Output** matches `go test` without `-v`: a passing test prints nothing, a
  failing one prints `--- FAIL: Name (0.00s)` followed by its indented
  `file:line: message` log lines. Exit 0 when all pass, 1 on any failure. A
  package with no test files prints `?   <name>  [no test files]` and exits 0.
  ONE deliberate divergence: the package summary line is a bare `ok` / `FAIL`,
  where Go prints `ok\t<pkg>\t0.002s` — neither the package path nor the
  elapsed time is reproducible.
- **Non-goals in this cut:** no subtests (`t.Run`), no benchmarks, no `-run`
  filter, no `-v`, no example tests, no coverage. `TestMain` is REJECTED with
  the ordinary signature diagnostic (it takes `*testing.M`), so it fails loudly
  rather than being skipped.
- **Known divergence — external test packages.** A `package foo_test` file in a
  `foo` directory is compiled as part of `foo`, because the compiler does not
  yet enforce that a package's files agree on their clause. Its tests therefore
  run, and they can see unexported identifiers that Go would hide. Do not rely
  on the isolation `package foo_test` gives in Go.

Gated by `//tests/probes:goo_test_probe` (`scripts/goo_test_probe.sh`, two
packages — one all-passing, one failing) in `//:verify_core`, and by the
`pkg_testing` conformance row.

## `--sim`: deterministic simulation

`goo run --sim`, `goo build --sim` and `goo test --sim` run a Goo program on
the deterministic simulator of the runtime scheduler
(`src/runtime/sim/README.md`). One seed gives one interleaving and one trace,
byte for byte. The compiler links `lib/libgoo_runtime_sim.a` in place of the
production runtime. The design is
`docs/superpowers/specs/2026-12-12-hybrid-quantum-replay-design.md`.

- **Flags** (`goo --help`; refused with a one-line error when `--sim` is
  absent or the value is out of range; tested by the `flag_*` rows of
  `tests/cli/cli_test.sh` in `make test`, which is not part of `make verify-core` or CI):
  `--seed=<n>` (default 1), `--trace-dir=<dir>` (default `./goo-sim-traces`,
  the trace is `<dir>/<seed>.trace`), `--sim-workers=<n>` (1..16, default 8).
  `goo test --sim` adds `--seeds=<n>` (1..1,000,000) and `--first-seed=<n>`.
  `goo build --sim` refuses `--seed`, `--trace-dir` and `--sim-workers` (a
  `--sim` binary reads its seed from `GOO_SIM_SEED`, and so on). Tested by
  `sim_run_pass`, `sim_run_replays`, `sim_build_binary`, `test_sim_all_pass`
  and `flag_build_seed` (and two more `flag_build_*` rows) in `make test` (the
  CLI suite), which is not part of `make verify-core` or CI.
- **Verdicts.** The exit code is the verdict: 0 pass, 2 runtime deadlock,
  10 deadlock, 11 invariant, 12 step limit, 13 time limit, 14 replay mismatch,
  15 table limit. The header label of a trace can differ for a runtime
  deadlock (it reads `verdict=exit`), so read the exit code. The replay line
  that `goo run --sim` prints names the verdict from the exit code, and an
  `os.Exit(2)` reads as `runtime-deadlock-abort` there too. The line is
  paste-ready: it keeps `--trace-dir=<dir>` when the user set it and ` -- <args>`
  when the program has arguments, and it quotes each word that a shell would
  split (`sim_shell_quote`). Tested by `sim_deadlock_verdict`,
  `sim_time_limit_busy_main`, `sim_replay_line_pasteable`, `deadlock_seed` and
  `step_limit_seed` in `make test` (the CLI suite), which is not part of
  `make verify-core` or CI. Gated by `//tests/sim:sim_entry_test`.
  **Open follow-up:** wrap the CLI suite (`tests/cli/cli_test.sh`) in a Bazel
  gate, so that these rows run in `verify-core`.
- **Scratch stack slots live in the entry block.** The code generator puts
  the temporaries of a loop body (the channel send temporary, the receive
  result, the array index base, and so on) in the entry block of the
  function, so a loop takes no new stack on each iteration. On main this
  matters most under `--sim` (256 KiB stack), and in a goroutine in a normal
  build too: a goroutine that did 100,000 buffered send/receive pairs died with
  "fatal error: stack overflow" (1 MiB). Gated by the golden fixture
  `examples/chan_loop_stack.goo` (`//examples:golden__chan_loop_stack`) and
  `//tests/probes:alloca_in_entry_probe` (the IR of
  `tests/sim_cli/loop_scratch.goo`). The self-test of both new probes and
  of the guard-page probe is `//tests/probes:sim_regression_selftest`.
- **The worker count is fixed at 8** under `--sim` (`--sim-workers=N` changes
  it). `GOMAXPROCS` and the CPU mask do not reach a `--sim` run. Gated by
  `//tests/probes:sim_quantum_machine_probe` (identical traces under
  `GOMAXPROCS=1`, `GOMAXPROCS=16` and `taskset -c 0`).
- **The trace.** Line 1 is a header with `workers=` and `hash=` before
  `verdict=`. A record is 56 bytes. `hash=` is a running hash over EVERY record
  ever written, not only the 65,536 records that the ring keeps. Gated by
  `//tests/probes:sim_quantum_hash_probe`.
- **One seed drives every draw:** the scheduler's pick, the seeded
  preemption, `sim_wake_one` and the quantum sampling. The seed reaches the
  schedule through the scheduler's pick, the seeded preemption and
  `sim_wake_one`. The quantum sampling draws from the same stream, but the
  quantum calls do not choose the order. Gated by
  `//tests/probes:sim_quantum_seed_probe` (the seed reaches the draws) and
  `//tests/probes:sim_quantum_schedule_probe` (the seed reaches the
  scheduler's choice). Replay is gated by `//tests/probes:sim_quantum_replay_probe`,
  which a clock outside the seam turns red.
- **`goostd/quantum`** is a Qiskit-shaped circuit API over the `qsim` C
  state-vector kernel (`include/qsim.h`, up to 20 qubits). At most 64 qsim
  states can be live at once (`GOO_QSIM_MAX_HANDLES`): a 65th concurrent `Run`
  panics with `qsim: no free handle (the table holds 64 states)`. In a
  production run the sampling seed is `GOO_SEED` (a decimal uint64; a
  malformed value ends the process with exit 64). Gated by
  `//tests/unit:qsim_test` (the kernel), `goostd/quantum/quantum_test.goo`
  (the package) and `//tests/probes:sim_quantum_panic_probe` (its panic
  messages) and `//tests/probes:goostd_quantum_test_probe` (`goo test` and
  `goo test --sim --seeds=3` of the package). The kernel gate `//tests/probes:sim_quantum_kernel_probe`
  checks the demo's scan optimum against the smallest eigenvalue of the
  Hamiltonian within 1e-6 (-1.857275).
- **The demo** `demos/hybrid_replay/` (a parallel VQE for H2, 100 seeds take
  about 13 s on the development machine) replays from one seed. See its
  README. Gated by the five `sim_quantum_*` probes above and
  `//tests/probes:sim_quantum_selftest`.

**Environment variables** that the simulator reads: `GOO_SIM_SEED`,
`GOO_SIM_TRACE_DIR` and `GOO_SIM_WORKERS` (set by the driver), and
`GOO_TEST_QUIET=1`, which the `goo test --sim` driver sets so that each test
binary prints no `ok` or `FAIL` line of its own (the driver prints one summary
line for all seeds). `GOO_SEED` is the seed of the quantum sampling in a
PRODUCTION run (see above). The program's own environment (`os.Getenv`) and
its files are input that the host decides: a replay is exact only with the
same environment and files.

**Not explored, on purpose.** No data race on plain memory is explored (only
seam calls are scheduling points). `far` is refused under `--sim`
(tested by `sim_far_refused` and `sim_far_refused_transitive` in `make test`,
which is not part of `make verify-core` or CI). There is no QPU, no wall
time and no speed claim. The Qiskit comparison is absent: not measured, needs
the owner's approval to install Qiskit.

**Known limits** (each is a fact, not a promise):

- Under `goo test --sim`, a real deadlock reads `time-limit` on about half the
  seeds (seeds 1..20 of `tests/sim_cli/pkg_deadlock`, 2026-12-12: 10 trace
  headers read `verdict=exit`, 10 read `time-limit`). Under `goo run --sim`,
  `tests/sim_cli/deadlock.goo` (a main that waits on an empty channel) exits 2
  on 20 of 20 seeds (gate: `sim_deadlock_verdict` covers one seed only).
- Goo's `Printf` has no width or precision (`%.6f` is refused). `%f` prints 6
  decimals, as in Go. `Sprintf` has no `%q` and no `%v` for a map.
- A shim call nested in a map-index assignment target does not resolve when
  the package is imported. `goostd/quantum/quantum.go` carries a workaround
  and a comment.
- **The simulator stack is 256 KiB for every simulated thread, main
  included** (production main has 8 MiB, a goroutine 1 MiB). A deep recursion
  on main can pass in production and overflow under `--sim`. Each stack has a
  `PROT_NONE` guard page below it, so an overflow ends the run with SIGSEGV
  (exit 139, `crash-139`), never a wrong result. Gated by
  `//tests/probes:sim_stack_guard_probe`.
- `goo test` does not test an imported goostd package as an import. The demo
  gate covers `quantum` as an import.

## `--target-cpu`

`goo --target-cpu=<cpu>` builds for one CPU: an LLVM name such as `haswell`
or `znver3`, or `native` for the build machine (its CPU name AND its feature
string, as clang's `-march=native`). Without the flag the CPU is generic
x86-64 (SSE2), so a program runs on any x86-64 machine. The CPU reaches the
backend and the optimizer's cost model, so at `-O2` a loop can vectorize with
256-bit AVX registers. A program built for a CPU runs only on machines that
have its features.

LLVM cannot validate a CPU through its C API, and it handles a bad one badly:
an unknown name prints "not a recognized processor" and silently builds for
the generic CPU, and a CPU that cannot run the triple (`i386`) ends in an
`LLVM ERROR` that exits the process. So `codegen_set_target_cpu` compiles an
empty function for the CPU in a FORKED CHILD first, and any complaint becomes
one `goo: error: --target-cpu=<cpu>: ...` diagnostic. An empty value is
refused. `--emit-llvm` IR does not record the CPU.

Gated by `//tests/probes:target_cpu_probe`
(`scripts/target_cpu_probe.sh`), which disassembles
`tests/target_cpu/axpy.goo` with the pinned `llvm-objdump`: the haswell build
must use ymm registers in `axpy`, and the default and `x86-64` builds must
not. `target_cpu_selftest` proves the probe can go red. Both need an x86_64
host with AVX2 to run the haswell build.

## Linking

`bin/goo` links a program by forking the system C toolchain: `gcc` on Linux,
`clang` on macOS, found on `PATH` (ADR 0006: a named prerequisite, as Rust's
`cc` is). `--linker <prog>` and `--link-flag <flag>` override it. When the
linker is not found, goo says so: `goo: error: linker 'gcc' not found on
PATH; install a C toolchain, or name one with --linker`. A linker that runs
and fails still prints the whole command.

**The hermetic recipe** links with the downloaded toolchain and no host C
toolchain at all:

    goo -o prog prog.goo --linker=<llvm>/bin/clang \
        --link-flag=--sysroot=<@llvm_sysroot>/sysroot \
        --link-flag=-fuse-ld=lld --link-flag=--rtlib=libgcc

Measured 2026-12-12: it links and runs, and only the C start files change
(host GCC against the sysroot's GCC 13). It does NOT lower the glibc floor:
either way a program needs glibc 2.38 or later, because
`libgoo_runtime.a` is compiled against the sysroot's 2.39 headers. Bundling a
linker by default was measured and deferred (ADR 0006 addendum): the
downloaded `lld` is 213 MB and `clang` 282 MB, against `bin/goo`'s 66 MB, for
no safety gain. Gated by `//tests/probes:hermetic_link_probe`, which also
checks through `--trace` that every C start file and shared library came from
the sysroot, and by `link_flags_probe` (the missing-linker message, with `gcc`
absent from `PATH`).

## Diagnostic format

Every user-facing compiler error and warning prints
`<file>:<line>:<col>: <severity>: <message>`, or `goo: <severity>: <message>`
when no position exists. When the source is registered, a snippet follows:
`%5d | <line>` and a caret line `      | <pad>^`. The column is a byte
offset, and the caret pad copies the tabs of the source line. Parse errors
print `syntax error, unexpected '<tok>'` at the rejected token. All of it goes
through `diag_emit` (`src/errors/diagnostic.c`). Lexer errors and the
in-memory `_testmain` file carry no snippet, on purpose.

A `  help: ` line is optional, and it holds a PASTE-READY fix or it is absent.
The text comes from the user's own call text. Where no correct fix exists (a
chained call, a package-level statement) the compiler prints no help.

Gated by `//tests/probes:diag_format_probe` (`scripts/diag_format_probe.sh`) in
`//:verify_core`. It checks the header grammar and the exact snippet and caret of the fixtures
in `tests/diag_format/format/`, and it builds each
`help/NAME.fixed.goo` to prove the help compiles. `diag-format-selftest`
(`//tests/probes:diag_format_selftest`) feeds it mutated stderr and bad help fixtures. The gate fails on zero
fixtures.

## Stdlib model

Two layers, both gated by `scripts/check_stdlib_coverage.sh` in verify-core:

- **C shim packages** (`fmt`, `os`, `time`, `sync`, ...): declarative
  signature table in `src/types/shim_signatures.c`, implementations in the
  runtime archive (`src/runtime/`).
- **Vendored source packages** (`strings`, `strconv`, `unicode/utf8`, `io`,
  `bytes`, ...): real Goo/Go source under `goostd/`, resolved via GOOROOT
  (bare import = GOOROOT-then-local; `./name` = source-dir only).

`os.ReadFile` returns `![]byte`, as Go's returns `[]byte`, so `data, err :=
os.ReadFile(p)` ports unchanged; convert with `string(data)`. It returned
`!string` until 2026-12-12, so older Goo code that compares or concatenates
the result as a string needs `string(...)`. The slice takes over the runtime's
read buffer (no copy).

`os.ReadLine()` returns one line of standard input as `!string`, without its
line ending. It removes the `\n` AND a `\r` before it, so a CRLF file and an LF
file give the same lines. This is by design (owner decision, 2026-12-20): a
caller that needs the raw bytes reads with `os.ReadFile`. It is a Goo function
with no Go equivalent.

`math.Log` (and each `math` function that the C library backs) can differ
from Go's in the last bit: Goo calls the C `libm`, and Go has its own code.
Measured 2026-12-20 on main at 904f5475, 100,000 inputs: 7,322 results of
`math.Log` differ by one unit in the last place, and glibc equals Goo on all
of them. This is an expected library difference, not a defect (owner decision
D4, 2026-12-20). A test compares with a tolerance, never bit for bit, unless
a fixture says that it needs identical bits. A port of Go's algorithms is
tracked in #552, and that change must update this paragraph. `math` has nine
functions (`Sqrt`, `Pow`, `Abs`, `Min`, `Max`, `Exp`, `Log`, `Sin`, `Cos`);
`Tanh` and the others are absent (#550).

`math/rand` is a third kind: a Goo-AUTHORED package in `goostd/rand` with Go's
API, NOT vendored source. Its generator is SplitMix64, so a seed gives a
different sequence than Go's, and the shared generator starts at seed 1 (Go
before 1.20). `Read`, `ExpFloat64`, `NormFloat64` and `NewZipf` are absent.

A shim package that exports a TYPE WITH A METHOD SET (`sync.Mutex`,
`time.Time`, `testing.T`, `os.File`) cannot use the signature table — it has
no way to spell a receiver — so it gets a bespoke `seed_<pkg>_package_exports`
in `src/types/type_checker.c`, wired into BOTH the main-import path (`goo.c`)
and the vendored-own-import path.

A seeded method has no Goo source, so nothing implements it. Codegen emits an
ADAPTER under the ordinary mangled package symbol
(`codegen_get_or_emit_shim_method_adapter`), which is what lets the direct
method-call path and the interface thunk builder both resolve it with no
special case. `os.File.Write` is the first.

## Memory model

**ARC ships and is ON by default.** ADR 0002
(docs/adr/0002-memory-model-arc-with-escape-analysis-elision.md, accepted
2026-07-28) chose automatic reference counting with the existing escape
analysis as the elision pass, and PRs #258–#286 built it.
`GOO_ARC_RELEASE=0` is the KILL SWITCH, not the default — it leaves the
release plan NULL and emits no release at all, which is what every "control"
figure below was measured with.

Measured 2026-08-02, three builds in ONE sitting, on `bench/daemon/daemon.goo`
(docs/adr/0005-measurements/scale-400k.md):

| 400,000 requests | peak RSS | in use at exit / 2,000 req |
|---|---|---|
| `GOO_ARC_RELEASE=0` (control) | 793,248 KB | 2,866,207 bytes / 88,003 blocks |
| **default, ARC on** | **26,276 KB** | **82,207 bytes / 4,003 blocks** |
| Go, same program | 8,232 KB | — |

96.7% of peak reclaimed; 1,433 → 41 bytes retained per request; 3.19x Go's
peak RSS, where ADR 0002's opening measurement was 81x. valgrind: 0 errors.

Re-measured 2026-11-27 for PR #376 (append allocates a new array instead of
`realloc`), four compilers in ONE sitting, same output-path length. valgrind
reported 0 errors on every row:

| compiler | ARC on: in use at exit / 2,000 req | ARC on: peak RSS, 400,000 req | `GOO_ARC_RELEASE=0`: in use at exit | `GOO_ARC_RELEASE=0`: peak RSS |
|---|---|---|---|---|
| main (`realloc` in append), checkout bin/goo | 82,204 bytes / 4,003 blocks | 26,944 KB | 3,480,204 bytes / 102,003 blocks | 930,676 KB |
| main, 939f2ffa built fresh | 82,204 bytes / 4,003 blocks | 26,496 KB | 3,480,204 bytes / 102,003 blocks | 932,992 KB |
| 719a1c58 (no array freed after growth) | 402,204 bytes / 10,003 blocks | 107,200 KB | 3,800,204 bytes / 108,003 blocks | 1,007,552 KB |
| fix/append-alias-sound (replaced array freed) | 82,204 bytes / 4,003 blocks | 27,008 KB | 3,800,204 bytes / 108,003 blocks | 1,007,552 KB |

THE 2026-08-02 CONTROL ABOVE IS STALE. Its 88,003 blocks are not what main
measures today: the fresh build of 939f2ffa and the checkout binary agree
on 102,003, so the binary is not the cause. The 6,000 blocks between main and
this branch with release OFF are the replaced arrays, which only the ARC
release frees now. `//tests/probes:arc_daemon_blocks_probe` gates the ARC-on block count
(budget 4,043, the measured 4,003 + 1%).

**Quote bytes, or re-measure all builds together.** A control drifted 5.6%
between two sittings, which made cross-session percentages non-comparable.
Read the BLOCK COUNT first — `main` reads `os.Args` and the runtime copies
`argv[0]` to the heap unfreed, so the byte total moves with the output path
length while the block count holds. The figures in this section are for a program with NO goroutines: each scheduler worker now owns a heap `goo_thread_t` that no production path frees (`goo_scheduler_shutdown` is never called), so a program that uses goroutines holds N more blocks in use at exit, one per worker.

### What is NOT reclaimed

- **Reference cycles leak.** ADR 0002 names this as the real cost, with no
  cheap fix. Swift ships the same way.
- **Every local with a method set is unreleasable** — `sync.Mutex`,
  `bytes.Buffer`, `os.File`, any user struct with methods. This is the
  CALLEE_VALUE ceiling, named at include/escape_core.h and load-bearing
  (discarding the taint dangled a receiver). **MEASURED 2026-08-02: 138
  locals, 13.1% of those refused for a named escape cause — fifth, not
  first.**
- **A call to a callee the analysis cannot see marks its arguments**, soundly
  and without evidence. That is `CALL_OPAQUE`, and it is the largest reason in
  the corpus at **578 locals** — against `CALL_RETAIN`'s **86**, which is the
  only one backed by a `param_escape` measurement, and `CALL_VARIADIC`'s 12.
  **87% of what the old single `CALL_RETAIN` bit reported was the analysis
  declining to answer, not a measured escape.**
  **216 locals are refused ONLY by a no-evidence mark** (all reading
  `RELEASE_NO_ESCAPES`), which is the upper bound on what precision here would
  unlock, against 325 released today (365 before the 2026-11-24 ownership
  fixes, docs/adr/0005-measurements/2026-11-24-arc-ownership.md).
  **The reachable fix is NARROWER than 578 suggests**: the dominant opaque
  callees are builtins and type conversions (`make`, `rune`, `uint64`, `int`),
  and most of their arguments are integers no release path would free. Decide
  the whitelist one builtin at a time, with a row each — `panic` genuinely
  propagates and `copy` writes one buffer into another.
  **MOSTLY FIXED 2026-12-12 (fix/arc-escape-types), without a whitelist.**
  Two engine faults inflated it. `make` and `new` take a TYPE as their first
  argument, and the taint engine had no arm for a type node, so its default
  answered "every site": ONE `make` refused EVERY local in its function. And
  the engine was type-blind, so an integer argument to a conversion, or a
  float stored into a slice, carried the taint of whatever it was computed
  from. A type node now has no taint, and neither does a bool, integer,
  float or char VALUE (Goo has no uintptr). The operand of `&` and the base
  of a selector are places, not values, and keep their taint: the first
  version of the scalar rule dropped `&y` on an int and left a global
  pointing at a dead stack slot (four arc_uaf fixtures, valgrind red, caught
  by verify_core). `make([]T)` and `make(map)` are also OWNED now, as a
  literal is; `make(chan)` is not. Census of examples/ and bench/, PR B's
  compiler against this one: RELEASE_OK 398 -> 533, RELEASE_NO_ESCAPES
  1,263 -> 691, CALL_OPAQUE 717 -> 191, UNCLASSIFIED 669 -> 239,
  CONTAINER_STORE 48 -> 14, and no local lost a release. The MNIST trainer
  that found it peaks at 100 MB, down from 139 MB (Go: 94 MB). The figures
  above this paragraph predate it.

  Full tables, and the severe limit that all of this counts LOCALS and not
  BYTES, in docs/adr/0005-measurements/reason-census.md. Re-take with
  `./scripts/arc_reason_census.sh`, or read any one program with
  `GOO_ARC_DEBUG=1 ./bin/goo -o /dev/null prog.goo`, which prints a verdict
  AND its reason set for each local.
- **An address-taken local whose address may escape is heap-promoted.** Both
  must hold (function_codegen.c:13-30): the address is taken (an explicit
  `&x`, or an implicit `&t` through a pointer-receiver call), AND it may
  escape. "May escape" means `local_escape` marks the local, or the receiver's
  `param_escape` summary says the receiver or result escapes, or the function
  has a `go` statement, or no verdict applies (a parameter, a function
  literal). A `go` statement alone, with no address taken, promotes nothing.
  The slot is allocated at the declaration, so a loop gets one block for each
  iteration, and no release path frees it (a fact about the code).
  MEASURED 2026-11-24: the daemon (no `&`) has 0 block delta, 4,003 blocks on
  both builds. One probe, an explicit `&x` stored in a global, 1,000 calls,
  leaves 1,000 blocks (24,000 bytes), where `main` left a dangling slot. The
  pointer-receiver and `go` triggers use the same allocation path and were NOT
  measured separately.
  docs/adr/0005-measurements/2026-11-24-addr-promotion.md.
  **A pointer-receiver METHOD VALUE is promoted like the call it stands for**
  (fix/method-value-promote, 2026-12-12). `f := t.reg; f()` with
  `func (t *T) reg() { G = t }` left G pointing at a dead stack slot on main:
  local_escape never marks a call through a local (`f()`), so the method's
  retention was invisible, and only the call path asked param_escape. A
  method value is now forced to the heap when param_escape says the method
  keeps or returns its receiver (or has no answer), and always when the
  method is promoted through an embedded field (no summary), or its receiver
  type is unknown. A method value taken THROUGH A POINTER (`p := &t; g :=
  p.reg`, `(&t).reg`) is caught by local_escape instead, which marks the
  base of a function-valued selector on a pointer, since codegen cannot
  follow p to t. Fixtures tests/arc_uaf/recv_method_value{,_int,_embed,
  _alias,_paren}.goo, valgrind red before.
  Cost: none measured. examples/method_value_probe.goo holds 7 blocks at
  exit on both builds, and a method value whose method keeps nothing emits
  the same IR on both (t stays on the stack).
- **A method value's environment is released (fix/method-value-env,
  2026-12-12).** `g := t.get` heap-allocates a cell holding the receiver (a
  pointer, or a COPY of T for a value receiver), and until this fix nothing
  freed it: 1,000 iterations with two method values left 2,000 blocks. A
  method value is now an OWNED binding (release_decision.c,
  is_method_value, which mirrors codegen's field-versus-method test, so a
  func-typed FIELD read `s.cb` is never owned), and the release frees FIELD 1
  of the `{ thunk, env }` pair. Calling g never hands the cell anywhere: the
  thunk loads the receiver out of it. Refused as for any owned value: `return
  g`, `go`, `defer` in a loop, a store, a rebind while another local holds
  the old env (rows 109-118). Gated by arc_release_probe (560,000 bytes
  leaked with release off, 0 on). The receiver itself stays refused. An
  owned method value still counts as HOLDING its receiver in has_alias, as a
  composite literal counts its elements: a value-receiver method value
  copies a slice or string header that shares the buffer, so `g := xs.n; xs =
  L{...}` must not free the array g reads (row 119,
  tests/arc_uaf/method_value_rebind.goo). CLOSURE environments still leak
  the same way; a func literal is not an owned binding.
- **A multi-assign target gets no store release.** `a, b = x, y` stores
  without freeing what the slots held. A LEAK, never a use-after-free, and
  untested rather than proven absent.
- **The earlier arrays of a growing slice are freed only for a RELEASE_OK
  local.** `append` never frees the old array when it grows (PR #376):
  another slice may share it. Codegen frees it at `L = append(L, ...)` when L
  reads RELEASE_OK, and condition 7 now runs for a self-appended local (no
  other local's value names L, and no `range` over L has the append in its
  body, and the address `&L` is not taken -- condition 8). EVERY OTHER
  self-appended slice leaks its earlier arrays: one that escapes (is
  returned, stored, passed to a retaining call), is aliased, or has its
  address taken. Whether a FREE is sound rests on the condition 7 and 8
  argument in release_decision.c's decide(), not on this bullet: the first
  version of the free had a use-after-free that every gate passed. MEASURED
  2026-11-27, 1,024 ints appended to
  an empty slice that is RETURNED: 16,552 bytes in 11 blocks on this branch
  and on 719a1c58, against main's 8,208 bytes in 1 block. The bound: less
  than the bytes of the final array, plus one block for each doubling. The
  daemon's `parts` is RELEASE_OK, so the daemon is back to 4,003 blocks (the
  table above).
- **A local with an explicit `&L` or a closure capture is never released
  (condition 8).** `&L` lets a callee or a pointer write into L's slot a
  value no binding records.
  Before fix/append-alias-sound this was a LIVE USE-AFTER-FREE ON MAIN on two
  paths that predate PR #376: the exit release (`set(&xs, v)` with
  `*p = v`, then `return len(xs)` freed the caller's v; also `p := &xs;
  *p = v`) and the store release of a rebound string (`setS(&s, other);
  s = s + "x"` freed other's buffer). tests/arc_uaf/addr_callee_*.goo and
  addr_local_exit.goo; all four fail with main's bin/goo. A named holder
  (`p := &xs`) reads RELEASE_NO_ALIASED, every other explicit `&L` or
  closure capture reads RELEASE_NO_ADDR_TAKEN. An IMPLICIT address is not
  seen (see the next bullet). Cost on the 641-program census: RELEASE_OK 366
  -> 360, all six value-struct literals whose slot codegen never released.
- **A method value counts as an address of its receiver (condition 8).**
  A pointer-receiver METHOD VALUE takes `&s` implicitly: `s := L{...};
  m := s.set; m(v); return len(s)`, with `func (l *L) set(o L) { *l = o }`,
  freed the caller's v at exit until fix/arc-method-value
  (tests/arc_uaf/method_value_set.goo, red under valgrind on main). The
  freshness scan now marks the root local of every selector used as a value
  whose type is a function (or is unknown): `m := s.set` reads
  RELEASE_NO_ALIASED, `apply(s.set, v)` RELEASE_NO_ADDR_TAKEN. A direct
  call `s.set(v)` is not a method value and keeps its verdict. WHAT IT
  COSTS: value-receiver method values and a pointer local's method value
  are refused too, because telling them apart needs a method lookup.
  Measured 2026-12-12 on the census corpus: 3 locals, RELEASE_OK 401 -> 398,
  all in examples/method_value_probe.goo (`pc`, `c2`, `c3`), and no other
  verdict changes. No use-after-free class is known open as of this fix.
- **LATENT: `&s.f` with no index is not an address of s.** `set(&s.f, v)`
  and `p := &s.f; *p = v` leave s RELEASE_OK (reviewed and measured
  2026-12-12). Harmless TODAY only because no release frees a struct's
  fields: a value struct literal is never released, and `s := &S{...}`
  is released with `dtor=none` (valgrind clean on both). The day a struct
  release frees its string, slice or map fields, this frees the caller's v.
  Extend `addr_root_name` (returns_fresh.c) before or with that change.
- **A slice owns its elements only if nothing else can write its array.**
  The exit walk of a slice's elements (`owns_elems`) frees every slot, so a
  value any other path put there is freed with it. Until fix/arc-elem-store
  each of these freed the caller's v (tests/arc_uaf/elem_*.goo, each red
  under valgrind on main): an index store `xs[0] = v`; an element address
  `p := &xs[0]; *p = v` or `set(&xs[0], v)`; an alias or view `ys := xs;
  ys[0] = v`, or an address through one, `ys := xs[:]; q := &ys[0];
  *q = v`; an append that is not a self-append, `append(xs[:1], v)`, which
  writes slot 1 in place; a nested or field store `q[0][0] = v`,
  `b.f[0] = v`; and a callee that writes its argument, `fill(xs, v)`.
  release_decision now records every such write, finding calls and appends
  through returns_fresh_calls, the same complete scan condition 8 uses.
  WHAT IT COSTS: passing a slice to ANY callee refuses its element
  ownership, because no summary says what a callee does to a slice's
  elements. The exceptions are `len`, `cap` and `strings.Join`, each with a
  release_decision_test row, decided one callee at a time; a Goo callee that
  only reads still refuses (elem row 26). A bool, number or string argument
  is skipped by its type, the one type this module reads. Measured
  2026-12-11 on the census corpus: the same 7 slices own their elements
  before and after, and the reason census is identical. `&xs[i]` refuses
  all of xs (RELEASE_NO_ADDR_TAKEN, or RELEASE_NO_ALIASED for a named
  holder), not only its elements, because a self-append that outgrows the
  array would free memory the pointer still names.
- **No local of a METHOD is released.** The release plan is keyed by the
  bare function name and codegen asks for a method as `Type__name`, so a
  method never finds an entry. Until fix/arc-registry-method-key the
  method's entry was found instead by a FREE function of the same name
  declared after it, which took the method's verdicts and freed live memory
  (tests/arc_uaf/method_plan_collision.goo). Methods now get no entry; a
  free function always gets its own.
- **An unbound temporary has no release site at all.** `return
  len(strings.ToUpper(x))` leaks 32 bytes with release OFF and ON.
- **The residual 82,207 is a conditional hand-over** — `f` reaches
  `counts[strings.ToUpper(f)]` on one arm only, so it is owned on one branch
  and orphaned on the other, which one release site cannot express.

### Arenas

Opt-in `arena { ... }` regions predate ARC and their reach is NARROWER than
the syntax suggests. Measured (ADR 0002): an arena reclaims only the
allocation sites codegen emits directly in the block (`new`, `&T{}`) and that
`block_escape` proves non-escaping. Every allocation made through a runtime
helper — `append`, slice/map literals, string operations, and therefore EVERY
stdlib call — is untouched. Wrapping ordinary code in an arena can measure
identically to not doing so. ADR 0002 re-specifies `arena` as the user-visible
name for a PROVEN region, which is not yet implemented.

## Project Structure

- `src/` - Source code
  - `lexer/` - Lexical analysis
  - `parser/` - Syntax analysis and AST generation  
  - `ast/` - Abstract syntax tree definitions
  - `types/` - Type system and type checking
  - `codegen/` - LLVM IR code generation
  - `runtime/` - Runtime system
  - `errors/` - Error handling
  - `test/` - Test framework
- `include/` - Header files
- `tests/` - Test files
- `examples/` - Example Goo programs
- `.taskmaster/` - Task management files

## Key Features (verified — every item is probe-gated in make verify-core)

- **Go-compatible core**: functions/methods/interfaces (method-set
  enforcement), structs + embedding (incl. qualified `sync.Mutex` and an
  embedded INTERFACE, which promotes its method set and dispatches
  dynamically — Go's `sort.Reverse` shape),
  packages (shim + vendored + local), goroutines/channels/select/close,
  defer (incl. in-loop), switch/type-switch, slices/maps/strings, os.Args,
  Go-parity nil and exit semantics.
- **Defer runs on panic** (#528): each function with a `defer` owns a
  `goo_defer_frame_t`, linked into a per-goroutine chain at entry and unlinked
  by `goo_defer_run` at each exit (`src/runtime/defer.c`). `goo_panic` and
  `goo_panic_n` end in `goo_panic_finish`, which runs the chain
  (`goo_defer_unwind_all`) and exits with code 2. There is no `recover()`. A
  panic inside a deferred call exits at once, and `os.Exit`, the deadlock
  abort, a stack overflow, a failed `GOO_ASSERT` and `GOO_PANIC_ABORT=1` run
  none. A runtime function MUST release its lock before it calls `goo_panic`,
  or a deferred call that takes the lock hangs. Gated by
  `//tests/probes:defer_panic_valgrind_probe` (15 programs under valgrind),
  the `defer_panic_*` golden fixtures and `//tests/unit/runtime:defer_test`.
- **Error unions** `!T` with `try`/`catch` (incl. value-yielding `catch =>`)
- **Nullable types** `?T` with `if let` / nil comparison
- **Comptime** blocks/values and inference-only monomorphized generics
- **Arena regions** `arena { ... }` with escape-analysis auto-promotion
- **Interface-target assertions** (`x.(I)`, `v, ok := x.(I)`, `case I:`)
  match against a closed-world list of struct implementers: the root scope
  plus every struct declared so far in any package (the checker's
  `decl_struct_types`). TWO KNOWN GAPS: packages compile before main, so an
  assertion inside a package cannot see a struct that main declares; and
  main finds a package type's methods through the package's exports, which
  leave out the methods of an UNEXPORTED type, so main's assertion on such a
  value misses. Go answers true in both. examples/iface_target_pkg.goo.
- **`goo test`**: runs `func TestXxx(t *testing.T)` in a package's `_test`
  files, with Go's output format and exit status (see the section above)
- **`io.Writer`**: `os.Stdout`/`os.Stderr` are real `*os.File` values, and
  `bytes.Buffer` is the second implementation. `fmt.Fprint/Fprintln/Fprintf`
  take any writer, including a user-defined one. Conversion to a named
  non-struct type (`IntSlice(x)`) works, so a named slice can carry a method
  set the way Go's does.
- **LLVM-based code generation** with real -O1/2/3 pipelines (differential
  gate proves -O2 IR differs and behavior matches)

The Task #22-era type-system frameworks (constraint inference, concept
generics, HKT, type-level programming, protocol-oriented programming) are
NOT in `bin/goo` (unlinked in P5.6, kept only behind standalone test
targets) — do not describe them as shipped features.

## Configuration Files

- `.taskmaster/config.json` - AI model configuration file (managed by models cmd)
- `.env` - API keys for AI providers (ANTHROPIC_API_KEY, etc.)
- `.cursor/mcp.json` - API keys for Cursor integration

## Grammar changes

- Any change to `src/parser/parser.y`, `src/parser/lexer_bridge.c`, or lexer token
  emission: use the **goo-grammar** skill (`.claude/skills/goo-grammar/`). Minimum bar
  even without the skill: `./scripts/grammar-tripwire.sh` must PASS (the exact counts
  recorded in `scripts/grammar-tripwire.sh`'s `EXPECTED_SR`/`EXPECTED_RR`) before AND
  after the change; any delta is stop-the-line (see the skill's conflict-ledger for
  the justified-delta procedure and the current baseline number).

## Language Standard

- We're using C23 in this project