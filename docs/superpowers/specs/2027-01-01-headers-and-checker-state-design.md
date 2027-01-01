# Borders for the large headers and the state of the type checker

**Date:** 2027-01-01
**Status:** Approved by the owner on 2027-01-01. Step A1 comes first. The other steps start when the 13
approved divisions of large files are on `main`. Each step is its own request.
Extends `2026-12-28-compiler-modules-design.md`, whose rules stay valid.

## 1. The problem, measured

The divisions give each subject its own `.c` file. The headers still show everything to everyone.
The numbers are from the tree with `type_checker.c` and `expression_checker.c` divided.

| Header | Lines | Commits since 2026-11-01 | Files of `src/` (164) that compile again after a change |
|---|---|---|---|
| `types.h` | 1,504 | 78 | 113 |
| `ast.h` | 1,642 | 35 | 122 |
| `codegen.h` | 923 | 100 | 57 |
| `runtime.h` | 1,239 | 65 | 87 |

Three facts decide the design:

1. **The compiler uses very little of `runtime.h`:** `GOO_RC_IMMORTAL`, `GOO_OBJ_HEADER_SIZE`,
   `GOO_HASH_SEED` and the kinds `GOO_MAPKEY_*`, in four files. A fifth file uses two limits of
   `qir_sim_limits.h`, which it gets through `runtime.h`. But `codegen.h` includes `runtime.h`, so
   57 of the 87 files are files of the compiler.
2. **`src/codegen` uses 9 of the 35 fields of `TypeChecker`,** with 67 accesses in 10 files. 36 of
   them are `current_scope` and 15 are `current_package`. One file of `src/comptime` and one of
   `src/compiler` also read fields.
3. **49 of the 113 files that read `types.h` never name `TypeChecker`, `Scope` or `Variable`.** They
   need `Type` only.

`CodeGenerator` has 82 fields, and 56 files read them. That struct is not in this proposal (section 6).

## 2. The options

| Option | For | Against |
|---|---|---|
| A. Divide each header by subject | A pure move. Fewer files compile again. A reader finds a subject in one place | Each file can still read each field |
| B. Hide the struct, and export functions | The compiler refuses a read of a private field. The checker can change its state freely | Each access changes. Conflicts with open branches |
| C. Keep the headers, and add a lint for private fields | No conflict | One more tool, and a second list that can be wrong |

**Proposal: A for the four headers, then B for `TypeChecker` only.** C does not reduce what compiles
again, and Bazel already gives the border of B at no cost (`visibility` and `layering_check`).

## 3. Step A: one header for each subject

A new header is beside its code, as section 1 of the design of 2026-12-28 says. The old header stays
and includes the new ones, so an open branch still compiles. A file moves to the small headers when it
changes for another reason, or in step A8. `runtime.h` is the one header that stays for good.

| Order | From | To | Why in this order |
|---|---|---|---|
| A1 | `runtime.h` | `object_layout.h`, with these constants and kinds | The smallest change with the largest effect. `codegen.h` no longer includes `runtime.h` |
| A2 | `types.h` | `type.h` (`Type`, its constructors and questions, about 70 functions) | 49 files need nothing else |
| A3 | `types.h` | `scope.h` (`Scope`, `Variable`, `Package`), `type_messages.h` | `tc_context.c` owns them already |
| A4 | `types.h` | the headers of the checker files that the divisions made | About 60 functions are in `types.h`, and only the checker calls many of them |
| A5 | `codegen.h` | the headers of the codegen files that the divisions made | It has 120 functions of 14 files |
| A6 | `runtime.h` | one header for each file of the divided `runtime.c`, and for the scheduler, channels and locks | It needs the division of `runtime.c` first |
| A7 | `ast.h` | `ast_nodes.h` with the 119 node types, and `ast_build.h` with the constructors | The gain is small. The node types stay together, because most users need many of them |
| A8 | each `#include` of `types.h`, `ast.h` and `codegen.h` | the subject headers | Then the three old headers go |

**A1 is tested.** In an experiment I moved these names to a small header and took `runtime.h` out of
`codegen.h` and of five `.c` files. The compiler builds. It gives equal LLVM text or equal messages for
74 of 74 example programs, which are each twelfth file of `examples/`. After a change of one comment in
`runtime.h`, a build of `bin/goo` ran 58 steps before and 1 step in the experiment.

## 4. Step B: the state of the checker

`struct TypeChecker` and `TcFunctionContext` move to `src/types/type_checker_state.h`, with private
visibility. `type_checker.h` has only `typedef struct TypeChecker TypeChecker;` and functions.

These functions replace the 67 accesses. The names are a proposal:

| Function | Replaces in `src/codegen` |
|---|---|
| `type_checker_enter_scope`, `type_checker_leave_scope` | each `current_scope = scope_new(...)` and its way back |
| `type_checker_scope` | the other reads of `current_scope` |
| `type_checker_package` | `current_package` |
| `type_checker_enter_function(checker, result)`, which returns the old result type | the save, change and restore of `current_return_type` |
| `type_checker_label_arena_depth(checker, label)` | a loop over three arrays of `tc_fctx` in `statement_codegen.c` |
| `type_interface_missing_any(...)` | `all_methods_visible = true`, a call, then `= false` in `interface_convert.c` |
| `type_checker_value_order(checker, &count)` | `value_decl_order` and its count |
| one function for each list of instances | `instantiations`, `comptime_instantiations` |

A function takes over a task and not a field. The label function is the example: the loop and the three
arrays disappear from codegen. A plain `get` and `set` for each field would move the coupling and not
remove it.

The branch `feat/generic-instances` changes the two lists of instances. That row waits for it.

No file in `src/` uses the fields `constraint_engine`, `concept_registry`, `hkt_registry` and
`protocol_registry`. They go in their own commit, after a search in `tests/` and `tools/`.

## 5. Rules and proof for each step

1. One header or one row of section 4 is one request. A step of A is a pure move. A step of B
   changes calls and no behaviour.
2. The compiler of both sides gives equal LLVM text, messages and exit status for each example and
   each refused program.
3. The layering build passes, and all tests pass with and without the address sanitizer.
4. For a step of A, the request gives the number of files that compile again, before and after.
5. For step B, a test target in `testing/layering` includes `type_checker_state.h` from outside
   `src/types`. Its build must fail. Without this control, nobody knows that the border exists.

## 6. Not in this proposal

- **`CodeGenerator`:** 56 files of one package read it. Groups of its fields have owners already, for
  example `codegen_cfctx.h`. That way goes on with the divisions.
- **Opaque `Type` and AST nodes:** they are data that each phase reads. Functions for each field
  would add code and hide nothing.
- **A time saving for a full build.** Only the build after a change gets faster.

## 7. Risks

| Risk | What reduces it |
|---|---|
| Conflicts with the library branches | The start after the 13 divisions, old headers that include the new ones, and small requests |
| An include that a file got by accident disappears | The layering build finds it |
| A program outside the repository includes `runtime.h` | `runtime.h` stays as a header that includes the others |
| A function of step B changes the order of a save and a restore | One function pair for each request, the equal output, and the sanitizer tests |

## 8. Decision of the owner (2027-01-01)

`runtime.h` stays as the header for programs outside the repository. `types.h`, `ast.h` and `codegen.h`
go when no file includes them, so that new code cannot depend on them again.
