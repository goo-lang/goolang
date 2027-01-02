// Task 7a: interprocedural param-escape summaries — table-driven unit test.
//
// Encodes all 15 rows of the test matrix in
// docs/superpowers/specs/2026-07-07-arena-7a-param-escape-summaries-design.md.
// Each row: a Goo source string -> parse_input -> (type_check_program, so
// FuncLitNode.captured_names is populated exactly the way the real compiler
// pipeline populates it, per row 7's requirement) -> param_escape_analyze ->
// assert escapes[]/return_escapes for the named function(s).
//
// Rows 2, 5, 7, 8, 10, 13, 14 are the load-bearing "must be true" cases (an
// unsound implementation shows up as a wrong `false` there). Rows 1, 6, 9,
// 11, 12 guard against trivially marking everything (which would be sound
// but useless).
//
// All 15 source strings verified to parse successfully against this
// front-end before this table was written (see task report). Row 2
// deliberately calls an unregistered/external function (fmt.Println) and so
// is expected to FAIL type-checking (undefined "fmt") — that's fine, we only
// need it to parse; param_escape_analyze operates on the AST regardless of
// type-check outcome, and the whole point of row 2 is exercising the
// external/unregistered-callee retain-all rule.

#include "parser.h"
#include "ast.h"
#include "types.h"
#include "param_escape.h"
#include "local_escape.h"
#include "returns_fresh.h"
#include "../goo_check.h"
#include "seed_imports.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MAX_EXPECT_PARAMS 4
#define MAX_EXPECT_FUNCS 3

typedef struct {
    const char* fn_name;
    size_t      param_count;                     // expected flattened param count
    bool        expected_escapes[MAX_EXPECT_PARAMS];
    bool        check_return_escapes;
    bool        expected_return_escapes;
} FuncExpectation;

typedef struct {
    int             row;
    const char*     description;
    const char*     src;
    FuncExpectation expect[MAX_EXPECT_FUNCS];
    int             expect_count;
} TestRow;

static TestRow rows[] = {
    {
        1, "param unused -> false",
        "package main\n"
        "func f(p *int) {\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        2, "param passed to a NON-whitelisted external -> true (pure-conservative retain)",
        "package main\n"
        "func f(p *int) {\n"
        "    stash(p)\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        3, "param returned -> true, return_escapes true",
        "package main\n"
        "func f(p *int) *int {\n"
        "    return p\n"
        "}\n",
        { { "f", 1, { true }, true, true } }, 1
    },
    {
        4, "one of two returned -> a=false, b=true",
        "package main\n"
        "func f(a *int, b *int) *int {\n"
        "    return b\n"
        "}\n",
        { { "f", 2, { false, true }, true, true } }, 1
    },
    {
        5, "stored to global -> true",
        "package main\n"
        "var g *int\n"
        "func f(p *int) {\n"
        "    g = p\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        6, "stored to plain local, never out -> false",
        "package main\n"
        "func f(p *int) {\n"
        "    x := p\n"
        "    _ = x\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        7, "captured by closure -> true",
        "package main\n"
        "func use(p *int) {\n"
        "}\n"
        "func f(p *int) {\n"
        "    go func() {\n"
        "        use(p)\n"
        "    }()\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        8, "passed to goroutine arg -> true (independent of callee's own summary)",
        "package main\n"
        "func g(x *int) {\n"
        "}\n"
        "func f(p *int) {\n"
        "    go g(p)\n"
        "}\n",
        {
            { "f", 1, { true }, false, false },
            { "g", 1, { false }, false, false }, // g itself doesn't retain x
        }, 2
    },
    {
        9, "passed to non-retaining user callee -> false",
        "package main\n"
        "func g(x *int) {\n"
        "}\n"
        "func f(p *int) {\n"
        "    g(p)\n"
        "}\n",
        {
            { "f", 1, { false }, false, false },
            { "g", 1, { false }, false, false },
        }, 2
    },
    {
        10, "passed to retaining user callee -> true (transitive)",
        "package main\n"
        "var g *int\n"
        "func stash(x *int) {\n"
        "    g = x\n"
        "}\n"
        "func f(p *int) {\n"
        "    stash(p)\n"
        "}\n",
        {
            { "f", 1, { true }, false, false },
            { "stash", 1, { true }, false, false },
        }, 2
    },
    {
        11, "recursion terminates -> p=false (self-call non-retaining)",
        "package main\n"
        "func f(p *int) {\n"
        "    f(p)\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        12, "mutual recursion terminates -> both false",
        "package main\n"
        "func a(p *int) {\n"
        "    b(p)\n"
        "}\n"
        "func b(q *int) {\n"
        "    a(q)\n"
        "}\n",
        {
            { "a", 1, { false }, false, false },
            { "b", 1, { false }, false, false },
        }, 2
    },
    {
        13, "transitive through return -> true",
        "package main\n"
        "func id(x *int) *int {\n"
        "    return x\n"
        "}\n"
        "func f(p *int) *int {\n"
        "    return id(p)\n"
        "}\n",
        {
            { "f", 1, { true }, true, true },
            { "id", 1, { true }, true, true },
        }, 2
    },
    {
        14, "field store on param (out-param) -> true",
        "package main\n"
        "type Box struct {\n"
        "    next *Box\n"
        "}\n"
        "func f(p *Box) {\n"
        "    p.next = p\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        15, "method receiver as param 0 -> true",
        "package main\n"
        "type T struct {\n"
        "    val int\n"
        "}\n"
        "var gT *T\n"
        "func (r *T) m() {\n"
        "    gT = r\n"
        "}\n",
        { { "m", 1, { true }, false, false } }, 1
    },
    {
        // A param sent on a channel is received by another goroutine or the
        // caller, so it outlives the function -> escapes. `ch <- p` is a
        // BinaryExprNode with the ARROW operator; before the fix walk_stmt
        // only handled assign operators, so the send was a discarded taint and
        // `p` was wrongly summarized non-retaining (which then let
        // block_escape keep a sent value in an arena -> use-after-free). `ch`
        // itself (param 0) is not sent, so it does not escape.
        16, "param sent on a channel -> true (ch does not, the sent value does)",
        "package main\n"
        "func send(ch chan *int, p *int) {\n"
        "    ch <- p\n"
        "}\n",
        { { "send", 2, { false, true }, false, false } }, 1
    },
    {
        // THE SAME SEND, INSIDE A SELECT CASE. Row 16 covers `ch <- p` as an
        // expression statement; this reaches the identical sink through the
        // select arm, where comm is an EXPRESSION and goes to
        // escape_walk_expr_stmt rather than escape_walk_stmt.
        //
        // Before that fix this passed because escape_walk_stmt dropped the
        // expression on `default:` and called escape_mark_all. The row exists so
        // the sink is pinned in each of the three passes and not in one.
        25, "param sent on a channel inside a SELECT case -> true",
        "package main\n"
        "func sendsel(ch chan *int, p *int) {\n"
        "    select {\n"
        "    case ch <- p:\n"
        "    }\n"
        "}\n",
        { { "sendsel", 2, { false, true }, false, false } }, 1
    },
    {
        // 7a' non-retaining whitelist: fmt.Println does not retain its args, so
        // a param only passed to it does NOT escape (was `true` pre-whitelist).
        17, "param passed to fmt.Println -> false (7a' whitelist, non-retaining)",
        "package main\n"
        "import \"fmt\"\n"
        "func f(p *int) {\n"
        "    fmt.Println(p)\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        // A whitelisted builtin (len) likewise does not retain its argument.
        18, "param passed to len -> false (7a' whitelist)",
        "package main\n"
        "func f(p *int) {\n"
        "    _ = len(p)\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        19, "param used as a method-call RECEIVER -> true (unresolved callee)",
        // Soundness row, mirroring block_escape row 30. A selector callee does
        // not resolve to a summary, and the receiver is not in call->args, so
        // the retain-all rule for an unresolved callee never covered it. The
        // receiver taint was computed and freed, so `stash` storing its
        // receiver in a global left f's param 0 marked non-escaping.
        "package main\n"
        "type T struct { x int }\n"
        "var g *T\n"
        "func (t *T) stash() {\n"
        "    g = t\n"
        "}\n"
        "func f(p *T) {\n"
        "    p.stash()\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        20, "param stored into a NAMED RESULT, bare return -> true",
        // CHARACTERISATION pin, not a bug fix — this already holds, and the
        // reason is load-bearing enough to nail down.
        //
        // The return sink walks ReturnStmtNode->values, which a bare `return`
        // leaves empty, so it never fires and return_escapes stays false. The
        // param is still correctly marked, but by a DIFFERENT sink: LocalEnv
        // is seeded from f->param_names only (analyze_function_body), a named
        // result is not a parameter, so `p = q` is a store to a non-local and
        // fires the store-escape sink instead.
        //
        // Anyone who later "tidies" named results into LocalEnv silently turns
        // this into an under-mark, because the return sink will NOT catch it.
        // That combination is a use-after-free, so this row must stay red in
        // that world.
        "package main\n"
        "type T struct { x int }\n"
        "func id(q *T) (p *T) {\n"
        "    p = q\n"
        "    return\n"
        "}\n",
        { { "id", 1, { true }, false, false } }, 1
    },
    {
        21, "param passed to a non-retaining SHIM -> false (whitelist widened past fmt)",
        // Rows 17 and 18 pin the fmt/builtin half of the whitelist. This is
        // the half that used to be missing, and its absence dominated
        // everything else in the ARC leg.
        //
        // A C shim has no Goo body, so param_escape_lookup misses and
        // call_taint took its "external/unregistered: pure-conservative"
        // branch. Measured on bench/daemon: EVERY local passed to any stdlib
        // call was marked escaping for that reason alone, so no release
        // consumer could ever reclaim anything in a real program. See
        // docs/superpowers/specs/2026-07-28-daemon-alloc-attribution-findings.md.
        //
        // goo_strings_trim_space does goo_alloc + memcpy, so it neither keeps
        // the argument nor returns a view of it. NOTE that is the SHIM's
        // behaviour, not Go's: Go's strings.TrimSpace returns a slice of its
        // argument.
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) string {\n"
        "    return strings.TrimSpace(s)\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        22, "param passed to errors.Unwrap -> true (its result ALIASES the argument)",
        // SOUNDNESS row, and the counterweight to row 21. Widening the
        // whitelist to a whole table is only safe if the table says no where
        // it must. goo_error_unwrap returns `e->cause` (src/runtime/runtime.c)
        // — a pointer INTO the argument's own structure — so its row is 0 and
        // has to stay 0.
        "package main\n"
        "import \"errors\"\n"
        "func f(e error) error {\n"
        "    return errors.Unwrap(e)\n"
        "}\n",
        { { "f", 1, { true }, false, true } }, 1
    },
    {
        23, "shim name SHADOWED by a local -> true (the base is a variable, not a package)",
        // SOUNDNESS row. goo_callee_is_non_retaining answers by package name
        // and selector, so a local named `strings` would otherwise collect the
        // strings package's whitelist and `strings.Split(p)` would read as
        // non-retaining — while Split is really a method on the local that
        // stores p. selector_base_is_local (escape_core.c) is the guard, and
        // membership in the walk's own LocalEnv is what it tests.
        "package main\n"
        "type Splitter struct { held *int }\n"
        "var g *Splitter\n"
        "func (s *Splitter) Split(p *int) {\n"
        "    s.held = p\n"
        "    g = s\n"
        "}\n"
        "func f(p *int) {\n"
        "    strings := &Splitter{}\n"
        "    strings.Split(p)\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        35, "the standard package under an ALIAS -> false (the path decides, #657)",
        "package main\n"
        "import st \"strings\"\n"
        "func f(s string) string {\n"
        "    return st.TrimSpace(s)\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        36, "a user package under a STANDARD NAME -> true (the path decides, #657)",
        // Before #657 the name `strings` was sufficient, so p did not escape.
        "package main\n"
        "import strings \"p/mine\"\n"
        "func f(p *int) {\n"
        "    strings.TrimSpace(p)\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        24, "param alive across a `for i := 0; i < 3; i++` loop -> false",
        // PRECISION row, and it closes the ledger item PR #255 opened.
        //
        // Deleting the AST_POSTFIX_EXPR arm from the shared engine
        // (src/types/escape_core.c) failed local-escape row 4 and left ALL 23
        // rows of this table green, so none of them covered `i++`. The measured
        // cause was not "undetected" but stronger: `--reach` counts ZERO
        // postfix nodes across every fixture in this file. No row here even
        // CONTAINED one.
        //
        // The teeth: without that arm the postfix falls to the default arm,
        // which marks every slot escaping on the spot, so `p` reads true and
        // this row fails. `for i := 0; i < 3; i = i + 1` would NOT fail, which
        // is exactly how the original defect was found.
        //
        // See docs/adr/0002-measurements/escape_arm_coverage.md.
        "package main\n"
        "func f(p *int) {\n"
        "    for i := 0; i < 3; i++ {\n"
        "        _ = p\n"
        "    }\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        25, "param passed to a DEFER whose callee does not retain it -> false",
        // PRECISION row, and the guard on PARAM_HOOKS.defer_is_like_go = false.
        //
        // This is the field where this pass and block_escape must disagree. At
        // FUNCTION granularity a defer runs inside the frame, before it is
        // gone, so `false` is the PRECISE answer here; block_escape sets the
        // same field true because its boundary closes first. Nothing recorded
        // that disagreement as a test until scripts/escape_teeth.sh flipped the
        // field and all 24 rows above stayed green.
        //
        // The teeth: flipped to true, a deferred argument escapes
        // unconditionally (sink #4), so `p` reads true and this row fails.
        // `sink` deliberately does NOT retain its parameter, so sink #5 is
        // silent and the defer treatment is the only thing that can mark `p`.
        "package main\n"
        "func sink(q *int) {\n"
        "}\n"
        "func f(p *int) {\n"
        "    defer sink(p)\n"
        "}\n",
        { { "f", 1, { false }, false, false } }, 1
    },
    {
        26, "returning a param sets BOTH escapes[0] and return_escapes",
        // The COUPLING row. It looks trivial and it is not: it is the reason
        // scripts/escape_teeth.sh carries no `retention-return` entry for the
        // block and local tables, and that omission needs a fact to stand on.
        //
        // Sink #1 (AST_RETURN_STMT in the shared engine) marks the returned
        // value BEFORE on_return records the interprocedural signal. So a
        // callee whose return_escapes is true ALWAYS has escapes[i] true as
        // well -- the two cannot be set apart by any fixture.
        //
        // The consequence for the other two passes: at a call site `retains`
        // reads callee_escapes[i], which is already true, so the argument is
        // marked by sink #5 no matter what return_escapes says. Forcing
        // return_escapes false there changes no verdict, which is exactly what
        // the teeth measured before the entries were dropped.
        //
        // param_escape is the one pass where the field IS observable, because
        // it composes: `func a(p) { return b(p) }` marks a's param only if
        // b(p)'s result carries taint. That is the `retention-return` entry
        // this table's own teeth still keep.
        "package main\n"
        "func id(p *int) *int {\n"
        "    return p\n"
        "}\n",
        { { "id", 1, { true }, true, true } }, 1
    },
    {
        27, "a bare return returns the named results (C3)",
        // `r = p; return` has no return VALUES, so the engine saw no flow from
        // p to the result: return_escapes stayed false and the caller's ARC
        // freed a live argument. `q` is never stored in a result, so it must
        // stay non-escaping, which proves the named results are not simply
        // marked wholesale. `keep` reaches its result through a local.
        "package main\n"
        "func pick(p *int, q *int) (r *int) {\n"
        "    r = p\n"
        "    return\n"
        "}\n"
        "func keep(p *int) (r *int) {\n"
        "    x := p\n"
        "    r = x\n"
        "    return\n"
        "}\n",
        { { "pick", 2, { true, false }, true, true },
          { "keep", 1, { true }, true, true } }, 2
    },
    {
        31, "a bare call reaches the free function, not a method of the same name",
        // The method T.Keep is declared FIRST and keeps nothing; the free
        // function Keep stores b in a global. `Keep(x, y)` is a bare call, and
        // a bare call never calls a method, but the callee lookup took the
        // first summary NAMED "Keep": the method's. b's retention was lost and
        // ARC freed a value the global still held (valgrind: invalid read,
        // tests/arc_uaf/method_name_collision.goo). The method has the free
        // function's parameters, so the wrong summary cannot be told apart by
        // its parameter count.
        "package main\n"
        "var G *int\n"
        "type T struct { v int }\n"
        "func (t *T) Keep(a *int, b *int) {\n"
        "}\n"
        "func Keep(a *int, b *int) {\n"
        "    G = b\n"
        "}\n"
        "func pass(a *int, b *int) {\n"
        "    Keep(a, b)\n"
        "}\n",
        { { "pass", 2, { false, true }, false, false } }, 1
    },
    {
        // The summary of a function must see the call too, or its callers release t.
        35, "a call in the target of an assignment keeps the parameter",
        "package main\n"
        "type T struct { v int }\n"
        "var G *T\n"
        "func hold(t *T) *int {\n"
        "    G = t\n"
        "    return &t.v\n"
        "}\n"
        "func store(t *T) {\n"
        "    *hold(t) = 7\n"
        "}\n",
        { { "store", 1, { true }, true, false } }, 1
    },
    {
        // The base of each method value is a struct value.
        36, "a method value through a pointer or in a holder keeps the parameter",
        "package main\n"
        "type T struct { v int }\n"
        "var G *T\n"
        "type Out struct { in T }\n"
        "func (t *T) reg() { G = t }\n"
        "type H struct { p *T }\n"
        "func (h H) keep() { G = h.p }\n"
        "func (h *H) read() int { return h.p.v }\n"
        "func field(o *Out) {\n"
        "    g := o.in.reg\n"
        "    g()\n"
        "}\n"
        "func holder(h H) {\n"
        "    g := h.keep\n"
        "    g()\n"
        "}\n",
        { { "field", 1, { true }, true, false }, { "holder", 1, { true }, true, false } }, 2
    },
    {
        // The receiver t stays marked.
        37, "an argument of a method follows the summary of that method",
        "package main\n"
        "type T struct { v int }\n"
        "var kept []byte\n"
        "func (t *T) take(n int, b []byte) int { return len(b) + t.v + n }\n"
        "func (t *T) keep(n int, b []byte) { kept = b }\n"
        "func (t *T) same(n int, b []byte) []byte { return b }\n"
        "func reads(t *T, b []byte) { _ = t.take(1, b) }\n"
        "func stores(t *T, b []byte) { t.keep(1, b) }\n"
        "func gives(t *T, b []byte) { _ = t.same(1, b) }\n",
        { { "reads", 2, { true, false }, true, false },
          { "stores", 2, { true, true }, true, false },
          { "gives", 2, { true, true }, true, false } }, 3
    },
    {
        // The result is the receiver and not the argument.
        40, "a method that returns its receiver does not keep the argument",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) state(b []byte) *T { return t }\n"
        "func asks(t *T, b []byte) { _ = t.state(b) }\n",
        { { "state", 2, { true, false }, true, true },
          { "asks", 2, { true, false }, true, false } }, 2
    },
    {
        // The first pass sees no summary of `deep` that keeps b yet.
        38, "methods that call each other reach the store at the end",
        "package main\n"
        "type T struct { v int }\n"
        "var kept []byte\n"
        "func top(t *T, b []byte) { t.even(4, b) }\n"
        "func (t *T) even(n int, b []byte) { if n > 0 { t.odd(n - 1, b) } }\n"
        "func (t *T) odd(n int, b []byte) { if n > 0 { t.even(n - 1, b) } else { t.deep(b) } }\n"
        "func (t *T) deep(b []byte) { kept = b }\n",
        { { "top", 2, { true, true }, true, false } }, 1
    },
    {
        // No declaration is known for each of these calls.
        39, "a method of an interface, and a variadic method with a spread, keep the argument",
        "package main\n"
        "type I interface { take(b []byte) int }\n"
        "type T struct { v int }\n"
        "func (t *T) take(b []byte) int { return len(b) }\n"
        "func (t *T) many(b ...byte) int { return len(b) }\n"
        "func iface(i I, b []byte) { _ = i.take(b) }\n"
        "func spread(t *T, b []byte) { _ = t.many(b...) }\n",
        { { "iface", 2, { true, true }, true, false },
          { "spread", 2, { true, true }, true, false } }, 2
    },
    {
        // The append is in the caller, so the caller must know (#888).
        41, "a callee that stores a view of a slice into the slice keeps it, a plain store does not",
        "package main\n"
        "type T struct { v int; sub []T }\n"
        "func view(xs []T) { ys := xs[0:1]\n"
        " xs[1] = T{sub: ys} }\n"
        "func plain(xs []int) { xs[1] = xs[0] + 1 }\n",
        { { "view", 1, { true }, true, false },
          { "plain", 1, { false }, true, false } }, 2
    },
    {
        42, "a param stored into a container that has its taint already -> true",
        // The caller still has the array in both, so a outlives the call. Nothing keeps h.
        "package main\n"
        "type H struct { xs []string }\n"
        "var shelf []string\n"
        "func put(ys []string, a string) {\n"
        "    if len(a) == 0 {\n"
        "        ys = []string{a}\n"
        "    }\n"
        "    ys[0] = a\n"
        "}\n"
        "func field(h *H, a string) {\n"
        "    ys := h.xs\n"
        "    if len(a) == 0 {\n"
        "        ys = []string{a}\n"
        "    }\n"
        "    ys[0] = a\n"
        "}\n",
        { { "put", 2, { false, true }, false, false },
          { "field", 2, { false, true }, false, false } }, 2
    },
    {
        43, "an element of p stored into p after p got another value -> true",
        // The element goes to memory that is not the slice of the caller, so what it holds
        // outlives the call. COST: h is marked too. The walk has no order, so t can also be an
        // element of h.xs, and a store of that one into p is then a store from outside.
        "package main\n"
        "type H struct { xs []string }\n"
        "var shelf []string\n"
        "func assigned(h *H, p []string) {\n"
        "    t := p[0]\n"
        "    p = h.xs\n"
        "    p[0] = t\n"
        "}\n"
        "func later(p []string) {\n"
        "    t := p[0]\n"
        "    for i := 0; i < 2; i++ {\n"
        "        p[0] = t\n"
        "        p = shelf\n"
        "    }\n"
        "}\n"
        "func address(p []string) {\n"
        "    t := p[0]\n"
        "    q := &p\n"
        "    *q = shelf\n"
        "    p[0] = t\n"
        "}\n",
        { { "assigned", 2, { true, true }, false, false },
          { "later", 1, { true }, false, false },
          { "address", 1, { true }, false, false } }, 3
    },
    {
        44, "an element of p stored into a local that shadows p, or after a receive -> true",
        "package main\n"
        "type H struct { xs []string }\n"
        "var shelf []string\n"
        "func shadowed(h *H, p []string) {\n"
        "    t := p[0]\n"
        "    if len(t) == 1 {\n"
        "        p := h.xs\n"
        "        p[0] = t\n"
        "    }\n"
        "}\n"
        "func received(c chan []string, p []string) {\n"
        "    t := p[0]\n"
        "    select {\n"
        "    case p = <-c:\n"
        "    }\n"
        "    p[0] = t\n"
        "}\n",
        { { "shadowed", 2, { true, true }, false, false },
          { "received", 2, { false, true }, false, false } }, 2
    },
    {
        45, "an element of p stored back into p -> false",
        // PRECISION. Each caller would leak its slice or its map.
        "package main\n"
        "type T struct { s string }\n"
        "func swap(p []string) {\n"
        "    t := p[0]\n"
        "    p[0] = p[1]\n"
        "    p[1] = t\n"
        "}\n"
        "func update(m map[string]T, k string) {\n"
        "    x := m[k]\n"
        "    x.s = \"b\"\n"
        "    m[k] = x\n"
        "}\n"
        "func part(p []string) {\n"
        "    ys := p[1:]\n"
        "    ys[0], ys[1] = ys[1], ys[0]\n"
        "}\n",
        { { "swap", 1, { false }, false, false },
          { "update", 2, { false, false }, false, false },
          { "part", 1, { false }, false, false } }, 3
    },
    {
        46, "an element of p stored into p before p gets another value, with no local -> true",
        // No local is declared, so only the lost slot asks for the second walk, and only
        // that walk sees that the store can go into the shelf.
        "package main\n"
        "var shelf []string\n"
        "var more bool\n"
        "func f(p []string) {\n"
        "    for more {\n"
        "        p[0] = p[1:][0]\n"
        "        p = shelf\n"
        "    }\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        // The call takes the address of p with no `&p` in the source, and then p is the shelf.
        // The mark of the receiver is what keeps the element, see EscapeHooks.keeps_own_slot.
        47, "a method with a pointer receiver changes p before the store -> true",
        "package main\n"
        "type S []string\n"
        "var shelf S\n"
        "func (s *S) reset() { *s = shelf }\n"
        "func f(p S) {\n"
        "    t := p[0]\n"
        "    p.reset()\n"
        "    p[0] = t\n"
        "}\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        // fmt calls String, and String keeps n (#842). The method stands after the function,
        // so the fixpoint must come back to f.
        48, "a String method keeps its receiver, so fmt.Println(n) does too -> true",
        "package main\n"
        "import \"fmt\"\n"
        "type Node struct { v int }\n"
        "var kept *Node\n"
        "func f(n *Node, x any, list []*Node, v int) { fmt.Println(n, x, list, v) }\n"
        "func g(s string, all []string, m map[string]int) { fmt.Println(s, all, m) }\n"
        "func (n *Node) String() string { kept = n\n return \"node\" }\n",
        { { "f", 4, { true, true, true, false }, false, false },
          { "g", 3, { false, false, false }, false, false } }, 2
    },
    {
        // The result goes to fmt and not to the caller, so `return n.name` keeps nothing.
        49, "String and Error that keep nothing -> false",
        "package main\n"
        "import \"fmt\"\n"
        "type Node struct { name string }\n"
        "var kept *Node\n"
        "func (n *Node) String() string { return n.name }\n"
        "func (n *Node) Error() string { return \"no \" + n.name }\n"
        "func (n *Node) Keep() string { kept = n\n return n.name }\n"
        "func f(n *Node, x any, list []*Node) { fmt.Println(n, x, list) }\n",
        { { "f", 3, { false, false, false }, false, false } }, 1
    },
    {
        50, "an Error method keeps a part of a receiver that is a copy -> true",
        "package main\n"
        "import \"fmt\"\n"
        "type Node struct { v int }\n"
        "type Fault struct { at *Node }\n"
        "var kept *Node\n"
        "func (e Fault) Error() string { kept = e.at\n return \"fault\" }\n"
        "func f(e Fault) string { return fmt.Sprintf(\"%v\", e) }\n",
        { { "f", 1, { true }, false, false } }, 1
    },
    {
        // `return n.name` marks n in the first pass, and the pass that finds `hold` marks no
        // new parameter. Only the new fact about String asks for the pass that corrects f.
        51, "a String method that keeps its receiver through two calls -> true",
        "package main\n"
        "import \"fmt\"\n"
        "type Node struct { name string }\n"
        "var kept *Node\n"
        "func f(n *Node) { fmt.Println(n) }\n"
        "func (n *Node) String() string { hold(n)\n return n.name }\n"
        "func hold(n *Node) { store(n) }\n"
        "func store(n *Node) { kept = n }\n",
        { { "f", 1, { true }, false, false } }, 1
    },
};

// returns_fresh rows (finding C2). A table of their own, because they assert
// nothing about escapes[] and the rows above assert nothing about ownership.
#define MAX_FRESH_FUNCS 6

typedef struct {
    const char* fn_name;
    bool        expected;
    // The name belongs to more than one function, so param_escape_lookup's
    // first match is not THE summary. Only the all-matches helper is checked.
    bool        name_is_shared;
    // param_escape_call_result_is_owned: returns_fresh AND not return_escapes.
    bool        expected_owned;
} FreshExpectation;

typedef struct {
    int              row;
    const char*      description;
    const char*      src;
    FreshExpectation expect[MAX_FRESH_FUNCS];
    int              expect_count;
} FreshRow;

static FreshRow fresh_rows[] = {
    {
        28, "returns_fresh needs a positive proof on every return path (C2)",
        // return_escapes is false for all four of getS, mkReg and mk, because
        // none of them returns a value derived from a PARAMETER. ARC read that
        // as "the caller owns the result" and freed GS[0] and r.items[0].
        //
        // mk is the recursion row: its second path returns mk's own result, so
        // a fixpoint that starts every function at "fresh is false" and only
        // raises it can never prove mk. The pass computes the dual instead --
        // "may return a borrowed value", which starts false and only rises.
        //
        // pick is Task 3.1's bare return of a named result that holds a param.
        "package main\n"
        "type Box struct{ v int }\n"
        "type Reg struct{ items []*Box }\n"
        "var GS []*Box\n"
        "func getS() *Box {\n"
        "    return GS[0]\n"
        "}\n"
        "func mkReg(r *Reg) *Box {\n"
        "    b := &Box{v: 30}\n"
        "    r.items = append(r.items, b)\n"
        "    return b\n"
        "}\n"
        "func mk(n int) *Box {\n"
        "    if n == 0 {\n"
        "        return &Box{v: 7}\n"
        "    }\n"
        "    return mk(n - 1)\n"
        "}\n"
        "func pick(p *Box) (r *Box) {\n"
        "    r = p\n"
        "    return\n"
        "}\n",
        { { "getS", false, false, false }, { "mkReg", false, false, false },
          { "mk", true, false, true },     { "pick", false, false, false } }, 4
    },
    {
        29, "returns_fresh: the local rule, and the shapes it must refuse",
        // viaLocal is the precision half: a local bound only to a fresh value
        // and escaping only by return is fresh.
        //
        // orNil is precision too: a literal, nil included, frees nothing when
        // released, so an error path that returns one must not make the
        // function's other paths leak.
        //
        // The other three are the soundness half. Each holds a value the
        // caller does not own on SOME path, and each is a way the local rule
        // could be fooled: a write through the local's address, a same-named
        // local in an inner scope that is not the one returned, and a rebind
        // to a global.
        "package main\n"
        "type Box struct{ v int }\n"
        "var G *Box\n"
        "func viaLocal() *Box {\n"
        "    b := &Box{v: 1}\n"
        "    return b\n"
        "}\n"
        "func addrTaken() *Box {\n"
        "    b := &Box{v: 1}\n"
        "    p := &b\n"
        "    *p = G\n"
        "    return b\n"
        "}\n"
        "func shadowGlobal(c bool) *Box {\n"
        "    if c {\n"
        "        G := &Box{v: 2}\n"
        "        _ = G\n"
        "    }\n"
        "    return G\n"
        "}\n"
        "func rebound(c bool) *Box {\n"
        "    b := &Box{v: 3}\n"
        "    if c {\n"
        "        b = G\n"
        "    }\n"
        "    return b\n"
        "}\n"
        "func orNil(c bool) *Box {\n"
        "    if c {\n"
        "        return &Box{v: 4}\n"
        "    }\n"
        "    return nil\n"
        "}\n",
        { { "viaLocal", true, false, true },      { "addrTaken", false, false, false },
          { "shadowGlobal", false, false, false }, { "rebound", false, false, false },
          { "orNil", true, false, true } }, 5
    },
    {
        30, "returns_fresh: a bare call never matches a method (C-3), and a multi-result function is never fresh (C-2)",
        // A bare call `get()` calls a function or a func VARIABLE, never a
        // method. Here the only `get` is a method, so a bare `get()` has no
        // summary: the helper answers false, and viaGet, which returns get's
        // result, is not fresh. At run time that call reaches a package-level
        // func variable that returns a container element.
        //
        // dup has a method of the same name as well; the method is skipped, so
        // the function's own answer stands.
        //
        // two returns one box in both results. Each result is fresh on its
        // own, but a caller that owned both would free the box twice.
        //
        // wrap is fresh but holds its argument, so returns_fresh is true and
        // the OWNERSHIP helper, which also needs !return_escapes, is false.
        "package main\n"
        "type Box struct{ v int }\n"
        "type Holder struct{ p *Box }\n"
        "type B struct{}\n"
        "func (b *B) get() *Box {\n"
        "    return &Box{v: 1}\n"
        "}\n"
        "func viaGet() *Box {\n"
        "    return get()\n"
        "}\n"
        "func dup() *Box {\n"
        "    return &Box{v: 3}\n"
        "}\n"
        "func (b *B) dup() *Box {\n"
        "    return nil\n"
        "}\n"
        "func two() (*Box, *Box) {\n"
        "    b := &Box{v: 5}\n"
        "    return b, b\n"
        "}\n"
        "func wrap(b *Box) *Holder {\n"
        "    return &Holder{p: b}\n"
        "}\n"
        "func only() *Box {\n"
        "    return &Box{v: 2}\n"
        "}\n",
        { { "get", false, true, false }, { "viaGet", false, false, false },
          { "dup", true, true, true },   { "two", false, false, false },
          { "wrap", true, false, false }, { "only", true, false, true } }, 6
    },
    {
        31, "returns_fresh: a multi-result function is fresh when each return gives DISTINCT fresh locals",
        // The MNIST trainer's `h, o := forward(...)`: two make'd slices, two
        // owners, about 41 MB that row 30's blanket refusal kept for the life
        // of the program. Every return statement is checked on its own: each
        // value is a literal (nil frees nothing) or a local that passes the
        // single-result rule, no name appears twice, and local_escape says
        // neither local may hold the other.
        //
        // chain binds a, b from pair() -- a Goo multi-result call keeps its
        // binding when the callee is proved, so freshness composes.
        "package main\n"
        "type Box struct{ v int }\n"
        "func pair() ([]float64, []float64) {\n"
        "    h := make([]float64, 3)\n"
        "    o := make([]float64, 2)\n"
        "    return h, o\n"
        "}\n"
        "func withNil(c bool) (*Box, *Box) {\n"
        "    b := &Box{v: 1}\n"
        "    if c {\n"
        "        return nil, nil\n"
        "    }\n"
        "    return b, nil\n"
        "}\n"
        "func chain() ([]float64, []float64) {\n"
        "    a, b := pair()\n"
        "    return a, b\n"
        "}\n",
        { { "pair", true, false, true }, { "withNil", true, false, true },
          { "chain", true, false, true } }, 3
    },
    {
        32, "returns_fresh: the multi-result shapes that must stay refused",
        // same is row 30's `two`: one box in both results.
        // holder returns b and a Holder that points at b: each fresh on its
        // own, one object reachable from both -- local_escape_may_hold.
        // alias returns b and a second local bound to b.
        // withParam returns a parameter in the second slot.
        // lits returns two composites with no local: refused, because the
        // value form is where `b, &Holder{p: b}` hides.
        // chainSame re-returns one result of pair() twice.
        "package main\n"
        "type Box struct{ v int }\n"
        "type Holder struct{ p *Box }\n"
        "func pair() ([]float64, []float64) {\n"
        "    h := make([]float64, 3)\n"
        "    o := make([]float64, 2)\n"
        "    return h, o\n"
        "}\n"
        "func same() (*Box, *Box) {\n"
        "    b := &Box{v: 1}\n"
        "    return b, b\n"
        "}\n"
        "func holder() (*Box, *Holder) {\n"
        "    b := &Box{v: 1}\n"
        "    h := &Holder{p: b}\n"
        "    return b, h\n"
        "}\n"
        "func alias() (*Box, *Box) {\n"
        "    b := &Box{v: 1}\n"
        "    c := b\n"
        "    return b, c\n"
        "}\n"
        "func withParam(p *Box) (*Box, *Box) {\n"
        "    b := &Box{v: 1}\n"
        "    return b, p\n"
        "}\n"
        "func lits() (*Box, *Box) {\n"
        "    return &Box{v: 1}, &Box{v: 2}\n"
        "}\n",
        { { "pair", true, false, true },  { "same", false, false, false },
          { "holder", false, false, false }, { "alias", false, false, false },
          { "withParam", false, false, false }, { "lits", false, false, false } }, 6
    },
    {
        33, "returns_fresh: a holder filled by a called setter shares its result",
        // h holds b only through setP's store, so the proof rests on
        // local_escape's call sink rather than a visible composite field.
        "package main\n"
        "type Box struct{ v int }\n"
        "type Holder struct{ p *Box }\n"
        "func setP(h *Holder, b *Box) {\n"
        "    h.p = b\n"
        "}\n"
        "func viaSetter() (*Holder, *Box) {\n"
        "    h := &Holder{}\n"
        "    b := &Box{v: 1}\n"
        "    setP(h, b)\n"
        "    return h, b\n"
        "}\n",
        { { "viaSetter", false, false, false } }, 1
    },
    {
        34, "returns_fresh: a []byte(s) conversion is a fresh copy of its parameter",
        // goo_bytes_from_string allocates and copies, so the result holds no
        // pointer the parameter holds: s does not escape through the return,
        // and the caller owns what it gets. Before this row the conversion
        // carried s's taint and the result read as s itself.
        "package main\n"
        "func viaLocal(s string) []byte {\n"
        "    b := []byte(s)\n"
        "    return b\n"
        "}\n"
        "func direct(s string) []byte {\n"
        "    return []byte(s)\n"
        "}\n"
        "func viewOf(s string) string {\n"
        "    return s[1:]\n"
        "}\n",
        { { "viaLocal", true, false, true }, { "direct", true, false, true },
          { "viewOf", false, false, false } }, 3
    },
    {
        35, "returns_fresh: string(b) and string(r) are fresh, a part of one is not (#826)",
        // The release of a part would free from the middle of the block.
        "package main\n"
        "func viaLocal(b []byte, none bool) string {\n"
        "    if none { return \"\" }\n"
        "    t := string(b)\n"
        "    return t\n"
        "}\n"
        "func ofRune(r rune) string {\n"
        "    return string(r)\n"
        "}\n"
        "func part(b []byte) string {\n"
        "    return string(b)[1:]\n"
        "}\n",
        { { "viaLocal", true, false, true }, { "ofRune", true, false, true },
          { "part", false, false, false } }, 3
    },
};

static void run_fresh_row(const FreshRow* row) {
    goo_check_row(row->row, row->description);

    char buf[256];
    int parse_rc = parse_input(row->src, "test.goo");
    snprintf(buf, sizeof(buf), "row %d: the fixture parses (rc=%d)", row->row, parse_rc);
    goo_check(parse_rc == 0 && ast_root != NULL, buf);
    if (parse_rc != 0 || !ast_root) {
        if (ast_root) { ast_node_free(ast_root); ast_root = NULL; }
        return;
    }
    TypeChecker* checker = type_checker_new();
    if (checker) {
        seed_imports(checker, ast_root);
        type_check_program(checker, ast_root);
    }

    ParamEscapeResult* result = param_escape_analyze(ast_root);
    goo_check(result != NULL, "param_escape_analyze returned a result");
    // returns_fresh is filled by its own pass, the way release_plan_analyze
    // runs it.
    LocalEscapeResult* locals = local_escape_analyze(ast_root, result);
    goo_check(locals != NULL, "local_escape_analyze returned a result");
    returns_fresh_compute(result, locals);
    for (int e = 0; result && e < row->expect_count; e++) {
        const FreshExpectation* fe = &row->expect[e];
        if (!fe->name_is_shared) {
            const ParamEscapeSummary* summary = param_escape_lookup(result, fe->fn_name);
            snprintf(buf, sizeof(buf), "row %d: summary for '%s' found", row->row, fe->fn_name);
            goo_check(summary != NULL, buf);
            if (summary) {
                snprintf(buf, sizeof(buf), "row %d: '%s'.returns_fresh == %s (got %s)",
                         row->row, fe->fn_name, fe->expected ? "true" : "false",
                         summary->returns_fresh ? "true" : "false");
                goo_check(summary->returns_fresh == fe->expected, buf);
            }
        }
        bool via_helper = param_escape_returns_fresh(result, fe->fn_name);
        snprintf(buf, sizeof(buf), "row %d: param_escape_returns_fresh('%s') == %s (got %s)",
                 row->row, fe->fn_name, fe->expected ? "true" : "false",
                 via_helper ? "true" : "false");
        goo_check(via_helper == fe->expected, buf);
        bool owned = param_escape_call_result_is_owned(result, fe->fn_name);
        snprintf(buf, sizeof(buf), "row %d: param_escape_call_result_is_owned('%s') == %s (got %s)",
                 row->row, fe->fn_name, fe->expected_owned ? "true" : "false",
                 owned ? "true" : "false");
        goo_check(owned == fe->expected_owned, buf);
    }
    if (result) {
        goo_check(!param_escape_returns_fresh(result, "__no_such_function__"),
                  "unknown function name is conservatively not fresh");
        goo_check(!param_escape_call_result_is_owned(result, "__no_such_function__"),
                  "unknown function name is conservatively not owned");
        param_escape_result_free(result);
    }
    local_escape_result_free(locals);
    if (checker) type_checker_free(checker);
    ast_node_free(ast_root);
    ast_root = NULL;
}

// Two methods of one name are two declarations, and each one has its own answer.
// The names must not decide: codegen kept a local on the stack when the summary
// of another type's method answered for it (#656).
static void run_decl_row(int row) {
    goo_check_row(row, "a summary is found by its declaration, not by its name");
    static const char kSrc[] =
        "package main\n"
        "type U struct { n int }\n"
        "type T struct { n int }\n"
        "var kept *T\n"
        "func (u *U) reg() { u.n = 1 }\n"
        "func (t *T) reg() { kept = t }\n"
        "func main() { }\n";
    const int parse_rc = parse_input(kSrc, "test.goo");
    goo_check(parse_rc == 0 && ast_root != NULL, "the fixture parses");
    if (parse_rc != 0 || !ast_root) { return; }

    ParamEscapeResult* result = param_escape_analyze(ast_root);
    const ASTNode* methods[2] = {NULL, NULL};
    size_t found = 0;
    for (const ASTNode* d = ((const ProgramNode*)ast_root)->decls; d; d = d->next) {
        if (d->type != AST_FUNC_DECL || !((const FuncDeclNode*)d)->receiver) { continue; }
        if (found < 2) { methods[found++] = d; }
    }
    goo_check(result != NULL && found == 2, "both methods are declared and analyzed");
    const ParamEscapeSummary* of_u = param_escape_of_decl(result, methods[0]);
    const ParamEscapeSummary* of_t = param_escape_of_decl(result, methods[1]);
    goo_check(of_u && &of_u->decl->base == methods[0] && !of_u->escapes[0],
              "U.reg does not keep its receiver");
    goo_check(of_t && &of_t->decl->base == methods[1] && of_t->escapes[0],
              "T.reg keeps its receiver");
    char name[] = "reg";
    const FuncDeclNode elsewhere = {.base = {.type = AST_FUNC_DECL}, .name = name};
    goo_check(param_escape_of_decl(result, &elsewhere.base) == NULL,
              "a declaration of another file has no summary, whatever its name");
    goo_check(param_escape_of_decl(result, NULL) == NULL, "no declaration, no summary");
    goo_check(param_escape_of_decl(NULL, methods[0]) == NULL, "no result, no summary");
    param_escape_result_free(result);
    ast_node_free(ast_root);
    ast_root = NULL;
}

static ASTNode* function_named(const ASTNode* program, const char* name) {
    for (ASTNode* d = ((const ProgramNode*)program)->decls; d; d = d->next) {
        if (d->type == AST_FUNC_DECL && strcmp(((const FuncDeclNode*)d)->name, name) == 0) { return d; }
    }
    return NULL;
}

// The call that is the only statement of the function `name`.
static CallExprNode* call_in(const ASTNode* program, const char* name) {
    const FuncDeclNode* fn = (const FuncDeclNode*)function_named(program, name);
    const ASTNode* only = fn ? ((const BlockStmtNode*)fn->body)->statements : NULL;
    return only ? (CallExprNode*)((const ExprStmtNode*)only)->expr : NULL;
}

// The packages of a program are analysed one after the other, the imported ones first. A
// later package reads the summaries of the earlier ones. The calls are changed by hand to
// name declarations of the first package, because this test has no import. `f.take(b)` then
// stands for a method call, and `f.read(b)` for a call `pkg.read(b)`.
static void run_earlier_row(int row) {
    goo_check_row(row, "a method and a function of an earlier package have their summaries");
    static const char kFirst[] =
        "package main\n"
        "type F struct { v int }\n"
        "func (f *F) take(b []byte) int { return len(b) }\n"
        "var kept []byte\n"
        "func read(b []byte) int { return len(b) }\n"
        "func second(a []byte, b []byte) { kept = b }\n"
        "func main() { }\n";
    static const char kSecond[] =
        "package main\n"
        "type F struct { v int }\n"
        "func caller(f *F, b []byte) { f.take(b) }\n"
        "func reader(f *F, b []byte) { f.read(b) }\n"
        "func both(f *F, a []byte, b []byte) { f.second(a, b) }\n";
    goo_check(parse_input(kFirst, "first.goo") == 0 && ast_root != NULL, "the first file parses");
    ASTNode* first = ast_root;
    ast_root = NULL;
    goo_check(parse_input(kSecond, "second.goo") == 0 && ast_root != NULL, "the second file parses");
    ASTNode* second = ast_root;
    ast_root = NULL;
    if (!first || !second) { return; }

    ParamEscapeResult* earlier = param_escape_analyze(first);
    static const char* const kLinks[3][2] = {
        { "caller", "take" }, { "reader", "read" }, { "both", "second" },
    };
    for (size_t i = 0; i < 3U; i++) {
        CallExprNode* call = call_in(second, kLinks[i][0]);
        goo_check(call && call->function->type == AST_SELECTOR_EXPR, "the function has its call");
        if (!call) { return; }
        ((SelectorExprNode*)call->function)->func_decl = function_named(first, kLinks[i][1]);
    }
    const ASTNode* take = function_named(first, "take");

    ParamEscapeResult* alone = param_escape_analyze(second);
    goo_check(param_escape_param_escapes(alone, "caller", 1), "without the first package, b is kept");
    goo_check(param_escape_param_escapes(alone, "reader", 1), "also for a function");
    ParamEscapeResult* after = param_escape_analyze_files(&second, 1, earlier);
    goo_check(!param_escape_param_escapes(after, "caller", 1), "with it, b is not kept");
    goo_check(param_escape_param_escapes(after, "caller", 0), "the receiver f is kept as before");
    goo_check(!param_escape_param_escapes(after, "reader", 1), "a function has no receiver to skip");
    goo_check(!param_escape_param_escapes(after, "both", 1), "a is not kept");
    goo_check(param_escape_param_escapes(after, "both", 2), "b is kept");
    goo_check(param_escape_of_decl(after, take) == NULL,
              "a summary of an earlier package does not answer for a receiver");

    // A package between the two has nothing to say about the method.
    ParamEscapeResult* later = param_escape_analyze_files(&second, 1, after);
    goo_check(!param_escape_param_escapes(later, "caller", 1), "nor two packages later");

    param_escape_result_free(alone);
    param_escape_chain_free(later);
    ast_node_free(first);
    ast_node_free(second);
}

// A later package declares a String method that keeps its receiver. The summary of an earlier
// function could not know that, and the function can give its argument to fmt.
static void run_later_text_method_row(int row) {
    goo_check_row(row, "a String method of a later package is not in an earlier summary");
    static const char kFirst[] =
        "package main\n"
        "import \"fmt\"\n"
        "type F struct { v int }\n"
        "func (f *F) show(x any, n int) { fmt.Println(x, n) }\n"
        "func main() { }\n";
    static const char kSecond[] =
        "package main\n"
        "type F struct { v int }\n"
        "type Node struct { v int }\n"
        "var kept *Node\n"
        "func (f *F) show(x any, n int) { }\n"
        "func (n *Node) String() string { kept = n\n return \"node\" }\n"
        "func caller(f *F, n *Node, v int) { f.show(n, v) }\n";
    goo_check(parse_input(kFirst, "first.goo") == 0 && ast_root != NULL, "the first file parses");
    ASTNode* first = ast_root;
    ast_root = NULL;
    goo_check(parse_input(kSecond, "second.goo") == 0 && ast_root != NULL, "the second file parses");
    ASTNode* second = ast_root;
    ast_root = NULL;
    TypeChecker* checker = type_checker_new();
    TypeChecker* later_checker = type_checker_new();
    if (!first || !second || !checker || !later_checker) { return; }
    seed_imports(checker, first);
    goo_check(type_check_program(checker, first), "the first package is valid");
    goo_check(type_check_program(later_checker, second), "the second package is valid");
    CallExprNode* call = call_in(second, "caller");
    ((SelectorExprNode*)call->function)->func_decl = function_named(first, "show");

    ParamEscapeResult* earlier = param_escape_analyze(first);
    ParamEscapeResult* after = param_escape_analyze_files(&second, 1, earlier);
    goo_check(!param_escape_param_escapes(earlier, "show", 1), "no known method keeps x");
    goo_check(param_escape_param_escapes(after, "caller", 1), "the node stays with String");
    goo_check(!param_escape_param_escapes(after, "caller", 2), "an int has no method");

    param_escape_chain_free(after);
    type_checker_free(checker);
    type_checker_free(later_checker);
    ast_node_free(first);
    ast_node_free(second);
}

// The results of the functions of an earlier package. As above, the calls of the second
// package get their declarations by hand.
static void run_earlier_result_row(int row) {
    goo_check_row(row, "a function of an earlier package answers for its result");
    static const char kFirst[] =
        "package main\n"
        "type F struct { v int }\n"
        "type Holder struct { b []byte }\n"
        "var kept string\n"
        "func makes(b []byte) string { return string(b) }\n"
        "func gives(s string) string { return s }\n"
        "func stored() string { return kept }\n"
        "func holds(b []byte) *Holder { return &Holder{b: b} }\n"
        "func (f *F) text(b []byte) string { return string(b) }\n"
        "func main() { }\n";
    static const char kSecond[] =
        "package main\n"
        "type F struct { v int }\n"
        "func passes(f *F, b []byte) string { return f.makes(b) }\n"
        "func lends(f *F) string { return f.stored() }\n"
        "func method(f *F, b []byte) string { return f.text(b) }\n";
    goo_check(parse_input(kFirst, "first.goo") == 0 && ast_root != NULL, "the first file parses");
    ASTNode* first = ast_root;
    ast_root = NULL;
    goo_check(parse_input(kSecond, "second.goo") == 0 && ast_root != NULL, "the second file parses");
    ASTNode* second = ast_root;
    ast_root = NULL;
    TypeChecker* checker = type_checker_new();
    if (!first || !second || !checker) { return; }
    goo_check(type_check_program(checker, first), "the first package is valid");

    ParamEscapeResult* earlier = param_escape_analyze(first);
    LocalEscapeResult* locals = local_escape_analyze(first, earlier);
    returns_fresh_compute(earlier, locals);

    static const char* const kLinks[3][2] = {
        { "passes", "makes" }, { "lends", "stored" }, { "method", "text" },
    };
    for (size_t i = 0; i < 3U; i++) {
        const FuncDeclNode* fn = (const FuncDeclNode*)function_named(second, kLinks[i][0]);
        const ReturnStmtNode* ret = (const ReturnStmtNode*)((const BlockStmtNode*)fn->body)->statements;
        CallExprNode* call = (CallExprNode*)ret->values;
        ((SelectorExprNode*)call->function)->func_decl = function_named(first, kLinks[i][1]);
    }
    ParamEscapeResult* after = param_escape_analyze_files(&second, 1, earlier);
    LocalEscapeResult* later_locals = local_escape_analyze(second, after);
    returns_fresh_compute(after, later_locals);

    // The first answer is "new memory", the second one is "the caller can release all of it".
    static const struct { const char* fn; bool fresh; bool owned; } kResults[] = {
        { "makes", true, true },   { "gives", false, false }, { "stored", false, false },
        { "holds", true, false },  { "text", false, false },
    };
    for (size_t i = 0; i < sizeof(kResults) / sizeof(kResults[0]); i++) {
        const ASTNode* decl = function_named(first, kResults[i].fn);
        goo_check(param_escape_function_returns_fresh(after, decl) == kResults[i].fresh, kResults[i].fn);
        goo_check(param_escape_function_result_is_owned(after, decl) == kResults[i].owned, kResults[i].fn);
    }
    goo_check(!param_escape_function_returns_fresh(after, second), "a node with no summary: not new");
    goo_check(!param_escape_function_result_is_owned(after, second), "and not owned");
    goo_check(param_escape_returns_fresh(after, "passes"), "a new result stays new over the border");
    goo_check(!param_escape_returns_fresh(after, "lends"), "a result of a global stays borrowed");
    goo_check(!param_escape_returns_fresh(after, "method"), "a method gives no answer");

    local_escape_result_free(locals);
    local_escape_result_free(later_locals);
    param_escape_chain_free(after);
    type_checker_free(checker);
    ast_node_free(first);
    ast_node_free(second);
}

int main(void) {
    size_t n = sizeof(rows) / sizeof(rows[0]);
    size_t n_fresh = sizeof(fresh_rows) / sizeof(fresh_rows[0]);
    goo_check_expect((int)(n + n_fresh + 4));

    for (size_t r = 0; r < n; r++) {
        TestRow* row = &rows[r];
        goo_check_row(row->row, row->description);

        char parsebuf[128];
        int parse_rc = parse_input(row->src, "test.goo");
        snprintf(parsebuf, sizeof(parsebuf),
                 "row %d: the fixture parses (rc=%d, ast_root=%p)",
                 row->row, parse_rc, (void*)ast_root);
        goo_check(parse_rc == 0 && ast_root != NULL, parsebuf);
        if (parse_rc != 0 || !ast_root) {
            if (ast_root) { ast_node_free(ast_root); ast_root = NULL; }
            continue;
        }

        // Run the real type checker so FuncLitNode.captured_names is
        // populated exactly the way the compiler pipeline populates it
        // (parse -> typecheck -> escape-analyze -> codegen). We deliberately
        // ignore the return code: row 2's source calls an unregistered
        // external function and is EXPECTED to fail type-checking, but that
        // must not stop param_escape_analyze from running on the resulting
        // (partially-checked) AST.
        TypeChecker* checker = type_checker_new();
        if (checker) {
            seed_imports(checker, ast_root);
            type_check_program(checker, ast_root);
        }

        ParamEscapeResult* result = param_escape_analyze(ast_root);
        if (!result) {
            goo_check(false, "param_escape_analyze returned NULL (allocation failure)");
        } else {
            for (int e = 0; e < row->expect_count; e++) {
                FuncExpectation* fe = &row->expect[e];
                const ParamEscapeSummary* summary = param_escape_lookup(result, fe->fn_name);

                char ctxbuf[256];
                snprintf(ctxbuf, sizeof(ctxbuf), "row %d: summary for '%s' found", row->row, fe->fn_name);
                goo_check(summary != NULL, ctxbuf);
                if (!summary) continue;

                snprintf(ctxbuf, sizeof(ctxbuf), "row %d: '%s' param_count == %zu (got %zu)",
                         row->row, fe->fn_name, fe->param_count, summary->param_count);
                goo_check(summary->param_count == fe->param_count, ctxbuf);

                size_t check_n = fe->param_count < summary->param_count ? fe->param_count : summary->param_count;
                for (size_t i = 0; i < check_n; i++) {
                    snprintf(ctxbuf, sizeof(ctxbuf), "row %d: '%s'.escapes[%zu] == %s (got %s)",
                             row->row, fe->fn_name, i,
                             fe->expected_escapes[i] ? "true" : "false",
                             summary->escapes[i] ? "true" : "false");
                    goo_check(summary->escapes[i] == fe->expected_escapes[i], ctxbuf);
                }

                if (fe->check_return_escapes) {
                    snprintf(ctxbuf, sizeof(ctxbuf), "row %d: '%s'.return_escapes == %s (got %s)",
                             row->row, fe->fn_name,
                             fe->expected_return_escapes ? "true" : "false",
                             summary->return_escapes ? "true" : "false");
                    goo_check(summary->return_escapes == fe->expected_return_escapes, ctxbuf);
                }

                // Also exercise the param_escape_param_escapes lookup helper
                // for consistency with the summary struct's own array.
                for (size_t i = 0; i < check_n; i++) {
                    bool via_helper = param_escape_param_escapes(result, fe->fn_name, i);
                    snprintf(ctxbuf, sizeof(ctxbuf),
                             "row %d: param_escape_param_escapes('%s', %zu) matches summary->escapes[%zu]",
                             row->row, fe->fn_name, i, i);
                    goo_check(via_helper == summary->escapes[i], ctxbuf);
                }
            }

            // Conservative-miss contract, checked once against a name/index
            // that can never be registered.
            {
                bool miss = param_escape_param_escapes(result, "__no_such_function__", 0);
                goo_check(miss == true, "unknown function name conservatively returns true");
            }

            param_escape_result_free(result);
        }

        if (checker) type_checker_free(checker);
        ast_node_free(ast_root);
        ast_root = NULL;

    }

    for (size_t r = 0; r < n_fresh; r++) run_fresh_row(&fresh_rows[r]);
    run_decl_row((int)(n + n_fresh + 1));
    run_earlier_row((int)(n + n_fresh + 2));
    run_earlier_result_row((int)(n + n_fresh + 3));
    run_later_text_method_row((int)(n + n_fresh + 4));

    return goo_check_done("param-escape-test");
}
