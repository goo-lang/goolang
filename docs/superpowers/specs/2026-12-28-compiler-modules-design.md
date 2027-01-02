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
name, and an internal header outside its module. Bazel refuses a cycle in `deps`. Neither sees a
call to a function that `codegen.h` declares, because every module includes that header. `nm` on
the archives of the targets shows these calls.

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

Before this work, 17 files of `src/codegen` were in one cycle. After the leaves there were 16, and
after `:interfaces` 13. After `:nullable` there were 12, and after `:arc_locals` 11. After `:function_frame` and `:instance_names` there are 9. But a cycle of files is a coarse fact. At
the level of functions, the recursive core is only 115 of 554 functions, in 9 files. 427 functions
cannot reach it. (The count comes from the text of the code, with a name as a call, so a function
pointer counts too.)

`value_scope.c` has no function of the core. The notes for ARC in `statement_codegen.c` kept it in
the cycle. They are in `:arc_locals` now, and `value_scope.c` is its own target.

`:arc_locals` asks the escape pre-pass one question: can an address in the
object live longer than the variable? It asks through a pointer in `CodeGenerator`
(`object_address_lives_on`), and it releases nothing without an answer. The pre-pass is the module
`:escape_prepass` now, below `:arc_locals`, so a call can replace the pointer.

`nullable_codegen.c` was in the cycle because of one function that nothing called. Look for a
caller before you move a function.

So the next step is not to break the recursion. It is to move the small helpers down. Then whole
files leave the cycle without a change of their own.

What stays is structural, because a code generator is recursive. Five calls hold the cycles
between files:

- `src/codegen`: `codegen_generate_expression`, `codegen_generate_statement`
- `src/types`: `type_checker_resolve_pending_decl`, `type_check_expression`,
  `check_pending_type`

When a lower module calls these through a pointer in its context, no cycle between files stays.
`:const_fold` does this for `type_checker_resolve_pending_decl`: it calls
`TypeChecker.resolve_pending_decl`, which `type_checker_new` sets.
This is the last step of a package, because each earlier step makes it smaller.

## 5. The modules of `src/codegen/codegen.c`

| Module | Functions | Lines | State |
|---|---|---|---|
| `:extern_symbols` | the table of the `extern "C"` names | 40 | done |
| `:backend` | target, IR, object, executable, optimizer | 850 | done |
| `:freestanding`, `:qasm3` | no change of code | | done |
| `:coerce` | conversion of a value to an LLVM type | 40 | done |
| `:equality` | `==` of strings, structs and type descriptors | 420 | done |
| `:alloc` | the arena stack and the routing of an allocation | 80 | done |
| `:wasm` | imports and exports | 80 | done |
| `:symbols` | the names of the symbols of a package | 60 | done |
| `:values` | the value table | 60 | done |
| `:package_values` | the value table of each package, and the change between packages | 85 | done |
| `:nil_check` | the test for a nil pointer, from `composite_codegen.c` | 60 | done |
| `:map_key` | the kind of a map key, and `map_key.c` | 180 | done |
| `:interfaces` | `interface_codegen.c`, `interface_convert.c` and `value_format.c` | 1,970 | done |
| `:nullable` | `nullable_codegen.c`: the value of a `?T` | 180 | done |
| `:map_slots` | keys and values of a map | 340 | done |
| `:arc_locals` | the release of the objects that locals own, from `statement_codegen.c` | 760 | done |
| `:scope_exit` | the cleanup before a `return`, a `break`, a `continue` or a `goto`, from `statement_codegen.c` | 250 | done |
| `:binary_ops` | the operands of a binary operation, and guarded division and comparison, from `expression_codegen.c` | 420 | done |
| `:value_scope` | the scope of a local in the value table | 45 | done |
| `:runtime_functions` | the declarations of the C runtime, from one table that the C compiler checks | 310 | done |
| `:function_frame` | the state that starts and ends with one function, from `codegen.c` | 110 | done |
| `:instance_names` | the symbol of a generic or comptime instance, and the function that a call names, from `monomorphize.c` and `call_codegen.c` | 50 | done |
| `:escape_prepass` | which locals of a function need a slot on the heap, from `function_codegen.c`. It emits no code | 775 | done |
| `:local_slots` | the slot of a named local, on the stack or on the heap, from `function_codegen.c` | 45 | done |
| `:defer_frame` | the frame that holds the deferred calls of a function, from `function_codegen.c` | 280 | done |
| `:function_values` | the thunks behind a function value, from `function_codegen.c` | 180 | done |
| `:generator` | `codegen_new` and `codegen_free`, from `codegen.c` | 240 | done |
| `:call_arguments` | what a call does with an argument: a conversion, a box, or the type of the parameter, from `call_codegen.c` | 195 | done |
| `:evaluation_order` | which parts of an expression Go evaluates in the order of the source, from `held_calls.c`. It emits no code | 170 | done |
| `:extern_decl` | the declaration of an `extern "C"` function, from `extern_codegen.c` | 105 | done |
| `:constant_strings` | a string that is known when the program is compiled, from `expression_codegen.c` | 60 | done |
| `:error_unions` | the value of a `!T`, from `error_union_codegen.c` | 120 | done |
| `:element_access` | the index of an element, its bounds check, and the store of a whole array, from `composite_codegen.c` | 95 | done |
| `:codegen` | the program driver, then the lowering | 700 | stays |

The three largest functions (`codegen_generate_call_expr`, `type_check_call_expr`,
`type_from_ast`) wait until the open PRs that change them are in `main`.

## 6. The modules of `src/types`

| Module | Functions | Lines | State |
|---|---|---|---|
| `:package_exports` | what `sync`, `os`, `qir`, `testing` and `time` export to the type checker | 420 | done |
| `:package_scope` | the current package, its scope and its comptime functions | 45 | done |
| `:const_int` | the arithmetic of integer constants, from `expression_helpers.c` | 270 | done |
| `:operator_types` | the type rules of the binary operators, from `expression_helpers.c` | 380 | done |
| `:type_set` | the types that a constraint such as `~int \| ~string` permits, new code | 85 | done |
| `:generic_instance` | the instance of a generic function that a call names, in this package or an imported one | 63 | done |
| `:const_range` | does a constant fit the range of its type, from `expression_checker.c` and `type_checker.c` | 510 | done |
| `:const_fold` | the value of a constant expression, the former `expression_helpers.c` | 620 | done |
| `:untyped_const` | an untyped constant gets the type of its context, from `expression_checker.c` and `type_checker.c` | 850 | done |

`:package_exports` uses only `:types` and `:tc_context` of this package, so it is in no cycle.
(`nm` on the objects shows this.)
