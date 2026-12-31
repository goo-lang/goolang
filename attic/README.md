# attic/

Dead code preserved for reference — **nothing in this directory is built,
tested, or shipped**, and none of it is part of the v1 surface.

- `stdlib/` (6.4k lines) — an early aspirational Goo standard library. Its
  syntax predates the current grammar and does not parse with today's
  compiler. The real, tested stdlib surface is the C shim layer
  (`src/types/shim_signatures.c` + runtime) plus the vendored source
  packages under `goostd/` resolved via GOOROOT. Moved here in P5.6
  (docs/2026-07-08-v1-roadmap.md) rather than deleted so the intended API
  sketches remain browsable.

- `status-docs/` — pre-audit status documents (P5.9). These claimed "100%
  test pass", "systems programming ready", completed LLVM/interface/memory-
  safety integrations, etc. The 2026-07-08 v1 audit showed the claims false
  or describing frameworks that were never reachable from `bin/goo` (and
  were unlinked in P5.6). Kept verbatim as a record of what was claimed.

  Three subdirectories were added by the 2026-08-17 truth pass. Every file in
  them advertised a feature that does not reach `bin/goo`:

  - `status-docs/language/` (2 files) — `COMPILATION_STATUS.md` ticked
    REPL, code completion, VS Code extension, LSP, Debug Adapter Protocol,
    performance monitoring, time-travel debugging and hot reload as ✅
    working; all of them are unlinked. `README_GOO_LANGUAGE.md`'s headline
    examples do not compile: `if user? { ... user!.name }` is a parse error
    (the live syntax is `if let`), and `!Error` is an unknown type.
  - `status-docs/features/` (5 files) — `repl.md`, `hot_reload.md`,
    `time_travel_debugging.md`, `performance_monitoring.md`,
    `enhanced_error_reporting.md`, for the `src/ide` and `src/errors`
    modules quarantined in the same pass.
  - `status-docs/task-reports/` (11 files) — "COMPLETION REPORT" documents
    for IDE integration, the performance dashboard, LSP navigation, syntax
    highlighting, dependent types, contract programming and proof
    generation. None of these ships.
- `docs/` — the June-2026 aspirational design suite (architecture, safety
  system, performance guarantees, killer features, WebAssembly, stdlib
  guide, developer experience, ...). These describe **intended designs,
  not verified behavior**. The living documents are `docs/01-VISION.md`,
  `docs/02-LANGUAGE-SPECIFICATION.md` (divergences are recorded there with
  locking tests), the dated roadmaps/specs under `docs/`, and `README.md`.

- `src/` (40 files, 30,732 lines) — subsystems that linked into **nothing**:
  not `bin/goo`, not `bin/test_runner`, not `lib/libgoo_runtime.a`. Moved here
  on 2026-08-17. `attic/tests/` and `attic/examples/` (24 files) hold the test
  and demo sources that only these modules fed.

  | Directory | files | What it claimed to be |
  |---|---|---|
  | `src/package/` | 10 | IPFS client, IPNS manager, P2P discovery, reputation system, AI cache, crypto verifier, `goo.mod` parser |
  | `src/concurrency/` | 9 | work stealing, NUMA scheduling, structured concurrency, dynamic chunking |
  | `src/async/` | 5 | async streams, reactive programming, transparent async, async resources |
  | `src/security/` | 5 | capability security, crypto, auditing, security patterns, security framework |
  | root | 5 | macro hygiene/safety, dependency analysis, auto-parallel analysis, `main.c` |
  | `src/types/` | 3 | taint analysis, protocol-oriented, runtime-optimization integration |
  | one each | 3 | `comptime/advanced_macro_system.c`, `errors/error_recovery.c`, `runtime/actor_system.c` |

  **Read the security code as a warning, not as a starting point.** The names
  promise guarantees the bodies never gave: `crypto_encrypt` was a `memcpy` of
  the plaintext, key generation was `rand() % 256` per byte, and package
  "signing" was a SHA-256 of `"hash:keyid:time"` with no private key anywhere.
  Its last commit with real content was 2025-06-16.

  **Two `system()` calls live in `package/ipfs_client.c`** — `system("ipfs
  daemon &")` at line 119 and `system("pkill ipfs")` at line 133. Neither is
  command injection: both strings are fixed literals with nothing interpolated.
  Both do resolve their binary through `$PATH`, so a writable directory earlier
  in `$PATH` substitutes the binary — and `pkill` kills by process NAME, so it
  reaches processes outside this program. They are harmless today only because
  nothing compiles this file.

  Anything resurrected from here must use `fork()` + `execvp()` on an argv
  vector, never `system()`. `src/codegen/codegen.c` already holds the worked
  example and the reasoning (P3.11): the shell also word-splits unquoted paths,
  which silently broke any output path containing a space.

  93 orphan Makefile stanzas (~200 lines) and 24 `.PHONY` names went with them
  — every one a standalone demo or test target that no gate ran, and two of
  which (`lsp-enhanced`, `test-capability-security`) already failed to build.
  The `BLOCKS_CC`/`BLOCKS_CFLAGS`/`BLOCKS_LDFLAGS` clang `-fblocks` path lost
  its last user in the same pass.

  A second pass the same day moved 35 more files (25,348 lines) that compiled
  into `bin/test_runner` but into no shipped binary: 24 `src/types/` frameworks
  (constraint inference, concept generics, HKT, type-level programming, flow
  analysis, reference manager, resource manager, bounds verifier, proof
  generation, `escape_analysis.c`), the 7-file `src/ide/` tree (REPL, hot
  reload, time-travel debugger, performance monitor), 5 `src/comptime/`
  optimisation modules, and the 3 root macro files. `bin/test_runner` itself is
  gone: its five unit-test files tested exactly those frameworks and never
  invoked `bin/goo`, so `make test` is now `test-cli` alone. Six standalone
  targets that broke with them (`test-reference`, `test-flow`,
  `test-hot-reload`, `test-time-travel-debug`, `test-performance`,
  `test-hardware-aware`) were removed, and `CLAUDE.md` no longer advertises the
  first two.

  **The invariant this leaves: `src/` holds what SHIPS, or what a GATE
  exercises.** `src/` went from 147 `.c` files to 71. Of those, 58 link into
  `bin/goo`.

  **Not moved in that pass**, though they met the same "unlinked" test:
  - `types/proof_smt.c`, `types/proof_obligations.c`, `types/proof_reporting.c`,
    `types/contracts.c`, `types/dependent_types.c`,
    `types/symbolic_expression.c`, `errors/ergonomic_errors.c` and
    `types/runtime_optimization_simple.c` — moved on 2026-12-29, see the entry
    below.
  - `src/ide/lsp_enhanced.c` — kept then; moved to `attic/src/ide/` later, see
    the entry below.
  - `src/main_minimal.c` — builds `bin/goo-analyzer` via `make analyzer`.
  - `src/main_simple.c` — builds `make test-main`.

- The proof, contract and dependent-type drafts (8 `.c` files, 4,263 lines, and
  6 headers, 2,647 lines, moved 2026-12-29) — `src/types/contracts.c`,
  `dependent_types.c`, `proof_obligations.c`, `proof_reporting.c`,
  `proof_smt.c`, `symbolic_expression.c`, `runtime_optimization_simple.c` and
  `src/errors/ergonomic_errors.c`. None linked into `bin/goo` or into a runtime
  archive. Nine test and demo sources moved with them, and no gate ran those.
  `ergonomic_errors.h` stays in `include/`, because headers that tests still
  include need it.

  `proof_cache_create()` once ran a shell on its argument (fixed 2026-08-14 with
  `mkdir(2)`). The gate `proof-cache-shell-probe` pinned that fix, and it was
  removed here because it compiled only these files. Restore the script, its row
  in `tools/families.tsv` and its control patch from git history before
  `proof_obligations.c` returns to `src/`.

- `src/ide/lsp_enhanced.c` (moved 2026-11-08, found by snare) — the enhanced
  LSP server. Its link was already broken (undefined `parser_cleanup`), and it
  has two stack-overflow defects. Fix both before you restore it:
  - CWE-121: `char result[4096]` in `handle_completion` receives up to 6,389
    bytes from `generate_intelligent_completions` through unbounded `strcat`.
  - CWE-121: `strncpy(partial_word, current_line + start, end - start)` copies
    into `char partial_word[64]` with no bound on `end - start`. An
    identifier of 64 or more characters overflows it.
  The `lsp-enhanced` Makefile target and the MISRA and safety baseline rows
  for this file were removed with it.

- `include/` (26 more headers, 8,387 lines, moved 2026-12-29) — the headers that
  the passes above left behind. 24 of them had no user outside `attic/`, and two
  (`deadlock_prevention.h`, `types/constraint_inference.h`) had no user at all.
  The other headers of retired modules are still in `include/`, because a file
  under `tests/` or `scripts/` includes them. A file here still finds its header
  with `-Iattic/include -Iinclude`.

- `type_application` (removed from `src/types/types.c` and `include/types.h`
  2026-11-08, found by snare, CWE-131) — only `attic/src/types/hkt_auto_impl.c`
  called it. Its name-size count skipped the `", "` separator and the `"?"`
  fallback for an argument with no name, so `Vec<?>` wrote 7 bytes into 6.
  Restoring the HKT code means restoring this function from git history and
  fixing that count first. `TYPE_APPLICATION` stays: free, equals, and
  `program_dump.c` still handle it.

- `examples/` (22 more `.goo` files, moved 2026-12-12) — feature sketches
  from June 2025 that do not parse with today's grammar, and that no build
  file, gate or probe read: `actor_system_demo`, `auto_parallel_demo`,
  `capability_security_demo`, `code_specialization_demo`,
  `contract_programming_examples`, `crypto_security_demo`, `debug_demo`,
  `dependent_types_examples`, `enhanced_interface_examples`,
  `ergonomic_error_handling_demo`, `hardware_aware_demo`, `hot_reload_demo`,
  `memory_safety_demo`, `package_management_demo`,
  `performance_monitoring_demo`, `repl_demo`, `repl_syntax_demo`,
  `structured_concurrency_demo`, `syntax_highlighting_demo`, `systems_demo`,
  `taint_analysis_demo` and `transparent_async_demo`. Several describe
  features that never reached `bin/goo` (REPL, hot reload, contracts,
  capabilities). Dated plans and specs that name them describe history and
  were left as they are. `examples_parse_probe` now keeps `examples/` from
  collecting more: every top-level `examples/*.goo` must parse, except the
  deliberate rejects in `tests/examples_parse/reject-allowlist.txt`.

If you resurrect anything from here, it must come with a parse/type/run
probe wired into `make verify-core` — that is the bar everything shipped
has to meet.

- `templates/`, `demo-project/` and `tools/project_wizard/` (moved 2026-12-25)
  — three program templates from June 2025, the wizard that copies them, and one
  project that it made. No template parses with today's grammar, and they import
  packages that Goo does not have (`flag`, `context`, `database/sql`).
  Their READMEs call them "production-ready" and use a command `goo new` that
  does not exist. The `wizard` target of the Makefile went with them.

- `tests/auto_parallel/` (9 files, moved from the repository root 2026-12-25) —
  the tests of the auto-parallel code in `src/`. No build file reads them.
  `status-docs/auto_parallel_performance_report.txt` is the output of one of them.
  Its loop counts and speedups are constants in that test, not measurements.
