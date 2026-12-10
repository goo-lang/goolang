# Comptime audit (M11-audit, 2026-05-15)

Empirical state of Zig-style `comptime` end-to-end through `bin/goo`. This is the deliverable for coord task `M11-audit`. Every claim in this document is grounded in a runnable command — verify by running, not by reading.

## TL;DR

- The parser, AST, and lexer for `comptime` all work. The comptime *engine* in `src/comptime/` (~6,200 LOC) is fully unreachable from the normal compile pipeline.
- `comptime const X int = 42` *appears* to compile and run successfully (exit 0). The output is wrong (`*` not `42`) but this is **a pre-existing `fmt.Println(int_const)` bug, not a comptime bug** — regular `const X int = 42` produces the same wrong output.
- `comptime { ... }` block form fails cleanly at `src/types/type_checker.c:555` (`Unknown statement type`) because `type_check_statement` has no `case AST_COMPTIME_BLOCK` arm.
- **LLVM is silently doing the comptime work for arithmetic-on-int-literals already** via its standard constant folder. This means the originally-planned MVP demo (`comptime const X = 6 * 7`) would prove *nothing* about comptime — it would behave identically with or without the `comptime` keyword. The MVP must be re-scoped to use something LLVM *cannot* fold.
- The C-level engine tests don't even link (`make comptime_test` fails with `Undefined symbols: _type_new`) — the Makefile target's source list is missing `src/types/types.c`.

## Audit programs

Five `bin/goo` invocations. Source files in `/tmp/audit_{a,b,c,d,e}.goo`, reproducible via the commands below.

| ID | Source | Compile | Run output | Exit | Diagnosis |
|---|---|---|---|---|---|
| a | `comptime const X int = 42` | OK | `*` | 0 | silent miscompile (Println bug) |
| b | `comptime const X int = 6 * 7` | OK | `*` | 0 | same — proves LLVM folded `6*7` |
| c | bare `comptime { x := 1 + 1 }` | **fails** | — | 1 | `type_check_statement` default arm |
| d | `const X int = 42` (no comptime) | OK | `*` | 0 | pre-existing const-print bug |
| e | `const X int = 65` (ASCII A) | OK | `A` | 0 | confirms char-printing hypothesis |

Reproduction:
```bash
bin/goo -o /tmp/a /tmp/audit_a.goo && /tmp/a   # prints *
bin/goo -o /tmp/b /tmp/audit_b.goo && /tmp/b   # prints *
bin/goo -o /tmp/c /tmp/audit_c.goo             # Type error at line:9:1 Unknown statement type
bin/goo -o /tmp/d /tmp/audit_d.goo && /tmp/d   # prints *
bin/goo -o /tmp/e /tmp/audit_e.goo && /tmp/e   # prints A
```

## Per-layer state

### Lexer — ✓ working
`comptime` keyword produces `TOKEN_COMPTIME` (token.c keyword table). Verified by program (a)/(b)/(c) all parsing the keyword without lex errors.

### Parser — ✓ working
Three grammar rules in `src/parser/parser.y`:
- `comptime_block: COMPTIME block` (line 1454) → builds `AST_COMPTIME_BLOCK`
- `COMPTIME FUNC ... { ... }` (line 300) → builds `FuncDecl` with `is_comptime = 1`
- `COMPTIME CONST ident type ASSIGN expr` (line 541) → builds `ConstDeclNode` with `is_comptime = 1`

The bare `comptime { }` form (program c) reaches the parser without error; the rejection happens later (in the type checker).

### AST — ✓ working
- `AST_COMPTIME_BLOCK` enum at `include/ast.h:73`
- `ComptimeBlockNode` struct, `ast_comptime_block_new()`, name table, free handling at `src/ast/ast.c:62, 237, 847-851`
- `is_comptime` flag on `FuncDeclNode` and `ConstDeclNode`

### Type checker — ✗ **dispatch gap**
**Smoking gun #1: `AST_COMPTIME_BLOCK` is never dispatched.**
- `src/types/type_checker.c:513-557` is `type_check_statement`. Its switch covers `AST_BLOCK_STMT`, `AST_EXPR_STMT`, `AST_VAR_DECL`, `AST_IF_STMT`, `AST_IF_LET_STMT`, `AST_FOR_STMT`, `AST_RETURN_STMT`, `AST_BREAK_STMT`/`CONTINUE_STMT`, `AST_GO_STMT`, `AST_SELECT_STMT`. **No `case AST_COMPTIME_BLOCK`.** Default arm (line 554-555) emits `"Unknown statement type"` — exactly what program (c) sees.

**Smoking gun #2: `is_comptime` is never read.**
- `grep -rn 'is_comptime' src/types/` → empty.
- `type_check_const_decl` (`src/types/type_checker.c:407-459`) processes `ConstDeclNode` identically whether `is_comptime` is 0 or 1. The flag is silently ignored.

The comptime engine's intended entry point (`comptime_type_evaluate` declared at `include/types.h:440`, `type_check_comptime_expr` at `include/types.h:446`, `type_check_comptime_block` at `include/types.h:447`) — these are declared but never *called* from the visitor dispatch. They're orphaned API surface.

### Codegen — ✗ **dispatch gap**
**Smoking gun #3: codegen also ignores `is_comptime`.**
- `grep -rn 'is_comptime\|AST_COMPTIME' src/codegen/` → empty.
- `codegen_const_decl` (`src/codegen/function_codegen.c:365-440`-ish) calls `codegen_generate_expression` on the RHS, expects `LLVMIsConstant` to be true (line 387), then emits a global with the value as initializer. **LLVM does the arithmetic folding here** — that's why program (b) produces 42 even with no comptime engine involvement.

**Smoking gun #4: no `AST_COMPTIME_BLOCK` arm in the statement-codegen switch.** The block form would crash or be ignored if it ever reached codegen, but it doesn't because the type checker rejects it first.

### Runtime / fmt.Println — ✗ **separate bug, blocks any const-printing demo**
Programs (a)/(b)/(d) all print `*` for value 42; program (e) prints `A` for value 65. The int *value* is correct (LLVM stored it correctly, the symbol lookup works). The print *format* is wrong: `fmt.Println` is treating an `int`-typed const as `char/byte`. This is unrelated to comptime but **blocks the planned MVP demo** because the demo prints an int constant.

Suspected location: how `fmt.Println` resolves the LLVM type of its var-arg argument when the source value is a global const (which is a pointer-to-int, not an int directly). The codegen path for `fmt.Println(X)` likely passes the *pointer* and the receiving format path mis-types it.

### Comptime engine — present, scaffolded, unreachable
- `src/comptime/` is 6,222 lines across 8 files. Two entry points reference `AST_COMPTIME_BLOCK`:
  - `src/comptime/comptime.c:1112` — `if (!comptime_block || comptime_block->type != AST_COMPTIME_BLOCK) { ... }`
  - `src/comptime/comptime_types.c:272` — same type guard
- No call site in `src/types/` or `src/codegen/` invokes these. They're library entry points with no callers.
- C-level tests at `tests/test_comptime.c` exercise the engine directly via C calls, never via a parsed Goo program.

### Tests — ✗ **don't even link**
`make comptime_test` fails:
```
Undefined symbols for architecture arm64: _type_new
  referenced from _comptime_value_get_type in comptime-21dd9d.o
```
The Makefile target at line 928 lists `tests/test_comptime.c $(SRCDIR)/comptime/comptime.c $(SRCDIR)/ast/ast.c $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c` but **omits `src/types/types.c`** which defines `type_new` (referenced from `comptime.c:comptime_value_get_type`). Joins the family of broken make targets — `make test-lexer`, `make test-units` (per session memory `status-docs-not-ground-truth`).

## Exact functions to fix (minimum cut for M11)

1. **`src/types/type_checker.c:513` — `type_check_statement`**
   Add `case AST_COMPTIME_BLOCK: return type_check_comptime_block(checker, stmt);` arm before the default. Helper function needs writing (the declaration at `include/types.h:447` exists but the body doesn't, per `grep`).

2. **`src/types/type_checker.c:407` — `type_check_const_decl`**
   Read `const_decl->is_comptime`. If set, evaluate the RHS via `comptime_type_evaluate()` and attach the resulting `ComptimeValue` to the const decl so codegen can read it. For arithmetic-on-int-literals this is redundant with LLVM folding — but it's the dispatch that makes the *engine* reachable.

3. **`src/codegen/function_codegen.c:~370` — `codegen_const_decl`**
   Read `is_comptime` (or the attached `ComptimeValue` from step 2) and emit the comptime-evaluated value directly as an LLVM constant. For the MVP this is also redundant with LLVM folding for trivial arithmetic — but is required for **anything LLVM can't fold** (recursive function calls, comptime-only constructs).

4. **`src/codegen/codegen.c:~236` — statement dispatch**
   Add `case AST_COMPTIME_BLOCK:` arm. For MVP scope: emit nothing (block produces no runtime code). Future: lower escaped comptime values into outer-scope constants.

5. **Makefile target for `comptime_test`** (line 928)
   Add `src/types/types.c` (and probably `src/errors/error.c`) to the source list so the C-level engine tests can actually build & run. Without this, the engine has no regression net.

## Revised MVP demo strategy

The original M11 plan's MVP (`comptime const X int = 6 * 7` → `42`) is **insufficient** because:
1. LLVM already folds `6 * 7` to `42` at compile time during normal const codegen — proves nothing about comptime.
2. `fmt.Println(int_const)` is broken regardless of comptime — would print `*` not `42`.

Two viable replacement strategies:

### Option α — strengthen the MVP (recommended)
Demo a `comptime const` whose RHS uses *something LLVM does not constant-fold by default*. Candidates:
- Recursive function call: `comptime const FIB10 int = fib(10)` — requires comptime function dispatch.
- Comptime-only operator or builtin: e.g., a hypothetical `@sizeof`, `@typeof`, `@compiler_version` — would need to be added.
- Differential probe: `comptime const A int = expensive_loop()` vs. `const B int = expensive_loop()` — if A is a literal in IR and B is a `call`, comptime is verifiably distinct.

The recursive `fib(10)` path is the most informative and aligns most closely with Zig's design. **It also requires fixing the `fmt.Println(int)` bug as a prerequisite** so the value can be verified at runtime — or sidestepping it by using exit code (`os.Exit(fib(10))` → process exits 55).

### Option β — keep the MVP at `6 * 7`, fix Println, accept that LLVM does the work
Cheaper. Proves the dispatch wiring exists without proving the engine evaluates. Honest if labeled clearly: "M11 MVP wires the dispatch; future M11-* tasks (function calls, comptime-only ops) prove evaluation."

**Recommendation:** Option α with `os.Exit` as the verification channel — sidesteps the Println bug, proves LLVM-can't-fold-this evaluation, and stays small. Concretely:
```goo
package main
import "os"

func fib(n int) int {
    if n < 2 { return n }
    return fib(n-1) + fib(n-2)
}

comptime const FIB10 int = fib(10)

func main() {
    os.Exit(FIB10)  // exits 55 iff comptime evaluated fib(10)
}
```
`bazel test //tests/probes:comptime_probe` runs the binary and asserts exit code 55. (The Make recipe `comptime-probe` is deleted.)

## Plan revisions

The originally-planned M11 chain is *mostly* still right, but two tasks need scope adjustment:

| Task | Original scope | Revised scope |
|---|---|---|
| M11-probe-gate | `examples/comptime_probe.goo` prints `42` | Probe uses `os.Exit(FIB10)` → exit 55, with `fib(10)` as the RHS — sidesteps Println bug, proves LLVM-folding is insufficient |
| M11-types-const | Wire `is_comptime` for arithmetic | Wire `is_comptime` + dispatch into the comptime engine for function-call RHS (the engine must be reachable, not just the flag) |
| M11-codegen-const | Emit literal from comptime value | Same — but now actually load-bearing (LLVM can't fold `fib(10)` itself) |

The remaining tasks (`M11-probe-strengthen`, `M11-block-dispatch`, `M11-verify-gate`) are unchanged.

A new prerequisite emerges:
- **M11-pre-println-fix** (or `M9-fmt-println-int` if filed under M9) — fix the `fmt.Println(int_const)` char-printing bug. Either as a strict prereq of the MVP or by using `os.Exit` as the verification channel to sidestep it.

## Open questions / risks

- **R1.** `type_check_comptime_block` is declared at `include/types.h:447` but its definition is not in `src/types/` per `grep`. Either it's elsewhere or needs writing. Confirm during M11-types-const.
- **R2.** `comptime_type_evaluate` likely needs a working `ComptimeContext` and bindings for `fib` to be callable. The engine may not yet support recursive function dispatch — would push M11 toward Option β + a follow-up "M11-comptime-fn-call" task.
- **R3.** Adding `src/types/types.c` to the `comptime_test` link line may surface further missing-symbol cascades (the engine probably depends on more of `src/types/`, `src/errors/`, etc.). Audit-of-the-audit-target.
- **R4.** Touching `src/types/type_checker.c` or `src/codegen/function_codegen.c` historically destabilizes the existing gates. Mitigation per plan: run `baseline-probe` + `smoke-stdlib` + `v2-bootstrap-pilot` after each M11-* commit.

## Conclusion

Minimum cut for M11 MVP: **2 dispatch arms (~50 LOC total) + 1 helper function body + 1 Makefile-line fix + 1 example file**. The hard work is in deciding what the demo actually proves; the wiring itself is small.

The Option α `fib(10)` demo is the cleanest path: it sidesteps the unrelated Println bug, exercises the comptime engine in a way LLVM cannot replicate, and produces a binary whose exit code is unambiguous evidence of compile-time evaluation.

---

## Engine reachability findings (M11-types-const-spike, 2026-05-15)

Empirical probe of the comptime engine's `comptime_eval_expression` entry point via four escalating tiers. Test lives at `tests/unit/comptime/test_engine_reachability.c`; build command in the file header.

### Results

| Tier | Source | Result |
|---|---|---|
| 1 | `comptime const X int = 42` (literal) | **PASS** — returns `ComptimeValue{int=42}` |
| 2 | `comptime const X int = 1 + 2` (arithmetic) | **PASS** — returns `ComptimeValue{int=3}` |
| 3 | `comptime const X int = fib(2)` (function call) | **FAIL** — null value (engine stub) |
| 4 | `comptime const X int = fib(10)` (recursive call) | **FAIL** — null value (engine stub) |

### Root cause: function-call evaluation is unimplemented

Two engine entry points exist for `AST_CALL_EXPR`:

- **`comptime_eval_function_call`** (`src/comptime/comptime.c:805`) handles intrinsics (`@emit`, `@typeof`, `@sizeof`) but explicitly TODO's user-defined function calls at line 867:
  ```c
  // TODO: Implement user-defined function calls
  return comptime_result_new(NULL, comptime_error_new(
      "User-defined function calls not yet implemented", call->pos), NULL);
  ```
- **`comptime_eval_function_call_enhanced`** (`src/comptime/comptime.c:1211`) appears to *attempt* user-defined call evaluation via `comptime_call_user_function`, but its argument-passing path is also unimplemented at line 1233:
  ```c
  ComptimeValue* args[16]; // Max 16 arguments
  size_t actual_arg_count = 0;
  // For now, assume no arguments since we don't have proper argument parsing
  // In a real implementation, we'd parse the arguments from call_node
  return comptime_call_user_function(ctx, func_node, args, actual_arg_count);
  ```

So `fib(10)` would reach `comptime_call_user_function` with `actual_arg_count = 0` even via the "enhanced" path — `fib` gets called with no args and fails. The half-implementation is misleading because the dispatch exists but the argument plumbing doesn't.

The engine *does* successfully evaluate: AST_LITERAL, AST_BINARY_EXPR, AST_IDENTIFIER, AST_UNARY_EXPR, plus control flow inside comptime blocks (AST_IF_STMT, AST_FOR_STMT — see lines 1250–1290). The capability ceiling is precisely at user-defined function calls with arguments.

### Engine entry point recommendation for integrate

Use **`comptime_eval_expression(ctx, rhs)`** directly. It correctly dispatches to the right specialized handlers (literal → AST_LITERAL case, arithmetic → AST_BINARY_EXPR case) without requiring a TypeChecker. The higher-level `comptime_type_evaluate` (declared at `include/types.h:440`) is a TypeChecker-coupled wrapper; the spike confirmed the lower-level pure-AST path works fine for the arithmetic/literal subset.

### Verdict: degraded scope (Option 3b)

The originally-planned MVP (`comptime const FIB10 int = fib(10)`) **cannot** ship via M11-types-const-integrate alone. The integration wiring is the easy part; the engine needs new code to support user-defined function calls with arguments. This is a genuine engine extension, not a dispatch tweak.

Two paths from here:

1. **Open `M11-engine-recursion`** as a follow-up coord task that implements argument passing in `comptime_call_user_function` and removes the line-867/1235 TODOs. M11-types-const-integrate ships with arithmetic-only dispatch; comptime-probe stays in TDD red until M11-engine-recursion lands.
2. **Replace the MVP demo with an intrinsic-based one.** The engine handles `@sizeof` etc. — a probe like `comptime const X int = @sizeof(int)` → `os.Exit(X)` would pass through the engine via a path LLVM doesn't have. But this requires (a) adding `@`-prefixed intrinsics to the parser/lexer (may not currently work), (b) defining a Goo `int` type-sized constant target. Scope creep.

**Recommendation:** path 1. Ship M11-types-const-integrate as scoped (arithmetic + literals), open M11-engine-recursion. The probe stays as the cross-cutting gate that brings both home.

### Engine transitive dependencies (build artifact)

The spike binary links against (in addition to test_engine_reachability.c):

```
src/comptime/comptime.c
src/ast/ast.c
src/lexer/lexer.c
src/lexer/token.c
src/parser/parser.tab.c
src/parser/lexer_bridge.c
src/parser/parser_errors.c
src/types/types.c
src/errors/error.c
src/errors/ergonomic_errors.c
```

`src/comptime/comptime_types.c` is **not** required for direct engine reachability — it's the TypeChecker bridge layer. Dropping it from the link sidesteps `type_check_expression` / `type_check_statement` undefined symbols. The M11-types-const-integrate task will need either type_checker.c (for the bridge path) or to skip the bridge entirely and call `comptime_eval_expression` directly.

`parser_init` and `parser_cleanup` are **declared in `include/parser.h:18-19` but never defined** anywhere in `src/`. Existing callers must work without them — calling either yields an unresolved-symbol error at link time. Probably another scaffolding-without-glue artifact; not blocking but worth noting for the broader audit pattern.

---

## Engine-recursion findings (M11-engine-recursion-audit, 2026-05-15)

Drilled into `src/comptime/comptime.c` after `comptime_call_user_function` (the half-implementation target at the line-1235 TODO). Verdict: **(b) full body-eval implementation, but most scaffolding exists** — the work is wiring up disconnected parts rather than building from scratch.

### What's already implemented

**`comptime_call_user_function`** (`comptime.c:1164`) — NOT a stub. Has a real body:
- Creates child context for function scope (line 1178)
- Tracks recursion depth via `ctx->current_recursion_depth` / `ctx->max_recursion_depth` (lines 1172-1174 + 1183) — recursion safety infrastructure already in place
- Binds params to **wrong names** (lines 1188-1196): hardcoded `"param_0"`, `"param_1"`, etc. via `snprintf`, not the actual parameter names from `func->params`. So the function body can't find its own parameters.
- Evaluates body via `comptime_eval_block(func_ctx, func->body)` (line 1199)
- Returns the result up the call chain

**`comptime_eval_statement_enhanced`** (`comptime.c:1391`) — handles `AST_IF_STMT`, `AST_FOR_STMT`, `AST_RETURN_STMT`, `AST_FUNC_DECL`. Falls back to the "original" `comptime_eval_statement` for anything else.

**`comptime_eval_function_call_enhanced`** (`comptime.c:1211`) — dispatches user-defined calls to `comptime_call_user_function`. The line-1235 TODO ("actual_arg_count = 0") is the args-passing gap.

**`comptime_eval_if_stmt`** (`comptime.c:1251`), **`comptime_eval_for_stmt`** (`comptime.c:1279`), **`comptime_eval_return_stmt`** (`comptime.c:1369`) — all have real bodies. Return-stmt currently treats return as a normal value-producing expression (no "early exit" signal).

### What's broken or missing

Six concrete bugs, all in `src/comptime/comptime.c`:

1. **Line 553-554** (`comptime_eval_expression`'s AST_CALL_EXPR case) dispatches to `comptime_eval_function_call` (the *original*, line 805), not `_enhanced`. So `_enhanced` (the one that knows how to call user functions) is never reached from the standard expression evaluator.

2. **Line 867** (`comptime_eval_function_call`): the explicit TODO returning "User-defined function calls not yet implemented" short-circuits before any user-function dispatch happens.

3. **Line 1233** (`comptime_eval_function_call_enhanced`): args are hardcoded to count 0. Even if the dispatch reached `comptime_call_user_function`, no values would be threaded in. Comment at lines 1235-1236: "For now, assume no arguments since we don't have proper argument parsing".

4. **Lines 1188-1196** (`comptime_call_user_function`'s param binding): uses positional names `"param_0"`, `"param_1"` instead of looking up the actual parameter names from `func->params`. Fib's body references `n`, not `param_0`, so the lookup fails.

5. **Lines 1087-1088** (`comptime_eval_block`): only evaluates the **first** statement of a block — `last_result = comptime_eval_statement(block_ctx, block_node->statements)`. Doesn't walk the linked list via `->next`. Comment at lines 1085-1086 admits this is a simplification. Fib's body has two top-level statements (`if n<2 { return n }` and `return fib(n-1) + fib(n-2)`), so the second is never reached.

6. **Line 1088** (same line): dispatches to the **original** `comptime_eval_statement`, not `_enhanced`. So even if the block walked all statements, AST_IF_STMT would hit the original's default case ("Unsupported statement type") because the original only handles EXPR/CONST_DECL/VAR_DECL.

Plus a design issue: return-statement value propagation. When `if n < 2 { return n }` evaluates with n=0, the engine has no flag/sentinel to tell the outer block "stop, the function is returning." Currently `comptime_eval_return_stmt` just returns the value normally, so the block walker would continue to the next statement (the recursive call) and overwrite the return value with the recursive result. The fix is a `is_return` flag on `ComptimeResult` that the block walker honors as "stop and propagate up."

### Estimated work

| Fix | Location | LOC |
|---|---|---|
| Route call-expr to `_enhanced` | comptime.c:553-554 (one-line redirect) | ~1 |
| Remove TODO at line 867 (or route through enhanced) | comptime.c:805-869 | ~5 |
| Actually evaluate call args | comptime.c:1228-1238 | ~15-25 |
| Bind real param names | comptime.c:1185-1196 | ~10-15 |
| Walk all block statements | comptime.c:1085-1094 | ~10 |
| Dispatch via `_enhanced` (or merge) | comptime.c:1088 | ~1 (one-line redirect) or ~50 (merge) |
| `is_return` flag + propagation | ComptimeResult struct + return-stmt + block walker | ~20-30 |
| Cleanup: merge original/enhanced duals or document why both | engine-wide | ~10-30 |

**Total estimate:** 70-150 LOC of real changes plus 1 struct-field addition.

### Audit Q answers (per the plan)

- **Q1:** `comptime_call_user_function` is implemented but with a critical bug (wrong param names). Not a stub. ✓
- **Q2:** Param binding uses positional `"param_N"` names; should look up actual names from `func->params` (a linked list of VarDeclNodes per the type checker's convention at `src/types/type_checker.c:241,248,278`). ✓
- **Q3:** Return propagates via the function-eval's last `ComptimeResult`, but the block walker can't distinguish "this is a return" from "this is just the last statement's value." Needs an `is_return` flag. ✓
- **Q4:** Other eval stubs/limitations:
  - `comptime_eval_block` evaluates only the first statement of a block (line 1087) — biggest single bug.
  - `comptime_eval_statement` doesn't dispatch on IF/FOR/RETURN — `_enhanced` does, but isn't reached.
  - `comptime_eval_if_stmt`, `for_stmt`, `return_stmt` themselves appear complete except for the return-propagation design gap.

### Verdict and decomposition

This is **verdict (b) but optimistic**: substantial wiring rather than from-scratch implementation. The three-subtask shape (audit → spike → impl) still fits:

- **audit** (this commit): documents the six bugs and the design gap. Done.
- **spike**: fix the bare minimum to make Tier 3 (fib(2)) PASS via direct engine API. Likely: (a) route call-expr dispatch through `_enhanced`, (b) fix args-passing at line 1228-1238, (c) fix param-name binding at lines 1185-1196, (d) add minimal block-walking + `is_return` propagation. Estimated 50-80 LOC.
- **impl**: scale the spike for full recursion (Tier 4, fib(10)). Likely just removing the trivial depth-limit hardcode in spike, plus polish: removing dead enhanced/original duals, edge cases, the eval_function_call line-867 TODO cleanup. Estimated 20-50 LOC additional.

The biggest risk now is **R3** (state corruption under recursion) from the original plan — `comptime_call_user_function` creates a new context per call (`comptime_context_new(ctx)` at line 1178) so scoping should be safe, but variable shadowing inside recursive calls hasn't been verified.

The line-867 TODO in the *original* `comptime_eval_function_call` could either be (a) replaced to dispatch through `_enhanced`, (b) removed entirely if we route the AST_CALL_EXPR dispatch to `_enhanced` instead. Path (b) is cleaner — picks the working implementation, leaves the half-implementation to be deleted in the impl-cleanup phase. The audit recommends (b).
