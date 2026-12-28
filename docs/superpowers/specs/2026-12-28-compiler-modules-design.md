# Modules for the compiler (Bazel targets as modules)

**Date:** 2026-12-28
**Status:** In progress. Adds the module form to the large-function roadmap of 2026-11-25
(branch `docs/large-function-refactor`).

## 1. The form of a module

A module is one Bazel target in `src/codegen` or `src/types`.

| Rust | Here |
|---|---|
| `pub` items | the header in `hdrs`, beside the code: `#include "src/codegen/backend.h"` |
| `pub(super)` items | a header `<module>_internal.h` in `srcs` |
| private items | `static` |
| `pub(in path)` | `visibility` |
| the dependencies of a crate | `deps` |

`layering_check` (the CI job `layering`) refuses the header of a target that `deps` does not
name, and an internal header outside its module. Bazel refuses a cycle.

C has no namespaces. A function that a module exports has the prefix of the module. A move
keeps the names that other files use already.

The header is beside the code, and not in `include/`. One label then gives the interface and
the implementation, so no target can take the header and forget the code. The older headers
stay in `include/` until their module moves.

## 2. Rules for a step

1. A step is a pure move. A repair or a new name for an existing export has its own commit.
2. The proof: `bin/goo` of both sides gives the same LLVM IR (-O0, -O2, -O3), the same
   executable and the same freestanding objects for each program of `examples/` and `tests/`.
   An older compiler is the control, and it must differ.
3. `nm` on the objects shows which files are still in a cycle.
4. One module or one group of leaves is one PR.

## 3. What a move touches besides the code

- `Makefile` `CODEGEN_SRCS`: the list of the sources is there too.
- The control patches in `tools/teeth/`. Regenerate the ones that name the file.
- `scripts/findings-baseline.*.tsv`. The gate accepts a moved finding. Take the rows of the old
  and the new file with `tools/findings_gate.py write ... FILE...`.
- The GCC analyser has a budget for each file. In a smaller file it goes deeper, and it can
  report code that did not change. Repair it, or show the analyser the invariant.
- `catalogue/diagnostics.tsv`, for `src/types` only: an id contains the file name.
- Scripts that copy or read one named file, such as `scripts/doc_claims_probe.sh`.

## 4. The cycles

Before this work, 17 files of `src/codegen` were in one cycle. A code generator is recursive,
so a part of that is structural. At the level of functions, five calls hold all cycles between
files:

- `src/codegen`: `codegen_generate_expression`, `codegen_generate_statement`
- `src/types`: `type_checker_resolve_pending_decl`, `type_check_expression`,
  `check_pending_type`

When a lower module calls these through a pointer in its context, no cycle between files stays.
This is the last step of a package, because each earlier step makes it smaller.

## 5. The modules of `src/codegen/codegen.c`

| Module | Functions | Lines | State |
|---|---|---|---|
| `:extern_symbols` | the table of the `extern "C"` names | 40 | done |
| `:backend` | target, IR, object, executable, optimizer | 850 | done |
| `:freestanding`, `:qasm3` | no change of code | | done |
| `:coerce` | conversion of a value to an LLVM type | 40 | next |
| `:equality` | `==` of strings, structs and type descriptors | 420 | next |
| `:alloc` | the arena stack and the routing of an allocation | 80 | next |
| `:wasm` | imports and exports | 80 | next |
| `:values` | the value table and the function frame | 200 | after #725 |
| `:map_slots` | keys and values of a map | 370 | after `:coerce` |
| `:codegen` | the program driver, then the lowering | 550 | stays |

The three largest functions (`codegen_generate_call_expr`, `type_check_call_expr`,
`type_from_ast`) wait until the open PRs that change them are in `main`.
