# Security Audit Fixes Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove the memory-safety defects (C1-C8, H1-H3) and the compiler
denial-of-service defects (M1-M7, L1-L5) that the 2026-11-24 audit found.

**Architecture:** The plan has six tracks. Each track is one branch from
`origin/main` and one pull request. Tracks 1, 4, 5 and 6 touch separate files
and can run in parallel. Track 2 must merge before Track 3 starts, because
both tracks change what the escape analysis promotes and releases.

Each defect gets a regression fixture first. The fixture must fail on
`origin/main`, and then the fix must make it pass.

**Tech Stack:** C23, LLVM-C API, bison, POSIX (`mmap`, `sigaltstack`), valgrind,
the existing golden runner (`scripts/run_golden.sh`).

**Spec:** `docs/2026-11-24-security-audit.md` (finding IDs C1-C8, H1-H3, M1-M7,
L1-L6 are from that file).

## Global Constraints

- Language standard: C23. CI builds with `make CC=gcc-14`. CI clang is 18.1.3.
- Before a pull request opens, `make verify-core` must pass. Read the real
  exit status, not the status of a pipe.
- A change to `src/parser/parser.y`, `src/parser/lexer_bridge.c`, or lexer token
  emission uses the `goo-grammar` skill. `./scripts/grammar-tripwire.sh` must
  pass before and after the change.
- A new gate in `VERIFY_ALL_DEPS` needs, in the same commit: a real
  `--self-test` mechanism in its script, and a bump of
  `tools/parity-gate-count.txt`. Do not add to
  `scripts/probe-teeth-baseline.txt`.
- Commits: conventional commits, imperative mood, one logical change for each
  commit. Commits are unsigned in this repository.
- A panic in an emitted program prints `panic: <message>` to stderr and exits
  with status 2. Use the Go message text where Go has one.
- A golden fixture is `examples/<name>.goo` plus `examples/<name>.expected.txt`
  (stdout). Add `examples/<name>.exit` (one integer) for a non-zero exit, and
  `examples/<name>.stderr.txt` (a substring) for the panic text. `make
  test-golden` and `make test-golden-o2` run every fixture.
- A reject fixture is `tests/golden/reject/<name>.goo` plus `<name>.err.txt`.
  `make test-golden-reject` runs it.
- Each new fixture must fail on `origin/main` before the fix. Record the failure
  output in the commit message body. A fixture that passes before the fix
  proves nothing.
- Do not raise the scope. A finding from a review of this work goes to the user
  as a question. It does not become a new task in this plan.

## Decisions (each needs approval from the user before its track starts)

**D1 - What promotes `&x` to the heap (Track 2).**
- (a) Delete line 159, so that every local whose address is taken goes to the
  heap. Pro: one line, and sound. Con: no release path frees a promoted slot.
  Every `&x` (each pointer-receiver call on a local, each `fmt.Sscan(&x)`)
  becomes a leak.
- (b) Promote a local only when `local_escape` says that its address escapes.
  Pro: a stack slot stays on the stack when the address does not escape. Con:
  this fix is only as sound as `local_escape`. Track 3 corrects the
  ownership side of that analysis, not the escape side.
- **Recommendation: (b).** Each pointer-receiver method call on a local takes
  its address, so (a) would add a leak to almost every program.

**D2 - When a caller owns a call result (Track 3).**
- (a) Close each hole separately: named results, global sources, and values
  stored into a parameter. Pro: small diffs. Con: the default stays "owned
  unless a hole is known". The next unknown hole is the next use-after-free.
- (b) Add a positive `returns_fresh` summary. The caller owns a result only if
  the callee proves it fresh. Fresh means that every return path gives a new
  allocation, and that the callee did not also store that allocation. Pro: the default becomes "not owned", so an unknown case
  leaks and does not free. Con: some locals that ARC releases today become
  unreleased. Track 3 measures the cost.
- **Recommendation: (b).** A leak is the failure mode that ADR 0002 accepts. A
  use-after-free is not acceptable.

**D3 - A safe `delete` during `range` (Track 4).**
- (a) The map counts its active iterators. While the count is above zero,
  `delete` marks an entry dead and does not free it. The last iterator to end
  frees the dead entries. Codegen emits `goo_map_iter_end` at each loop exit
  through the existing `codegen_emit_loop_scope_releases` sites. Pro: a small
  change, and a missed exit (a panic) only leaks. Con: one runtime call at
  each loop exit.
- (b) Reference-count each list node, so that a cursor keeps its node alive.
  Con: a removed node must also keep its `next` alive, and a loop that ends
  early keeps the whole tail alive.
- (c) Replace the list with a hash table now. This also fixes M6. Con: a large
  change to the hottest runtime structure. Also, a table still needs (a) to
  stay safe when its storage grows during a `range`.
- **Recommendation: (a) now. Do (c) later as its own performance plan.** The
  key format from Task 4.1 carries over to (c) without change.

**D4 - Goroutine stack (Track 5).**
- (a) Reserve a 1 MiB stack with `mmap(MAP_NORESERVE | MAP_STACK)` and a
  `PROT_NONE` guard page below it. A `SIGSEGV` handler on an alternate stack
  prints `fatal error: stack overflow` and exits 2. Pro: the kernel commits only
  the pages that the goroutine uses, so the physical cost stays the same. A
  stack overflow stops the program and does not corrupt memory. Con: 1 MiB of
  address space for each goroutine, and a signal handler in the runtime.
- (b) Keep the 64 KiB heap block and add a guard page only. Con: recursion that
  is legal in Go still stops the program at a small depth.
- (c) Growable stacks. Con: `ucontext` cannot move a stack, so this needs a new
  scheduler.
- **Recommendation: (a).** Task 5.1 waits until `worktree-sim-scheduler`
  merges, because that branch changes 328 lines of `concurrency.c`.

**D5 - How CI catches a use-after-free fixture (Tracks 2 and 3).**
- `test-golden-poison` is not in `verify-core`. A plain golden fixture can pass
  while it reads freed memory.
- **Recommendation:** add one gate, `arc-uaf-probe` (Task 2.1). It runs each
  `tests/arc_uaf/*.goo` under valgrind and compares stdout. Do not move all of
  `test-golden-poison` into `verify-core`, because its cost and its state on
  `main` are not measured.

## Review Focus

1. **Address taken inside a loop, with a closure and a goroutine together.**
   The decl-site allocation (Task 2.2) must give each iteration its own slot.
   The existing closure-capture fixture must not change its output. Task 2.2
   pins this with `tests/arc_uaf/loop_addr_closure.goo`.
2. **`break`, `return` and `goto` out of a `range` over a map, and a panic
   inside one.** The iterator count must return to zero on every exit except a
   panic. Task 4.2 pins `map_range_break_then_delete`.
3. **A map with string keys that a goroutine fills and `main` reads.** The new
   key format must keep the key bytes alive for the life of the entry. Task 4.1
   pins `map_string_key_from_goroutine`.
4. **A recursive function with a fresh result (`returns_fresh` fixpoint).**
   Pessimistic start: a recursive function is not fresh until the iteration
   proves it. Task 3.2 pins `tests/arc_uaf/recursive_fresh.goo`.
5. **The daemon benchmark after Tracks 2 and 3.** The block count must not
   grow without a recorded reason. Tasks 2.3 and 3.4 measure it.

---

## Track 1 - Codegen and channel checks (branch `fix/audit-codegen-checks`)

Findings C5, C6, C7, H3, L3. Model tier: sonnet.

### Task 1.1: `make([]T, len, cap)` range checks (C5)

**Files:**
- Modify: `src/codegen/call_codegen.c:1157-1190`
- Modify: `src/runtime/runtime.c:1353` (`goo_slice_alloc`)
- Create: `examples/make_negative_len.{goo,expected.txt,exit,stderr.txt}`,
  `examples/make_negative_cap.*`, `examples/make_len_gt_cap.*`

**Interfaces:**
- Produces: `void goo_panic_makeslice_len(void) __attribute__((noreturn))` and
  `void goo_panic_makeslice_cap(void) __attribute__((noreturn))` in
  `include/runtime.h` and `src/runtime/runtime.c`.

- [ ] **Step 1: Write the three failing fixtures**

```go
// examples/make_negative_len.goo
package main

import "fmt"

func main() {
	n := 0
	n = n - 1
	s := make([]int, n)
	fmt.Println("unreachable", len(s))
}
```
`expected.txt` is empty. `.exit` is `2`. `.stderr.txt` is
`makeslice: len out of range`.

`make_negative_cap.goo`: the same body with `s := make([]int, 0, n)`.
`.stderr.txt` is `makeslice: cap out of range`.

`make_len_gt_cap.goo`: `l, c := 100, 2` then `s := make([]int, l, c)`.
`.stderr.txt` is `makeslice: cap out of range`.

- [ ] **Step 2: Run** `make test-golden`. Expected: all three fail. The first prints `unreachable -1`.

- [ ] **Step 3: Emit the checks in `call_codegen.c`.** After `len64` and
  `cap64` are widened, emit `len < 0` (signed) → call
  `goo_panic_makeslice_len`. Then emit `cap < 0 || len > cap` (signed) → call
  `goo_panic_makeslice_cap`. Use the same branch-to-cold-block shape as the
  existing bounds check. In `goo_slice_alloc`, panic with
  `makeslice: len out of range` when `count < 0`. This is defence in depth
  for callers that do not go through codegen.

- [ ] **Step 4: Run** `make test-golden test-golden-o2`. Expected: PASS, with no other fixture changed.

- [ ] **Step 5: Commit** `fix(codegen): panic on a negative or inverted make length (C5)`

### Task 1.2: Load a map value from a struct field before a map call (C6)

**Files:**
- Modify: `src/codegen/expression_codegen.c:154, :214, :1810`
- Modify: `src/codegen/composite_codegen.c:200`
- Create: `examples/map_in_struct_field.*`, `examples/map_in_struct_field_nil_write.*`

- [ ] **Step 1: Write the failing fixtures**

```go
// examples/map_in_struct_field.goo
package main

import "fmt"

type S struct{ m map[string]int }

func (s *S) Put(k string, v int) { s.m[k] = v }

func main() {
	s := &S{m: make(map[string]int)}
	s.Put("a", 1)
	s.m["b"] = 2
	s.m["a"] += 10
	v := S{m: map[string]int{"z": 5}}
	fmt.Println(len(s.m), s.m["a"], s.m["b"], v.m["z"])
}
```
`expected.txt`: `2 11 2 5`.

`map_in_struct_field_nil_write.goo`: `var s S` then `s.m["a"] = 1`. `.exit` is
`2`. `.stderr.txt` is `assignment to entry in nil map`.

- [ ] **Step 2: Run** `make test-golden`. Expected: the first fixture crashes with SIGSEGV. The second exits 0.

- [ ] **Step 3: Fix the four sites.** When the map base is an lvalue (a field
  or an index result), load the map pointer from the lvalue address before
  the call. Use the same path that already loads the index value. Do not
  change the path for a plain local map, which is correct.

- [ ] **Step 4: Run** `make test-golden test-golden-o2`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(codegen): pass a struct-field map by value to the map runtime (C6)`

### Task 1.3: `MinInt / -1` and `MinInt % -1` (H3)

**Files:**
- Modify: `src/codegen/expression_codegen.c:2627` (SDiv), `:2640` (SRem), and the compound `/=` and `%=` path
- Create: `examples/minint_div_neg1.*`

- [ ] **Step 1: Write the failing fixture**

```go
// examples/minint_div_neg1.goo
package main

import "fmt"

func main() {
	x := int64(-9223372036854775808)
	y := int64(-1)
	fmt.Println(x/y, x%y)
	a := int32(-2147483648)
	b := int32(-1)
	fmt.Println(a/b, a%b)
	c := int8(-128)
	d := int8(-1)
	c /= d
	fmt.Println(c)
}
```
`expected.txt`:
```
-9223372036854775808 0
-2147483648 0
-128
```

- [ ] **Step 2: Run** `make test-golden test-golden-o2`. Expected: -O0 fails with SIGFPE. -O2 prints `1 0`.

- [ ] **Step 3: Guard signed division.** After the existing divide-by-zero
  check, branch on `divisor == -1`. On that branch, `/` gives `0 - x`
  (wrapping `LLVMBuildSub`, no `nsw` flag) and `%` gives `0`. Otherwise use
  `SDiv`/`SRem`. Join with a phi. Apply the same guard to every signed width.

- [ ] **Step 4: Run** `make test-golden test-golden-o2`. Expected: PASS at both levels.

- [ ] **Step 5: Commit** `fix(codegen): define MinInt / -1 and MinInt % -1 as Go does (H3)`

### Task 1.4: Channel buffer size overflow (C7)

**Files:**
- Modify: `src/runtime/channels.c:11-29` (`goo_make_chan`)
- Create: `examples/make_chan_huge.*`

- [ ] **Step 1: Write the failing fixture.** The body is `n := 1 << 61` then
  `ch := make(chan int, n)` then `ch <- 1`. `.exit` is `2`. `.stderr.txt` is
  `makechan: size out of range`.

- [ ] **Step 2: Run** `make test-golden`. Expected: fail (SIGSEGV or a wrong exit).

- [ ] **Step 3: Check the product.** Use `ckd_mul` from `<stdckdint.h>` (C23).
  Panic with `makechan: size out of range` if the multiplication overflows or
  the size is negative.

- [ ] **Step 4: Run** `make test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(runtime): refuse a channel buffer whose size overflows (C7)`

### Task 1.5: Nil check for a value-receiver call through a pointer (L3)

**Files:**
- Modify: `src/codegen/call_codegen.c`, value-receiver call path (about :406-430)
- Create: `examples/nil_ptr_value_receiver.*`

- [ ] **Step 1: Write the failing fixture.** `type T struct{ a int }`,
  `func (t T) Val() int { return t.a }`, then `var p *T` and
  `fmt.Println(p.Val())`. `.exit` is `2`. `.stderr.txt` is
  `invalid memory address or nil pointer dereference`.

- [ ] **Step 2: Run** `make test-golden`. Expected: fail with SIGSEGV (rc 139).

- [ ] **Step 3: Emit the existing nil-pointer check** on the receiver pointer
  before the load that makes the value copy.

- [ ] **Step 4: Run** `make test-golden test-golden-o2`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(codegen): nil-check the pointer before a value-receiver call (L3)`

---

## Track 2 - Address-taken locals (branch `fix/audit-addr-escape`)

Finding C1. Needs D1 and D5. Model tier: opus for Task 2.2, because the
promotion decision must be sound across closures, goroutines, and loops. Sonnet
for Tasks 2.1 and 2.3.

### Task 2.1: The `arc-uaf-probe` gate (D5)

**Files:**
- Create: `scripts/arc_uaf_probe.sh`, `tests/arc_uaf/` (directory)
- Modify: `Makefile` (target `arc-uaf-probe`, add it to `VERIFY_ALL_DEPS`, add it to `.PHONY`)
- Modify: `tools/parity-gate-count.txt` (+1)

**Interfaces:**
- Produces: a fixture is `tests/arc_uaf/<name>.goo` plus
  `tests/arc_uaf/<name>.expected.txt`. The gate passes only if each fixture
  compiles (default flags, ARC on), runs under `valgrind --error-exitcode=99`
  with exit 0, and prints the expected stdout.

- [ ] **Step 1: Write `scripts/arc_uaf_probe.sh`** with these rules:
  - The script fails if the fixture list is empty.
  - The script fails if a compile fails. Check the compiler status before you
    compare output.
  - The script prints `arc-uaf-probe: SKIPPED (valgrind not found)` and exits
    0 only when valgrind is absent. This is the same rule as `arc-release-probe`.
  - The script reads each exit status directly, never through a pipe.
  - `--self-test` uses `$(CC)` to compile a 5-line C program that reads
    freed memory. The harness must report that program as a failure. The
    harness must also report a correct C program as a pass. The self-test
    sets its own `PATH`, so it does not depend on the state of the machine.

- [ ] **Step 2: Add the target and the gate.** Wire `arc-uaf-probe` and its
  self-test into `VERIFY_ALL_DEPS`. Bump `tools/parity-gate-count.txt` by 1.

- [ ] **Step 3: Run** `./scripts/arc_uaf_probe.sh --self-test`. Expected: PASS. Then run `make probe-teeth-probe` and `tools/parity_test.sh`. Expected: PASS.

- [ ] **Step 4: Commit** `test(arc): add arc-uaf-probe, a valgrind gate for use-after-free fixtures`

### Task 2.2: Promote an escaping `&x`, and allocate it at the declaration (C1)

**Files:**
- Modify: `src/codegen/function_codegen.c:155-160` (`escape_prepass_compute`), `:409-452` (`codegen_alloc_local_promoted`)
- Create: `tests/arc_uaf/addr_return.goo`, `addr_field.goo`, `addr_global.goo`,
  `addr_chan.goo`, `addr_iface.goo`, `addr_loop_list.goo`,
  `addr_loop_append.goo`, `loop_addr_closure.goo` (each with `.expected.txt`)

**Interfaces:**
- Consumes: `local_escape` verdicts for the function (see
  `include/escape_core.h`), and the `arc-uaf-probe` fixture format from Task 2.1.

- [ ] **Step 1: Write the failing fixtures.** Each one calls `fill()` after the
  escape, so that a dangling slot is overwritten:

```go
// tests/arc_uaf/addr_return.goo
package main

import "fmt"

func f(x int) *int { return &x }

func fill() int {
	var a [64]int
	s := 0
	for i := 0; i < 64; i++ {
		a[i] = 0x5555
		s += a[i]
	}
	return s
}

func main() {
	p := f(41)
	fill()
	fmt.Println(*p)
}
```
Expected: `41`.

```go
// tests/arc_uaf/addr_loop_list.goo  (body of main)
type N struct {
	v    int
	next *N
}
// in main:
var head *N
for i := 0; i < 3; i++ {
	n := N{v: i}
	n.next = head
	head = &n
}
for p := head; p != nil; p = p.next {
	fmt.Println(p.v)
}
```
Expected: `2`, `1`, `0` on three lines.

The other fixtures use the same shape:

- `addr_field`: the function returns `B{p: &x}`.
- `addr_global`: `G = &y`, then `fill()`, then `*G`.
- `addr_chan`: send `&x` on a buffered channel, return, and receive in `main`.
- `addr_iface`: return `&t` as an interface value and call a method on it.
- `addr_loop_append`: `v := i + 40` then `r = append(r, &v)`, for two
  iterations. Expected: `40 41`.
- `loop_addr_closure`: the body of `main` is below. Expected: `0`, `1`, `2`,
  `2` on four lines.

```go
fs := []func() int{}
done := make(chan int, 1)
for i := 0; i < 3; i++ {
	n := i
	p := &n
	fs = append(fs, func() int { return *p })
}
go func() { done <- fs[2]() }()
for _, f := range fs {
	fmt.Println(f())
}
fmt.Println(<-done)
```

- [ ] **Step 2: Run** `make arc-uaf-probe`. Expected: every fixture except `loop_addr_closure` fails.

- [ ] **Step 3: Change the promotion rule.** Remove the `g_escape_has_go`
  reset. Keep a name in the promoted set only if `local_escape` reports that
  the address of that local escapes (any reason other than none). Keep the
  existing `go` capture case as an escape reason. If `local_escape` has no
  taint for the address of a local, stop and report this to the controller.
  Do not add a second escape analysis. Allocate every promoted
  slot at the declaration site, as the `force_promote` path already does.
  Delete the entry-block hoist, and update its comment. Then each execution
  of a declaration in a loop makes a new slot.

- [ ] **Step 4: Run** `make arc-uaf-probe test-golden test-golden-o2`. Expected: PASS, with no golden output changed.

- [ ] **Step 5: Commit** `fix(codegen): heap-promote a local whose address escapes, per declaration (C1)`

### Task 2.3: Measure and document the cost of Task 2.2

**Files:**
- Modify: `CLAUDE.md`, section "What is NOT reclaimed"
- Modify: `docs/adr/0005-measurements/` (add `2026-11-24-addr-promotion.md`)

- [ ] **Step 1: Measure the daemon benchmark.** Build `bench/daemon/daemon.goo`
  from `origin/main` and from this branch in one sitting. Run each at 400,000
  requests. Record peak RSS, and bytes and blocks in use at exit. Read the
  block count first.

- [ ] **Step 2: Write the measurement file** with both rows and the command
  lines. Add one bullet to "What is NOT reclaimed": an escaping
  address-taken local is heap-promoted and never released. Give the measured
  block delta.

- [ ] **Step 3: Commit** `docs(arc): measure the cost of escaping-address promotion`

---

## Track 3 - ARC ownership (branch `fix/audit-arc-ownership`)

Findings C2, C3, C4. Needs D2. Start after Track 2 merges. Model tier: opus for
Tasks 3.2 and 3.3, because each one changes a soundness argument in an
interprocedural fixpoint. Sonnet for Tasks 3.1 and 3.4.

### Task 3.1: A bare `return` returns the named results (C3)

**Files:**
- Modify: `src/types/escape_core.c:952-967` (the `AST_RETURN_STMT` arm)
- Modify: `src/types/param_escape.c` and `src/types/local_escape.c`, only where the named-result names must enter the environment
- Create: `tests/arc_uaf/named_result_bare_return.{goo,expected.txt}`

- [ ] **Step 1: Write the failing fixture**

```go
package main

import "fmt"

type Box struct{ s string }

func pick(p *Box) (r *Box) {
	r = p
	return
}

func use() *Box {
	b := &Box{s: "alive"}
	r := pick(b)
	if r.s == "" {
		return nil
	}
	return b
}

func main() {
	b := use()
	fmt.Println(b.s)
}
```
Expected: `alive`.

- [ ] **Step 2: Run** `make arc-uaf-probe`. Expected: FAIL (valgrind invalid read).

- [ ] **Step 3: Treat a bare `return`** in a function with named results as
  `return r1, r2, ...`. Call the `on_return` hook with the taint of each named
  result.

- [ ] **Step 4: Run** `make arc-uaf-probe param-escape-test local-escape-test release-decision-test`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(escape): a bare return reports the named results' taint (C3)`

### Task 3.2: Own a call result only on a positive `returns_fresh` proof (C2)

**Files:**
- Modify: `include/param_escape.h:31-38` (add a field), `src/types/param_escape.c`
- Modify: `src/types/release_decision.c:1029-1042` (`call_result_is_owned`)
- Modify: `tests/` unit test for `param_escape` (where `param-escape-test` lives)
- Create: `tests/arc_uaf/result_stored_in_param.goo`, `result_from_global_slice.goo`, `recursive_fresh.goo` (each with `.expected.txt`)

**Interfaces:**
- Produces: `bool returns_fresh;` in `ParamEscapeSummary`. True only if every
  return path of the function gives one of these values:
  - a fresh allocation expression (`&T{}`, `new`, `make`, a composite literal)
  - the result of an owned-result shim
  - a call to a function whose summary has `returns_fresh`
  - a local that holds only such a value, with RETURN as its only escape reason
- `call_result_is_owned` returns `s->returns_fresh`, not `!s->return_escapes`.
  Keep `return_escapes` for retention, because other callers read it.

- [ ] **Step 1: Write the failing fixtures**

```go
// tests/arc_uaf/result_stored_in_param.goo
package main

import "fmt"

type Box struct{ v int }
type Reg struct{ items []*Box }

func mkReg(r *Reg) *Box {
	b := &Box{v: 30}
	r.items = append(r.items, b)
	return b
}

func use(r *Reg) int {
	b := mkReg(r)
	if b.v > 0 {
		return 1
	}
	return 0
}

func main() {
	r := &Reg{}
	n := use(r)
	fmt.Println(n, r.items[0].v)
}
```
Expected: `1 30`.

`result_from_global_slice.goo`: `var GS []*Box`, `func getS() *Box { return
GS[0] }`, and `peek()` reads `getS().v`. `main` calls `peek()` two times, then
prints `GS[0].v`. Expected: `2 2`.

`recursive_fresh.goo`: a loop of 3 iterations calls `mk(2)` and prints the
`v` field of each result. The function `mk` is:

```go
func mk(n int) *Box {
	if n == 0 {
		return &Box{v: 7}
	}
	return mk(n - 1)
}
```

Expected: `7` on three lines. This fixture must also stay free of leaks, but
the gate checks only valgrind errors.

Add a unit test to the `param_escape` suite with these assertions:
`returns_fresh` is false for `getS`, false for `mkReg`, true for `mk`, and
false for `pick` from Task 3.1.

- [ ] **Step 2: Run** `make arc-uaf-probe param-escape-test`. Expected: the first two fixtures and the unit test fail.

- [ ] **Step 3: Compute `returns_fresh`** in the existing outer fixpoint.
  Initialise every summary to `false`. Set it to `true` only when the rule
  above holds with the current summaries. Iterate until no summary changes.
  The value only goes from false to true, so the iteration stops. The result
  is the least fixpoint, which is the sound one.

- [ ] **Step 4: Run** `make arc-uaf-probe param-escape-test release-decision-test release-decision-teeth test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(arc): own a call result only when the callee proves it fresh (C2)`

### Task 3.3: Condition 6 follows views through locals (C4)

**Files:**
- Modify: `src/types/release_decision.c` (condition 6, `mark_mentions` at :259, and the header comment for condition 6)
- Create: `tests/arc_uaf/loop_view_substring.goo`, `loop_view_split_elem.goo` (each with `.expected.txt`)

- [ ] **Step 1: Write the failing fixtures**

```go
// tests/arc_uaf/loop_view_substring.goo
package main

import (
	"fmt"
	"strings"
)

func main() {
	outer := ""
	for i := 0; i < 3; i++ {
		x := strings.ToUpper("abcdef")
		y := x[1:]
		outer = y
	}
	fmt.Println(outer)
}
```
Expected: `BCDEF`.

`loop_view_split_elem.goo`: `parts := strings.Split("a,b,c", ",")`,
`e := parts[1]`, `outer = e`. Expected: `b`.

- [ ] **Step 2: Run** `make arc-uaf-probe`. Expected: FAIL (invalid read).

- [ ] **Step 3: Replace the name test with a taint test.** Find each
  assignment in the loop whose target lives longer than one iteration. If
  the `local_escape` taint set of its right-hand side contains a
  loop-declared local `x`, refuse the release of `x`. Use the taint sets that `local_escape` already
  computes. Do not walk names again.

- [ ] **Step 4: Run** `make arc-uaf-probe release-decision-test release-decision-teeth arc-loop-carried-probe test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(arc): refuse a loop release when a view of the local escapes the iteration (C4)`

### Task 3.4: Measure the precision cost of Track 3

**Files:**
- Modify: `docs/adr/0005-measurements/` (add `2026-11-24-arc-ownership.md`), `CLAUDE.md` "Memory model" figures if they move

- [ ] **Step 1: Run** `./scripts/arc_reason_census.sh` on `origin/main` and on this branch. Record the released-local count and each reason count.

- [ ] **Step 2: Run** the daemon benchmark, both builds in one sitting, as in Task 2.3.

- [ ] **Step 3: Write the measurement file.** If the block count at exit grows, list the locals that ARC no longer
  releases. Give the reason for each one.

- [ ] **Step 4: Commit** `docs(arc): measure the precision cost of the ownership fixes`

---

## Track 4 - Map runtime correctness (branch `fix/audit-map-runtime`)

Findings C8, H2. Needs D3. Model tier: sonnet.

### Task 4.1: String map keys keep their length (H2)

**Files:**
- Modify: `include/runtime.h:441-447`, `src/runtime/runtime.c:1077-1340` (key compare, set, get, delete, iterator, key release)
- Modify: `src/codegen/codegen.c:835` and each map call site in `src/codegen/` that passes a string key (`grep -n goo_map_ src/codegen/*.c`)
- Create: `examples/map_string_key_nul.*`, `examples/map_string_key_substring.*`, `examples/map_string_key_from_goroutine.*`

**Interfaces:**
- Produces: `typedef struct GooStrKey { const char* ptr; int64_t len; } GooStrKey;`
  in `include/runtime.h`. A string-keyed map stores a pointer to a heap
  `GooStrKey` that the entry owns. The key bytes are copied at insert. Lookups
  pass a pointer to a stack `GooStrKey`. `goo_map_iter_next_sv` gives back the
  stored `GooStrKey*`, and codegen builds the `{ptr, len}` string from it.
  Compare with `len` equality, then `memcmp`.

- [ ] **Step 1: Write the failing fixtures**

```go
// examples/map_string_key_substring.goo
package main

import "fmt"

func main() {
	m := map[string]int{}
	m["x\x00y"] = 1
	m["x\x00z"] = 2
	s := "hello world"
	m[s[0:5]] = 3
	m[s] = 4
	fmt.Println(len(m), m["x\x00y"], m["x\x00z"], m["hello"], m["hello world"])
	for k := range m {
		if k == "hello" {
			fmt.Println("found", len(k))
		}
	}
}
```
`expected.txt`: `4 1 2 3 4` then `found 5`. Split this program into
`map_string_key_nul` and `map_string_key_substring` along its two halves.

`map_string_key_from_goroutine.goo`: a goroutine builds 100 keys with
`strconv.Itoa(i)` into a map, then sends `done`. `main` sums `m["0"]` to
`m["99"]`. Expected: the sum.

- [ ] **Step 2: Run** `make test-golden`. Expected: the NUL and substring fixtures fail.

- [ ] **Step 3: Implement the key format** above. Keep `goo_map_set_sv_owning`
  semantics: the entry always owns its `GooStrKey` copy, so release the
  owned key of the caller after the copy.

- [ ] **Step 4: Run** `make test-golden test-golden-o2 arc-release-probe arc-map-key-local-probe`. Then run `GOO_ARC_DEBUG=1` on `bench/daemon/daemon.goo` and compare its key verdicts with `origin/main`. Expected: PASS, and the same verdicts.

- [ ] **Step 5: Commit** `fix(runtime): compare string map keys by length and bytes (H2)`

### Task 4.2: `delete` during `range` defers the free (C8)

**Files:**
- Modify: `include/runtime.h`, `src/runtime/runtime.c` (`GooMapSV`, `goo_map_iter_init_sv`, `goo_map_iter_next_sv`, `goo_map_delete_sv`, `goo_map_clear_sv`, lookup functions)
- Modify: `src/codegen/statement_codegen.c` (map `range` lowering, and `codegen_emit_loop_scope_releases` call sites at :524, :540, :562, :580)
- Create: `examples/map_range_delete_all.*`, `examples/map_range_break_then_delete.*`, `examples/map_range_clear.*`

**Interfaces:**
- Produces: `int32_t active_iters;` in `GooMapSV`, `bool dead;` in
  `GooMapEntrySV`, and `void goo_map_iter_end_sv(GooMapSV* m)`.
  `goo_map_iter_init_sv` increments `active_iters`. `goo_map_iter_end_sv`
  decrements it, and at zero it unlinks and frees every dead entry.
- While `active_iters > 0`, `delete` and `clear` set `dead` and release
  nothing. Lookup, `len`, and the iterator skip dead entries.

- [ ] **Step 1: Write the failing fixtures**

```go
// examples/map_range_delete_all.goo
package main

import "fmt"

func main() {
	m := map[string]int{"a": 1, "b": 2, "c": 3, "d": 4}
	n := 0
	for range m {
		n++
		delete(m, "a")
		delete(m, "b")
		delete(m, "c")
		delete(m, "d")
	}
	fmt.Println(n, len(m))
}
```
`expected.txt`: `1 0`.

`map_range_break_then_delete.goo`: range over 4 keys and `break` after the
first key. Then `delete` every key outside the loop and print `len(m)`. Then
range again and print the count. Expected: `0` then `0`.

`map_range_clear.goo`: call `clear(m)` inside a range, and print the
iteration count and `len(m)`. Expected: `1 0`.

Also copy each of these three programs into `tests/arc_uaf/` with the same
expected output, so that valgrind checks them.

- [ ] **Step 2: Run** `make test-golden arc-uaf-probe`. Expected: `map_range_delete_all` fails under valgrind.

- [ ] **Step 3: Implement the counter** as in Interfaces. Emit
  `goo_map_iter_end_sv` when a map `range` ends normally, and at each exit
  that `codegen_emit_loop_scope_releases` already handles for that loop. A
  panic out of the loop leaks the dead entries. Write that leak in the
  comment of `goo_map_iter_end_sv`.

- [ ] **Step 4: Run** `make test-golden test-golden-o2 arc-uaf-probe arc-release-probe`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(runtime): defer the free of a map entry deleted during range (C8)`

---

## Track 5 - Runtime hardening (branch `fix/audit-runtime-hardening`)

Findings H1, M5. Needs D4. Model tier: sonnet.

### Task 5.1: Guarded goroutine stacks (H1)

Start this task only after `worktree-sim-scheduler` merges to `main`. Rebase
on that `main`.

**Files:**
- Modify: `src/runtime/concurrency.c` (stack allocation and free, `GOO_GOROUTINE_STACK_SIZE`), `src/runtime/platform.c` if the signal set-up belongs there
- Create: `examples/goroutine_deep_recursion.*`, `examples/goroutine_stack_overflow.*`

**Interfaces:**
- Produces: `GOO_GOROUTINE_STACK_SIZE` is `(1024 * 1024)`. The allocation is
  one `mmap` of size plus one page. The lowest page is `PROT_NONE`. The free
  is `munmap`. A `SIGSEGV` handler on a `sigaltstack` prints `fatal error:
  stack overflow` and calls `_exit(2)` when the fault address is in a guard
  page. Otherwise the handler restores the default action and raises the
  signal again.

- [ ] **Step 1: Write the failing fixtures.** `goroutine_deep_recursion.goo`
  runs the recursive function (a `[64]int` local, depth 5000) in a goroutine,
  and sends the result on a channel. Expected: `5000`.
  `goroutine_stack_overflow.goo` recurses with no limit in a goroutine.
  `.exit` is `2`. `.stderr.txt` is `stack overflow`.

- [ ] **Step 2: Run** `make test-golden`. Expected: both fail (SIGSEGV, rc 139).

- [ ] **Step 3: Implement** as in Interfaces. Install the handler one time,
  at runtime start.

- [ ] **Step 4: Run** `make test-golden test-golden-o2` and the concurrency probes in `verify-core`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(runtime): guard each goroutine stack and report overflow (H1)`

### Task 5.2: A bad `far` message is an error, not a panic (M5)

**Files:**
- Modify: `src/runtime/far_transport.c:148-165`, and the shim signature in `src/types/shim_signatures.c` if the receive function gets an error result
- Modify: the `far` fixtures (`grep -rln far_ examples tests scripts`)

- [ ] **Step 1: Write the failing test.** Extend the existing far-shim probe:
  a peer sends a 9-byte message, then a valid 8-byte message. The receiver
  must report one error and then receive the valid value.

- [ ] **Step 2: Run** the far-shim probe. Expected: FAIL (the process exits 2 at the first message).

- [ ] **Step 3: Change** `nng_far_recv_f64` to return an error for a wrong
  size, and keep the socket open. Choose the error form that the existing
  far API uses for a failed `nng_recv`.

- [ ] **Step 4: Run** the far-shim probe from the main checkout path (worktree paths exceed the 108-byte socket limit). Expected: PASS.

- [ ] **Step 5: Commit** `fix(far): report a malformed message as an error, not a panic (M5)`

---

## Track 6 - Compiler front end and driver (branch `fix/audit-compiler-dos`)

Findings M1, M2, M3, M4, M7, L1, L2, L4, and the FIFO half of L5. Model tier:
haiku for Tasks 6.1, 6.4 and 6.7 (one or two files, complete spec). Sonnet for
the other tasks.

### Task 6.1: `read_file` reads a stream, and the resolver skips a non-file (M2, L5)

**Files:**
- Modify: `src/compiler/goo.c:513-540` (`read_file`), `src/package/import_resolver.c:111` (`is_buildable_source`)
- Test: `tests/cli/` (add one case to the `test-cli` suite)

- [ ] **Step 1: Write the failing tests.** A CLI case: `cat ok.goo | bin/goo build -o out /dev/stdin` must exit 0 and `./out` must print `hi`. A second case: a directory with `mkfifo y.go` and one valid `main.go`, with `timeout 10`. `goo build` must exit 0 and must not time out.

- [ ] **Step 2: Run** `make test`. Expected: the first case fails with a parse error, and the second case times out (rc 124).

- [ ] **Step 3: Read until EOF** with a buffer that doubles in size, and
  check `ferror`. In `is_buildable_source`, accept a name only if `stat`
  reports `S_ISREG`.

- [ ] **Step 4: Run** `make test`. Expected: PASS. Also run the first case under valgrind with no error.

- [ ] **Step 5: Commit** `fix(driver): read source from a stream, and skip a non-regular file (M2, L5)`

### Task 6.2: A total step budget for comptime (M1)

**Files:**
- Modify: `src/comptime/comptime.c` (the evaluator context, near :530 and :695)
- Create: `tests/golden/reject/comptime_step_budget.{goo,err.txt}`

**Interfaces:**
- Produces: `#define GOO_COMPTIME_STEP_BUDGET 10000000` and a `steps` counter
  in the evaluator context. Each call and each loop iteration adds 1. When
  the count passes the budget, evaluation stops with the error `comptime
  evaluation exceeded 10000000 steps`.

- [ ] **Step 1: Write the failing reject fixture.** The recursive `fib` from
  `examples/comptime_probe.goo`, with `comptime const F int = fib(40)`.
  `.err.txt` holds `comptime evaluation exceeded`. Confirm that
  `examples/comptime_probe.goo` still passes.

- [ ] **Step 2: Run** `make test-golden-reject`. Expected: FAIL (timeout).

- [ ] **Step 3: Implement** the counter as in Interfaces.

- [ ] **Step 4: Run** `make test-golden-reject test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(comptime): stop evaluation after a total step budget (M1)`

### Task 6.3: A nesting limit in the type checker and codegen (M3)

**Files:**
- Modify: `src/types/expression_checker.c` (`type_check_expression` entry), `src/codegen/expression_codegen.c` (`codegen_generate_expression` entry)
- Create: `tests/golden/reject/deep_call_chain.{goo,err.txt}`, `deep_binary_chain.*`, `deep_selector_chain.*`, `deep_index_chain.*`
- Create: `scripts/gen_deep_fixtures.py`, only if the fixtures are too large to keep in the repository. Prefer committed files below 64 KiB.

**Interfaces:**
- Produces: `#define GOO_MAX_EXPR_DEPTH 2000`. A depth counter goes up at
  the entry of each function and down at each exit. Past the limit, the
  checker reports `expression nesting exceeds 2000 levels` at the position
  of the node and returns an error type. Codegen keeps the same counter as a
  defensive assert, because the checker refuses such input first.

- [ ] **Step 1: Write the four failing reject fixtures.** Use 8,000 `()`
  links, 4,000 `&&true` terms, 16,000 `.b` links, and 32,000 `[0]` links.
  Each `.err.txt` holds `expression nesting exceeds`. Add one golden fixture
  with a chain of 1,000 `+1` terms that must still compile and print `1001`.

- [ ] **Step 2: Run** `make test-golden-reject`. Expected: FAIL (SIGSEGV).

- [ ] **Step 3: Implement** the counter. Each early return must decrement it.

- [ ] **Step 4: Run** `make test-golden-reject test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(types): refuse expression nesting deeper than 2000 levels (M3)`

### Task 6.4: `ast_add_child` in constant time (M4)

**Files:**
- Modify: `src/ast/ast.c:761`, and the list-head struct in `include/ast.h` (add a tail pointer)
- Test: the `ast-free-leak-probe` and the golden suites

- [ ] **Step 1: Write the failing test.** A shell case in `tests/cli/`:
  generate a call with 200,000 arguments and require `goo build` to finish in
  under 5 seconds with `timeout 5`.

- [ ] **Step 2: Run** the case. Expected: FAIL (rc 124).

- [ ] **Step 3: Keep a tail pointer** for each child list. Update it on each
  append and each removal. Grep for every direct write to the `next` field
  of a child list, and update the tail there too.

- [ ] **Step 4: Run** the case, then `make ast-free-leak-probe test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `perf(ast): append a child in constant time (M4)`

### Task 6.5: Literal overflow and bad escapes are errors (M7)

Use the `goo-grammar` skill. Run `./scripts/grammar-tripwire.sh` before and
after the change.

**Files:**
- Modify: `src/parser/lexer_bridge.c:434, :439`, and the string, rune, and escape scanner in `src/lexer/`
- Create: `tests/golden/reject/int_literal_overflow.*`, `float_literal_overflow.*`, `escape_bad_unicode.*`, `escape_bad_octal.*`, `rune_literal_bad.*`, `int_literal_bad_prefix.*`

- [ ] **Step 1: Write the failing reject fixtures.** Each one holds one bad
  literal and the Go error text as its `.err.txt`:
  - `99999999999999999999999999999999999`: `integer constant overflow`
  - `1e999999999`: `floating-point constant overflow`
  - `"\U00110000"` and `"\uD800"`: `escape sequence is invalid Unicode code point`
  - `"\8"` and `"\400"`: `unknown escape sequence` and `octal escape value > 255`
  - `'''`: `empty rune literal or unescaped ' in rune literal`
  - `08`, `0x`, `1e`: `invalid digit` and the related messages

- [ ] **Step 2: Run** `make test-golden-reject`. Expected: FAIL (each compiles today).

- [ ] **Step 3: Check the conversions.** Use `errno == ERANGE` after
  `strtoull` and `strtod`. Validate each escape against the Go specification
  rules.

- [ ] **Step 4: Run** `./scripts/grammar-tripwire.sh`, `make test-golden-reject test-golden`. Expected: PASS, with the same conflict counts.

- [ ] **Step 5: Commit** `fix(lexer): reject an overflowing literal and an invalid escape (M7)`

### Task 6.6: The checker refuses `1/0` constants and a no-value call (L1, L2)

**Files:**
- Modify: `src/types/expression_checker.c` (constant folding of `/` and `%`, and the `:=` value check)
- Create: `tests/golden/reject/const_div_zero.*`, `void_call_value.*`

- [ ] **Step 1: Write the failing reject fixtures.** `const x = 1/0` with
  `.err.txt` `division by zero`. `x := func() { return }()` with `.err.txt`
  `used as value`.

- [ ] **Step 2: Run** `make test-golden-reject`. Expected: FAIL (SIGSEGV and SIGILL).

- [ ] **Step 3: Report the errors** in the checker, at the position of the node.

- [ ] **Step 4: Run** `make test-golden-reject test-golden`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(types): reject constant division by zero and a no-value call as a value (L1, L2)`

### Task 6.7: The JSON writer reports depth as an error (L4)

**Files:**
- Modify: `src/ast/json_writer.c:32` (`open_container`), `src/compiler/goo.c:1398` (`program_dump_write` caller)
- Test: the existing program-dump probe

- [ ] **Step 1: Write the failing test.** Add a case to the program-dump probe:
  an input nested deeper than `JW_MAX_DEPTH` must give exit 1 and the message
  `nesting exceeds JW_MAX_DEPTH`. It must not give SIGABRT.

- [ ] **Step 2: Run** the probe. Expected: FAIL (rc 134).

- [ ] **Step 3: Return an error** from `open_container`, and pass it up to `program_dump_write`.

- [ ] **Step 4: Run** the program-dump probe and `make verify-core`. Expected: PASS.

- [ ] **Step 5: Commit** `fix(dump): report JSON depth overflow as an error, not an abort (L4)`

---

## Not in this plan

- **M6, the hash table map.** This needs its own plan after Track 4 (D3 option c).
- **L5, symlinked imports.** Go also follows a symlinked directory in a module. Decide the policy with the user first.
- **L6, unreachable code.** Fix each item when a source path reaches it. Each item stays in the audit file.
- **Checker gaps that accept invalid input** (`x, y := 1`, `panic()`, `x := []`,
  `func() int { return }`, duplicate constant map keys), and the compatibility
  gaps (three-index slices, `recover`, arrays through a pointer). These are
  correctness work, not security work.
