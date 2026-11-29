# Go Compatibility Wave 1 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove the silent wrong results that valid Go programs get from `bin/goo` today, then accept the common Go shapes that the superset corpus and the QPU client need: assignments and declarations with three or more names, case lists, qualified and anonymous composite literals, local types, user error types, and the missing stdlib members.

**Architecture:** Each task is one Go construct or one silent defect, with a golden from `go run` and a superset-ratchet update. Grammar tasks replace the fixed two-name productions with list productions; a scratch bison experiment on 79f9bee1 measured every grammar change below, so each task states its expected conflict count. Runtime fixes stay in the existing deep units (`src/runtime/runtime.c`, `src/runtime/channels.c`); stdlib members use the two-layer model (C shim table or vendored `goostd/` source).

**Tech Stack:** C23, Bison 3.8.2, LLVM C API, GNU Make, bash probes, Go 1.27.4 at `/usr/local/go/bin/go` (reference results only).

**Spec:** No design document. The inputs are the user decisions of 2026-11-27 (superset rule, order of work), the superset triage of main (`.claude/worktrees/security-audit-fixes/.superpowers/triage-L{1,2,3}.txt`), and section 8 of `docs/superpowers/specs/2026-11-27-qpu-project-1-design.md` (branch `docs/qpu-project-1`). Appendix A records the probes this plan rests on.

## Global Constraints

- Superset rule: all valid Go is valid Goo (proven-race exception). No task may change the meaning of a valid Go program. `unsafe`, `recover()` and `init()` stay rejected (v1 decision). Do not touch them.
- Base: `origin/main` 79f9bee1. Build with `make -j16 lexer`. C23, `-Werror -Wpedantic`: `make lexer` prints 0 diagnostics.
- G1, one-fixture check (from the repo root, because the linker path to `lib/libgoo_runtime.a` is relative):
  `GOOROOT=$PWD ./bin/goo -o build/NAME.bin examples/NAME.goo > build/NAME.cerr 2>&1; echo $?` then `./build/NAME.bin > build/NAME.out 2>&1; echo $?` then `diff build/NAME.out examples/NAME.expected.txt; echo $?`. Read each `$?` directly. Never read a status through a pipe.
- G2, expected output: write `examples/NAME.goo` as pure Go. Copy it to the scratchpad as `NAME.go` (never commit a `.go` copy in `examples/`). Run `/usr/local/go/bin/go run NAME.go > examples/NAME.expected.txt`. Never write an expected file by hand.
- G3, grammar: a task that edits `src/parser/parser.y` or `src/parser/lexer_bridge.c` loads the `goo-grammar` skill. Run `./scripts/grammar-tripwire.sh` before the edit (PASS at the count the previous task left) and after it. The count each task expects is in its Files block. The counts assume the task order of this plan. Any count other than the stated one is stop-the-line. A stated delta (Tasks 6, 7, 11) still needs the justified-delta procedure of `.claude/skills/goo-grammar/references/conflict-ledger.md`: `-Wcounterexamples`, a state diff with `bison -r all` against the previous grammar, an update of `EXPECTED_SR` in `scripts/grammar-tripwire.sh` and a history row in the ledger, all in the task's commit. Do not use mid-rule actions: they add states and change counts.
- G4, differential for grammar tasks: before the edit, `cp bin/goo build/goo.before`. After the edit, for every `examples/*.goo` that has an `.expected.txt`, compare `build/goo.before --emit-llvm` with `bin/goo --emit-llvm` output. All must be byte-identical, except the fixtures that the task adds or names. This is the "no change of meaning" proof for the existing corpus.
- G5, gates for every task: `make test-golden test-golden-o2 test-golden-reject`, `make spec-conformance`, `make findings-probe`, `bash scripts/assertion_density_probe.sh` (a task that adds C code adds assertions to keep the density, then runs `--update-baseline` and `--self-test`), `make diagnostics-drift-probe` (a new or changed type-checker message: regenerate with `LC_ALL=C python3 scripts/extract_diagnostics.py > catalogue/diagnostics.tsv`), and `./scripts/superset_probe.sh --update` with the three `tests/superset/pass-L*.txt` files in the same commit. Report the actual new passes in the commit body. The gains in this plan are upper bounds (programs whose FIRST L1 error is the construct). A program that also fails on a later construct does not move.
- G6, findings: no (tool, rule, file) group may rise above `scripts/findings-baseline.gcc16-tidy23-cppcheck2.22.tsv` (host) or `scripts/findings-baseline.gcc14-tidy18-cppcheck2.13.tsv` (CI). Measure the CI one in the `ci` podman container: `git archive HEAD | podman exec -i ci tar -x -C /w`, then in `/w` with `PATH=/t/bin:$PATH`: `make CC=gcc-14 LLVM_CONFIG=/usr/bin/llvm-config-18 src/parser/parser.tab.c`, then the same prefix with `findings-probe`. MISRA 15.6 (braces on every body), 10.4 (operands of one essential type) and 22.8 to 22.10 (`errno` set to 0 before, and tested after, `strtod`/`strtoll`/`strtoull`) fail most often. Fix new findings in code. Do not adopt them into a baseline.
- G7, golden count: a task that adds N passing goldens raises `EXPECT_PASS` in `tools/golden_bazel.sh` (513 on 79f9bee1) by N in the same commit, or the CI check "both compilers emit identical IR" fails.
- G8, conformance matrix: a task that makes a construct work adds a `works` row to `tests/spec/manifest.tsv` with its `tests/spec/<id>.goo` and `.expected.txt` (from `go run`), and updates the counts in `docs/GO_SPEC_CONFORMANCE.md` from the runner's summary line.
- G9, stdlib: a new stdlib symbol must appear in a golden-wired `examples/*.goo` (`make stdlib-smoke-coverage`), and `docs/stdlib-coverage.json` must match (`make stdlib-coverage`, then `make stdlib-coverage-drift`). A shim package type with methods uses a `seed_<pkg>_package_exports` function in `src/types/type_checker.c`, wired into BOTH import paths (see CLAUDE.md "Stdlib model").
- G10, AST: append new enum values and struct fields at the TAIL of `include/ast.h` only. Initialise each new field at every `malloc(sizeof(<Node>))` site of that node.
- Commit: `git -c commit.gpgsign=false commit`, conventional subject, imperative mood, trailer `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`. Stage explicit paths only. The pre-commit hook runs `make test`. Do not push.
- Do not run `make verify-core` inside `.claude/worktrees/*`: `far-shim-probe` fails there (socket path over 108 bytes). That is known.

## Review Focus

1. Assignment order with an index on the left: `i, x[i] = 1, 100` must store into `x[0]` (Go evaluates the index operands first, then assigns left to right). Today this shape is a parse error, so Task 6 makes it reachable for the first time. Test in Task 6.
2. Redeclaration in `:=`: `a, b := 1, 2` then `b, c := 3, 4` in the same scope assigns the existing `b` and declares only `c`. `a, a, a = 1, 2, 3` leaves `a == 3`. Test in Task 6.
3. Zero values in every container: a struct field, a `make([]error, n)` element, a map miss, `new(T)`, an array element, a named result, and a `?T` field are all nil. Test in Task 3.
4. Two local types with the same name in two functions, and a local type that shadows a package-level type: each keeps its own identity in a type switch and a type assertion. Test in Task 12.
5. A `struct{...}` or `interface{...}` type body inside an `if`, `for`, `switch` or `range` header (`if x == struct{}{} {`, `for _, v := range []interface{}{1} {`): Go accepts both. The lexer bridge reads the type's `{` as the body brace today. The expected result is that both compile and run as in Go. If the bridge cannot do that without a conflict delta, the fallback is a positioned parse error, pinned by a reject fixture and reported. Test in Task 13.

---

## Group 1 — Silent wrong results

### Task 1: Float formatting matches Go

**Files:**
- Create: `src/runtime/float_format.c`, `include/float_format.h`, `examples/fmt_float_probe.goo`, `examples/fmt_float_probe.expected.txt`
- Modify: `src/runtime/runtime.c:664-667` (`goo_print_float`), `:738-747` (`goo_float_to_string`), `src/codegen/runtime_integration.c:259,307` (declarations), `src/codegen/call_codegen.c:4221,4535,5046,5058,5266-5293`, `src/codegen/interface_codegen.c:581`, `Makefile` and `src/runtime/BUILD` (new source), `tools/golden_bazel.sh`
- Grammar: none. Superset: no program is known to move (no L3 failure on 79f9bee1 is a float print). Record any change.

**Interfaces:**
- Produces (`include/float_format.h`): `goo_string_t goo_format_float(double v, int32_t fmt, int32_t prec, int32_t bits);` with Go `strconv.FormatFloat` meaning: `fmt` is `'g'`, `'e'` or `'f'`; `prec == -1` means the shortest text that reads back as the same value at `bits` (32 or 64) precision.
- `goo_print_float(double, int32_t bits)` and `goo_float_to_string(double, int32_t bits)` gain the `bits` argument and give Go `%v` output (`'g'`, -1). Task 17 uses `goo_format_float` for `strconv.FormatFloat`.

- [ ] **Step 1: Write the failing golden** `examples/fmt_float_probe.goo` (G2). Program and Go output (measured 2026-11-27):

```go
package main

import "fmt"

func main() {
	fmt.Printf("%f\n", 3.14159)           // 3.141590
	fmt.Println(1.0 / 3.0)                // 0.3333333333333333
	fmt.Println(0.785398163397448)        // 0.785398163397448
	fmt.Printf("%v\n", 2.5)               // 2.5
	fmt.Println(2.0)                      // 2
	fmt.Println(1e21)                     // 1e+21
	fmt.Println(100000000.0)              // 1e+08
	x := 0.1
	fmt.Println(x + 0.2)                  // 0.30000000000000004
	fmt.Println(fmt.Sprint(1.0 / 3.0))    // 0.3333333333333333
	fmt.Println(fmt.Sprintf("%v", 1.5e-7)) // 1.5e-07
	var f32 float32 = 0.1
	fmt.Println(f32)                      // 0.1
	var z float64
	fmt.Println(-z, 1/z, -1/z)            // 0 +Inf -Inf
}
```

  Add `fmt.Println(z/z)` (Go: `NaN`) and `fmt.Println(-0.0 * x)` style cases only if `go run` accepts them. Take every expected line from `go run`.
- [ ] **Step 2: Run G1.** Expected RED: line 1 prints `3.14159`, line 2 prints `0.333333`.
- [ ] **Step 3: Implement `goo_format_float`.** Shortest digits: for `bits == 64`, try `snprintf("%.*e", p, v)` for p = 0..16 and take the first text that `strtod` reads back as `v`. For `bits == 32`, use `strtof` and p = 0..8. Then lay the digits out by Go's `'g'` rule (`strconv/ftoa.go`): with decimal exponent `exp`, use the `%e` form when `exp < -4 || exp >= eprec`. For `prec == -1`, `eprec` is 6 (so `100000000.0` gives `1e+08` and `123456789.0` gives `1.23456789e+08`). For `prec >= 0`, `eprec` is `prec`, lowered to the digit count when the digit count is smaller and all digits are before the point. The exponent has a sign and at least two digits (`1e+08`, `1.5e-07`). Trailing zeros are dropped in `'g'`. Specials: `+Inf`, `-Inf`, `NaN`. `'f'` with `prec >= 0` is `snprintf("%.*f")`. Assert the buffer bounds with `GOO_ASSERT`.
- [ ] **Step 4: Route every float print through it.** `%f` calls `goo_format_float(v, 'f', 6, bits)`. Println, Print, Sprint, `%v` and the interface print at `interface_codegen.c:581` pass `bits` 32 for `TYPE_FLOAT32` (no `fpext` before the decision is lost: pass the widened double plus bits 32).
- [ ] **Step 5: Run G1** → GREEN. Run G5 and G6. Add 1 to `EXPECT_PASS` (G7).
- [ ] **Step 6: Commit** `fix(runtime): format floats as Go does in fmt`.

### Task 2: Reject the `@` token instead of dropping it

**Files:**
- Modify: `src/parser/lexer_bridge.c:448-451` (the skip of an unmapped token)
- Create: `tests/golden/reject/at_token_reject.goo`, `tests/golden/reject/at_token_reject.err.txt`
- Grammar: no `parser.y` change. Tripwire 31/0 before and after (G3 applies because the bridge is touched).
- Superset: no change (Go rejects `@`, so no corpus program contains it).

**Interfaces:**
- Consumes: `goo_lexer_error_count` (`src/lexer/lexer.c:16`). The type checker refuses to emit code while it is non-zero.
- Fact: `src/lexer/lexer.c:316-318` lexes `@` as `TOKEN_DEREF`, `map_token_to_bison` has no case for it, and `bridge_next_mapped` skips every unmapped token. `TOKEN_DEREF` is the only unmapped token that the lexer emits (measured by comparing `include/token.h` with the bridge's cases).

- [ ] **Step 1: Write the reject fixture.** `at_token_reject.goo`: `package main` / `import "fmt"` / `func main() { n := 5; m := @n; fmt.Println(m) }` (one statement for each line). `.err.txt`: `unexpected '@'`.
- [ ] **Step 2: Run** `bash scripts/run_golden_reject.sh > build/rej.log 2>&1; echo $?` → RED (`at_token_reject` compiles and prints 5).
- [ ] **Step 3: Implement.** When `bison_token == -1` and the type is not `TOKEN_ERROR` or `TOKEN_UNKNOWN` (the lexer already counts those), increment `goo_lexer_error_count` and print `<file>:<line>:<col>: error: syntax error, unexpected '<literal>'` with the lexer's existing `fprintf` shape (lexer errors carry no snippet, CLAUDE.md "Diagnostic format"). Then skip the token as today. Do not map `TOKEN_DEREF` to `DEREF`: that makes the `attribute_list FUNC` arms of `func_decl` reachable, and those arms belong to the QPU attribute work (QPU design section 5).
- [ ] **Step 4: Run** the reject suite → GREEN, then G5 and G6.
- [ ] **Step 5: Commit** `fix(parser): reject an unmapped token instead of dropping it`.

### Task 3: The zero value of `error` and `?T` is nil

**Files:**
- Modify: `src/codegen/type_mapping.c:410-490` (nullable layout and `codegen_create_nullable_*`), `src/codegen/nullable_codegen.c`, and every `is_null` site in `function_codegen.c`, `interface_codegen.c`, `expression_codegen.c`, `error_union_codegen.c`, `statement_codegen.c`, `call_codegen.c`, `composite_codegen.c` (93 lines on 79f9bee1: `grep -rn is_null src/codegen --include='*.c'`)
- Create: `examples/zero_nil_probe.goo`, `examples/zero_nil_probe.expected.txt`
- Grammar: none. Superset: no program is known to move. Five L2-pass/L3-fail programs panic on a self-check (`const3.go`, `const8.go`, `fixedbugs/bug201.go`, `fixedbugs/bug494.go`, `fixedbugs/issue17640.go`). Record any that pass.

**Interfaces:**
- Fact: a nullable (and so `error`, which is `?*int8` tagged `"error"`, `src/types/tc_context.c:49`) lowers to `{ i1, ptr }` where field 0 is `is_null`. Every zero-filled store (`zeroinitializer`, `LLVMConstNull`, `calloc`, the runtime `memset` on a map miss) therefore makes `is_null == 0`, which reads as NOT nil. `var e error` works only because that path stores an explicit nil.
- Produces: field 0 becomes `has_value` (1 = a value is present, 0 = nil). All-zero bits are nil. The helper names stay; their bodies flip. No other ABI changes.

Design choice (pros and cons):
- A. Invert the flag (recommended). Pro: every zero-filled byte in codegen AND the runtime becomes a correct nil at once, with no list of zero-init sites to keep. Con: 93 sites to flip in one commit; one missed site inverts a nil test. The goldens and the probe below catch a missed site.
- B. Keep `is_null` and store an explicit nil at each zero-init site. Pro: smaller diff. Con: the runtime zero-fills too (`make`, map miss, `new`, slice growth), so the list is open-ended and a missed site is a silent wrong result again.

- [ ] **Step 1: Write the failing golden** `zero_nil_probe.goo` (G2). It prints `== nil` for: a named result `func a() (err error) { return }`, `func b() (err error) { return err }`, `func e() (n int, err error) { return }` (second value), a struct field `var r R` and `R{n: 1}` where `R` has `err error`, `make([]error, 2)[0]`, `map[string]error{}["x"]`, `new(R).err`, `[2]error` element 1, and a struct field of type `?int` (Goo-only shape: put it in a second fixture `examples/zero_nullable_probe.goo` with a hand-checked `.expected.txt`, because Go cannot run it). Go prints `true` for every Go line. Also print `fmt.Println(7, err)` for the named-result error: Go prints `7 <nil>`.
- [ ] **Step 2: Run G1** → RED: every line prints `false`, and `fmt.Println(7, err)` prints `7 ` (QPU item 27).
- [ ] **Step 3: Flip the flag** in the constructors and every reader. A reader that tests `is_null` tests `!has_value`.
- [ ] **Step 4: Run G1** → GREEN for both fixtures. Run G5, G6 and G7 (+2).
- [ ] **Step 5: Commit** `fix(codegen): make the zero value of a nullable nil`.

### Task 4: `fmt` calls `String()` on a Stringer

**Files:**
- Modify: `src/codegen/call_codegen.c` (the Println/Print dispatch near `:4171-4230`, the Sprint path near `:4535`, the `%v` arm at `:5322` and the `%s` arm at `:5213`), the `%s` type check that refuses a Stringer today
- Create: `examples/fmt_stringer_probe.goo`, `.expected.txt`
- Grammar: none. Superset: no program is known to move. Record any change.

**Interfaces:**
- Consumes: the method-set lookup the interface-satisfaction check already uses (`check_interface_assign`, `src/types/type_checker.c:2437`).
- Produces: `static LLVMValueRef codegen_stringer_display(CodeGenerator*, TypeChecker*, ValueInfo* arg, Position)` that returns the `String()` result, or NULL when the static type has no `String() string` in its method set. Go's rule: a value of type `T` uses `String` only if `T`'s method set has it (a pointer-receiver `String` is not used for a `T` value). `error` keeps priority over `Stringer` (Go's `handleMethods` order). Task 16 reuses this helper for `Error()`.

- [ ] **Step 1: Write the failing golden** from QPU probe t05/s21 (G2): `type State int`, `const (Queued State = iota; Running)`, `func (s State) String() string`. Print `fmt.Println(Running)`, `fmt.Printf("%v\n", Queued)`, `fmt.Sprint(Running)`, `fmt.Printf("%s\n", Running)`, and a pointer-receiver Stringer printed as value and as pointer. Go: `Running`, `Queued`, `Running`, `Running`, then the value form prints the fields and the pointer form prints `String()`.
- [ ] **Step 2: Run G1** → RED: prints `1`, `0`, `1`, and `%s` fails at compile time.
- [ ] **Step 3: Implement** the helper and call it first in each print arm.
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7.
- [ ] **Step 5: Commit** `fix(codegen): print a Stringer through its String method`.

### Task 5: `select` on an unbuffered channel

**Files:**
- Modify: `src/runtime/channels.c:538-575` (`goo_chan_try_send`), `:577-631` (`goo_chan_try_recv`), `:682-718` (`goo_select`), `include/runtime.h:858-866` (channel fields, tail only)
- Create: `examples/select_unbuffered_probe.goo`, `.expected.txt`
- Grammar: none. Superset: no program is known to move. Record any change.

**Interfaces:**
- Fact: `goo_chan_try_send` and `goo_chan_try_recv` handle only `capacity > 0`. An unbuffered blocking send parks its value in `rv_slot` with `rv_full = 1` (`channels.c:330-360`), which no try function reads. Measured: select-receive against a blocking send takes the 2 s timer arm (QPU item 22) or hangs with no timer; select-send against a blocking receive hangs; select against select hangs (Appendix A, sel01, sel03, sel04, sel05). Go completes all four.
- Produces: an offer protocol for an unbuffered select-send. Add `uint64_t rv_seq` (incremented each time a receiver takes `rv_slot`) and `int rv_offer` (1 while `rv_slot` holds a select's offer, not a blocking send).
  - `goo_chan_try_recv`, `capacity == 0`: if `rv_full`, copy `rv_slot`, clear `rv_full` and `rv_offer`, increment `rv_seq`, wake `send_waiters`, broadcast `not_full`, return 1.
  - Select-send on an unbuffered channel: if `!rv_full`, deposit, set `rv_full = rv_offer = 1`, remember `rv_seq`, wake receivers. On each later poll: if `rv_seq` moved, the send case fires. If another case fires first, retract under the mutex (`rv_full && rv_offer && rv_seq unchanged` → clear `rv_full`). If the value was taken in the meantime, the send case fires instead. Never retract a blocking sender's value.
  - A blocking `goo_chan_send` that finds `rv_full` waits as today.

- [ ] **Step 1: Write the failing golden** with four sections (G2): sel01 (`done` unbuffered, 5 ms sender, `time.After(2s)`; print the chosen arm and `elapsed < 1000 ms`), sel03 (two unbuffered channels, no timer), sel04 (select-send in a goroutine against select-receive in main), sel05 (select-send in main against a blocking receive). Add a loop of 1000 select rendezvous between two goroutines and print the sum. Go output: `done`, `true`, `done`, `7`, `9`, and the sum.
- [ ] **Step 2: Run G1** → RED: `timeout`, `false`, then a hang. The golden runner's 10 s timeout makes the hang a failure (rc 124).
- [ ] **Step 3: Implement** the protocol above.
- [ ] **Step 4: Run G1** → GREEN 10 times in a row. Run `make chan-mt-stress fanin-stress sim-sched-test sim-false-deadlock-probe` (each PASS), then G5, G6, G7.
- [ ] **Step 5: Commit** `fix(runtime): let select complete on an unbuffered channel`.

## Group 2 — Declarations and assignments with three or more names

### Task 6: `=` and `:=` with any number of names

**Files:**
- Modify: `src/parser/parser.y` (`short_var_decl` arms at `:775` and `:785`; `simple_stmt` arms at `:1256`, `:1263`, and the two `expression COMMA expression ASSIGN` arms; a new `expr_list2` nonterminal next to `expression_list` at `:2327`), `src/parser/parser_actions.c:288-325` and `:586-604`, `src/types/type_checker.c:2805-2960` (`name_count == 2` destructure) and `:3366-3470` (`type_check_multi_assign`, `Type* vtypes[2]`), `src/codegen/statement_codegen.c:133-200`, `src/codegen/function_codegen.c:2374-2720`, `src/types/qir_ownership.c:719`, `scripts/grammar-tripwire.sh`, `.claude/skills/goo-grammar/references/conflict-ledger.md`
- Create: `examples/multi_name_assign_probe.goo`, `.expected.txt`; `tests/spec/decl_multi_assign_n.goo`, `.expected.txt`
- Grammar: 31 → **28** S/R, 0 R/R (measured). The removed conflicts are expected to be the COMMA conflicts of the "simple_stmt tuple-assignment vs tuple-short-decl" family (ledger family 3) in the statement, `if`-init and `switch`-init `identifier •` states. On the base grammar's `bison -r all` report these are states 367, 491 and 501. State 485 (`FOR identifier •`) keeps its conflict until Task 7. Confirm with the state diff. A drop is a delta: do the ledger procedure (G3).
- Superset: L1 up to 27 (Appendix B, list B6). Three of them (`fixedbugs/issue23188.go`, `fixedbugs/issue4620.go`, `reorder.go`) need family 3 gone (`i, x[i] = …`).

**Interfaces:**
- Grammar: `expr_list2: expression COMMA expression | expr_list2 COMMA expression ;`. New `simple_stmt` arms `expr_list2 ASSIGN expression_list` and `expr_list2 SHORT_ASSIGN expression_list` replace the six two-name arms. Keep `identifier SHORT_ASSIGN expression`, the range arms and the select arms unchanged in this task.
- Produces (`parser_actions.c`): `ASTNode* assign_list_new(ASTNode* targets, ASTNode* values, int is_short_decl, Position pos);`. With one value and `:=`, it builds the `VarDeclNode` destructure (names[N], one value) that `short_var_decl_new_2` builds today. With one value and `=`, it builds the `MultiAssignNode` that `multi_assign_call_new` builds today. Otherwise it builds `MultiAssignNode{count = N, values = chain}`. For N == 2 the result must be the same node shapes as today (G4 proves it).
- Checker messages (Go wording, new catalogue rows): `assignment mismatch: %zu variables but %zu values` and `assignment mismatch: %zu variables but %s returns %zu values`. A non-identifier on the left of `:=` keeps the existing `Left side of := must be an identifier`.
- Comma-ok forms (map index, type assertion, receive) stay N == 2 only, as in Go.

- [ ] **Step 1: Write the failing golden** (G2), one line for each shape: `a, b, c := 1, 2, 3`; `a, b, c = c, a, b` (Go: `3 1 2`); `x, ok, s := f3()` with `func f3() (int, bool, string)`; `_, _, z := f3()`; `p, q, r = f3()`; `i, x[i] = 1, 100` with `i := 0; x := []int{0, 0}` (Go: `1 100 0`, Review Focus 1); `b, c := 3, 4` after `a, b := 1, 2` (Review Focus 2); `a, a, a = 1, 2, 3` (Go: `3`); `for w, i, j := 0, 0, 0; i < 3; i, j = i+1, j+2 { w += j }`. Add the reject fixture `tests/golden/reject/assign_mismatch_reject.goo` (`a, b, c := 1, 2`) with `.err.txt` `assignment mismatch: 3 variables but 2 values`.
- [ ] **Step 2: Run** the tripwire (31/0 PASS), G1 (RED: `syntax error, unexpected ','` at the second comma), and the reject suite (RED).
- [ ] **Step 3: Edit the grammar,** then the tripwire → 28/0. Do the ledger procedure.
- [ ] **Step 4: Implement** `assign_list_new` and the N-name checker and codegen paths. Codegen order for `=`: evaluate every left-hand index and pointer operand, then every right-hand value, then store left to right.
- [ ] **Step 5: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 6: Commit** `feat(parser): accept assignments with any number of names`.

### Task 7: `for` with `=` and with three or more names

**Files:**
- Modify: `src/parser/parser.y:1479-1515` (range arms), `src/parser/parser_actions.c`, `scripts/grammar-tripwire.sh`, the ledger
- Create: `examples/range_assign_probe.goo`, `.expected.txt`; `tests/spec/stmt_range_assign.goo`, `.expected.txt`
- Grammar: 28 → **27** S/R, 0 R/R (measured: the same family-3 COMMA conflict in the `FOR identifier •` state goes). Ledger procedure (G3).
- Superset: L1 up to 12 (list B7).

**Interfaces:**
- Grammar: replace `FOR identifier COMMA identifier SHORT_ASSIGN RANGE expression block` with `FOR expr_list2 SHORT_ASSIGN RANGE expression block`, and add `FOR expr_list2 ASSIGN RANGE expression block` and `FOR expression ASSIGN RANGE expression block`.
- Produces: `ASTNode* range_assign_desugar(ASTNode* targets, ASTNode* range_expr, ASTNode* body, Position pos);`. It returns an ordinary `ForStmtNode` with fresh key and value names, and a first body statement `targets = fresh names` (a `MultiAssignNode` from Task 6, or a single assignment). Fresh names use a character that a Go identifier cannot hold (for example `.rk0`, `.rv0`), so no user name can collide. `:=` with more than two names is the checker error `range clause permits at most two iteration variables` (Go wording).

Design choice: A. desugar in the parser (recommended). Pro: every range kind (slice, array, string, map, channel) reuses the tested `:=` lowering, and Go's rule (the targets are assigned at the start of each iteration and keep the last values after the loop) holds by construction. Con: two hidden names in the program dump. B. lvalue fields on `ForStmtNode` and stores in each range lowering. Pro: no hidden names. Con: five lowerings change, and each one can get the evaluation order wrong.

- [ ] **Step 1: Write the failing golden** (G2): `for k = range m` (one key), `for k, v = range m` on a one-entry map (print `k v` after the loop), `for i = range []int{1, 2, 3}` (Go: `2`; the corpus shape `range [5]struct{}{}` waits for Task 13), `for _, c = range "héllo"` (print the last rune), `for m2[k] = range s` (index target), and `for _ = range ch` after `close(ch)`.
- [ ] **Step 2: Run** the tripwire (28/0), G1 → RED (`syntax error, unexpected 'range'`).
- [ ] **Step 3: Edit the grammar** → 27/0. Ledger procedure.
- [ ] **Step 4: Implement** the desugar.
- [ ] **Step 5: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 6: Commit** `feat(parser): accept range clauses that assign`.

### Task 8: `select` comma-ok receive (`case v, ok = <-c` and `:=`)

**Files:**
- Modify: `src/parser/parser.y:1701-1707` (the `is_declare = -1` arm), `src/types/type_checker.c` (the "requires close()" rejection), `src/codegen/statement_codegen.c` (select lowering), `src/runtime/channels.c` (`goo_chan_try_recv` reports closed), `include/runtime.h`, `include/ast.h` (`SelectCaseNode`, tail fields)
- Create: `examples/select_commaok_probe.goo`, `.expected.txt`
- Grammar: **27** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 4 (list B8).

**Interfaces:**
- Grammar: replace the arm with `CASE expr_list2 SHORT_ASSIGN expression COLON case_body` and `CASE expr_list2 ASSIGN expression COLON case_body`. The checker requires exactly two targets and a receive expression.
- Fact: the `is_declare = -1` comment says that comma-ok was cut because `close()` did not exist. `close()` shipped in P3.1 (`channels.c:604-617`).
- Produces: `int goo_chan_try_recv2(goo_channel_t* ch, void* data, int* ok);` (`ok = 0` for a closed, drained channel). `goo_select_case_t` gains `int ok` (tail). `SelectCaseNode` gains `struct ASTNode* ok_target` (tail).

- [ ] **Step 1: Write the failing golden** (G2): a buffered channel with one value then `close`. In a loop, `select { case v, ok := <-c: … }` prints `1 true` then `0 false`. Repeat with `case v, ok = <-c` into existing names.
- [ ] **Step 2: Run** the tripwire (27/0), G1 → RED.
- [ ] **Step 3: Edit the grammar** → 27/0. Implement the checker, runtime and codegen parts.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 5: Commit** `feat: support comma-ok receive in select`.

### Task 9: `var` with any number of names and initialiser lists

**Files:**
- Modify: `src/parser/parser.y:726-769` (`var_decl`) and `:911-930` (`var_spec`), `src/parser/parser_actions.c:531-572` (`var_decl_new_1/2/3`), `src/types/type_checker.c` (var decl with `name_count > 1` and a value chain), `src/codegen/function_codegen.c` (local var decl), `src/codegen/codegen.c` (package-level var decl)
- Create: `examples/var_multi_probe.goo`, `.expected.txt`; `tests/spec/decl_var_multi.goo`, `.expected.txt`
- Grammar: **27** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 19 (list B9; `zerosize.go` also needs Task 14).

**Interfaces:**
- Grammar: `ident_list2: identifier COMMA identifier | ident_list2 COMMA identifier ;`. Replace the 2-name and 3-name `var_decl` arms with `VAR ident_list2 type`, `VAR ident_list2 ASSIGN expression_list`, `VAR ident_list2 type ASSIGN expression_list`. Add the same three shapes to `var_spec`.
- Produces: `ASTNode* var_decl_new_n(ASTNode* names, ASTNode* type, ASTNode* values);` (`values` is NULL, a chain of N, or one multi-value expression). `var_decl_new_2/3` become thin calls to it, or go.
- Fact: the comment at `parser.y:730-740` names the missing part: codegen that walks the value chain in step with the names.

- [ ] **Step 1: Write the failing golden** (G2): `var a, b, c int` (prints `0 0 0`), `var a, b byte = 5, 3`, `var x, _ = f()`, `var p, q = 1, "x"`, `var tt, ok = i.(*T)` (comma-ok), a package-level `var g1, g2 int = 7, 8`, and a group `var ( four, five = 4, 5 )`.
- [ ] **Step 2: Run** the tripwire (27/0), G1 → RED (`syntax error, unexpected '='`).
- [ ] **Step 3: Edit the grammar** → 27/0. Implement.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 5: Commit** `feat(parser): accept var declarations with any number of names`.

## Group 3 — Case lists, composite literals, local types

### Task 10: Case lists

**Files:**
- Modify: `src/parser/parser.y:1929-1931` (`case_clause`)
- Create: `examples/case_list_probe.goo`, `.expected.txt`; `tests/spec/stmt_case_list.goo`, `.expected.txt`
- Grammar: **27** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 4 (list B10).

**Interfaces:**
- Grammar: `CASE expression COLON case_body` becomes `CASE expression_list COLON case_body`. Fact: `CaseClauseNode.exprs` is already a `next` chain and every consumer iterates it (`statement_codegen.c:902`, `type_checker.c:4989`, the escape, release, ownership and dump passes). No checker or codegen change is expected. If one is needed, stop and report.

- [ ] **Step 1: Write the failing golden** (G2) from QPU probes u15/v03: `case "Queued", "Running":` (Go: `1 2 0` for the three inputs), `case 1, 2:` with a `fallthrough` in one arm, a tagless `switch { case a < 0, a > 10: }`, and a list that runs over two lines after a comma.
- [ ] **Step 2: Run** the tripwire (27/0), G1 → RED (`syntax error, unexpected ','`).
- [ ] **Step 3: Edit the grammar** → 27/0.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 5: Commit** `feat(parser): accept case lists`.

### Task 11: Qualified composite literals (`pkg.T{}`, `&pkg.T{}`)

**Files:**
- Modify: `src/parser/parser.y:2604-2618` (`struct_lit`), `src/parser/parser_actions.c:342` (`struct_literal_new`), `include/ast.h` (`StructLiteralNode`, tail field), the struct-literal arm of the type checker, `scripts/grammar-tripwire.sh`, the ledger
- Create: `examples/qualified_complit_probe.goo`, `.expected.txt`
- Grammar: 27 → **28** S/R, 0 R/R (measured). The new conflict is on plain `'{'` after `selector_expr` in the `IF expression LBRACE` fallback state: counterexample `if a.b • { … }`. It is family 2 of the ledger (struct literal against the plain-LBRACE fallback arm). The input is lexically unreachable: the bridge turns the first depth-0 `{` after `if`/`for`/`switch` into `LBRACE_BODY`. Go itself needs parentheses there. Ledger procedure (G3), plus a probe that `if v == pkg.T{} {` is a parse error and `if v == (pkg.T{}) {` works. Rejected alternative: `identifier DOT identifier LBRACE …` measured +8.
- Superset: L1 up to 2 (`fixedbugs/bug206.go`, `fixedbugs/issue9321.go`).

**Interfaces:**
- Grammar: three arms `selector_expr LBRACE struct_lit_inits RBRACE`, `… COMMA RBRACE`, `selector_expr LBRACE RBRACE`. The action accepts only a selector of the form `identifier.identifier`. Any other operand is the parse-action error `invalid composite literal type`.
- Produces: `StructLiteralNode.type_package` (`char*`, tail; NULL for a local type). The checker resolves the pair the same way as `type_name: identifier DOT identifier` (`parser.y:2775`, resolved by `type_from_ast`'s `AST_BASIC_TYPE` arm).

- [ ] **Step 1: Write the failing golden** (G2) from QPU probes t10/u10: `b := strings.Builder{}`, `b.WriteString("hi")`; `p := &bytes.Buffer{}`, `p.WriteString("yo")`; a keyed literal of a vendored package type. Go: `hi`, `yo`.
- [ ] **Step 2: Run** the tripwire (27/0), G1 → RED (`syntax error, unexpected '{', expecting '}'`).
- [ ] **Step 3: Edit the grammar** → 28/0. Ledger procedure. Implement.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 5: Commit** `feat(parser): accept qualified composite literals`.

### Task 12: Type declarations inside a function

**Files:**
- Modify: `src/parser/parser.y:1209-1223` (`simple_stmt`), `src/types/type_checker.c:3138-3240` (`declare_type_shells`, `type_check_type_decl`) and the statement dispatcher, `src/codegen/statement_codegen.c` (a no-op arm for `AST_TYPE_DECL`)
- Create: `examples/local_type_probe.goo`, `.expected.txt`; `tests/spec/decl_local_type.goo`, `.expected.txt`
- Grammar: **28** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 33 (list B12).

**Interfaces:**
- Grammar: add `type_decl` to `simple_stmt`, next to `const_decl` (`:1222`). Grouped `type ( … )` is out of scope (`convT2X.go` and four others fail on it at top level too).
- Produces: `int type_check_local_type_decl(TypeChecker*, ASTNode* decl);`. It registers the shell in `checker->current_scope` (so the name is block-scoped and may shadow an outer type), then runs `type_check_type_decl`. Methods on a local type stay impossible (Go: methods are top-level only). Fact: `codegen_type_to_llvm` keys its struct cache by `Type*` and LLVM makes named struct types unique, so two local `T`s get two LLVM types.

- [ ] **Step 1: Write the failing golden** (G2): `type point struct{ x, y int }` and `type ID int` inside `main`; the same name `T` with different fields in two functions; a local `T` that shadows a package-level `T`; each local type sent through `any` and back with a type switch and an assertion (Review Focus 4). Go: `3 3`, then each function's own fields, then `local`/`global` from the type switches.
- [ ] **Step 2: Run** the tripwire (28/0), G1 → RED (`syntax error, unexpected 'type'`).
- [ ] **Step 3: Edit the grammar** → 28/0. Implement.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7, G8. If the type switch confuses the two `T`s, stop: that is the identity defect of `fixedbugs/bug201.go` (Question 5), not this task.
- [ ] **Step 5: Commit** `feat: accept type declarations inside functions`.

### Task 13: Anonymous struct literals and interface conversions

**Files:**
- Modify: `src/parser/parser.y:2107-2186` (`primary_expr`), `:2282-2286` (`type_call_arg`), `src/parser/lexer_bridge.c` (`bridge_token_starts_type` near `:138` and `bridge_token_continues_type` near `:95`: add `INTERFACE`), `include/ast.h` (`StructLiteralNode.type_expr`, tail), the struct-literal and conversion arms of `src/types/expression_checker.c`
- Create: `examples/anon_type_expr_probe.goo`, `.expected.txt`
- Grammar: **28** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 27 (list B13).

**Interfaces:**
- Grammar: `primary_expr` gains `struct_type LBRACE struct_lit_inits RBRACE`, `… COMMA RBRACE`, `struct_type LBRACE RBRACE` and `interface_type LPAREN expression RPAREN`. `type_call_arg` gains `interface_type` (`new(interface{})`).
- Facts: `var xs []interface{}` fails today with `syntax error, unexpected ']'` because `bridge_token_starts_type` has no `INTERFACE` case, so `[]` before `interface` lexes as an empty literal. `any(5)` fails with `Undefined variable 'any'`, and `append(xs, 2)` on `[]any` fails with `cannot use int64 as element of []?`. `struct{}` works in type position (`map[string]struct{}`) but not as a literal.
- Produces: `StructLiteralNode.type_expr` (`ASTNode*`, tail, NULL unless anonymous). A conversion `I(x)` to any interface type (`interface{…}`, `any`, a named interface) checks and lowers like the assignment `var t I = x`.

- [ ] **Step 1: Write the failing golden** (G2): `c <- struct{}{}`, `s := struct{ a, b int }{1, 2}`, `&struct{ x int }{}`, `m["a"] = struct{}{}`, a struct literal as a keyed field value, `var xs []interface{}` plus `append(xs, 1)`, `i := interface{}(5)`, `any(5)`, `(interface{})(nil)` printed, `new(interface{})`. Add the two Review Focus 5 shapes.
- [ ] **Step 2: Run** the tripwire (28/0), G1 → RED (`syntax error, unexpected 'struct'`).
- [ ] **Step 3: Implement** the grammar, the bridge cases and the checker arms. Tripwire → 28/0.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7, G8.
- [ ] **Step 5: Commit** `feat: accept anonymous struct literals and interface conversions`.

### Task 14: `new` with an array type

**Files:**
- Modify: `src/parser/parser.y:2282-2286` (`type_call_arg`), the `new` arm of the checker and of `src/codegen/call_codegen.c`
- Create: `examples/new_array_probe.goo`, `.expected.txt`
- Grammar: **28** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 13 (list B14), plus `zerosize.go` with Task 9.

**Interfaces:**
- Grammar: `type_call_arg` gains `array_type`. Fact: `(*[8]byte)(s)` conversions (`convert4.go` and three others) are a different shape and stay out of scope.
- Produces: `new([N]T)` returns `*[N]T` of zeroed memory. `p[i]` and `len(p)` on a pointer to an array work as in Go (check the auto-dereference in the index and `len` paths).

- [ ] **Step 1: Write the failing golden** (G2): `p := new([4]int)`, `p[1] = 7`, print `p[1] len(p)` (Go: `7 4`), `new([2]string)[0:]` with `len`, `new([3]*T)` element `== nil`.
- [ ] **Step 2: Run** the tripwire (28/0), G1 → RED (`syntax error, unexpected ')', expecting '{'`).
- [ ] **Step 3: Implement.** Tripwire → 28/0.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7.
- [ ] **Step 5: Commit** `feat: accept new with an array type`.

### Task 15: Array literals with `[...]`

**Files:**
- Modify: `src/parser/parser.y:2670-2724` (`slice_lit`), `include/ast.h` (`ArrayTypeNode.length_from_elems`, tail), the array-literal checker arm (length = highest index + 1, with keyed elements)
- Create: `examples/array_ellipsis_probe.goo`, `.expected.txt`
- Grammar: **28** S/R, 0 R/R (measured, no change).
- Superset: L1 up to 10 (list B15).

**Interfaces:**
- Grammar: `LBRACKET ELLIPSIS RBRACKET type LBRACE composite_elem_list RBRACE` and the `COMMA RBRACE` form. The action builds an `ArrayTypeNode` with `length = NULL` and `length_from_elems = 1`. `[...]T{}` with no elements is length 0 (add that arm as well).

- [ ] **Step 1: Write the failing golden** (G2): `a := [...]int{1, 2, 3}` (Go: `3 3` for `len(a), a[2]`), `[...]string{"a", "b"}`, keyed `[...]byte{1, 4: 1, 1}` (Go: length 6), `&[...]int{1, 2}`, a package-level `var d = [...]int{1, 2, 3, }`, `[...]func() int{f, g}`.
- [ ] **Step 2: Run** the tripwire (28/0), G1 → RED (`syntax error, unexpected '...'`).
- [ ] **Step 3: Implement.** Tripwire → 28/0.
- [ ] **Step 4: Run** G1 → GREEN, G4, G5, G6, G7.
- [ ] **Step 5: Commit** `feat: accept array literals with an inferred length`.

## Group 4 — User error types

### Task 16: A user type with `Error() string` is an `error`

**Files:**
- Modify: `include/runtime.h:28-32` (`struct goo_error`, tail fields), `src/runtime/` (error constructor and `goo_error_message`), `src/types/type_checker.c` (assignment, return, argument and comparison of a type with `Error() string` to `error`; the `return type mismatch` arm at `:4355`), `src/codegen/interface_codegen.c` (an `Error` thunk), `src/codegen/call_codegen.c` (`codegen_error_display_string`, `.Error()` dispatch, type assertion `err.(*T)`)
- Create: `examples/user_error_probe.goo`, `.expected.txt`; `tests/spec/err_user_type.goo`, `.expected.txt`
- Grammar: none. Superset: no corpus program is known to fail L2 on this alone. Record any change.

**Interfaces:**
- Fact: `error` is `?*int8` named `"error"` and points at a runtime `struct goo_error { message, code, cause }`. Measured: `return &HTTPError{Code: c}` from a func returning `error` gives `return type mismatch: cannot return *HTTPError from a function returning error`. A value receiver fails the same way.

Design choice (pros and cons):
- A. Box the user value (recommended for this wave). Add `const void* dyn_vtable`, `void* dyn_data` and `const char* dyn_type` (tail) to `struct goo_error`. Converting a `T` with `Error() string` to `error` allocates a `goo_error` that holds the value and an `Error` thunk. `goo_error_message` calls the thunk when `dyn_vtable` is set. Pro: `err == nil`, `fmt.Errorf("%w")`, `errors.Is`, `!T` bridging and the `(T, error)` ABI do not change. Con: `err.(*T)` and `errors.As` need the `dyn_type` key. Identity is by pointer for pointer types and by a copy for value types, which matches Go.
- B. Make `error` a real interface `{vtable, data}`. Pro: Go's model exactly, and Task 4's Stringer machinery covers it. Con: every runtime error path (`goo_new_error`, `%w`, `errors.Is`, `!T`, error unions) changes ABI in one step. Too large for this wave.

- Produces: `ValueInfo* codegen_box_user_error(CodeGenerator*, TypeChecker*, ValueInfo* value, Position);` and the checker predicate `int type_implements_error(const Type* t);` (true when `Error() string` is in `t`'s method set). Task 21 consumes `dyn_type`.

- [ ] **Step 1: Write the failing golden** from QPU probes t27/u05/u06 (G2): a `*HTTPError` returned as `error` and printed (`http 404`), assigned to `var e2 error` and called with `e2.Error()` (`http 500`), `get(200) == nil` (`true`), a value-receiver `MyErr` returned and printed (`boom`), `err.(*HTTPError).Code` (`404`), `fmt.Errorf("x: %w", herr)` printed and unwrapped with `errors.Unwrap` back to the same pointer (`true`).
- [ ] **Step 2: Run G1** → RED (`return type mismatch`).
- [ ] **Step 3: Implement** option A.
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7, G8.
- [ ] **Step 5: Commit** `feat: let a user type with an Error method be an error`.

## Group 5 — Missing stdlib members

### Task 17: `strconv` with Go's signatures

**Files:**
- Modify: `goostd/strconv/strconv.go:195` (`ParseInt`), `examples/strconv_vendored_probe.goo` and its `.expected.txt` (its calls use the old one-argument form at `:45` and `:51`)
- Create: `examples/strconv_go_api_probe.goo`, `.expected.txt`
- Grammar: none. Superset: L2 up to 2 (`fixedbugs/bug120.go` needs `FormatFloat` and `ParseFloat`; `fixedbugs/bug260.go` needs `ParseUint`).

**Interfaces:**
- Produces, Go signatures: `func ParseInt(s string, base int, bitSize int) (int64, error)`, `func ParseUint(s string, base int, bitSize int) (uint64, error)`, `func ParseFloat(s string, bitSize int) (float64, error)`, `func FormatFloat(f float64, fmt byte, prec, bitSize int) string`. `ParseFloat` and `FormatFloat` call C through the shim table (`src/types/shim_signatures.c`): `strtod` with `errno` checked (MISRA 22.8 to 22.10), and Task 1's `goo_format_float`. Errors use Go's text `strconv.ParseInt: parsing "x": invalid syntax` and `… value out of range`. Fact: the `(T, error)` to `!T` bridge (`tests/spec/err_interface_bridge.goo`) keeps `catch` working on the new signatures.

- [ ] **Step 1: Write the failing golden** (G2) from QPU probes s02 to s04: `ParseInt("ff", 16, 64)` (`255 true`), `ParseInt("-8", 10, 8)`, `ParseInt("300", 10, 8)` (the range error text), `ParseUint("3", 16, 64)` (`3 true`), `ParseFloat("1.5e3", 64)` (`1500`), `FormatFloat(1.5, 'g', -1, 64)` (`1.5`), `FormatFloat(x, 'g', 17, 64)`, `FormatFloat(0.1, 'f', 2, 32)`.
- [ ] **Step 2: Run G1** → RED (`wrong number of arguments (have 3, want 1)`, then `has no member`).
- [ ] **Step 3: Implement.** Update `strconv_vendored_probe` to the Go form, and keep its expected output unchanged.
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7, G9.
- [ ] **Step 5: Commit** `feat(stdlib): give strconv Go's parse and format signatures`.

### Task 18: Small members: `strings`, `bytes`, `utf8`, `math`

**Files:**
- Modify: `goostd/strings/strings.go` (`IndexByte`, `LastIndex`, `Cut`), `goostd/bytes/` (`Buffer.WriteByte`), `goostd/utf8/` (`ValidString`, `RuneError`, `AppendRune`), `src/types/shim_signatures.c` (`math.Floor`, `math.Mod`)
- Create: `examples/stdlib_small_members_probe.goo`, `.expected.txt`
- Grammar: none. Superset: L2 up to 1 (`fixedbugs/issue23522.go` also needs `math.Copysign`, so add `Copysign` to the shim table too).

**Interfaces:**
- Go signatures: `func IndexByte(s string, c byte) int`, `func LastIndex(s, substr string) int`, `func Cut(s, sep string) (before, after string, found bool)` (needs Task 6 for its three-name call), `func (b *Buffer) WriteByte(c byte) error`, `func ValidString(s string) bool`, `const RuneError = '�'`, `func AppendRune(p []byte, r rune) []byte`, `func Floor(x float64) float64`, `func Mod(x, y float64) float64`, `func Copysign(f, sign float64) float64`.

- [ ] **Step 1: Write the failing golden** (G2): `strings.IndexByte("abc", 98)` (`1`), `strings.LastIndex("abcabc", "bc")` (`4`), `strings.Cut("k=v", "=")` (`k v true`), `WriteByte(65)` then `String()` (`A`), `utf8.ValidString("abc")` (`true`), `utf8.RuneError` (`65533`), `math.Floor(2.5)` (`2`), `math.Mod(7, 3)` (`1`), `math.Copysign(3, -1)` (`-3`).
- [ ] **Step 2: Run G1** → RED (`has no member`).
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7, G9.
- [ ] **Step 5: Commit** `feat(stdlib): add small strings, bytes, utf8 and math members`.

### Task 19: `time.Since`, `Time` methods and `time.Duration(n)`

**Files:**
- Modify: `src/types/type_checker.c` (`seed_time_package_exports`: `Since`, `Time.Sub`, `Time.Add`, `Time.Before`, `Time.After`, `Time.Unix`), `src/codegen/call_codegen.c` (`codegen_get_or_emit_shim_method_adapter` cases), `src/runtime/time_shim.c`, the checker's conversion arm (a call whose callee is a qualified type name `pkg.T(x)`)
- Create: `examples/time_methods_probe.goo`, `.expected.txt`
- Grammar: none. Superset: L2 up to 1 (`maplinear.go`).

**Interfaces:**
- Fact: `time.Time` is a seeded struct `{ _nanos int64 }` (`time_shim.c:66-70`). Measured: `time.Since` is `has no member 'Since'`, `Time.Add`/`Before` are `Struct has no field or method`, and `time.Duration(1500)` is `Cannot call non-function type Duration`.
- Produces: the Go signatures `func Since(t Time) Duration`, `func (t Time) Sub(u Time) Duration`, `func (t Time) Add(d Duration) Time`, `func (t Time) Before(u Time) bool`, `func (t Time) After(u Time) bool`, `func (t Time) Unix() int64`. The conversion `pkg.T(x)` to a qualified named non-struct type works like the local `IntSlice(x)` conversion (CLAUDE.md "Key Features").

- [ ] **Step 1: Write the failing golden** (G2) from QPU probes s09, t06 to t09, u08. Print only clock-free facts: `b.Sub(a) == 2*time.Second` (`true`), `a.Before(b)`, `b.After(a)`, `a.Unix() > 0`, `time.Since(t) < time.Second`, `int64(time.Duration(1500) * time.Millisecond)` (`1500000000`).
- [ ] **Step 2: Run G1** → RED.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7, G9.
- [ ] **Step 5: Commit** `feat(stdlib): add time.Since, Time arithmetic and Duration conversion`.

### Task 20: `sort.Slice`

**Files:**
- Modify: `goostd/sort/sort.go`
- Create: `examples/sort_slice_probe.goo`, `.expected.txt`
- Grammar: none. Superset: no program is known to move.

**Interfaces:**
- Go signature: `func Slice(x any, less func(i, j int) bool)`.

Design choice: A. a vendored generic function `func Slice[T any](x []T, less func(i, j int) bool)` (recommended first). Pro: pure Goo source, no C and no closure ABI from C. Inference-only generics ship (spec row `generic_func`). Con: a call with an `any`-typed argument (not a slice type) does not infer, and Go accepts it. B. a codegen intrinsic that calls a C sort with the closure and the element size. Pro: accepts `any`. Con: C must call a Goo closure, and no runtime code does that today. Step 1 checks the facts that A needs. If a generic function in a vendored package cannot be called from `main`, stop and report: do not start B without approval.

- [ ] **Step 1: Write the failing golden** (G2) from QPU probe s16: sort `[]int{3, 1, 2}` (`1 2 3`), a `[]string` by length, and a slice of structs by a field. Stable order is not required by Go, so use distinct keys.
- [ ] **Step 2: Run G1** → RED (`has no member 'Slice'`).
- [ ] **Step 3: Implement** an insertion sort for short slices and a heap sort above 12 elements, both through `less` and an element swap.
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7, G9.
- [ ] **Step 5: Commit** `feat(stdlib): add sort.Slice`.

### Task 21: `errors.As`

**Files:**
- Modify: `src/types/shim_signatures.c` or a checker special case (the second argument is a pointer to any type that implements `error`), `src/runtime/` (walk the `cause` chain and compare `dyn_type`)
- Create: `examples/errors_as_probe.goo`, `.expected.txt`
- Grammar: none. Superset: no program is known to move.

**Interfaces:**
- Consumes: Task 16's `dyn_type`, `dyn_data` and `type_implements_error`.
- Produces: `func As(err error, target any) bool` with Go's meaning: the first error in the `Unwrap` chain whose dynamic type equals `*target`'s element type is stored through `target`.

- [ ] **Step 1: Write the failing golden** from QPU probe s07 (G2): `errors.As(fmt.Errorf("w: %w", errors.New("x")), &h)` (`false`), the same with a wrapped `*HTTPError` (`true`, then `h.Code`), and a value-type target.
- [ ] **Step 2: Run G1** → RED (`has no member 'As'`).
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run G1** → GREEN, then G5, G6, G7, G9.
- [ ] **Step 5: Commit** `feat(stdlib): add errors.As`.

---

## Model for each task

| Task | Model | Reason for opus |
|---|---|---|
| 1, 2, 4 | sonnet | |
| 3 | opus | 93 sites in 9 codegen files change one ABI bit. One missed site silently inverts a nil test. |
| 5 | opus | A concurrency protocol (offer, take, retract) with lost-wakeup and double-delivery risks. |
| 6, 7, 9 | opus | Grammar changes with a conflict delta (6, 7) or a new list production (9), and N-name codegen with Go's evaluation order. |
| 8 | opus | Grammar, runtime and codegen in one task. |
| 10 | sonnet | One production, measured zero delta, consumers already iterate. |
| 11 | opus | A +1 conflict that needs the justified-delta procedure. |
| 12 | sonnet | |
| 13 | opus | Four new `primary_expr` arms plus a lexer-bridge change to the `[]` lookahead. |
| 14, 15, 17, 18, 19, 20, 21 | sonnet | |
| 16 | opus | A change of the `error` representation that every error path reads. |

## Appendix A — Probes (2026-11-27, `bin/goo` built from 79f9bee1)

Each probe is a `package main` file in the scratchpad `gocompat-probe/` folder, compiled with `GOOROOT=<repo> ./bin/goo -o` and run, and also run with `go run` (Go 1.27.4). Every Go run exits 0.

| Item | Goo result | Go result | Task |
|---|---|---|---|
| `%f` of 3.14159 | `3.14159` | `3.141590` | 1 |
| `Println(1.0/3.0)`, `Println(0.785398163397448)`, `Println(0.1+0.2)` | `0.333333`, `0.785398`, `0.3` | `0.3333333333333333`, `0.785398163397448`, `0.30000000000000004` | 1 |
| `m := @n` | compiles, prints 5 | `invalid character U+0040 '@'` | 2 |
| named result `(err error)`, bare return, `== nil` | `false` | `true` | 3 |
| zero `error` in struct field, `make` element, map miss, `new`, array | all `false` | all `true` | 3 |
| `Println(t.Value, t.Expiry, err)` with that err | `abc 42 ` | `abc 42 <nil>` | 3 (QPU 27) |
| explicit `return 7, nil` then `Println(v, err)` | `7 <nil>` (works) | `7 <nil>` | none |
| `Println(Running)` for a Stringer | `1` | `Running` | 4 (QPU 26) |
| select: ready unbuffered `done` vs `time.After(2s)` | `timeout` after 2 s | `done` | 5 (QPU 22) |
| select: same with a BUFFERED `done` | `done` (works) | `done` | none |
| select: two unbuffered channels, no timer | hang (rc 124) | `done` | 5 |
| select-send vs select-receive; select-send vs blocking receive | hang, hang | `7`, `9` | 5 |
| `var a, b, c int` | works | | none |
| `a, b, c = 1, 2, 3`; `a, b, c := 1, 2, 3`; `x, ok, sel := f()` | `unexpected ','` | works | 6 |
| `for k, v = range m` | `unexpected 'range'` | works | 7 |
| `var x, _ = f()`; `var a, b byte = 5, 3`; package `var g1, g2 int = 7, 8` | `unexpected '='` | works | 9 |
| `case "Queued", "Running":` | `unexpected ','` | works | 10 |
| `strings.Builder{}`, `&bytes.Buffer{}` | `unexpected '{', expecting '}'` | works | 11 |
| `type point struct{…}` inside `main` | `unexpected 'type'` | works | 12 |
| `struct{}{}`, `struct{a, b int}{1, 2}`, `map[string]struct{}{}` value | `unexpected 'struct'` | works | 13 |
| `var s struct{ a int }` | works | | none |
| `var xs []interface{}`; `interface{}(5)`; `any(5)` | `unexpected ']'`; `unexpected 'interface'`; `Undefined variable 'any'` | works | 13 |
| `new([4]int)` | `unexpected ')', expecting '{'` | `7 4` | 14 |
| `[...]int{1, 2, 3}` | `unexpected '...'` | `3 3` | 15 |
| `*HTTPError` or value `MyErr` returned as `error` | `return type mismatch` | works | 16 (QPU 23) |
| `strconv.ParseInt("ff", 16, 64)` | `wrong number of arguments (have 3, want 1)` | `255 true` | 17 |
| `strconv.ParseUint`, `ParseFloat`, `FormatFloat` | `has no member` | works | 17 |
| `strings.IndexByte`, `strings.LastIndex`, `bytes.Buffer.WriteByte`, `utf8.ValidString`, `math.Floor`, `math.Mod` | `has no member` / `no field or method` | works | 18 |
| `strings.Cut` with three names | `unexpected ','` (masked by Task 6) | `k v true` | 18 |
| `time.Since`; `Time.Add`, `Before`; `time.Duration(1500)` | `has no member`; `no field or method`; `Cannot call non-function type Duration` | works | 19 |
| `sort.Slice` | `has no member 'Slice'` | `1 2 3` | 20 |
| `errors.As` | `has no member 'As'` | `false` | 21 |
| `append(xs, 2, 3)` | `append expects exactly two arguments` | `3` | Question 2 |
| `x &^= 2` | `unexpected '='` | `4` | Question 3 |
| `println("hi", 1.5, 3)` | stdout `hi 1.5 3` | stderr `hi 1.5 3` | Question 4 |

Scratch grammar experiment: `scratchpad/gram/steps2.py` applied each grammar change of Tasks 6 to 15 to a copy of `src/parser/parser.y` (placeholder actions, no mid-rule actions) and ran `bison -d`. Cumulative counts in task order: 28, 27, 27, 27, 27, 28, 28, 28, 28, 28. Bison conflict counts depend only on rules and precedence, so real actions give the same counts.

## Appendix B — Corpus programs whose FIRST L1 error each task removes

Paths are under `third_party/go-test-corpus/go1.27.4/`. Measured with `bin/goo --emit-ast-json` on the 274 L1 failures of 79f9bee1.

- B6 (Task 6, 27): `closedchan.go`, `decl.go`, `fixedbugs/bug065.go`, `fixedbugs/bug184.go`, `fixedbugs/bug196.go`, `fixedbugs/bug227.go`, `fixedbugs/bug242.go`, `fixedbugs/bug331.go`, `fixedbugs/bug346.go`, `fixedbugs/bug347.go`, `fixedbugs/bug348.go`, `fixedbugs/bug440_32.go`, `fixedbugs/bug491.go`, `fixedbugs/bug498.go`, `fixedbugs/issue14646.go`, `fixedbugs/issue18149.go`, `fixedbugs/issue22662.go`, `fixedbugs/issue23188.go`, `fixedbugs/issue4562.go`, `fixedbugs/issue4620.go`, `fixedbugs/issue5856.go`, `fixedbugs/issue7044.go`, `fixedbugs/issue76008.go`, `literal.go`, `nil.go`, `reorder.go`, `utf.go`
- B7 (Task 7, 12): `escape.go`, `fixedbugs/bug406.go`, `fixedbugs/issue13162.go`, `fixedbugs/issue4167.go`, `fixedbugs/issue5373.go`, `fixedbugs/issue59572.go`, `fixedbugs/issue9691.go`, `for.go`, `mapclear.go`, `range.go`, `range4.go`, `stringrange.go`
- B8 (Task 8, 4): `fixedbugs/issue16870.go`, `fixedbugs/issue43111.go`, `fixedbugs/issue43292.go`, `fixedbugs/issue8347.go`
- B9 (Task 9, 19): `fixedbugs/bug159.go`, `fixedbugs/bug243.go`, `fixedbugs/bug244.go`, `fixedbugs/bug264.go`, `fixedbugs/bug291.go`, `fixedbugs/bug366.go`, `fixedbugs/bug436.go`, `fixedbugs/bug452.go`, `fixedbugs/bug456.go`, `fixedbugs/issue10320.go`, `fixedbugs/issue4396b.go`, `fixedbugs/issue46725.go`, `fixedbugs/issue4752.go`, `fixedbugs/issue53619.go`, `fixedbugs/issue5607.go`, `noinit.go`, `simassign.go`, `zerodivide.go`, `zerosize.go`
- B10 (Task 10, 4): `fixedbugs/issue43480.go`, `fixedbugs/issue8325.go`, `nosplit.go`, `switch.go`
- B11 (Task 11, 2): `fixedbugs/bug206.go`, `fixedbugs/issue9321.go`
- B12 (Task 12, 33): `append.go`, `bigmap.go`, `blank.go`, `closure2.go`, `fixedbugs/bug026.go`, `fixedbugs/bug027.go`, `fixedbugs/bug047.go`, `fixedbugs/bug048.go`, `fixedbugs/bug055.go`, `fixedbugs/bug148.go`, `fixedbugs/bug285.go`, `fixedbugs/bug286.go`, `fixedbugs/bug290.go`, `fixedbugs/bug333.go`, `fixedbugs/bug355.go`, `fixedbugs/bug378.go`, `fixedbugs/gcc65755.go`, `fixedbugs/issue16037_run.go`, `fixedbugs/issue23017.go`, `fixedbugs/issue23814.go`, `fixedbugs/issue24503.go`, `fixedbugs/issue24547.go`, `fixedbugs/issue26094.go`, `fixedbugs/issue37716.go`, `fixedbugs/issue39541.go`, `fixedbugs/issue43619.go`, `fixedbugs/issue48898.go`, `fixedbugs/issue6269.go`, `fixedbugs/issue69507.go`, `fixedbugs/issue8606.go`, `fixedbugs/issue8947.go`, `map.go`, `range3.go`
- B13 (Task 13, 27): `atomicload.go`, `fixedbugs/bug457.go`, `fixedbugs/issue13160.go`, `fixedbugs/issue15439.go`, `fixedbugs/issue16016.go`, `fixedbugs/issue16130.go`, `fixedbugs/issue18595.go`, `fixedbugs/issue18661.go`, `fixedbugs/issue19113.go`, `fixedbugs/issue22781.go`, `fixedbugs/issue23837.go`, `fixedbugs/issue24419.go`, `fixedbugs/issue24763.go`, `fixedbugs/issue27695.go`, `fixedbugs/issue30956.go`, `fixedbugs/issue31546.go`, `fixedbugs/issue33062.go`, `fixedbugs/issue38093.go`, `fixedbugs/issue4396a.go`, `fixedbugs/issue62203.go`, `fixedbugs/issue70156.go`, `fixedbugs/issue79197.go`, `fixedbugs/issue8004.go`, `gcgort.go`, `gcstring.go`, `print.go`, `struct0.go`
- B14 (Task 14, 13): `const4.go`, `fixedbugs/bug045.go`, `fixedbugs/bug059.go`, `fixedbugs/issue16095.go`, `fixedbugs/issue19078.go`, `fixedbugs/issue27518a.go`, `fixedbugs/issue30476.go`, `fixedbugs/issue80188.go`, `gc.go`, `gc1.go`, `heapsampling.go`, `recover3.go`, `uintptrescapes3.go`
- B15 (Task 15, 10): `complit.go`, `fixedbugs/bug187.go`, `fixedbugs/bug202.go`, `fixedbugs/bug203.go`, `fixedbugs/bug259.go`, `fixedbugs/issue15528.go`, `fixedbugs/issue21687.go`, `initcomma.go`, `initialize.go`, `peano.go`

Total upper bound at L1: 151 of the 274 L1 failures. 46 more are `unsafe` (rejected by decision).

## Questions for the controller

1. Task 3 flips the nullable flag for all of codegen in one commit. Is a change of that width acceptable in wave 1, or do you want it on its own branch with a full IR differential first?
2. QPU item 30 (`append(s, x, y)` with two or more elements, a T gap) is not in the agreed list, but the QPU client and many corpus programs need it. Add it as a task after Task 15?
3. Two small L1 groups have no task: `&^=` (`fixedbugs/bug317.go`, `named.go`) and multi-name `const` specs (`iota.go`, `fixedbugs/issue6866.go`). Add them to Task 6 and Task 9, or leave them for wave 2?
4. `println` writes to stdout in Goo and to stderr in Go (probe p01). It is a silent difference, but the superset L3 check depends on it (the corpus `.out` files hold Go's stderr), and 32 corpus programs with an `.out` file call `println`. Change it, pin it as `divergent` in the conformance matrix, or leave it?
5. All 8 corpus programs that pass L2 and fail L3 on 79f9bee1 give a wrong result, and none is in QPU section 8, so this plan does not fix them: `fixedbugs/bug201.go` (an assertion to `*T3`, where `type T3 T1`, succeeds), `fixedbugs/bug494.go`, `const3.go`, `const8.go`, `fixedbugs/issue17640.go` (the program's self-check panics), `fixedbugs/issue32175.go` (named-result defer, already pinned as `div_named_result_defer`), `fixedbugs/issue35576.go` (`print(f())` of a three-value call prints a struct), and `fixedbugs/issue73476.go` (a nil-dereference panic where Go prints `0 1 2 …`). Task 3 can move some of them. Do you want a wave-1 task to triage the rest, given the "silent wrong results first" order?
6. Goo keywords break valid Go identifiers loudly: `match` (`fixedbugs/issue26411.go`), `try` (`recover.go`), and also `catch`, `let`, `enum`, `arena`, `comptime`, `concept`. That is a superset violation (loud, not silent). Should a later wave make them contextual?
7. Task 2 rejects `@` everywhere. The QPU project's section 5 will later give `@` a meaning in front of declarations. Confirm that a reject now is the right interim state.
8. Task 20 option A does not accept `sort.Slice(x, …)` when `x` has static type `any`. Is that gap acceptable for wave 1?

## Controller rulings (2026-11-27)

1. Task 3 (the zero value of `error` and `?T` is nil) runs FIRST, on its own branch, on opus. Before and after, run a full IR differential: `--emit-llvm` over every golden fixture at -O0 and -O2, and explain every changed function. The controller confirmed the defect on main: for a named result, a struct field, a `make([]error, n)` element and a map miss, `== nil` gives false where Go gives true.
2. Task 5 (`select` on an unbuffered channel) leaves this plan. The goroutine parking plan covers it as Task B5, ruling 10, because the fix needs parked waiters.
3. Add a task after Task 15: `append(s, x, y)` with two or more elements (QPU design item 30).
4. Fold `&^=` into Task 6 and `const` specs with several names into Task 9, if the grammar change is the same. If not, they go to wave 2.
5. Add a task: `print` and `println` write to stderr, as in Go (coord task goolang:D-println-stderr). The superset rule decides this. Update each golden fixture that depends on the old stream, and record the superset change.
6. Add a task: triage the 8 corpus programs that pass L2 and fail L3 (they give a wrong result with exit 0). The task reports the cause of each one. A fix that the triage finds becomes its own task.
7. Task 2 refuses `@` everywhere for now. QPU project 1 can give it a meaning in front of a declaration later.
8. Task 20: `sort.Slice` on a value of static type `any` stays out of wave 1.
9. (Owner, 2026-11-27.) The rule is "all Go is valid Goo, with obvious exceptions, because Goo aims to be better than Go". The reserved Goo keywords (`match`, `try`, `catch`, `let`, `enum`, `arena`, `comptime`, `concept`) are such an exception by design and stay reserved. No task removes them. Add them to the by-design divergences in docs/GO_SPEC_CONFORMANCE.md (with `unsafe`, `recover()` and `init()`). An accidental difference, such as a silent wrong result, `println` on stdout or float formatting, is still a defect to fix.
10. (Controller, 2026-11-27, found during Tasks 1 and 4.) Two more defects for this wave, each after the task that owns the same code:
    - `x := 1/z` with `z` a float64 variable gives an LLVM module verification error (`icmp eq double %z, i0 0`): the divide-by-zero check treats the untyped constant division as an integer division. A loud crash, not a silent result. Fix it next to Task 3's area or as its own small task; add a golden fixture from `go run`.
    - `string(t)` with `type Tag string` gives "cannot convert Tag to string". Go allows a conversion between a named string type and `string`. Add it next to Task 16 (named types) or as its own small task.
11. (Owner, 2026-11-27: "take the most basic go stdlib packages across first, then work on supporting the harder ones".) A measurement of 53 basic stdlib packages from the real Go source (report in /tmp/claude-1000/-mnt-ssd2-Workspace-github-com-goolang/91a25246-c17e-4366-a39e-6904b4115a86/scratchpad/stdlib-move/, with a positive control both ways) found 4 that compile and run today (container/list, container/ring, encoding, structs) and 33 that fail first on a syntax error. So the order of the grammar tasks follows the number of stdlib packages that each one unblocks:
    - Task 10 (case lists, 7 packages, among them unicode, unicode/utf8, unicode/utf16) moves up to run right after Task 6.
    - Task 6 includes selector and index targets in a multi-value `=` (`n, b.err = f()`), which block 5 packages (bufio, encoding/hex, base32, base64, ascii85).
    - New tasks, in this order: (a) an embedded qualified interface (`io.Writer` inside an interface; container/heap, hash); (b) a grouped type declaration `type ( ... )` (hash/fnv); (c) a named function type `type F func(int) int` (bufio); (d) `*p++` and `*p--` (sort); (e) 3-index slices `a[i:j:k]` (unicode/utf8, image/jpeg); (f) range over an integer `for i := range n` (Go 1.22); (g) a one-line embedded struct `type B struct{ A }`, which does not parse today although CLAUDE.md lists embedding.
    - Struct tags stay in the QPU list.
12. (Controller, after Tasks 6 and 7.) The Task 6 grammar of this plan refused `for i, j := 0, 3; i < j; ...`, which is valid Go and compiled before. The implementer used `FOR expr_list2 SHORT_ASSIGN RANGE expression block` instead; its `bison -r all` diff shows only removed conflicts (four COMMA conflicts, ledger family 3), so Task 6 ends at 27 S/R and Task 7 is a zero delta. Accepted.
13. (Controller, found during Task 7; TOP PRIORITY, a silent wrong result.) After `i := n+1` and then `for i := range s {}`, the outer `i` reads the slot of the loop variable and prints 0. Go prints n+1. This existed before Task 7 (4427f67a). Fix it next, with a golden fixture from `go run`. It also blocks corpus program issue5373 at L3.
14. (Controller, found during Task 6.) Two gaps: Goo cannot slice an array (`a[:n]` where `a` is `[4]byte`), and `io.EOF` does not exist. Add both after Task 10.
15. (Controller, from the PR #373 review.) `const n float64 = 3/2` crashes the compiler (SIGILL, exit 132) on main, in native and emit modes. Go gives 1 (an untyped integer division, then the conversion). A loud crash. Fix it with the `1/z` defect of ruling 10, with a golden fixture from `go run`.
16. (Controller, from the PR #372 review.) `goo_format_float` clamps a precision above 400 (`FF_MAX_PREC`); Go prints every digit (`5e-324` with `%.500f` is 502 characters in Go, 402 in Goo). No program reaches it today, because Printf precision is a compile error. Task 17 (strconv.FormatFloat) must remove the clamp, with a heap buffer sized from the precision, and pin `%.500f` and `%.1000f` of 5e-324 and 1.7976931348623157e308 against `go run`.
17. (Controller, from the PR #372 review.) Loud gaps that the fmt review met, to schedule with the stdlib stages: the verbs `%g` and `%e`, any width or precision (`%.3f`, `%10.2f`) are compile errors; `math.Inf`, `math.NaN` and `math.MaxFloat64` do not exist. Each is a compile error, not a wrong result.
18. (Controller, 2026-11-27 18:52, process follow-up, not Go-compat.) `analyzer-lanes-probe` failed once in a pre-push verify-core on PR #377's merge commit d5b93940: its cppcheck lane ran 232 s at -j1, exit 0, with 0 'Checking' lines and 0 findings (checked=0/69). A rerun of the same commit alone gave 138 'Checking' lines, 4,220 findings and PASS. Load average was about 15 with several verify-core runs at once. The gate refused the empty result, which is correct; the cause of the empty cppcheck output is unknown. Find it (a shared cppcheck build dir or output path between parallel targets is the first suspect) before the flake costs another push.
19. (Owner, 2026-11-27 19:40, from the PR #372 second review.) A nil pointer whose `String()` or `Error()` has a POINTER receiver prints `<nil>` in Goo; Go calls the method and prints its text (a nil-safe method, for example `func (l *L) String() string { if l == nil { return "nil-list" } ... }`, prints `nil-list`), and prints `<nil>` only when the method panics, because fmt recovers. Goo has no `recover`. Accepted as a documented divergence for #372. Fix it when fmt gets a recover-like path (a runtime guard that turns a nil-receiver fault inside the fmt call into `<nil>`). Also from that review, older and loud or cosmetic: a boxed map, slice, channel or pointer without `String` prints its TYPE NAME in an `interface{}` (`map[string]int64` where Go prints `map[]`); `%q` and `%d` on a struct are compile errors; `[]interface{}{...}` in an expression is a syntax error.
20. (Controller, process follow-up from the PR #378 review, not Go-compat.) (a) The density self-test has no fault that only the COUNT check can catch: replacing the count test with `if false` keeps the self-test green, because each count fault also lowers the density. Add a fault with baseline `$((A + 1)) $((E * 2))`. (b) `GOLDEN_BAZEL_REPLAY` in tools/golden_bazel.sh skips the real run and still prints PASS; print "REPLAY MODE - no suite ran" and use a distinct exit or message instead. (c) `bazel test //tools:golden_bazel` (tagged manual) cannot work in the runfiles tree (no examples/); that was already true before #378.
21. (Controller, from the PR #373 third round.) `src/codegen/composite_codegen.c` intercepts `os.Args`, `os.Stdout` and `os.Stderr` by the NAME `os`, as it did for `math` before #373. A local or parameter named `os` may read the package value. Probe it (`os := struct{ Args []string }{...}; fmt.Println(os.Args)` against `go run`); if it is wrong, apply the same `TYPE_PACKAGE` check that #373 added for `math`.
22. (Controller, from the Task 11 report.) Struct equality `a == b` does not compile for any struct type, local or qualified: "Failed to generate binary operation". Go compares comparable structs field by field. A loud gap, not a wrong result; it blocks stdlib code that compares struct values (for example `image/color` and `go/token`). Schedule it with the stage 1 compiler gaps.
23. (Controller, from the Task 11 fix round.) The compiler CRASHES (exit 139, a segmentation fault) on two sibling short declarations of func literals with different result types: `f := func() []int {...}` and `f := func() map[string]int {...}` in sibling blocks. It happens on main too, with plain blocks. A crash is loud, but it is a compiler defect on valid Go; find the cause first (likely a scope or type cache keyed by the name `f`). Also from that round: `for _, s := range []struct{A, B int}{{1, 2}}` fails (anonymous struct literal, Task 13).
24. (Controller, 2026-11-29, from the ruling 13 fix, branch fix/range-shadow-slot.) The key of a range over a slice, array or string has the type `int32` in Goo; Go gives it `int`. The range lowering in `src/codegen/statement_codegen.c` registers the key with `type_checker_get_builtin(checker, TYPE_INT32)`. Repro: `for i := range s { j := i; f := func() int { return j }; _ = f() }` gives "return type mismatch: cannot return int32 from a function returning int64"; Go compiles it. An index above 2^31-1 would also wrap. The map-key and channel range loops are not checked yet. Fix after the crashes (rulings 23, 15), with a golden fixture from `go run`.
25. (Controller, 2026-11-29, from the ruling 23 review.) Codegen mirrors each local into the checker scope so that a `type_check_call_expr` re-check can resolve a name. Ruling 13 scoped the codegen value table of a `for`; ruling 23 scoped the checker scope of a block. Nothing scopes the checker scope of a `for` header or a `switch` init: `for f := 0; f < 1; f++ {}` (or `switch f := 0; f {}`) then `f := func() map[string]int {...}; len(f())` gives "Cannot call non-function type int64"; Go prints 2. `if` init is correct. Loud, on main too. Fix after rulings 13 and 23 merge: `scope_push`/`scope_pop` around the `for` lowering (the ruling 13 wrapper) and the `switch` init; probe `select` and a type switch `switch v := x.(type)` too. Golden fixture from `go run`.
26. (Controller, 2026-11-29, from the ruling 15 fix; TOP PRIORITY, a silent wrong result.) `goo_fold_const_int` (src/types/expression_helpers.c) folds in uint64_t with unsigned `/`, `%` and `>>`, so a negative constant folds wrong: `const g int = -7 / 2` gives 9223372036854775804 (Go -3), `-7 % 3` gives 0 (Go -1), `-8 >> 1` gives 9223372036854775804 (Go -4), also for a local and an untyped `const`. The run-time `x := -7 / 2` is correct. The first ruling 15 fix converted the folded pattern to float with a "starts with a unary minus" rule, which turned the loud error of `const h float64 = 3 - 10` and `2 * -3` into a silent 1.8446744073709552e+19 (Go -7, -6). So rulings 15 and 26 are fixed together, on branch fix/const-float-int-div: the folder gets signed Go constant semantics. Check `goo_fold_const_int_ctx` and every caller.
27. (Owner, 2026-11-29: "yes, add math and fmt verbs after the queue".) After the current queue (rulings 13, 23, 15+26, 22, 25, 24, then Tasks 12, 9, 13, 14, 15), add one stdlib task: `math` and the `fmt` verbs. Measured 2026-11-29 with a neural-network program in the style of a C tutorial (youtu.be/ULaymSktxlo): structs with strides, value and pointer matrices, uint32 and float32, `goo test` all give output identical to Go; the only blockers are (a) `math` has 5 members (Abs, Max, Min, Pow, Sqrt), so Exp, Log and Round are missing, and (b) `Printf` with a precision (`%.6f`, `%8.3f`) or `%e`/`%g` is a compile error (ruling 17). Approach (controller recommendation): libm C shims now (strategy C), with a gate that compares each function with go1.27.4 on fixed inputs, because glibc and Go can differ in the last bit; replace with vendored Go `math` source when the trusted stdlib can compile it (it needs `unsafe` for Float64bits). Fold ruling 17 (verbs, width, precision, math.Inf/NaN/MaxFloat64) and ruling 16 (precision above 400) into the same task.
28. (Controller, 2026-11-29, from the ruling 15/26 fix, branch fix/const-float-int-div; NOT verified by the controller yet.) (A) Loud crash on valid Go: `const a = 5; const b = a / 2` at package level gives SIGSEGV in `codegen_emit_divzero_check` (expression_codegen.c:1567) from `codegen_generate_const_decl`: the codegen const folder uses the context-free fold, misses `a`, and falls to run-time division code with no builder block. `a + 2` works. Go prints 2. (B) Invalid Go accepted: the return, switch and call fit gates still guess the sign from the AST, so `func f() uint64 { return 3 - 10 }` is accepted and wraps; Go rejects it. (C) `const f float64 = 1<<64 - 1` is a compile error (the folder range is [-2^63, 2^64)); Go prints 1.8446744073709552e+19. (D) An integer literal above 2^64 saturates to MaxUint64 with no error; Go rejects it. Order: A first (a crash on valid Go), then B and D (they accept invalid Go), then C.
25b. (Controller CORRECTION, 2026-11-29.) Ruling 25 is wrong about `switch`: the controller probe had an EMPTY switch body, which fails with a syntax error, and the cut output hid that. The `switch` init is scoped already (the parser wraps it in a block, as for `if`, and #400 scopes blocks); range keys and type-switch bindings push their own scope; select bindings never enter the checker scope. Only the three-clause `for` init leaked. Fixed on branch fix/header-checker-scope (7cd01699).
29. (Controller, 2026-11-29, from the ruling 25 fix; loud gaps on valid Go, Go outputs not yet checked by `go run`.) (A) An empty `switch` body is a syntax error: `switch f := 0; f {}` gives "unexpected }, expecting case or default"; Go accepts it. A grammar change: use the goo-grammar skill and the tripwire. (B) Range over an integer (Go 1.22): `for f := range 1 {}` gives "for-range supported only on slice/array/string/map/channel types". Known limits, not defects: `select` with `v, ok :=`, and a closure that captures a loop variable.
30. (Controller, 2026-11-29, from the ruling 22 fix, branch feat/struct-equality; not yet run with `go run` by the controller.) (A) Interface `==` does not compile: `var a, b any = 1, 1; a == b` gives "Failed to generate binary operation"; Go prints true (and panics at run time on an uncomparable dynamic type). The runtime has `goo_iface_key_eq`, but its panic text says "map key". Struct fields of interface type stay refused until this lands. (B) A `switch` on a comparable struct tag is refused (type_checker.c near 5116); the new comparator can probably lift it. (C) A struct map key with an array field is still refused by `struct_is_comparable_key`; the comparator supports arrays now, but the key hash was not checked. (D) Cosmetic: `type_to_string` prints `int` as `int64` in diagnostics, so a message says `[]int64` where Go says `[]int`.
31. (Controller, 2026-11-29, from the ruling 28A fix, branch fix/const-ident-div-crash; both loud, both on main before that branch.) (A) An untyped float constant with an integer value is refused as an array length: `const x = 5.0; var arr [x]int` gives "array length must be a constant expression"; Go accepts it (len 5, checked with go run). (B) Untyped constant arithmetic that mixes an int and a float constant is refused: `const a = 5; const f = a / 2.0` gives "mismatched types int64 and float64"; Go prints 2.5 (reported by the implementer, not yet run with go run by the controller). Both need untyped-constant kinds in the checker (Go: an untyped constant takes the kind of the "largest" operand: int < rune < float < complex).
32. (Controller, 2026-11-29, from the ruling 24 fix, branch fix/range-key-int.) (A) Range over a pointer to an array is refused: `p := &a; for i, v := range p {}` gives "for-range supported only on slice/array/string/map/channel types"; Go ranges over the array (reported with Go output by the implementer, not yet run by the controller). Loud. Fold into ruling 29 (range over an integer), the same check. (B) `fmt.Printf("%T", x)` is "unknown format verb"; fold into ruling 27 (the fmt verbs task).
33. (Controller, 2026-11-29, from the ruling 29A fix, branch fix/empty-switch-body.) `select {}` now compiles and blocks forever through `goo_select(NULL, 0, -1)`, which sleeps the worker thread in a 1 s loop (the same polling idiom as every blocking select in channels.c today). Two differences from Go remain: (1) it holds one OS worker thread instead of parking the goroutine, so N such goroutines starve N workers; (2) with no other goroutine, Go stops with "fatal error: all goroutines are asleep - deadlock!" and Goo blocks forever. Both belong to the goroutine-parking work (feat/goroutine-parking). Also noted: Goo accepts `switch w := v.(type) {}` where Go rejects "declared and not used" (Goo has no unused-variable check).
34. (Controller, 2026-11-29, from the ruling 29B fix; TOP PRIORITY, a silent wrong result, confirmed with go run.) In a range over a slice, an array or a string, a write to the key variable changes the iteration count: `for i := range s { i += 10; c++ }` on 3 elements gives c=1 (Go 3); `for i := range a { i = 100; d++ }` on 4 elements gives d=1 (Go 4). The loop counter and the key slot are one alloca. Go 1.22 gives each iteration its own variable. Fix with a hidden counter, as the integer range of branch feat/range-over-int does; stack the fix on that branch. The three-clause `for` is correct.
35. (Controller, 2026-11-29, from the ruling 29B fix; loud, not yet run by the controller.) Through a pointer to an array, `len(p)` gives "len() requires an array, slice, string, or map argument" and `p[i]` gives "Cannot index type *[4]int64"; Go accepts both (len N, auto-dereference). So the Go pattern `for i := range p { p[i] ... }` does not compile yet.
