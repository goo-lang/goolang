# Memory model reference

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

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
release frees now.

Measured 2026-12-22 for issue #602 (a local that is a map key gets its own
release), 2,000 requests, ARC on, 0 valgrind errors: from 82,141 bytes in 4,003
blocks to 141 bytes in 3 blocks. The 3 blocks are the program arguments and do
not grow with the number of requests. `//tests/probes:arc_daemon_blocks_probe`
gates the block count (budget 3).

**Quote bytes, or re-measure all builds together.** A control drifted 5.6%
between two sittings, which made cross-session percentages non-comparable.
Read the BLOCK COUNT first — `main` reads `os.Args` and the runtime copies
`argv[0]` to the heap unfreed, so the byte total moves with the output path
length while the block count holds. The figures in this section are for a program with NO goroutines: each scheduler worker owns a heap `goo_thread_t`, and `goo_scheduler_shutdown` is never called, so a program that uses goroutines holds more blocks in use at exit. The number follows the workers and not the goroutines: a program with a channel, a Mutex, a WaitGroup and a sleep in each round holds 22 blocks at `GOMAXPROCS=1` after 100 rounds and after 1,000 (measured 2026-12-22).

### What a release may touch

- **A pointer reaches an object header only with an ownership proof.** A slice
  or string can be a view (`v[2:]`, `s[16:]`), and the 16 bytes before its
  pointer are then data of the program. The type and the LLVM shape cannot tell
  a view from an object. Until #601 each store to a package variable wrote a
  "never free" count there, and `queue = v[2:]` changed `v[0]` to -1. A package
  variable needs no mark: a value that comes from one is never proven fresh
  (`returns_fresh.c`), so no local that holds it gets a release. The replaced
  object of a package variable is not released either, which is a leak.
- **A name is not a variable.** The escape passes and the release plan know a
  variable by its name in one flat table for each function, and an inner block
  can declare a local with the name of a parameter, a named result or a package
  variable. Two rules keep the verdict on the correct variable:
  - The checker records where each identifier lives (`IdentBinding`,
    `include/ast.h`). In `{ g := 1 }; g = x` the store goes to the package
    variable, so `x` escapes. An identifier that the checker did not resolve
    counts as the worst case.
  - Codegen binds parameters and named results through `vscope_add_param`, which
    makes no release site.
  - A call through a variable does not take the summary of the function with its
    name (`callee_is_variable`). An `arena` block does not see the parameters and the
    outer locals in its table, so the scope from the checker decides.
  - An `arena` block needs one more fact. The checker counts the arena blocks
    around each declaration (`Scope.arena_depth`), and `block_escape` accepts a
    local only if its declaration is inside the block. The release plan refuses a
    name when ANY declaration of it is in an arena, because an arena object has no
    header.

### Packages

A function of an imported package leaves the same blocks as the same function in `main`:

- The files of a package are one unit for the analyses (`codegen_analyze_unit`), so a function
  sees the helpers in the other files.
- The summaries of each package stay for the packages after it. So the caller of `pkg.F` releases
  an argument that F does not keep, and a result that F proves to be new (`returns_fresh`).

`package_release_probe` counts the blocks that stay for each form of call, with one number for
`main`, a package of one file and a package of two files (`_PACKAGE_RELEASE_ROWS`,
tests/probes/memory.bzl). It has the forms that leak in all three.

### Find a wrong release

A wrong release frees an object that the program still reads. To find the call:

```
python3 tools/go_compare.py releases PROGRAM            # a .goo file or a package directory
python3 tools/go_compare.py releases --sim-seed 1 PROGRAM   # for a program with goroutines
```

It prints the file, line, function, local and kind of the release that is sufficient for the
failure. If two releases do it together, for example a double free, it prints both, and one of
them can be correct. The exit status is 0 for a found release, 3 when the program does not fail,
and 1 when there is no answer (the text says why). It needs `valgrind`, `bin/goo` and no Go.

The search uses `--arc-releases`, an option for work on the compiler:

- `goo --arc-releases=list PROGRAM` prints one row for each release: number, file, line, function,
  local and kind, with a tab between them. It writes no program. The list also has the releases of
  package functions that the program does not call. The function column has the symbol there
  (`goo_pkg__strings__ToValidUTF8`), and the packages have the first numbers.
- `--arc-releases=A..B` emits only these releases, and `none` (or `1..0`) emits none. Each other
  text is an error.
- **A number is valid for one source, one compiler and one set of options.** It is the order in
  which codegen builds the calls. Do not store it. Use the line and the name.
- An excluded release has a number too, and only its call is missing. The load, the `NULL` store
  and each `goo_retain` stay, so the result is a leak and never a new defect. An excluded map key
  uses the setter that does not own the key.
- `GOO_ARC_RELEASE=0` is different: it removes the plan, and then there is no release to select.

Each call that releases is built in `src/codegen/release_calls.c`. A new place that releases must
go through it, or it has no number. `release_range_probe` compares the IR of `1..K-1` and `1..K`
for each K of a program with all nine kinds, and exactly one call may appear.
`release_search_probe` runs the search with a compiler that has one wrong rule
(`//src/compiler:goo_wrong_release`).

The search finds the cause of one failure. It does not find a missing release, and a program that
does not fail is no proof that its releases are correct.

### What is NOT reclaimed

- **A method, an instance of a generic function and a function literal have no release plan**, in
  `main` and in a package, so their locals leak. Codegen finds the plan of a function by its
  declaration (`release_plan_find`).
- **Reference cycles leak.** ADR 0002 names this as the real cost, with no
  cheap fix. Swift ships the same way.
- **A loop variable whose address a function literal takes leaks one slot for
  each iteration.** `local_escape` does not analyse a literal, so codegen cannot
  prove that an address dies with its iteration. The variable gets a new slot in
  each iteration, and nothing releases it. This is a leak and never a use after
  free. A variable that a closure captures needs the new slot in any case.
  MEASURED 2026-12-25, blocks in use at exit for
  `for i := 0; i < n; i++ { inc(&i) }` in a literal (the body adds 2 to `i`):
  with n = 10, 1 block before the per-iteration change and 6 after it. With
  n = 1,000, 1 before and 501 after. An analysis of the literal as a unit of its
  own removes the limit. The `__goo_lit_0` row of `LOOP_VAR_SLOTS`
  (scripts/arc_release_probe.sh) holds the present result: when it turns red,
  change this note.
- **A header variable of a pointer or slice type whose address is taken leaks one
  slot for each iteration.** In `for p := head; p != nil; p = p.next { see(&p) }`,
  `p` could hold its own address, and `local_escape` does not say that it does not
  (`t.self = &t` is the case where it does). MEASURED 2026-12-25, blocks in use at
  exit: with n = 10, 2 before the per-iteration change and 13 after it. With
  n = 1,000, 2 before and 1,003 after. A range variable of such a type, and a
  header variable of a type with no pointer, do not have this limit.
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
  must hold (the comment above `EscapePrepass`, escape_prepass.c): the address is
  taken (an explicit
  `&x`, or an implicit `&t` through a pointer-receiver call), AND it may
  escape. "May escape" means `local_escape` marks the local, or the receiver's
  `param_escape` summary says the receiver or result escapes, or the function
  has a `go` statement, or no verdict applies (a parameter, a function
  literal). A `go` statement alone, with no address taken, promotes nothing.
  `&p.f` with a pointer p and `&s[i]` with a slice s take no address of p or s:
  the storage is in the object behind it, so p or s stays on the stack
  (`escape_root_local`). Until 2026-12-28 they promoted p or s, which leaked one
  block for each call.
  THE OLD PROMOTION ALSO HID WRONG VERDICTS. ARC releases no promoted slot, and
  the plan read RELEASE_OK for an object that a method still held:
  `*p.f.m() = v`, or `q := &p.f; g := q.in.m; g()` beside a `go` statement
  (`tests/arc_uaf/addr_through_pointer_kept.goo`). `local_escape` sees these
  addresses now (`mark_lvalue_parts`, `method_value_may_keep_base`). Codegen still
  refuses the release in the same cases (`codegen_object_address_lives_on`) as a
  second barrier. MEASURED 2026-12-28: without it, no release changes in 1,895
  programs, and 327 programs that keep addresses stay clean under valgrind.
  The slot is allocated at the declaration, so a loop gets one block for each
  iteration, and no release path frees it (a fact about the code).
  MEASURED 2026-11-24: the daemon (no `&`) has 0 block delta, 4,003 blocks on
  both builds. One probe, an explicit `&x` stored in a global, 1,000 calls,
  leaves 1,000 blocks (24,000 bytes), where `main` left a dangling slot. The
  pointer-receiver and `go` triggers use the same allocation path and were NOT
  measured separately.
  docs/adr/0005-measurements/2026-11-24-addr-promotion.md.
  **The summary of a method is found by its declaration, never by its name**
  (#656, 2026-12-26). The analysis covers the files of one package. A method of
  another package has no summary there, so its receiver goes to the heap. The lookup used the bare name before, and a method of the same name on a
  different type answered for it: with `T.reg` in one file and `U.reg` in the
  other, `t.reg()` left a dangling pointer to `t`. In one file, the methods of a
  name no longer share one answer. Fixture: examples/method_two_files.goo.
  **An argument of a method follows the summary of that method** (2026-12-30), and an
  argument of `pkg.F` follows the summary of F (2027-01-01). Before, such a call kept
  each argument, so `buf := make([]byte, n); r.Read(buf)` lost buf in each call,
  whatever Read did. Now `EscapeHooks.declared_retention` looks for the declaration
  that the call names (`SelectorExprNode.func_decl`). It also asks the summaries of the
  packages that were compiled before this one (`ParamEscapeResult.earlier`). The caller
  still keeps the argument if the call names no declaration (a method of an interface, a
  method value, a function in a variable, a type parameter, an `extern "C"` function), for
  `go` and `defer`, and for a spread `x...`. The RECEIVER does not follow this rule: each
  method call still marks it, and a receiver of a type of another package still goes to
  the heap. `copy(dst, src)` and `append(dst, src...)` in the
  method still keep both slices, also for bytes, so a method that copies its
  argument is not helped yet. Arena blocks do not ask a method either.
  Fixtures: tests/arc_uaf/method_argument_{read,kept}.goo and
  tests/arc_uaf/package_keeps_{argument,value}.goo.
  **The name `len` is not always the builtin** (#656). A program can declare a
  function named `len`, `cap`, `append`, `byte` and so on. The escape and release
  rules for a builtin apply only when `CallExprNode.callee_is_declared` is false.
  The type checker sets it, because an analysis of one file does not see a
  declaration in another. Fixtures: examples/builtin_name_two_files.goo and
  tests/arc_uaf/builtin_name_callee.goo.
  **The facts of a standard function are found by the path of its package**
  (#657, 2026-12-26). The table in `shim_signatures.c` says that `fmt.Println`
  keeps no argument and that `strings.Split` gives new memory. The analyses read
  `SelectorExprNode.package_path`, which the type checker writes, and never the
  name before the dot. A user package can have the name or the alias `strings`,
  and its functions can keep what they get. The standard package can have an alias
  too, and it keeps its facts. A selector with no path gets the safe answer.
  Fixtures: examples/pkg_named_strings.goo, examples/pkg_alias_fmt.goo and
  tests/arc_uaf/std_package_alias.goo.
  **`fmt` calls into the program** (#842, 2027-01-02). `fmt` keeps no argument, but it
  calls the method `String` or `Error` of one, and such a method can store its receiver.
  param_escape finds out if the package, or an earlier one, has a text method that keeps
  its receiver (`ParamEscapeResult.text_method_keeps`). A result that comes from the
  receiver (`return e.msg`) does not count, because `fmt` only reads it. If there is one,
  each argument of `fmt` whose type can have a method escapes. It is one fact and not one
  for each type: such a method is rare, and a search by type must know aliases, embedded
  fields and the value in an interface. A function of an earlier package has a summary
  that is older than the method, so its arguments get the same rule. THE COST is a leak of
  the printed objects in such a program only: the releases of 1,062 programs did not
  change. Two methods keep nothing and still count: one that stores a NEW value in its
  receiver and returns that field (`c.cache = c.v + "x"; return c.cache`), and one that
  calls `String` of an interface value, because the analysis cannot see that callee.
  Fixtures: tests/arc_uaf/text_method_keeps.goo and examples/arena_text_method.goo.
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
  base of a function-valued selector, since codegen cannot follow p to t.
  See "A method value keeps what its receiver leads to" for a base that is no
  pointer itself. Fixtures tests/arc_uaf/recv_method_value{,_int,_embed,
  _alias,_paren}.goo, valgrind red before.
  Cost: none measured. examples/method_value_probe.goo holds 7 blocks at
  exit on both builds, and a method value whose method keeps nothing emits
  the same IR on both (t stays on the stack).
- **A slice of an array keeps the array alive through `&a`.** The checker rewrites
  `a[1:3]` to a slice of `&a`, so the rule above decides: when the slice can escape,
  `a` is on the heap, and nothing releases that slot. For `s.arr[1:3]` the root of the
  address is `s`. A new pass that looks for the address of a local needs no case for a
  slice of an array, but it must follow a slice expression to its base. The LATENT
  hazard below for `&s.f` applies to `s.arr[1:3]` in the same way: a release that
  frees the fields of a struct must first learn about both. Fixtures
  tests/arc_uaf/array_slice_*.goo.
- **A variable of a loop is a new variable in each iteration (Go 1.22).** Its
  address can outlive the iteration and still stay in the function (`last = &i`),
  and `local_escape` answers for the function only. So a local that a loop
  declares, in its header or its body, also moves to the heap when a local that
  lives longer than one iteration may hold its address
  (`escape_outlives_iteration`, on the `holds` matrix of `local_escape`). A holder
  of a type with no pointer does not count (a struct counts only if a field can
  hold one), and a holder that a disjoint loop declares does not count either, so
  `total += v; f(&v)` keeps `v` on the stack. A range loop allocates the slot at
  the start of the body. A three-clause loop allocates the next slot before the
  post statement and copies the value. In a function with a `go` statement each
  address is on the heap, but a range or header variable gets a slot for each
  iteration only when its address outlives one. The receiver of `go v.m()`, a
  pointer-receiver method, always moves to the heap, because the method runs
  later. No release path frees these slots: a loop that keeps `&i` leaves one
  block for each iteration, where Go has a collector. MEASURED 2026-12-25: the
  same 2,847 allocation sites in the IR of 778 example programs before and after.
- **A method value's environment is released (fix/method-value-env,
  2026-12-12).** `g := t.get` heap-allocates a cell holding the receiver (a
  pointer, or a COPY of T for a value receiver), and until this fix nothing
  freed it: 1,000 iterations with two method values left 2,000 blocks. A
  method value is now an OWNED binding (release_ownership.c,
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
- **A local that goes to a `go` call is released, with a reference for the
  goroutine (#597, 2026-12-22).** `go fill(m, k)` used to refuse m for the
  whole function, and nobody else freed it: 200 rounds with a 2 MB buffer and
  four goroutines peaked at 412 MB, now 6 MB (Go: 14 MB). These are the only
  retains that codegen emits:
  - `local_escape` marks the argument `GO_SHARED`, and not `GO_ARG`, when the
    summary of the function proves that it does not keep that parameter. Both
    are escapes for every reader except condition 1, which permits a reason
    set of exactly `GO_SHARED`. Conditions 2 to 8 still apply.
  - At the `go` statement codegen retains the object of each released local
    that an argument MAY HOLD (`release_plan_go_call_holds`, from the taint of
    the arguments). It retains the local's object and not the argument, because
    `m[1:]` points into an array and has no header. The start function of the
    goroutine releases each reference when the called function returns.
  - The retain reads the local's SLOT, so it is correct only while the slot
    holds the object that the argument was made from. Conditions 6 and 7 give
    that, and a function with a `goto` is refused completely.
  - STILL REFUSED (`GO_ARG`), a leak: a method (`go p.run(m)`), a function
    value or literal, a spread, a parameter that the function stores, returns,
    captures or gives to another `go` call, and a channel.
  - STILL LEAKED: the ELEMENTS of a slice that a goroutine may hold
    (`strings.Split`, then `go show(parts[1])`). The array has a count and its
    elements do not, so `owns_elems` is false for such a local.
  Fixtures tests/arc_uaf/go_shared_{release,outlives,rebind,kept,elems}.goo.
- **A literal that holds the old value of its own target refuses the release.**
  `head = &Node{next: head}` makes the new node hold the old one, so the store
  must not free it. Condition 7 once skipped each value of the local itself, which
  is correct for `s = s + "x"` (a copy). For a literal it was a use after free: a list
  of three nodes printed 5 and not 103. A part of the literal that has a type with no
  pointer does not count, so `p = &Point{x: p.x + 1}` still frees the old point.
  ITS COST: the local leaks each value. Fixtures
  tests/arc_uaf/own_literal_{rebind,release}.goo.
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
  verdict changes.
- **A method value keeps what its receiver leads to (escape_core.c,
  method_value_may_keep_base).** A call through a local (`g()`) marks nothing, so
  the method value is marked where it is made. Until 2026-12-28 that was true
  only for a base that is a pointer. Two shapes read freed memory on main, with a
  wrong value and no message. In `q := &p.f; g := q.in.keep; g()` the receiver is
  a struct value in the object of p. In `h := H{p: p}; g := h.keep; g()` it is a
  copy that holds p. Now each method value marks its base, and everything that
  the base holds, unless `param_escape_method_keeps_receiver` proves that the
  method keeps and returns nothing. That proof covers the methods of the analysed
  file only. It keeps the release of p, and the stack slot of h, for a method
  that only reads. param_escape itself asks for no proof: the parameter in
  `func f(h H) { g := h.read; g() }` counts as kept.
  COSTS: a method that calls another method of its receiver has no proof, because
  each method call marks its receiver. So with
  `func (a A) calls() int { return a.size() }`, `g := a.calls` refuses the release
  of what a holds. This only leaks.
  Until 2026-12-29 the proof went by the name of the method. The analysis covered one
  file, so a harmless method of the same name there was a proof for a method that
  another file declares, and an `arena` freed an object that the method kept (#656).
  Now `SelectorExprNode.func_decl` names the declaration, and a method that the package
  does not declare has no proof.
  Fixtures: `method_value_through_pointer`, `method_value_contents`,
  `method_value_arena`.
- **A call in the target of an assignment has the sinks of any other call
  (escape_core.c, mark_lvalue_parts).** In `*hold(p) = 7`, `*hold(p) += 6`,
  `*p.num() = 7` and `table(p)["a"] = 1` the call can keep p, and until 2026-12-28
  no pass looked at it. The same two repairs apply to all three passes: the
  releases, the summaries of the functions, and the choice of the arena.
  COSTS: a function that RETURNS an address in its argument marks it, as at every
  other place, because a summary does not tell the two apart. So
  `*element(words, 1) = "z"` refuses the release of words. Measured on 1,264
  programs that compile: one release less, one heap slot more, and no other
  change. Fixtures: `target_call_keeps`, and for the arena
  `examples/arena_hidden_address_probe.goo`.
- **`&s.f` is an address of s when s is a struct VALUE.** `set(&s.f, v)` and
  `p := &s.f; *p = v` change what s holds, so s never reads RELEASE_OK
  (`addr_target`, returns_fresh.c). It counts for the verdict
  of s only: a constructor that fills `&s.f` of its result still returns a fresh
  object, and its caller keeps its releases. Through a pointer,
  `&p.f` or `&s.q.f`, the address is in the object and not in the variable. It
  does not count, and p keeps its release: a rule that counts it leaks each
  object of `for { p := &T{}; read(&p.n) }`.
  COSTS: verdicts are for a name, so a different variable s in another block of
  the function is refused too and leaks. No program of the repository has this.
  STILL LATENT for the fields of `*p`: `p := &S{f: d}; set(&p.f, v)` puts the
  caller's v into the object, and p is released with `dtor=none`. The day that
  release frees the fields too, it frees v. Such a change must refuse the
  fields of a p that has a field address taken.
- **`var xs []T` starts as an owned slice**, the same as `xs := []T{}`: a
  release of the nil slice does nothing. The record holds the declaration
  itself as the first value (`declares_nil_slice`, release_bindings.c). A NULL
  value still means "not readable" and refuses, because a `select` or a type
  switch binds a real value that way.
  LIMITS: only slices do this. `var s string`, `var p *T` and `var m map[K]V`
  still read NOT_OWNED after an assignment. And `returns_fresh` does not know
  the declaration, so the caller of a function that returns its `var out []T`
  does not release the result. `out := []T{}` has no such limit.
- **A local that only ever holds literals and nil slices is not released**
  (`holds_no_memory`, release_decision.c). A release of such a value does
  nothing, but the call to `goo_release` is in the program: a `//goo:noheap`
  function was refused for `s := "a"; s = "b"`, and a freestanding object got
  an undefined symbol. The verdict is NOT_OWNED. A self-append counts as
  memory, because no recorded value names its array.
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
  A callee also writes each array that its argument HOLDS. Until 2026-12-30,
  `w := W{parts: xs}; lend(w)` counted as a store into a slot of w only, so the
  exit walk freed the string that lend put in xs. A slice of slices, a pointer, a
  map and a slice of structs had the same defect. A `[]string` holds no other
  array, so it reaches its own slots only (element row 47). Fixture:
  tests/arc_uaf/element_write_in_callee.goo.
  release_decision now records every such write, finding calls and appends
  through returns_fresh_calls, the same complete scan condition 8 uses.
  `mark_shared_elems` visits each local that can write such an array one time.
  Do not ask about each write again for each slice: that made
  a function with 400 variables compile for more than a minute (#694), and
  `release_plan_scaling_probe` holds the cost.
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
- **A `range` variable is an element with a name (#887).** After `for _, x := range
  xs { s = x }` the local s holds an element, and no value that the plan records
  names xs. So the slice keeps its elements when another local holds what x holds
  (`range_part_is_held`, which searches for holders of x). The array still goes,
  because x is a copy. A loop that only reads x keeps the release of the elements.
  Fixture: tests/arc_uaf/range_value_kept.goo.
- **A `range` variable can hold the local itself (2027-01-02).** In `for _, x := range
  []*Node{p} { s = x }` the literal holds p, and s holds the node of p after the loop.
  `p = mk()` then released what s reads, also for a string, a map literal and the form
  `for _, s = range`. `has_alias` for p now continues through the loop to the holders of
  x, and through an inner loop over x. A search visits each loop one time: without that
  rule, eight nested loops took minutes. A loop over the contents of p (`range p.list`,
  `range xs[1:]`) gives parts of p and not p, so the object of p still goes. WHO ADDS THE
  RELEASE OF PARTS must ask `range_part_is_held` too. Fixture:
  tests/arc_uaf/range_holds_source.goo.
- **A number holds no memory.** After `n := p.v` the local n is no holder of p, and the
  type of the value proves it. Before 2027-01-02 each such read refused the release of p
  at its next store, and `strings.TrimRight` leaked for that reason.
- **A slice must not be released at an append if an element points into it (#888).**
  A store `xs[i] = v` marks nothing that xs holds already, because the value stays
  where it was. That is wrong for `xs[1] = T{sub: xs[:1]}`: an append moves the
  elements and frees the array that the new element still reads. The engine now
  marks such a store when the element type can point into an array of itself
  (`may_hold_own_array`, escape_core.c): through a slice or a pointer to the element
  or to a part of it, or through an interface. The mark is in the shared engine,
  because a callee can make the store and the caller the append. WHAT IT COSTS: a
  slice of interfaces, or of structs that can point to their own type by value,
  leaks when it stores one of its elements in itself. `[][]int` and `[]*Node` do not.
  Fixture: tests/arc_uaf/slice_holds_own_array.goo.
- **A store into an element marks the value, also if the container has its taint
  already.** `m[k] = m[k] + x` puts nothing new into m, so it must not mark m. Until
  2027-01-02 the rule for that form took the WHOLE taint of the container away from the
  stored value. A shared bit does not prove a shared fate: after `ys := h.xs` and a
  branch with `ys = []string{a + "x"}`, the store `ys[0] = a` marked nothing, and the
  release of a left the caller with freed memory. Only two things are exempt now
  (`taint_apart_from`, escape_core.c): a read of the elements of the same container in
  the statement, and the own slot of the container, which a value has that came out of
  it before (`x := m[k]; x++; m[k] = x`).
  A parameter loses its own slot when it can name other memory: at an assignment, at a
  receive in a select, at `&p`, and when a local shadows it. A method with a pointer
  receiver can also change p, and there param_escape marks p itself. The engine then walks the function again, because a store before that place can run after it in a
  loop. A local keeps its own slot, because that slot only permits the release of the
  local, and the release plan refuses a local with a value that it does not own.
  WHAT IT COSTS: a value that comes out of a container has the bits of all that the
  container holds. So after `a := []string{x, y}` the exchange `t := a[0]; a[0] = a[1];
  a[1] = t` marks x and y, and they leak. `a[0], a[1] = a[1], a[0]` does not. And
  `row := grid[1]; row[0] = grid[0][0]` marks grid, if the elements can hold memory.
  No program of the repository has these forms: 2,118 locals of the 1,042 that compile
  are released, before and after (2027-01-02).
  Fixtures: tests/arc_uaf/store_shared_taint.goo, and the leak control
  store_back_owned.goo.
- **Each value that a slice variable receives must bring owned elements**
  (`bound_elems_are_owned`, release_ownership.c). Until #698 only the elements of
  the FIRST literal counted, so `xs = []string{s}` or `xs := g()` and then an
  append of a fresh value freed s, or the elements of g. nil, a literal with
  fresh elements and a shim with a `returns_owned_elems` row are readable. Any
  other value answers false. Fixtures: tests/arc_uaf/slice_rebind_elems.goo and
  the leak control slice_rebind_owned.goo.
  WHAT IT COSTS: a Goo callee that returns fresh elements, followed by an append,
  leaks them (`xs := nodes(n); xs = append(xs, &T{})`), because no summary says
  who owns the elements of a result. Measured 2026-12-26: no program of the
  repository changes (IR identical for 1,255).
- **No local of a METHOD is released.** The release plan is keyed by the
  bare function name and codegen asks for a method as `Type__name`, so a
  method never finds an entry. Until fix/arc-registry-method-key the
  method's entry was found instead by a FREE function of the same name
  declared after it, which took the method's verdicts and freed live memory
  (tests/arc_uaf/method_plan_collision.goo). Methods now get no entry; a
  free function always gets its own.
- **An unbound temporary has no release site at all.** `return
  len(strings.ToUpper(x))` leaks 32 bytes with release OFF and ON.
- **`string(b)` and `string(r)` give new memory** (`goo_call_makes_string`,
  `nonretaining.c`, #826). Three analyses ask it, because each had its own wrong
  answer: `binding_is_owned` (the result belongs to nobody), `returns_fresh` (the
  caller does not own it) and `call_taint` (b escapes into it, so b leaked too).
  The answer needs the checked type of the operand. A conversion from a string
  type copies nothing in Go, and the release of such a result would free the
  operand. The checker refuses that form today. When a type with a string below
  it is accepted (`string(name)`), it must stay outside this rule or copy.
  STILL LEAKS, by the rule above: a conversion with no name in `len(string(b))`,
  `f(string(b))`, `string(b) == s`, `switch string(b)`, and `m[string(b)]` as a
  read. Three places do release one with no name: an operand of a concatenation,
  the key of a map store, and an element of a slice that owns its elements.
- **A map copies the bytes of a string key** (`goo_strkey_copy`), so a store
  takes nothing from the program, and a local that is a key is released as any
  other local. The owning setter frees a string key AT THE STORE. Codegen may
  emit it only for a temporary with no name: ADR 0005 also allowed a local, and
  each later read of that local was a use after free (issue #602). An interface
  key and a struct key are boxes that keep the pointers in them, so
  `map_copies_key` (`escape_core.c`) must stay false for both. The key variable
  of a `range` over such a map, or over a map with a pointer key, is one more name
  for an object that the map holds (#886). A string key variable is a new copy.
- **The entries of a map are a linked list, and the hash index only finds one.**
  The list fixes the iteration order (newest first), so a replay reads nothing
  else. The index (`goo_map_index_*`, `runtime.c`) starts at 9 entries and can be
  dropped and built again at any time. A deleted entry stays in the list while a
  range loop runs, but it leaves the index at once. A map with an INTERFACE key
  has no index, because a type descriptor holds no hash function, so its lookups
  walk the list. The hash has no random seed. `map_work_probe` counts
  instructions to hold the cost, and `map_test` compares with a plain list.

### Arenas

Opt-in `arena { ... }` regions predate ARC and their reach is NARROWER than
the syntax suggests. Measured (ADR 0002): an arena reclaims only the
allocation sites codegen emits directly in the block (`new`, `&T{}`) and that
`block_escape` proves non-escaping. Every allocation made through a runtime
helper — `append`, slice/map literals, string operations, and therefore EVERY
stdlib call — is untouched. Wrapping ordinary code in an arena can measure
identically to not doing so. ADR 0002 re-specifies `arena` as the user-visible
name for a PROVEN region, which is not yet implemented.
