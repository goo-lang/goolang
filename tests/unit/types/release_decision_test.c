// T4: the release decision — table-driven unit test.
//
// This is the FIRST decision in the ARC leg that a consumer acts on by FREEING
// memory, so the soundness invariant runs the OPPOSITE way from its three escape
// siblings: there, `escapes = true` is the safe answer; here, `release = false`
// is. A wrong `true` frees live memory.
//
// EVERY ROW ASSERTS THE VERDICT, NOT JUST THE BOOLEAN. A row that refuses a
// local for the wrong reason would still pass a boolean check, and this arc has
// now been bitten twice by a check that passed for an unrelated cause (a
// function extractor that matched forward declarations, and a local_escape run
// whose imports had not resolved). Asserting the cause is what stops it.
//
// IMPORT-FREE ON PURPOSE. `.handoff.md` records a local_escape table that looked
// confident and was conservative for an unrelated reason: the imports had not
// resolved, and the tell was `i`, a plain int loop counter, reading as escaping.
// The shim half of condition 2 therefore cannot be covered here — it needs a
// resolved `strings` import — and is covered by an integration probe instead.

#include "parser.h"
#include "ast.h"
#include "types.h"
#include "local_escape.h"
#include "param_escape.h"
#include "release_decision.h"
#include "../goo_check.h"
#include "seed_imports.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MAX_EXPECT_LOCALS 4

typedef struct {
    const char*    local;
    ReleaseVerdict verdict;
} LocalExpectation;

typedef struct {
    int              row;
    const char*      description;
    const char*      src;
    const char*      fn;
    LocalExpectation expect[MAX_EXPECT_LOCALS];
    int              expect_count;
} TestRow;

// A callee that returns a VIEW of its argument, so its ParamEscapeSummary
// carries return_escapes = true. This is the TrimPrefix shape that
// include/local_escape.h names as the hole, written without an import.
#define BORROW_HELPER \
    "func borrowView(s string) string {\n" \
    "    return s[1:]\n" \
    "}\n"

// A callee that returns a FRESH allocation: return_escapes = false.
#define OWNED_HELPER \
    "func makeOwned() *int {\n" \
    "    return new(int)\n" \
    "}\n"

static TestRow rows[] = {
    // ---------------- RELEASE: all four conditions hold ----------------
    {
        1, "new(int) at function scope, dies here -> RELEASE",
        "package main\n"
        "func f() {\n"
        "    a := new(int)\n"
        "    _ = a\n"
        "}\n",
        "f", { { "a", RELEASE_OK } }, 1
    },
    {
        2, "call to a Goo function with return_escapes false -> RELEASE",
        "package main\n"
        OWNED_HELPER
        "func f() {\n"
        "    a := makeOwned()\n"
        "    _ = a\n"
        "}\n",
        "f", { { "a", RELEASE_OK } }, 1
    },
    {
        3, "a composite literal is a fresh allocation -> RELEASE",
        "package main\n"
        "type T struct { x int }\n"
        "func f() {\n"
        "    p := &T{x: 1}\n"
        "    _ = p\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },

    // ---------------- CONDITION 1: escapes ----------------
    {
        4, "returned -> refuse, ESCAPES",
        "package main\n"
        "func f() *int {\n"
        "    a := new(int)\n"
        "    return a\n"
        "}\n",
        "f", { { "a", RELEASE_NO_ESCAPES } }, 1
    },
    {
        5, "stored to a global -> refuse, ESCAPES",
        "package main\n"
        "var g *int\n"
        "func f() {\n"
        "    a := new(int)\n"
        "    g = a\n"
        "}\n",
        "f", { { "a", RELEASE_NO_ESCAPES } }, 1
    },

    // ---------------- CONDITION 2: not owned ----------------
    //
    // THE ROW THAT MATTERS MOST. `b` does not outlive f, so condition 1 passes
    // and local_escape alone would say "release". borrowView returns `s[1:]`,
    // a view into the CALLER's buffer, so a release frees the caller's string.
    {
        6, "bound to a callee that returns a VIEW of its arg -> refuse, NOT_OWNED",
        "package main\n"
        BORROW_HELPER
        "func f(s string) {\n"
        "    b := borrowView(s)\n"
        "    _ = b\n"
        "}\n",
        "f", { { "b", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        7, "bound to a slice expression directly -> refuse, NOT_OWNED",
        "package main\n"
        "func f(s string) {\n"
        "    c := s[1:]\n"
        "    _ = c\n"
        "}\n",
        "f", { { "c", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        8, "an ALIAS of another local -> refuse, NOT_OWNED (one owner only)",
        "package main\n"
        "func f() {\n"
        "    a := new(int)\n"
        "    d := a\n"
        "    _ = d\n"
        "}\n",
        // `a` still releases: it is the owner. `d` must not, or the buffer is
        // freed twice.
        "f", { { "a", RELEASE_OK }, { "d", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        9, "bound to an INDEX read -> refuse, NOT_OWNED (aliases the container)",
        "package main\n"
        "func f(xs []*int) {\n"
        "    e := xs[0]\n"
        "    _ = e\n"
        "}\n",
        "f", { { "e", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        10, "bound to a SELECTOR -> refuse, NOT_OWNED (a field of something else)",
        "package main\n"
        "type T struct { p *int }\n"
        "func f(t *T) {\n"
        "    q := t.p\n"
        "    _ = q\n"
        "}\n",
        "f", { { "q", RELEASE_NO_NOT_OWNED } }, 1
    },

    // ---------------- CONDITION 3: arena-routed ----------------
    //
    // An arena pointer has NO object header, so goo_release would compute
    // `ptr - GOO_OBJ_HEADER_SIZE` on an interior pointer and free() it.
    // local_escape's boundary is the FUNCTION, so `z` reads as non-escaping and
    // nothing else refuses it.
    {
        11, "declared inside `arena { }` -> refuse, ARENA",
        "package main\n"
        "func f() {\n"
        "    arena {\n"
        "        z := new(int)\n"
        "        _ = z\n"
        "    }\n"
        "}\n",
        "f", { { "z", RELEASE_NO_ARENA } }, 1
    },

    // ---------------- CONDITION 6: the loop-carried store ----------------
    //
    // THESE TWO ROWS USED TO EXPECT RELEASE_NO_LOOP_SCOPE, and the change is the
    // point of the increment rather than an accommodation to it. Condition 4's
    // loop half refused every local declared in a loop, because the only
    // placement on offer was function exit, where a release frees one of N.
    // Codegen now releases at ITERATION end, so the refusal has to answer the
    // real question instead: does the value outlive its iteration?
    //
    // WHY THIS PAIR OF ROWS MATTERS MORE THAN ITS PREDECESSOR. The measurement
    // that motivated condition 6 recorded that the HAZARD and the CONTROL were
    // INDISTINGUISHABLE -- both read RELEASE_NO_LOOP_SCOPE, so the old table
    // could not have told a correct relaxation from a memory-corrupting one.
    // Rows 12a and 12b below are that pair, and they now disagree.
    {
        12, "declared inside a loop, nothing retains it -> RELEASE; outer too",
        "package main\n"
        "func f(n int) {\n"
        "    outer := new(int)\n"
        "    for i := 0; i < n; i++ {\n"
        "        inner := new(int)\n"
        "        _ = inner\n"
        "    }\n"
        "    _ = outer\n"
        "}\n",
        "f", { { "outer", RELEASE_OK }, { "inner", RELEASE_OK } }, 2
    },
    {
        13, "the daemon's shape: err bound inside the loop -> RELEASE per iteration",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for i := 0; i < n; i++ {\n"
        "        err := makeOwned()\n"
        "        _ = err\n"
        "    }\n"
        "}\n",
        "f", { { "err", RELEASE_OK } }, 1
    },
    {
        // THE HAZARD. `last` is declared OUTSIDE the loop, so it still points at
        // the buffer after the iteration that produced it ends. Releasing `s`
        // per iteration leaves `last` dangling, and the read after the loop is
        // an invalid read -- NOT a double free, because `last` is refused
        // separately as REBOUND.
        //
        // Condition 1 does not catch this and cannot: local_escape's boundary is
        // the FUNCTION, `last` never leaves the function, so `s` genuinely does
        // not escape it. The answer is correct and useless at this granularity.
        40, "loop-carried store into an OUTER local -> refuse, BLOCK_ESCAPE",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    last := makeOwned()\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        last = s\n"
        "    }\n"
        "    _ = last\n"
        "}\n",
        "f", { { "s", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },
    {
        // THE CONTROL for row 14, differing ONLY in where the target is
        // declared. `t` dies with the same iteration `s` does, so `s` may go.
        // If this row and row 14 ever agree again, condition 6 has stopped
        // discriminating and the measurement it was built from has regressed.
        41, "store into a local of the SAME iteration -> still RELEASE",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        t := s\n"
        "        _ = t\n"
        "    }\n"
        "}\n",
        "f", { { "s", RELEASE_OK } }, 1
    },
    {
        // A FIELD STORE, AND IT IS A LAYERING ROW, NOT A CONDITION 6 ROW.
        //
        // It was WRITTEN expecting BLOCK_ESCAPE and it measured NO_ESCAPES:
        // a store into a struct field makes `s` escape the whole function, so
        // condition 1 refuses it first and condition 6 is never consulted. The
        // expectation is corrected rather than the code, because condition 1 is
        // the better answer -- it holds at every granularity.
        //
        // CONDITION 6 IS STILL THE BACKSTOP HERE, and that was checked by
        // MUTATION rather than assumed: moving the condition 6 test above
        // condition 1 turns this row's verdict into BLOCK_ESCAPE. The same
        // check was run for `acc = append(acc, s)`, whose safety today rests
        // entirely on append's elements being marked retaining.
        42, "loop-carried store into a FIELD -> condition 1 refuses it FIRST",
        "package main\n"
        "type Box struct { p *int }\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    b := Box{}\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        b.p = s\n"
        "    }\n"
        "    _ = b\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // THE LOOP HEADER, which is NOT iteration-scoped however it looks. `p`
        // is bound ONCE for the whole loop and read by every following
        // iteration's condition, so an iteration-end release frees it under the
        // test about to run. Kept at LOOP_SCOPE, the cause whose reach narrowed.
        43, "a pointer declared in the loop HEADER -> refuse, LOOP_SCOPE",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for p := makeOwned(); n > 0; n = n - 1 {\n"
        "        _ = p\n"
        "    }\n"
        "}\n",
        "f", { { "p", RELEASE_NO_LOOP_SCOPE } }, 1
    },
    {
        // A SWITCH IS A BREAK SCOPE, and this row exists because it was a live
        // use-after-free found in review of the first version of condition 6.
        //
        // codegen raises cfctx.loop_depth for a `switch` as well as a `for`,
        // because both are things a `break` leaves. This walk raised its own
        // counter only for a `for`. So `s` and `keep` read as the SAME depth,
        // condition 6 did not mark the store between them, and the switch's
        // `break` released `s` while `keep` still pointed at the buffer.
        //
        // The two counters must track each other exactly. If cfctx gains a
        // scope kind, this walk must gain it too, and this row is what notices.
        45, "a switch-case local stored into a LOOP-BODY local -> refuse, BLOCK_ESCAPE",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for i := 0; i < n; i++ {\n"
        "        keep := makeOwned()\n"
        "        switch i {\n"
        "        case 0:\n"
        "            s := makeOwned()\n"
        "            keep = s\n"
        "        }\n"
        "        _ = keep\n"
        "    }\n"
        "}\n",
        "f", { { "s", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },
    {
        // THE MULTI-ASSIGN COUNT MISMATCH. `x, keep = pass(s)` hands the ONE
        // value to the FIRST target and NULL to the rest, so a per-pair scan
        // compares the call with x's depth and never with keep's.
        //
        // `pass` returns a value derived from its argument, so condition 1
        // ALSO refuses `s` here -- this row would pass without condition 6 at
        // all. It is kept because it pins that the ONE value reaches EVERY
        // target: local_escape unions a multi-assign's value taint into each
        // target, so `keep` holds `s` and condition 6 would refuse it too.
        47, "multi-assign, one call feeding two targets -> refuse `s`",
        "package main\n"
        "func pass(a *int) (int, *int) {\n"
        "    return 1, a\n"
        "}\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    keep := makeOwned()\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        inner := 0\n"
        "        inner, keep = pass(s)\n"
        "        _ = inner\n"
        "    }\n"
        "    _ = keep\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // THE TWO-VALUE MULTI-ASSIGN REBIND, and this row is a PRECONDITION for
        // work that lives in another module.
        //
        // `a, b = mk(), mk()` must reach RELEASE_OK, because codegen's
        // multi-assign arm hangs a release-before-store on exactly this verdict
        // (multi_assign_codegen.c, pass 2). Until 2026-08-02 that call did not
        // exist and `a, b = x, y` leaked both previous values -- measured at
        // 44,999 bytes in 2,000 blocks on examples/arc_multi_assign_probe.goo,
        // which is what release-OFF leaks.
        //
        // WHAT THIS ROW GUARDS is the half the probe cannot diagnose. If a
        // future condition starts refusing this shape, the probe goes red with
        // "expected 1501 blocks reclaimed, got N" and says nothing about WHY.
        // This row names the module and the verdict.
        //
        // Row 47 above is the OTHER multi-assign shape -- one call feeding two
        // targets, which condition 6 refuses. Both are needed: that one pins a
        // refusal, this one pins an acceptance, and a suite with only refusals
        // is satisfied by a rule that refuses everything.
        48, "two-value multi-assign rebind -> release both targets",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    a := makeOwned()\n"
        "    b := makeOwned()\n"
        "    for i := 0; i < n; i++ {\n"
        "        a, b = makeOwned(), makeOwned()\n"
        "    }\n"
        "    _ = a\n"
        "    _ = b\n"
        "}\n",
        "f", { { "a", RELEASE_OK }, { "b", RELEASE_OK } }, 2
    },
    {
        // A GOTO MAKES THE WHOLE FUNCTION UNREADABLE, and that is load-bearing
        // rather than incidental. The `goto` arm in codegen releases the
        // current scope's locals before it branches, which would be wrong for a
        // BACKWARD goto inside one iteration -- it would free a local the label
        // still reads.
        //
        // That is unreachable only because this walk has no arm for a label or
        // a goto, so both fall to `default:` and refuse every local here. If
        // this walk ever learns labels, the codegen arm needs a real fix and
        // this row is the tripwire that says so.
        46, "a function containing a goto -> every local refuses, UNKNOWN",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        seen := 0\n"
        "    again:\n"
        "        if seen == 0 {\n"
        "            seen = 1\n"
        "            goto again\n"
        "        }\n"
        "        _ = s\n"
        "    }\n"
        "}\n",
        "f", { { "s", RELEASE_NO_UNKNOWN } }, 1
    },
    {
        // NESTED LOOPS. `s` belongs to the INNER iteration and `outer_local` to
        // the outer one, which is longer. A depth comparison is what separates
        // them -- a boolean "is it in a loop" cannot.
        44, "inner-loop local stored into an OUTER-loop local -> refuse, BLOCK_ESCAPE",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for i := 0; i < n; i++ {\n"
        "        keep := makeOwned()\n"
        "        for j := 0; j < n; j++ {\n"
        "            s := makeOwned()\n"
        "            keep = s\n"
        "        }\n"
        "        _ = keep\n"
        "    }\n"
        "}\n",
        "f", { { "s", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },

    {
        // CONDITION 4, the re-assignment half, and it is a SOUNDNESS row rather
        // than a precision one. The DECLARATION site is a clean allocation, so
        // condition 2 reads `a` as owned. The later `a = t.p` leaves it holding a
        // field of someone else's struct, and a release at exit would free that.
        // Only counting bindings catches this.
        //
        // Added because scripts/release_decision_teeth.sh reported this condition
        // UNGUARDED: deleting it from decide() left all 15 original rows green.
        // CAUSE CHANGED WITH THE REBOUND RELAXATION, and this row is the reason
        // the change is safe. `t.p` is a selector, so condition 2' finds a
        // BORROWED value in the slot and refuses on that -- a stricter and more
        // specific answer than "it was rebound". If condition 2' were ever
        // dropped, this row is what goes RELEASE_OK and frees `t`'s field.
        16, "declared owned, then RE-ASSIGNED to a borrowed value -> refuse, NOT_OWNED",
        "package main\n"
        "type T struct { p *int }\n"
        "func f(t *T) {\n"
        "    a := new(int)\n"
        "    a = t.p\n"
        "    _ = a\n"
        "}\n",
        "f", { { "a", RELEASE_NO_NOT_OWNED } }, 1
    },

    // ---------------- conservative defaults ----------------
    {
        14, "a scalar literal owns nothing to release -> refuse, NOT_OWNED",
        "package main\n"
        "func f() {\n"
        "    k := 1\n"
        "    _ = k\n"
        "}\n",
        "f", { { "k", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        15, "an UNRESOLVED callee -> refuse (conservative), NOT_OWNED",
        "package main\n"
        "func f() {\n"
        "    u := unknownExternal()\n"
        "    _ = u\n"
        "}\n",
        "f", { { "u", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // THE CLIFF, LIFTED. This row used to assert RELEASE_NO_UNKNOWN: the walk
        // did not read `switch`, `type switch`, `select` or `if let`, so ANY
        // function containing one was refused entirely and `a` -- an obvious
        // candidate at function scope -- went with it.
        //
        // The four arms now read those statements, so this row asserts the
        // OPPOSITE verdict, and that flip IS the feature. The row is kept rather
        // than deleted because it is the record of what the limit was and of the
        // exact shape that measured it.
        //
        // RELEASE_NO_UNKNOWN IS STILL REACHABLE, and row 34 is what keeps it so.
        // Without a row holding that verdict, release_decision_teeth.sh would
        // report the unreadable condition as unguarded -- which is precisely why
        // this row was added in the first place.
        17, "a function containing a SWITCH is now READ -> RELEASE",
        "package main\n"
        "func f(n int) {\n"
        "    a := new(int)\n"
        "    switch n {\n"
        "    case 1:\n"
        "        _ = a\n"
        "    }\n"
        "}\n",
        "f", { { "a", RELEASE_OK } }, 1
    },

    // ---------------- SELF-APPEND, and the double-free it must not cause -----
    //
    // `L = append(L, x)` does not REBIND L to a different object. It GROWS L's
    // object: append writes into the buffer or reallocs it, and goo_realloc frees
    // the old base itself. One local, one live buffer, ownership never moves.
    //
    // Two changes made this reachable, and NEITHER alone did anything. Measured:
    // before them `xs = append(xs, n)` read RELEASE_NO_ESCAPES; after giving
    // `append` a non-retaining slice argument it read RELEASE_NO_REBOUND; only
    // with the self-append rule as well does it read RELEASE_OK. Building either
    // half alone would have been worth 0%.
    {
        18, "L = append(L, x) is a self-append, not a rebind -> RELEASE",
        "package main\n"
        "var sink int\n"
        "func f(n int) {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, n)\n"
        "    sink = sink + len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // THE DOUBLE-FREE GUARD, and the reason the self-append rule is written
        // as `L = append(L, ...)` and not as "any append".
        //
        // `t := append(s, x)` can leave t.data == s.data, because append reuses
        // the buffer when capacity suffices. Two owners of one buffer is a double
        // free. It is refused because call_result_is_owned finds no summary for
        // `append` and answers false, so this row pins condition 2 carrying the
        // weight rather than the self-append rule being widened.
        19, "t := append(s, x) may SHARE s's buffer -> refuse, NOT_OWNED",
        "package main\n"
        "var sink int\n"
        "func f(s []int, n int) {\n"
        "    t := append(s, n)\n"
        "    sink = sink + len(t)\n"
        "}\n",
        "f", { { "t", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // A CROSS-append is a real rebind: `a` ends up holding b's buffer, so it
        // has two candidate owners and must stay refused. The self-append rule
        // matches arg 0 against the target BY NAME precisely to exclude this.
        20, "a = append(b, x) is a rebind of a to b's buffer -> refuse, REBOUND",
        "package main\n"
        "var sink int\n"
        "func f(n int) {\n"
        "    a := []int{1}\n"
        "    b := []int{2}\n"
        "    a = append(b, n)\n"
        "    sink = sink + len(a) + len(b)\n"
        "}\n",
        // `b` is still its own owner and still releases; only `a` is refused.
        "f", { { "a", RELEASE_NO_NOT_OWNED }, { "b", RELEASE_OK } }, 2
    },
    {
        // A COMPOUND operator is never an append, so it stays a rebind. Without
        // the `plain_assign` guard, `xs += ...` would take the self-append path
        // by accident.
        // NOW RELEASES, and the journey of this row is worth recording. It read
        // RELEASE_NO_REBOUND, because a rebind was refused outright. Both values
        // are FRESH slice literals and nothing holds either one, so releasing at
        // the store is correct and this is a real reclamation the old condition
        // 4 was throwing away.
        //
        // IT WENT THROUGH RELEASE_NO_ALIASED ON THE WAY, and that was a defect in
        // condition 7's first form: `sink = sink + len(xs)` MENTIONS xs, and a
        // scanner that counted every mention called it an alias. len() returns an
        // int and can alias nothing. has_alias now prunes any value that
        // binding_is_owned calls fresh -- a concat here -- which is what makes
        // this row, and the daemon, reclaim at all.
        21, "rebound to a second fresh literal, only read by len -> RELEASE",
        "package main\n"
        "var sink int\n"
        "func f(n int) {\n"
        "    xs := []int{1}\n"
        "    xs = []int{2}\n"
        "    sink = sink + len(xs) + n\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },

    // ---------------- STRING CONCATENATION, condition 2's binary arm ----------
    //
    // `s := a + b` on strings lowers to goo_string_concat (src/runtime/runtime.c
    // :523), which ALWAYS returns fresh goo_alloc memory, or {NULL, 0} when both
    // operands are empty. goo_release is a no-op on NULL. So the local is the one
    // owner and the binding site is an allocation, exactly as `new(T)` is.
    //
    // WITHOUT THIS ARM THE STRING RELEASE IS WORTH NOTHING. AST_BINARY_EXPR fell
    // to the conservative default, so the only owned string bindings left were a
    // Goo call and a non-retaining shim. Concatenation is how ordinary Goo code
    // builds a string, and `.handoff.md` records five plans that shipped-looking
    // work would have been worth 0% without a measurement first.
    {
        22, "s := a + b on strings is a fresh allocation -> RELEASE",
        "package main\n"
        "var sink int\n"
        "func f() {\n"
        "    a := \"abc\"\n"
        "    b := \"def\"\n"
        "    s := a + b\n"
        "    sink = sink + len(s)\n"
        "}\n",
        // `a` and `b` stay refused: a bare literal is immortal (GOO_RC_IMMORTAL),
        // owns no heap object, and falls to the conservative default. Asserting
        // them here proves the arm widened the CONCATENATION and nothing else.
        "f", { { "s", RELEASE_OK },
               { "a", RELEASE_NO_NOT_OWNED },
               { "b", RELEASE_NO_NOT_OWNED } }, 3
    },
    {
        // OWNERSHIP DOES NOT DEPEND ON THE OPERANDS, and that is the whole
        // difference between concatenation and `borrowView` in row 6. borrowView
        // returns `s[1:]`, a VIEW into the caller's buffer. Concatenation COPIES
        // both operands into new memory, so a parameter operand is as safe as a
        // local one and the result aliases neither.
        23, "s := p + \"x\" with a PARAMETER operand still copies -> RELEASE",
        "package main\n"
        "var sink int\n"
        "func f(p string) {\n"
        "    s := p + \"x\"\n"
        "    sink = sink + len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_OK } }, 1
    },
    {
        // CONDITION 4 STILL BITES, and this row is why the concat arm does not
        // need a kill rule of its own. `s += "e"` is a compound assignment, so
        // note_assignment counts a second binding and decide() refuses BEFORE it
        // ever reaches condition 2.
        //
        // Releasing the last value would in fact be correct here, because each
        // concatenation returns new memory. The refusal costs reclamation and is
        // never unsafe, and relaxing condition 4 is a separate change with its
        // own rows. Recorded in the .handoff.md ledger.
        24, "s := a + b then s += \"e\" is a rebind -> refuse, REBOUND",
        "package main\n"
        "var sink int\n"
        "func f() {\n"
        "    a := \"abc\"\n"
        "    s := a + \"d\"\n"
        "    s += \"e\"\n"
        "    sink = sink + len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // AN INTEGER `+` REACHES THE SAME ARM, and this verdict is DELIBERATE.
        //
        // release_decision.c is a pure AST module with no type information, so it
        // cannot tell a string `+` from an integer one. Approving both costs
        // nothing, because the decision is only HALF the guard: codegen_arc_note_
        // local refuses any slot that is not a pointer, a 3-field slice or a
        // 2-field string, and `n`'s slot is a bare i64.
        //
        // Do not "fix" this row by narrowing the arm. The two-layer split is what
        // lets each layer stay simple, and arc-release-probe is what proves the
        // second layer actually refuses.
        // `_ = n` and NOT `sink = sink + n`. Measured: the global store makes `n`
        // ESCAPE, so the row read RELEASE_NO_ESCAPES and would have gone green on
        // condition 1 the moment condition 2 widened -- passing for a cause it was
        // not written to measure. Row 22 avoids this because `len(s)` yields a
        // fresh int and propagates none of s's taint.
        25, "an INTEGER + reaches the same arm -> RELEASE_OK, refused by codegen",
        "package main\n"
        "func f(x int, y int) {\n"
        "    n := x + y\n"
        "    _ = n\n"
        "}\n",
        "f", { { "n", RELEASE_OK } }, 1
    },

    // ---------------- CONDITION 5: declared inside a conditional block -------
    //
    // A SOUNDNESS ARC, not a precision one, and it was a LIVE BUG on main before
    // these rows. Measured on the shape row 26 uses, with `f(false)`:
    //
    //   Use of uninitialised value of size 8
    //      at goo_release (runtime.c:203)      <- the immortal-count read
    //      by f
    //    Uninitialised value was created by a stack allocation at f
    //   ... and again at runtime.c:215, which is the __atomic_fetch_sub -- a
    //   WRITE through the garbage pointer, to an arbitrary address.
    //
    // WHY. codegen_alloc_local_promoted (src/codegen/local_slots.c) sends an
    // ordinary local to codegen_create_entry_alloca, so the SLOT is hoisted to the
    // entry block. The initialising store stays at the declaration site. A local
    // declared inside a branch therefore has a slot on every path and a VALUE only
    // on the taken one, and an LLVM alloca is undef rather than zero.
    // goo_obj_headerless screens only NULL and goo_zerobase, so nothing downstream
    // catches it.
    //
    // The direct run exited 0 -- the garbage happened to be benign that time. Only
    // valgrind saw it. That is why this is a refusal and not a "known limitation".
    //
    // THE FIX THAT WOULD RECOVER THE PRECISION is an entry-block zero store, the
    // shape defer_entry_store_zero already uses for a defer placed in a branch
    // that is never taken (src/codegen/defer_codegen.c). Then an unexecuted
    // declaration leaves NULL and goo_release no-ops. That is the NEXT increment,
    // deliberately not this one.
    {
        26, "declared inside an IF branch -> RELEASE (slot zeroed)",
        "package main\n"
        "var sink int\n"
        "func f(c bool) {\n"
        "    if c {\n"
        "        a := new(int)\n"
        "        sink = sink + 1\n"
        "        _ = a\n"
        "    }\n"
        "}\n",
        "f", { { "a", RELEASE_OK } }, 1
    },
    {
        // The ELSE branch is the same hazard. Written separately because the arm
        // raises the depth around then_stmt and else_stmt independently, so a fix
        // that covered only one would leave this green.
        27, "declared inside an ELSE branch -> RELEASE (slot zeroed)",
        "package main\n"
        "var sink int\n"
        "func f(c bool) {\n"
        "    if c {\n"
        "        sink = sink + 1\n"
        "    } else {\n"
        "        b := new(int)\n"
        "        _ = b\n"
        "    }\n"
        "}\n",
        "f", { { "b", RELEASE_OK } }, 1
    },
    {
        // THE CONTRAST, and it is what keeps condition 5 about the DECLARATION
        // SITE rather than about the presence of an `if` in the function. Mirrors
        // row 12's outer/inner pair for loops. Without this row, a fix that
        // refused every local in any function containing a branch would pass.
        28, "function scope local, with an `if` elsewhere -> RELEASE",
        "package main\n"
        "var sink int\n"
        "func f(c bool) {\n"
        "    outer := new(int)\n"
        "    if c {\n"
        "        sink = sink + 1\n"
        "    }\n"
        "    _ = outer\n"
        "}\n",
        "f", { { "outer", RELEASE_OK } }, 1
    },

    // ---------------- THE SWITCH / SELECT PRECISION CLIFF, now read ----------
    //
    // The walk used to meet `switch`, `type switch`, `select` and `if let` at its
    // `default:` arm and mark the WHOLE function unreadable, so every local in it
    // refused with RELEASE_NO_UNKNOWN. Row 17 pinned that. Ordinary Goo code
    // contains a switch frequently, so it was the widest precision limit left.
    //
    // Reading them is not merely recursion. Each one BINDS, and a missed binding
    // is a use-after-free rather than a lost optimisation. Rows 32 and 33 are the
    // two that carry that weight.
    {
        29, "a local declared inside a SWITCH case body -> RELEASE (slot zeroed)",
        "package main\n"
        "var sink int\n"
        "func f(n int) {\n"
        "    switch n {\n"
        "    case 1:\n"
        "        c := new(int)\n"
        "        sink = sink + 1\n"
        "        _ = c\n"
        "    }\n"
        "}\n",
        "f", { { "c", RELEASE_OK } }, 1
    },
    {
        // A TYPE SWITCH BIND IS A VIEW of the interface's data pointer, so no
        // local owns it. Recorded with a NULL binding value, which condition 2
        // then refuses. Not a limit to lift -- releasing it would free through
        // the interface the caller still holds.
        30, "v := x.(type) binds a VIEW of the operand -> refuse, NOT_OWNED",
        "package main\n"
        "var sink int\n"
        "type Shape interface { Area() int }\n"
        "func f(x Shape) {\n"
        "    switch v := x.(type) {\n"
        "    case Shape:\n"
        "        sink = sink + 1\n"
        "        _ = v\n"
        "    }\n"
        "}\n",
        "f", { { "v", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // AN `if let` BIND IS THE UNWRAPPED NULLABLE, which aliases whatever the
        // nullable held. Same treatment, same cause.
        31, "if let v = opt binds the unwrapped value -> refuse, NOT_OWNED",
        "package main\n"
        "var sink int\n"
        "func f(p ?*int) {\n"
        "    if let v = p {\n"
        "        sink = sink + 1\n"
        "        _ = v\n"
        "    }\n"
        "}\n",
        "f", { { "v", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // SOUNDNESS ROW, and it was a TRIPWIRE until the select arm was fixed.
        //
        // `case a = <-ch:` is SelectCaseNode.is_declare == 0 -- an assignment into
        // an ALREADY-DECLARED outer local. The declaration site is a clean
        // allocation, so condition 2 reads `a` as owned, and only counting the
        // select's rebind catches that `a` ends up holding what the channel
        // delivered.
        //
        // IT ASSERTED RELEASE_NO_ESCAPES UNTIL escape_core's select arm LANDED.
        // That arm walked `sc->comm` -- an EXPRESSION -- with escape_walk_stmt, so
        // it fell to a `default:` that called escape_mark_all and every local in
        // any function containing a select read as escaping. Condition 1 therefore
        // refused first and this rule was unobservable; bypassing condition 1 was
        // the only way to see it. The row was written to FAIL when that was fixed,
        // and it did.
        //
        // Fails now if the AST_SELECT_STMT arm stops reading is_declare == 0.
        32, "case a = <-ch: rebinds an OUTER local -> refuse, REBOUND",
        "package main\n"
        "var sink int\n"
        "func f(ch chan *int) {\n"
        "    a := new(int)\n"
        "    select {\n"
        "    case a = <-ch:\n"
        "        sink = sink + 1\n"
        "    }\n"
        "    _ = a\n"
        "}\n",
        "f", { { "a", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // SOUNDNESS ROW, and the one that fails if the case BODIES are not walked
        // at all. Row 16's shape, moved inside a case: the declaration site is a
        // clean allocation and the later `a = t.p` leaves `a` holding a field of
        // someone else's struct. Refusing the whole function used to cover this
        // by accident; now the walk has to actually see it.
        33, "an assignment INSIDE a case body is still a rebind -> refuse, REBOUND",
        "package main\n"
        "var sink int\n"
        "type T struct { p *int }\n"
        "func f(n int, t *T) {\n"
        "    a := new(int)\n"
        "    switch n {\n"
        "    case 1:\n"
        "        a = t.p\n"
        "    }\n"
        "    sink = sink + 1\n"
        "    _ = a\n"
        "}\n",
        "f", { { "a", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // RELEASE_NO_UNKNOWN MUST STAY REACHABLE, or release_decision_teeth.sh
        // reports the unreadable condition as unguarded once `switch` becomes
        // readable. AST_LABEL_STMT and AST_GOTO_STMT are still unread, and a
        // label WRAPS a statement -- `L: a = t.p` assigns -- so refusing on one
        // is conservative for a real cause and not an arbitrary placeholder.
        34, "a function containing a LABEL is still unreadable -> UNKNOWN",
        "package main\n"
        "var sink int\n"
        "func f(n int) {\n"
        "    a := new(int)\n"
        "    if n > 0 {\n"
        "        goto done\n"
        "    }\n"
        "    sink = sink + 1\n"
        "done:\n"
        "    _ = a\n"
        "}\n",
        "f", { { "a", RELEASE_NO_UNKNOWN } }, 1
    },
    {
        // THE ROW THE NULLABLE-POINTER ARM EXISTS FOR. errors.New is
        // non_retaining = 1, so condition 2 approves. Before the codegen arm
        // this verdict was correct and emitted nothing.
        //
        // The read is errors.Is(e, e), not e.Error(): a method call on a
        // local marks it escaping unconditionally (escape_core.c's
        // call_taint), so e.Error() would read RELEASE_NO_ESCAPES here
        // regardless of the codegen arm. errors.Is is non_retaining = 1, so
        // it does not trip that rule -- which is the only reason it is used
        // here. It does NOT dereference e: goo_error_is (runtime.c) compares
        // err == target on the first loop iteration and returns immediately
        // for identical arguments, without reading err->cause. This row
        // exercises the RELEASE_OK verdict, not a read of freed memory.
        35, "an owned error binding -> RELEASE_OK",
        "package main\n"
        "import \"errors\"\n"
        "func f() int {\n"
        "    e := errors.New(\"boom\")\n"
        "    if errors.Is(e, e) {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", {{"e", RELEASE_OK}}, 1
    },
    {
        // SOUNDNESS. errors.Unwrap returns a pointer INTO its argument, so its
        // row is non_retaining = 0 and condition 2 must refuse. Inert before
        // the nullable-pointer arm; load-bearing after it.
        36, "an unwrapped error is BORROWED -> refused",
        "package main\n"
        "import \"errors\"\n"
        "func f() int {\n"
        "    outer := errors.New(\"boom\")\n"
        "    inner := errors.Unwrap(outer)\n"
        "    if inner == nil {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", {{"inner", RELEASE_NO_NOT_OWNED}}, 1
    },
    {
        // THE ROW THIS CHANGE EXISTS FOR. Two targets, ONE value. Before this,
        // both recorded NULL and condition 2 refused. strconv.Atoi is
        // non_retaining = 1, which is defined over the WHOLE result list, so
        // no result aliases the argument. Its results are an error union, so
        // they are never one object either, and every result is owned. A GOO
        // multi-value call stays refused: see row 76.
        37, "a tuple destructure from a non-retaining shim -> owned",
        "package main\n"
        "import \"strconv\"\n"
        "func f(s string) int {\n"
        "    n, err := strconv.Atoi(s)\n"
        "    if err == nil {\n"
        "        return n\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", {{"err", RELEASE_OK}}, 1
    },
    {
        // SOUNDNESS. A Goo callee whose return_escapes is TRUE returns a value
        // derived from a parameter, so NO target of its destructure is owned.
        38, "a tuple destructure from a borrowing callee -> refused",
        "package main\n"
        "func two(s string) (string, int) {\n"
        "    return s[1:], 1\n"
        "}\n"
        "func f(s string) int {\n"
        "    a, b := two(s)\n"
        "    return len(a) + b\n"
        "}\n",
        "f", {{"a", RELEASE_NO_NOT_OWNED}}, 1
    },
    {
        // UNCHANGED BEHAVIOUR, pinned. Counts MATCH here, so each target keeps
        // its own value and this change must not touch it.
        39, "two targets, two values -> each keeps its own binding",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    a, b := strings.TrimSpace(s), s\n"
        "    return len(a) + len(b)\n"
        "}\n",
        "f", {{"a", RELEASE_OK}, {"b", RELEASE_NO_NOT_OWNED}}, 2
    },

    // ---------------- CONDITIONS 2' AND 7: releasing at the STORE -----------
    //
    // Condition 4 used to refuse every rebound local outright, because a second
    // binding left the first value with no release site. The store IS that site.
    // These four rows are the whole of that relaxation: one that must release,
    // and three that must not, each refused by a DIFFERENT rule.
    {
        // THE WIN, and it is bench/daemon/daemon.goo's `main` verbatim in shape.
        // Measured there: 80,000 bytes per 2,000 requests, the last record of
        // that program's return line.
        //
        // `last` is declared at FUNCTION scope, so condition 6 and the
        // loop-header rule do not reach it -- the only thing that ever refused
        // it was condition 4's rebound half.
        //
        // THE INITIALISER IS A LITERAL ON PURPOSE. `last := ""` is the shape
        // include/runtime.h names as the reason string literals carry a real
        // GOO_RC_IMMORTAL header. Condition 2 would refuse it (a literal is not
        // "owned"), which is exactly why the rebound path asks
        // all_values_release_safe instead. Change that and this row goes red.
        40, "declared to a LITERAL, reassigned to fresh values in a loop -> RELEASE",
        "package main\n"
        "func make1(i int) *int {\n"
        "    return new(int)\n"
        "}\n"
        "func f(n int) {\n"
        "    last := new(int)\n"
        "    for i := 0; i < n; i++ {\n"
        "        last = make1(i)\n"
        "    }\n"
        "    _ = last\n"
        "}\n",
        "f", { { "last", RELEASE_OK } }, 1
    },
    {
        // CONDITION 7, AND NOTHING ELSE PROVIDES IT. `p := last` keeps a second
        // pointer to last's buffer WITHOUT making it outlive f, so local_escape
        // reports nothing and condition 1 passes. Releasing at the next store
        // leaves `p` dangling inside the same function.
        //
        // `p` itself is refused by condition 2 as a plain alias (row 8's rule),
        // which is a different question from this one: that stops `p` freeing
        // the buffer, and condition 7 stops `last` freeing it out from under p.
        41, "another local ALIASES the value -> refuse, ALIASED",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    last := makeOwned()\n"
        "    p := last\n"
        "    for i := 0; i < n; i++ {\n"
        "        last = makeOwned()\n"
        "    }\n"
        "    _ = p\n"
        "}\n",
        "f", { { "last", RELEASE_NO_ALIASED }, { "p", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        // CONDITION 2'. borrowView returns a view of its argument, so one of the
        // values reaching the slot is the CALLER's buffer. The store cannot tell
        // which value it holds on any given pass, so one borrowed value refuses
        // the local outright.
        42, "a BORROWED value reaches the slot -> refuse, NOT_OWNED",
        "package main\n"
        BORROW_HELPER
        "func f(s string, n int) {\n"
        "    last := s + \"x\"\n"
        "    for i := 0; i < n; i++ {\n"
        "        last = borrowView(s)\n"
        "    }\n"
        "    _ = last\n"
        "}\n",
        "f", { { "last", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // CONDITION 1 STILL RUNS FIRST. The relaxation is inside condition 4, so
        // a rebound local that ESCAPES must still refuse for the original
        // reason -- its final value has to survive the return.
        43, "a rebound local that ESCAPES -> refuse, ESCAPES (condition 1 first)",
        "package main\n"
        OWNED_HELPER
        "func f(n int) *int {\n"
        "    last := makeOwned()\n"
        "    for i := 0; i < n; i++ {\n"
        "        last = makeOwned()\n"
        "    }\n"
        "    return last\n"
        "}\n",
        "f", { { "last", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // FINDING C2, review C-1. A composite literal is owned, and has_alias
        // pruned an owned value whole. But `Holder{p: x}` holds x, so the
        // store release on `x = makeOwned()` freed the value h.p still read.
        // A composite is now scanned like any other value.
        73, "a struct literal that holds the local is an ALIAS -> refuse",
        "package main\n"
        OWNED_HELPER
        "type Holder struct{ p *int }\n"
        "func f() int {\n"
        "    x := makeOwned()\n"
        "    h := Holder{p: x}\n"
        "    x = makeOwned()\n"
        "    if *h.p > 0 && *x > 0 {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", { { "x", RELEASE_NO_ALIASED } }, 1
    },
    {
        // FINDING C2, review C-3. A parameter spelled like a top-level
        // function is a func VALUE, and a bare call reaches whatever it holds.
        // makeOwned's summary says nothing about that.
        74, "a bare call through a PARAMETER named like a function -> refuse",
        "package main\n"
        OWNED_HELPER
        "func f(makeOwned func() *int) int {\n"
        "    b := makeOwned()\n"
        "    if *b > 0 {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", { { "b", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The same through a LOCAL func variable that shadows the function.
        75, "a bare call through a LOCAL named like a function -> refuse",
        "package main\n"
        OWNED_HELPER
        "var G *int\n"
        "func f() int {\n"
        "    makeOwned := func() *int { return G }\n"
        "    b := makeOwned()\n"
        "    if *b > 0 {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", { { "b", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // FINDING C2, review C-2. Both results of `two` are ONE object, each
        // fresh on its own. A caller that owned both would release it twice,
        // so `two` is not fresh and neither result is owned. Row 121 is the
        // distinct case, which is.
        76, "a tuple destructure from a Goo callee whose results share -> refuse both",
        "package main\n"
        "func two() (*int, *int) {\n"
        "    b := new(int)\n"
        "    return b, b\n"
        "}\n"
        "func f() int {\n"
        "    x, y := two()\n"
        "    if *x+*y > 0 {\n"
        "        return 1\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", { { "x", RELEASE_NO_NOT_OWNED }, { "y", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        // FINDING C4. `y` is a VIEW of `s` declared in the SAME iteration, so
        // the store `y := s` outlives nothing, and `keep = y` names `y` alone.
        // A test on the names in each right-hand side never connects `keep` to
        // `s`, and `s` was released while `keep` still held it. The value flow
        // does connect them, which is why condition 6 reads local_escape's
        // taint rather than the names. Row 40 is the direct form.
        77, "a loop local reaching an OUTER local through an intermediate -> refuse",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    keep := makeOwned()\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        y := s\n"
        "        keep = y\n"
        "    }\n"
        "    _ = keep\n"
        "}\n",
        "f", { { "s", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },
    {
        // A LOOP-HEADER HOLDER. `p` is recorded at the SAME depth as the body,
        // but it lives across every iteration and the next condition reads
        // it. A depth comparison alone sees two locals of one iteration and
        // releases `s` under `p`.
        78, "a loop local stored into the loop's HEADER local -> refuse",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for p := makeOwned(); *p < n; n = n - 1 {\n"
        "        s := makeOwned()\n"
        "        p = s\n"
        "    }\n"
        "}\n",
        "f", { { "s", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },
    {
        // A HOLDER NAME DECLARED TWICE. The first `keep` lives in an earlier
        // loop, the second at function scope. One record holds both, so the
        // depth of the FIRST declaration made `keep` look as short-lived as
        // `s`, and `s` was released while the second `keep` held it. The
        // holder role must use the SHALLOWEST declaration of the name.
        79, "a holder whose name was first declared inside a loop -> refuse",
        "package main\n"
        OWNED_HELPER
        "func f(n int) {\n"
        "    for i := 0; i < n; i++ {\n"
        "        keep := makeOwned()\n"
        "        _ = keep\n"
        "    }\n"
        "    keep := makeOwned()\n"
        "    for i := 0; i < n; i++ {\n"
        "        s := makeOwned()\n"
        "        keep = s\n"
        "    }\n"
        "    _ = keep\n"
        "}\n",
        "f", { { "s", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },
    {
        // A QIR HANDLE IS NOT ARC MEMORY. qir.Alloc is non_retaining in the
        // shim table, and call_result_is_owned refuses every qir.* result for
        // that reason. returns_fresh must refuse it too, or a Goo wrapper
        // launders the handle into an owned result one call later.
        80, "a Goo function returning qir.Alloc() -> not owned",
        "package main\n"
        "import \"qir\"\n"
        "func mk() qir.Qubit {\n"
        "    return qir.Alloc()\n"
        "}\n"
        "func f() {\n"
        "    q := mk()\n"
        "    qir.H(q)\n"
        "}\n",
        "f", { { "q", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // io.EOF is one immortal object of the runtime, so a release of it does
        // nothing. A read loop returns it on one path and a new error on another,
        // and that new error leaked while io.EOF counted as borrowed.
        162, "a Goo function returning a new error or io.EOF -> released",
        "package main\n"
        "import (\n"
        "    \"errors\"\n"
        "    \"io\"\n"
        ")\n"
        "func mk(n int) error {\n"
        "    if n == 1 {\n"
        "        return errors.New(\"x\")\n"
        "    }\n"
        "    return io.EOF\n"
        "}\n"
        "func f() {\n"
        "    e := mk(1)\n"
        "    _ = e == nil\n"
        "}\n",
        "f", { { "e", RELEASE_OK } }, 1
    },
    {
        // Only the fixed object. An error in a variable has another owner.
        163, "a Goo function returning a new error or a global error -> not owned",
        "package main\n"
        "import \"errors\"\n"
        "var EOF error = errors.New(\"EOF\")\n"
        "func mk(n int) error {\n"
        "    if n == 1 {\n"
        "        return errors.New(\"x\")\n"
        "    }\n"
        "    return EOF\n"
        "}\n"
        "func f() {\n"
        "    e := mk(1)\n"
        "    _ = e == nil\n"
        "}\n",
        "f", { { "e", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // io.EOF is a selector, and so is a field. The variable still owns its error.
        // The field of a parameter would prove nothing: return_escapes refuses it.
        164, "a Goo function returning a new error or a field of a global -> not owned",
        "package main\n"
        "import \"errors\"\n"
        "type box struct { EOF error }\n"
        "var held box\n"
        "func mk(n int) error {\n"
        "    if n == 1 {\n"
        "        return errors.New(\"x\")\n"
        "    }\n"
        "    return held.EOF\n"
        "}\n"
        "func f() {\n"
        "    e := mk(1)\n"
        "    _ = e == nil\n"
        "}\n",
        "f", { { "e", RELEASE_NO_NOT_OWNED } }, 1
    },

    // ---- CONDITION 7 FOR A SELF-APPENDED LOCAL (PR #376 review) ----------
    //
    // Codegen frees the array a self-append replaced, `xs = append(xs, ...)`,
    // when xs reads RELEASE_OK. That free is sound only if no other value
    // still points into the old array. Condition 7 asked that question only
    // for a local bound more than once, and a self-append is not a binding,
    // so every row below read RELEASE_OK for xs and freed a live array. Each
    // row is the unit form of tests/arc_uaf/append_alias_<shape>.goo, where
    // valgrind reports the invalid read.
    {
        81, "u := xs, then xs self-appends -> xs ALIASED",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 7)\n"
        "    u := xs\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = u\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        82, "t := xs[1:], then xs self-appends -> xs ALIASED",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 1)\n"
        "    xs = append(xs, 2)\n"
        "    t := xs[1:]\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = t\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        // THE RANGE TEMPORARY IS NOT A NAMED LOCAL. `range xs` evaluates xs
        // once and iterates that header for the whole loop, so an append in
        // the body that moves xs frees the array the loop still reads. No
        // record's values name xs here: only the range clause does.
        83, "for range xs whose body self-appends xs -> xs ALIASED",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 1)\n"
        "    sum := 0\n"
        "    for _, v := range xs {\n"
        "        xs = append(xs, 10)\n"
        "        sum = sum + v\n"
        "    }\n"
        "    _ = sum\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        84, "xs, ys = append(xs, 6), xs -> xs ALIASED",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 5)\n"
        "    ys := []int{}\n"
        "    xs, ys = append(xs, 6), xs\n"
        "    _ = ys\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        85, "b := Box{s: xs}, then xs self-appends -> xs ALIASED",
        "package main\n"
        "type Box struct { s []int }\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 4)\n"
        "    b := Box{s: xs}\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = b\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        86, "p := &xs[0], then xs self-appends -> xs ALIASED",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 4)\n"
        "    p := &xs[0]\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = p\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        87, "ys := append(xs[:1], 9), then xs self-appends -> xs ALIASED",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 1)\n"
        "    xs = append(xs, 2)\n"
        "    ys := append(xs[:1], 9)\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = ys\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        // The block reuse shape: the freed array of xs is handed to ys's
        // append, so u reads 99 where Go prints 7. ys has no alias and stays
        // RELEASE_OK, which pins that the rule refuses the aliased local only.
        88, "u := xs, one self-append, then a fresh ys -> xs ALIASED, ys OK",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 7)\n"
        "    u := xs\n"
        "    xs = append(xs, 8)\n"
        "    ys := []int{}\n"
        "    ys = append(ys, 99)\n"
        "    _ = u\n"
        "    _ = ys\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED }, { "ys", RELEASE_OK } }, 2
    },
    {
        // THE RANGE RULE IS NOT ONLY FOR APPEND. A store that rebinds the
        // ranged local frees the old value at the store, and the loop still
        // iterates it. Measured before this rule: valgrind reported an invalid
        // read in goo_utf8_decode (tests/arc_uaf/range_rebind_string.goo).
        89, "for range last whose body rebinds last -> last ALIASED",
        "package main\n"
        "func f(s string) {\n"
        "    last := \"\"\n"
        "    last = s + \"a\"\n"
        "    for _, c := range last {\n"
        "        last = last + \"x\"\n"
        "        _ = c\n"
        "    }\n"
        "    _ = last\n"
        "}\n",
        "f", { { "last", RELEASE_NO_ALIASED } }, 1
    },
    {
        // The control for rows 83 and 89: the range is over before the
        // append, so the range temporary is dead and nothing reads the old
        // array. The rule asks about stores INSIDE the loop body only.
        90, "for range xs, self-append AFTER the loop -> xs OK",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 1)\n"
        "    sum := 0\n"
        "    for _, v := range xs {\n"
        "        sum = sum + v\n"
        "    }\n"
        "    xs = append(xs, 3)\n"
        "    _ = sum\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // n is a copy of an int and holds no pointer into the array. The type of the value
        // proves it. An element with a pointer still refuses (row 86 and row 183).
        91, "n := xs[0] of a []int holds nothing -> xs OK",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 1)\n"
        "    n := xs[0]\n"
        "    xs = append(xs, 2)\n"
        "    _ = n\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // ...and the prune that keeps it usable. `n := xs[0] + 1` is a `+`,
        // which condition 2's table calls fresh (a concat copies, an integer
        // holds nothing), so the scan skips it and xs keeps its release.
        92, "n := xs[0] + 1 is a fresh value -> xs OK",
        "package main\n"
        "func f() {\n"
        "    xs := []int{}\n"
        "    xs = append(xs, 1)\n"
        "    n := xs[0] + 1\n"
        "    xs = append(xs, 2)\n"
        "    _ = n\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },

    // ---- CONDITION 8: AN ADDRESS THAT NO RECORD HOLDS (recovery review) ---
    //
    // `&L` lets whoever holds the address write ANY value into L's slot, and
    // no binding of L records it. So conditions 2 and 7, which read L's
    // recorded values and every other record, prove nothing about L. Each row
    // below read RELEASE_OK, and its fixture in tests/arc_uaf/addr_*.goo read
    // freed memory under valgrind: the free released a value somebody else
    // owned.
    {
        93, "set(&xs, other), then xs self-appends -> xs ADDR_TAKEN",
        "package main\n"
        "func set(p *[]int, v []int) {\n"
        "    *p = v\n"
        "}\n"
        "func f() {\n"
        "    other := []int{7, 8}\n"
        "    xs := []int{1, 2}\n"
        "    set(&xs, other)\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = other\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // The EXIT release, no append at all: a live use-after-free on main.
        94, "set(&xs, v) with a parameter v, released at exit -> xs ADDR_TAKEN",
        "package main\n"
        "func set(p *[]int, v []int) {\n"
        "    *p = v\n"
        "}\n"
        "func f(v []int) int {\n"
        "    xs := []int{1, 2}\n"
        "    set(&xs, v)\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // The STORE release of a rebound string: a live use-after-free on main.
        95, "setS(&s, other), then s = s + \"x\" -> s ADDR_TAKEN",
        "package main\n"
        "func setS(p *string, v string) {\n"
        "    *p = v\n"
        "}\n"
        "func f(a string) {\n"
        "    other := a + \"-other\"\n"
        "    s := a + \"-s\"\n"
        "    setS(&s, other)\n"
        "    s = s + \"x\"\n"
        "    _ = other\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // A NAMED holder of the address, bound once. has_alias would see p's
        // value `&xs`, but condition 7 ran only for a rebound or
        // self-appended local, so the exit release freed the caller's v.
        // The verdict is ALIASED: the address IS in a record.
        96, "p := &xs; *p = v, released at exit -> xs ALIASED",
        "package main\n"
        "func f(v []int) int {\n"
        "    xs := []int{1, 2}\n"
        "    p := &xs\n"
        "    *p = v\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        // The control: the same named holder with a self-append already read
        // ALIASED before condition 8, and must still.
        97, "p := &xs, then xs self-appends -> xs ALIASED (unchanged)",
        "package main\n"
        "func f() {\n"
        "    xs := []int{1, 2}\n"
        "    p := &xs\n"
        "    for i := 0; i < 100; i++ {\n"
        "        xs = append(xs, i)\n"
        "    }\n"
        "    _ = p\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        // A METHOD and a FREE FUNCTION share the bare name Keep, and the
        // method comes first. The plan stored both under "Keep", and a
        // lookup took the first entry, so the free function's t read the
        // method's RELEASE_OK and was freed while reg still held it
        // (valgrind: invalid read, tests/arc_uaf/method_plan_collision.goo).
        // Codegen asks for a method as Type__name, so the method's entry was
        // never found for the method itself.
        98, "a free function does not take the release verdicts of a method of the same name",
        "package main\n"
        "type Node struct { s string }\n"
        "var reg []string\n"
        "func (n *Node) Keep() int {\n"
        "    t := n.s + \"!\"\n"
        "    return len(t)\n"
        "}\n"
        "func Keep(s string) {\n"
        "    t := s + \"?\"\n"
        "    reg = append(reg, t)\n"
        "}\n",
        "Keep", { { "t", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // The plan half of row 98. With the method's entry in the plan, a
        // lookup of the free function's t found the METHOD's entry first,
        // where no local is named t, and answered NO_BINDING: the free
        // function's t was never released. Row 98 cannot see that half,
        // because there both bodies name t.
        99, "a free function's local is not looked up in the plan entry of a method of the same name",
        "package main\n"
        "type Node struct { s string }\n"
        "func (n *Node) Keep() int {\n"
        "    u := n.s + \"!\"\n"
        "    return len(u)\n"
        "}\n"
        "func Keep(s string) int {\n"
        "    t := s + \"?\"\n"
        "    return len(t)\n"
        "}\n",
        "Keep", { { "t", RELEASE_OK } }, 1
    },
    {
        // THE ADDRESS OF AN ELEMENT IS AN ADDRESS INTO THE LOCAL. q writes the
        // caller's s into p's slot 0, where no element site records it, and the
        // exit walk of p's elements would free it (CLAUDE.md, open class 2).
        100, "q := &p[0]; *q = PARAMETER -> p ALIASED (a named holder of its address)",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := &p[0]\n"
        "    *q = s\n"
        "    return len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ALIASED } }, 1
    },
    {
        // NO NAMED HOLDER, so condition 8's own reason. set writes the caller's
        // s into p's slot 0 through the element address; nothing in f binds
        // that address, so only &p[0] counting as an address of p refuses it.
        101, "set(&p[0], PARAMETER) -> p ADDR_TAKEN",
        "package main\n"
        "func set(q *string, v string) {\n"
        "    *q = v\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    set(&p[0], s)\n"
        "    return len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // A POINTER-RECEIVER METHOD VALUE TAKES &s IMPLICITLY. m(v) runs
        // `*l = o` on s's slot, so s holds the caller's v at exit, and the exit
        // release would free it (CLAUDE.md, the open method-value class).
        // m is an OWNED binding since fix/method-value-env, and has_alias
        // still counts it: a method value holds its receiver.
        102, "m := s.set; m(PARAMETER) -> s ALIASED (m names an implicit &s)",
        "package main\n"
        "type L []string\n"
        "func (l *L) set(o L) {\n"
        "    *l = o\n"
        "}\n"
        "func f(a string, v L) int {\n"
        "    s := L{a + \"1\", a + \"2\"}\n"
        "    m := s.set\n"
        "    m(v)\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ALIASED } }, 1
    },
    {
        // THE SAME ADDRESS, PASSED RATHER THAN BOUND: no local holds it.
        103, "apply(s.set, PARAMETER) -> s ADDR_TAKEN",
        "package main\n"
        "type L []string\n"
        "func (l *L) set(o L) {\n"
        "    *l = o\n"
        "}\n"
        "func apply(g func(L), v L) {\n"
        "    g(v)\n"
        "}\n"
        "func f(a string, v L) int {\n"
        "    s := L{a + \"1\", a + \"2\"}\n"
        "    apply(s.set, v)\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // CONTROL: a DIRECT call is not a method value. It keeps the verdict
        // it had before (measured 2026-12-11: NO_ESCAPES, for CALLEE_VALUE),
        // so the fix must not read the call's own selector as one.
        104, "s.set(PARAMETER), a direct call -> s NO_ESCAPES, unchanged",
        "package main\n"
        "type L []string\n"
        "func (l *L) set(o L) {\n"
        "    *l = o\n"
        "}\n"
        "func f(a string, v L) int {\n"
        "    s := L{a + \"1\", a + \"2\"}\n"
        "    s.set(v)\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // A make'd slice is fresh and owned: nothing about make's TYPE
        // argument should refuse it (local_escape_test rows 55-57).
        105, "d := make([]float64, n), used locally -> d OK",
        "package main\n"
        "func f(n int) int {\n"
        "    d := make([]float64, n)\n"
        "    d[0] = 1.5\n"
        "    return len(d)\n"
        "}\n",
        "f", { { "d", RELEASE_OK } }, 1
    },
    {
        // make(map) lowers through the map literal's path, so it is owned
        // exactly as a map literal is.
        106, "m := make(map[string]int), used locally -> m OK",
        "package main\n"
        "func f(s string) int {\n"
        "    m := make(map[string]int)\n"
        "    m[\"k\"] = len(s)\n"
        "    return len(m)\n"
        "}\n",
        "f", { { "m", RELEASE_OK } }, 1
    },
    {
        // A CHANNEL IS SHARED BY DESIGN (a goroutine, a select), and nothing
        // here proves its last user, so make(chan) is never owned.
        107, "c := make(chan int, 1) -> c NOT_OWNED",
        "package main\n"
        "func f() int {\n"
        "    c := make(chan int, 1)\n"
        "    c <- 1\n"
        "    return 0\n"
        "}\n",
        "f", { { "c", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // SOUNDNESS: owned is not the same as releasable. A make'd slice
        // stored in a global still escapes.
        108, "d := make([]string, 1); reg = d -> d refused",
        "package main\n"
        "var reg []string\n"
        "func f(s string) int {\n"
        "    d := make([]string, 1)\n"
        "    reg = d\n"
        "    return 0\n"
        "}\n",
        "f", { { "d", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // A METHOD VALUE is a fresh goo_alloc'd environment (composite_codegen.c),
        // owned like a literal. Calling it through the local reads the env and
        // keeps nothing: the thunk loads the receiver out and passes that.
        109, "g := t.get; return g() -> g released (its bound env is a fresh block)",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f() int {\n"
        "    t := T{v: 1}\n"
        "    g := t.get\n"
        "    return g()\n"
        "}\n",
        "f", { { "g", RELEASE_OK } }, 1
    },
    {
        // A value receiver: the env holds a struct COPY, which the thunk loads
        // and passes by value, so the method never sees the env either.
        110, "g := t.val (value receiver); g() -> g released",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f() int {\n"
        "    t := T{v: 1}\n"
        "    g := t.val\n"
        "    return g()\n"
        "}\n",
        "f", { { "g", RELEASE_OK } }, 1
    },
    {
        // SOUNDNESS: the caller calls the returned value after f's exit.
        111, "return g -> g refused",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f() func() int {\n"
        "    t := &T{v: 1}\n"
        "    g := t.get\n"
        "    return g\n"
        "}\n",
        "f", { { "g", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: a deferred call reads the env at exit. Defers run before
        // releases at function scope, but nothing proves that in a loop (row 114).
        112, "defer g() -> g refused",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f() int {\n"
        "    t := T{v: 1}\n"
        "    g := t.get\n"
        "    defer g()\n"
        "    return 0\n"
        "}\n",
        "f", { { "g", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: the goroutine may call g after f returns.
        113, "go g() -> g refused",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f() int {\n"
        "    t := &T{v: 1}\n"
        "    g := t.get\n"
        "    go g()\n"
        "    return 0\n"
        "}\n",
        "f", { { "g", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: g is REBOUND while h still holds its first env. The
        // store release at `g = u.get` would free the env h calls next.
        // (A single-binding `h := g` is safe for the reason a single-binding
        // `q := p` is: both die at exit and only g is released.)
        114, "h := g; g = u.get; h() -> g refused (aliased)",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func f() int {\n"
        "    t := T{v: 1}\n"
        "    u := T{v: 2}\n"
        "    g := t.get\n"
        "    h := g\n"
        "    g = u.get\n"
        "    return h() + g()\n"
        "}\n",
        "f", { { "g", RELEASE_NO_ALIASED } }, 1
    },
    {
        // SOUNDNESS: a loop local is released at ITERATION end, but its deferred
        // call runs at function exit -- after the env is gone.
        115, "for loop: g := t.get; defer g() -> g refused",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f(n int) int {\n"
        "    t := T{v: 1}\n"
        "    for i := 0; i < n; i++ {\n"
        "        g := t.get\n"
        "        defer g()\n"
        "    }\n"
        "    return 0\n"
        "}\n",
        "f", { { "g", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: a global keeps the env.
        116, "reg = g -> g refused",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func (t T) val() int { return t.v }\n"
        "var reg func() int\n"
        "func f() int {\n"
        "    t := &T{v: 1}\n"
        "    g := t.get\n"
        "    reg = g\n"
        "    return 0\n"
        "}\n",
        "f", { { "g", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: a func-typed FIELD read copies a pair whose env belongs
        // to the struct. It is not a method value and must never be owned.
        117, "g := s.cb (a func field) -> g not owned",
        "package main\n"
        "type S struct { cb func() int }\n"
        "func f(s S) int {\n"
        "    g := s.cb\n"
        "    return g()\n"
        "}\n",
        "f", { { "g", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The same field PROMOTED through an embedded struct: the checker
        // rewrites s.cb to s.Inner.cb, so the leaf is a direct member again.
        118, "g := s.cb (promoted func field) -> g not owned",
        "package main\n"
        "type Inner struct { cb func() int }\n"
        "type S struct {\n"
        "    Inner\n"
        "    w int\n"
        "}\n"
        "func f(s S) int {\n"
        "    g := s.cb\n"
        "    return g()\n"
        "}\n",
        "f", { { "g", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // SOUNDNESS: a VALUE-receiver method value copies a slice header, and
        // the copy shares xs's array. Rebinding xs would free the array g
        // still reads. has_alias must count g even though g is owned; before
        // that, only condition 8 (returns_fresh's method-value root) refused
        // xs, a different rule standing in by accident.
        119, "g := xs.n (value receiver); xs = L{...}; g() -> xs ALIASED",
        "package main\n"
        "type L []string\n"
        "func (l L) n() int { return len(l) }\n"
        "func f(a string) int {\n"
        "    xs := L{a + \"1\", a + \"2\"}\n"
        "    g := xs.n\n"
        "    xs = L{a + \"3\"}\n"
        "    return g() + len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        // The pointer form: g's env holds the first *T. C2's rule (a method
        // value on a pointer marks its base) refuses p as escaping.
        120, "p := &T{}; g := p.get; p = &T{}; g() -> p refused",
        "package main\n"
        "type T struct { v int }\n"
        "func (t *T) get() int { return t.v }\n"
        "func f() int {\n"
        "    p := &T{v: 1}\n"
        "    g := p.get\n"
        "    p = &T{v: 2}\n"
        "    return g() + p.v\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ESCAPES } }, 1
    },
    {
        121, "h, o := pair() with distinct fresh results -> both released",
        // The MNIST trainer's forward pass: two make'd slices per call, freed
        // by neither side before this row.
        "package main\n"
        "func pair() ([]float64, []float64) {\n"
        "    h := make([]float64, 3)\n"
        "    o := make([]float64, 2)\n"
        "    return h, o\n"
        "}\n"
        "func f() int {\n"
        "    h, o := pair()\n"
        "    return len(h) + len(o)\n"
        "}\n",
        "f", { { "h", RELEASE_OK }, { "o", RELEASE_OK } }, 2
    },
    {
        122, "a, b := same() where both results are one box -> both refused",
        "package main\n"
        "type Box struct{ v int }\n"
        "func same() (*Box, *Box) {\n"
        "    b := &Box{v: 1}\n"
        "    return b, b\n"
        "}\n"
        "func f() int {\n"
        "    a, b := same()\n"
        "    return a.v + b.v\n"
        "}\n",
        "f", { { "a", RELEASE_NO_NOT_OWNED }, { "b", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        123, "x, y := m.pair() through a local receiver -> refused",
        // call_result_is_owned refuses a selector call through a local: the
        // method has no bare-call summary to prove it.
        "package main\n"
        "type M struct{}\n"
        "func (m *M) pair() ([]int, []int) {\n"
        "    a := make([]int, 1)\n"
        "    b := make([]int, 1)\n"
        "    return a, b\n"
        "}\n"
        "func f() int {\n"
        "    m := &M{}\n"
        "    x, y := m.pair()\n"
        "    return len(x) + len(y)\n"
        "}\n",
        "f", { { "x", RELEASE_NO_NOT_OWNED }, { "y", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        124, "x, y := pair(); x = y -> only y released",
        // After the rebind x and y are one array. A plain assignment hands x no
        // provable value, so x is not owned and y's array is freed once, by y;
        // x's first array leaks, which is the safe side. Row 125 is the escape.
        "package main\n"
        "func pair() ([]int, []int) {\n"
        "    a := make([]int, 1)\n"
        "    b := make([]int, 1)\n"
        "    return a, b\n"
        "}\n"
        "func f() int {\n"
        "    x, y := pair()\n"
        "    x = y\n"
        "    return len(x) + len(y)\n"
        "}\n",
        "f", { { "x", RELEASE_NO_NOT_OWNED }, { "y", RELEASE_OK } }, 2
    },
    {
        125, "x, y := pair(); x = y; G = x -> y escapes through x",
        "package main\n"
        "var G []int\n"
        "func pair() ([]int, []int) {\n"
        "    a := make([]int, 1)\n"
        "    b := make([]int, 1)\n"
        "    return a, b\n"
        "}\n"
        "func f() int {\n"
        "    x, y := pair()\n"
        "    x = y\n"
        "    G = x\n"
        "    return len(x) + len(y)\n"
        "}\n",
        "f", { { "x", RELEASE_NO_ESCAPES }, { "y", RELEASE_NO_ESCAPES } }, 2
    },

    // ---------------- []byte(s): a conversion COPIES ----------------
    {
        126, "b := []byte(s) of a parameter -> RELEASE, the conversion copies",
        // goo_bytes_from_string allocates and memcpy's, so b owns its array
        // and aliases nothing, even when s is borrowed from the caller. Before
        // this row the conversion read NOT_OWNED and every []byte(s) leaked.
        "package main\n"
        "func f(s string) int {\n"
        "    b := []byte(s)\n"
        "    return len(b)\n"
        "}\n",
        "f", { { "b", RELEASE_OK } }, 1
    },
    {
        127, "b := []byte(s); return b -> refuse, ESCAPES",
        "package main\n"
        "func f(s string) []byte {\n"
        "    b := []byte(s)\n"
        "    return b\n"
        "}\n",
        "f", { { "b", RELEASE_NO_ESCAPES } }, 1
    },
    {
        128, "b := []byte(s); c := b -> one owner, never two",
        // b's single exit release frees the array once; c is an alias and is
        // never released. Condition 7 (ALIASED) asks only of a rebound local.
        "package main\n"
        "func f(s string) int {\n"
        "    b := []byte(s)\n"
        "    c := b\n"
        "    return len(b) + len(c)\n"
        "}\n",
        "f", { { "b", RELEASE_OK }, { "c", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        130, "c := b; b = []byte(s) -> refuse, ALIASED: the store would free c's array",
        // The use-after-free this rule exists for: releasing at the rebind
        // frees the first array while c still reads it.
        "package main\n"
        "func f(s string) int {\n"
        "    b := []byte(s)\n"
        "    c := b\n"
        "    b = []byte(s + s)\n"
        "    return len(b) + len(c)\n"
        "}\n",
        "f", { { "b", RELEASE_NO_ALIASED }, { "c", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        129, "b = []byte(s) rebinds an owned slot -> RELEASE at the store",
        "package main\n"
        "func f(s string) int {\n"
        "    b := []byte(s)\n"
        "    b = []byte(s + s)\n"
        "    return len(b)\n"
        "}\n",
        "f", { { "b", RELEASE_OK } }, 1
    },
    {
        131, "x := keep(s), keep returns its []byte(s) -> RELEASE, the caller owns the copy",
        "package main\n"
        "func keep(s string) []byte {\n"
        "    b := []byte(s)\n"
        "    return b\n"
        "}\n"
        "func f(s string) int {\n"
        "    x := keep(s)\n"
        "    return len(x)\n"
        "}\n",
        "f", { { "x", RELEASE_OK } }, 1
    },
    {
        132, "x := conv(s), conv is `return []byte(s)` -> RELEASE",
        "package main\n"
        "func conv(s string) []byte {\n"
        "    return []byte(s)\n"
        "}\n"
        "func f(s string) int {\n"
        "    x := conv(s)\n"
        "    return len(x)\n"
        "}\n",
        "f", { { "x", RELEASE_OK } }, 1
    },
    // ---------------- `go`: the goroutine holds its own reference ----------------
    {
        // THE SHAPE OF #597. fill keeps nothing, codegen retains m for each
        // goroutine, so f's own reference is f's to release.
        133, "go fill(m), fill keeps nothing -> RELEASE",
        "package main\n"
        "func fill(m []int, k int) { m[k] = 1 }\n"
        "func f(n int) int {\n"
        "    m := make([]int, n)\n"
        "    go fill(m, 0)\n"
        "    go fill(m, 1)\n"
        "    return n\n"
        "}\n",
        "f", { { "m", RELEASE_OK } }, 1
    },
    {
        // SOUNDNESS: keep stores its parameter, and the goroutine's reference
        // ends when keep returns.
        134, "go keep(m), keep stores its parameter in a global -> refused",
        "package main\n"
        "var g []int\n"
        "func keep(m []int) { g = m }\n"
        "func f(n int) int {\n"
        "    m := make([]int, n)\n"
        "    go keep(m)\n"
        "    return n\n"
        "}\n",
        "f", { { "m", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: the goroutine's reference does not count for the caller.
        135, "go fill(m); return m -> refused",
        "package main\n"
        "func fill(m []int, k int) { m[k] = 1 }\n"
        "func f(n int) []int {\n"
        "    m := make([]int, n)\n"
        "    go fill(m, 0)\n"
        "    return m\n"
        "}\n",
        "f", { { "m", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // SOUNDNESS: codegen retains what m's slot holds AT the go statement.
        // A rebound m no longer holds the array v views, so the store release
        // would free it under the goroutine. Condition 7 must still run.
        136, "v := m[1:]; m = make(...); go fill(v) -> m refused (aliased)",
        "package main\n"
        "func fill(m []int, k int) { m[k] = 1 }\n"
        "func f(n int) int {\n"
        "    m := make([]int, n)\n"
        "    v := m[1:]\n"
        "    m = make([]int, n)\n"
        "    go fill(v, 0)\n"
        "    return len(m)\n"
        "}\n",
        "f", { { "m", RELEASE_NO_ALIASED }, { "v", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        // SOUNDNESS: v outlives the iteration that made m, so a later go call
        // cannot reach m's slot to retain it. Condition 6.
        137, "loop: go fill(v); m := make(...); v = m -> m refused",
        "package main\n"
        "func fill(m []int, k int) { m[k] = 1 }\n"
        "func f(n int) int {\n"
        "    v := []int{0}\n"
        "    for i := 0; i < n; i++ {\n"
        "        go fill(v, 0)\n"
        "        m := make([]int, n)\n"
        "        v = m\n"
        "    }\n"
        "    return n\n"
        "}\n",
        "f", { { "m", RELEASE_NO_BLOCK_ESCAPE } }, 1
    },
    {
        // SOUNDNESS, the same shape made with goto: no loop raises a depth, so
        // condition 6 is silent. The walk must refuse the whole function.
        138, "goto back over go fill(v); m := make(...); v = m -> refused",
        "package main\n"
        "func fill(m []int, k int) { m[k] = 1 }\n"
        "func f(n int) int {\n"
        "    v := []int{0}\n"
        "    i := 0\n"
        "again:\n"
        "    if i > 0 {\n"
        "        go fill(v, 0)\n"
        "        return n\n"
        "    }\n"
        "    m := make([]int, n)\n"
        "    v = m\n"
        "    i++\n"
        "    goto again\n"
        "}\n",
        "f", { { "m", RELEASE_NO_UNKNOWN } }, 1
    },
    // An argument that WRITES to a local which an earlier argument holds. Codegen
    // reads the slot after the last argument, so the retain would miss the object
    // that the goroutine got. Both writes are refused by an escape today. These
    // rows fail if a more precise mark permits one of them.
    {
        139, "go show(s, bad() catch e { s = ... }) -> s refused",
        "package main\n"
        "func show(s string, k int) int { return len(s) + k }\n"
        "func bad(n int) !int { return n }\n"
        "func f(a string) int {\n"
        "    s := a + \"1\"\n"
        "    go show(s, bad(1) catch e {\n"
        "        s = a + \"2\"\n"
        "        7\n"
        "    })\n"
        "    return 0\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ESCAPES } }, 1
    },
    {
        140, "go show(s, func() int { s = ... }()) -> s refused",
        "package main\n"
        "func show(s string, k int) int { return len(s) + k }\n"
        "func f(a string) int {\n"
        "    s := a + \"1\"\n"
        "    go show(s, func() int {\n"
        "        s = a + \"2\"\n"
        "        return 8\n"
        "    }())\n"
        "    return 0\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // The plan knows a local by its name, and the FIRST declaration is
        // outside. The rebind in the block releases an object with no header.
        141, "declared outside, and again inside `arena { }` -> refuse, ARENA",
        "package main\n"
        "func f() {\n"
        "    z := new(int)\n"
        "    println(*z)\n"
        "    arena {\n"
        "        z := new(int)\n"
        "        z = new(int)\n"
        "        println(*z)\n"
        "    }\n"
        "}\n",
        "f", { { "z", RELEASE_NO_ARENA } }, 1
    },
    {
        // The direct call of row 80. The table says that qir.Alloc keeps no
        // argument, and that proves nothing here: a qubit handle has no header.
        161, "q := qir.Alloc() -> not owned",
        "package main\n"
        "import \"qir\"\n"
        "func f() {\n"
        "    q := qir.Alloc()\n"
        "    qir.H(q)\n"
        "}\n",
        "f", { { "q", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // A FIELD OF A STRUCT VALUE is part of the variable's own slot, so its
        // address is an address of the variable: the callee puts the CALLER's v
        // into s.
        142, "s := T{f: d}; slot(&s.f, PARAMETER) -> s ADDR_TAKEN",
        "package main\n"
        "type in struct { n int }\n"
        "type T struct {\n"
        "    f []int\n"
        "    i in\n"
        "    q *in\n"
        "}\n"
        "func slot(p *[]int, v []int) { *p = v }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func f(v []int) int {\n"
        "    d := []int{1, 2}\n"
        "    s := T{f: d}\n"
        "    slot(&s.f, v)\n"
        "    return len(s.f)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // The same with a field inside a field.
        143, "s := T{}; put(&s.i.n, 3) -> s ADDR_TAKEN",
        "package main\n"
        "type in struct { n int }\n"
        "type T struct {\n"
        "    f []int\n"
        "    i in\n"
        "    q *in\n"
        "}\n"
        "func slot(p *[]int, v []int) { *p = v }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func f() int {\n"
        "    s := T{}\n"
        "    put(&s.i.n, 3)\n"
        "    return s.i.n\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // CONTROL: `&p.f` through a POINTER local points into the object, and
        // not into the slot of p. A write through it cannot change which object
        // p owns, so p keeps its release. A rule that counts it leaks each object
        // of `for { p := &T{}; read(&p.n) }`.
        144, "p := &T{}; put(&p.i.n, 3) -> p OK",
        "package main\n"
        "type in struct { n int }\n"
        "type T struct {\n"
        "    f []int\n"
        "    i in\n"
        "    q *in\n"
        "}\n"
        "func slot(p *[]int, v []int) { *p = v }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func f() int {\n"
        "    p := &T{}\n"
        "    put(&p.i.n, 3)\n"
        "    return p.i.n\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },
    {
        // CONTROL: a pointer FIELD ends the chain in the same way: the address
        // is in the object that s.q points to.
        145, "s := T{q: b}; put(&s.q.n, 3) -> s OK",
        "package main\n"
        "type in struct { n int }\n"
        "type T struct {\n"
        "    f []int\n"
        "    i in\n"
        "    q *in\n"
        "}\n"
        "func slot(p *[]int, v []int) { *p = v }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func f(b *in) int {\n"
        "    s := T{q: b}\n"
        "    put(&s.q.n, 3)\n"
        "    return s.q.n\n"
        "}\n",
        "f", { { "s", RELEASE_OK } }, 1
    },
    {
        // An INDEX in the chain keeps its answer, also when a pointer follows:
        // the slice can own its elements, and the address is in one of them.
        146, "xs := []*T{&T{}}; put(&xs[0].n, 3) -> xs ADDR_TAKEN",
        "package main\n"
        "type T struct { n int }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func f() int {\n"
        "    xs := []*T{&T{}}\n"
        "    put(&xs[0].n, 3)\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // NO COST FOR A CONSTRUCTOR. The field address of s says nothing about p,
        // and the caller still owns the object that p names.
        147, "p, s := mk(), and mk takes &s.n of its struct result -> p OK",
        "package main\n"
        "type T struct { n int }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func mk() (*T, T) {\n"
        "    p := &T{}\n"
        "    s := T{}\n"
        "    put(&s.n, 3)\n"
        "    return p, s\n"
        "}\n"
        "func f() int {\n"
        "    p, s := mk()\n"
        "    return p.n + s.n\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },
    {
        // The result of mk is still a fresh value, so it is not an alias of its
        // argument, and the rebound string keeps its releases.
        148, "h := mk(s), mk takes &r.n of its struct result; s rebound -> s OK",
        "package main\n"
        "type T struct { n int }\n"
        "func put(p *int, v int) { *p = v }\n"
        "func mk(x string) T {\n"
        "    r := T{}\n"
        "    put(&r.n, len(x))\n"
        "    return r\n"
        "}\n"
        "func f(a string) int {\n"
        "    s := a + \"1\"\n"
        "    h := mk(s)\n"
        "    s = a + \"2\"\n"
        "    return h.n + len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_OK } }, 1
    },
    {
        // KNOWN LIMIT, a safe leak. Both variables named s share one record, so the
        // field address of the first one refuses the second one too.
        149, "read(&s.n) of a struct s, and s := &T{} in another block -> s refused",
        "package main\n"
        "type T struct { n int }\n"
        "func read(p *int) int { return *p }\n"
        "func f() int {\n"
        "    t := 0\n"
        "    {\n"
        "        s := T{n: 1}\n"
        "        t = t + read(&s.n)\n"
        "    }\n"
        "    {\n"
        "        s := &T{n: 2}\n"
        "        t = t + s.n\n"
        "    }\n"
        "    return t\n"
        "}\n",
        "f", { { "s", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // A DECLARATION WITH NO VALUE HOLDS NOTHING, so it is as good a start as
        // `xs := []int{}`. The release of a nil slice does nothing.
        150, "var xs []int, then xs self-appends -> xs OK",
        "package main\n"
        "func f() int {\n"
        "    var xs []int\n"
        "    xs = append(xs, 1)\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // The same for a named slice type, and with a value from make.
        151, "type L []int; var xs L; xs = make([]int, 3) -> xs OK",
        "package main\n"
        "type L []int\n"
        "func f() int {\n"
        "    var xs L\n"
        "    xs = make([]int, 3)\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // In a loop, each iteration declares a new slice and releases it.
        152, "for { var xs []int; self-append } -> xs OK",
        "package main\n"
        "func f(n int) int {\n"
        "    t := 0\n"
        "    for i := 0; i < n; i++ {\n"
        "        var xs []int\n"
        "        xs = append(xs, i)\n"
        "        t += len(xs)\n"
        "    }\n"
        "    return t\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // THE DANGEROUS SHAPE: the array is the CALLER's.
        153, "var xs []int; xs = PARAMETER -> xs NOT_OWNED",
        "package main\n"
        "func f(v []int) int {\n"
        "    var xs []int\n"
        "    xs = v\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The append frees the array that ys still reads.
        154, "var xs []int; ys := xs; xs self-appends -> xs ALIASED",
        "package main\n"
        "func f() int {\n"
        "    var xs []int\n"
        "    xs = append(xs, 1)\n"
        "    ys := xs\n"
        "    xs = append(xs, 2)\n"
        "    return len(xs) + ys[0]\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        155, "var xs []int; set(&xs, PARAMETER) -> xs ADDR_TAKEN",
        "package main\n"
        "func set(p *[]int, v []int) { *p = v }\n"
        "func f(v []int) int {\n"
        "    var xs []int\n"
        "    set(&xs, v)\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ADDR_TAKEN } }, 1
    },
    {
        // A receive that stores into the declared slice gives it a value that no
        // binding describes.
        156, "var xs []int; case xs = <-c -> xs NOT_OWNED",
        "package main\n"
        "func f(c chan []int) int {\n"
        "    var xs []int\n"
        "    select {\n"
        "    case xs = <-c:\n"
        "    }\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // A goroutine keeps the slice after f returns.
        157, "var xs []int; go keep(xs), keep stores it -> xs ESCAPES",
        "package main\n"
        "var g []int\n"
        "func keep(v []int) { g = v }\n"
        "func f() int {\n"
        "    var xs []int\n"
        "    xs = append(xs, 1)\n"
        "    go keep(xs)\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // A closure reads the variable itself, so it is address-taken.
        158, "var xs []int; go func() { use(xs) }() -> xs ESCAPES",
        "package main\n"
        "func use(v []int) int { return len(v) }\n"
        "func f() int {\n"
        "    var xs []int\n"
        "    xs = append(xs, 1)\n"
        "    go func() { use(xs) }()\n"
        "    return len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ESCAPES } }, 1
    },
    {
        // CONTROL: only slices changed. A string starts as "" in the same way, and
        // it still waits for its own row.
        159, "var s string; s = s + PARAMETER -> s NOT_OWNED",
        "package main\n"
        "func f(a string) int {\n"
        "    var s string\n"
        "    s = s + a\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // Each name of the declaration gets the value, not only the first.
        160, "var xs, ys []int; both grow -> both OK",
        "package main\n"
        "func f(n int) int {\n"
        "    var xs, ys []int\n"
        "    xs = append(xs, n)\n"
        "    ys = append(ys, n)\n"
        "    return len(xs) + len(ys)\n"
        "}\n",
        "f", { { "xs", RELEASE_OK }, { "ys", RELEASE_OK } }, 2
    },
    {
        // goo_cstr_from_bytes allocates and copies, so t owns its string and shares nothing with b.
        161, "t := string(b), b a parameter -> RELEASE, the conversion copies (#826)",
        "package main\n"
        "func f(b []byte) int {\n"
        "    t := string(b)\n"
        "    return len(t)\n"
        "}\n",
        "f", { { "t", RELEASE_OK } }, 1
    },
    {
        // goo_string_from_rune always allocates.
        162, "t := string(r) of a rune -> RELEASE",
        "package main\n"
        "func f(r rune) int {\n"
        "    t := string(r)\n"
        "    return len(t)\n"
        "}\n",
        "f", { { "t", RELEASE_OK } }, 1
    },
    {
        // string(b) reads b and does not keep it. It was a call to an unknown callee, so b escaped.
        163, "b := make([]byte, 4); t := string(b) -> both RELEASE",
        "package main\n"
        "func f() int {\n"
        "    b := make([]byte, 4)\n"
        "    t := string(b)\n"
        "    return len(t)\n"
        "}\n",
        "f", { { "b", RELEASE_OK }, { "t", RELEASE_OK } }, 2
    },
    {
        164, "t := string(b); return t, and a view of t -> refuse, ESCAPES",
        "package main\n"
        "func f(b []byte, whole bool) string {\n"
        "    t := string(b)\n"
        "    u := string(b)\n"
        "    if whole {\n"
        "        return t\n"
        "    }\n"
        "    return u[1:]\n"
        "}\n",
        "f", { { "t", RELEASE_NO_ESCAPES }, { "u", RELEASE_NO_ESCAPES } }, 2
    },
    {
        165, "c := t; t = string(b) -> refuse, ALIASED: the store would free the string of c",
        "package main\n"
        "func f(b []byte) int {\n"
        "    t := string(b)\n"
        "    c := t\n"
        "    t = string(b[1:])\n"
        "    return len(t) + len(c)\n"
        "}\n",
        "f", { { "t", RELEASE_NO_ALIASED }, { "c", RELEASE_NO_NOT_OWNED } }, 2
    },
    {
        166, "t = string(b) rebinds an owned slot -> RELEASE at the store",
        "package main\n"
        "func f(b []byte) int {\n"
        "    t := \"\"\n"
        "    for i := 0; i < 3; i++ {\n"
        "        t = string(b[i:])\n"
        "    }\n"
        "    return len(t)\n"
        "}\n",
        "f", { { "t", RELEASE_OK } }, 1
    },
    {
        167, "x := g(b), g is `return string(b)` -> RELEASE, the caller owns the copy",
        "package main\n"
        "func g(b []byte) string {\n"
        "    return string(b)\n"
        "}\n"
        "func f(b []byte) int {\n"
        "    x := g(b)\n"
        "    return len(x)\n"
        "}\n",
        "f", { { "x", RELEASE_OK } }, 1
    },
    {
        // The call gives back its argument, which the caller of f still reads.
        168, "string := same; t := string(s), a VARIABLE with the name string -> refuse",
        "package main\n"
        "func same(s []byte) []byte { return s }\n"
        "func f(s []byte) int {\n"
        "    string := same\n"
        "    t := string(s)\n"
        "    return len(t)\n"
        "}\n",
        "f", { { "t", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The same for a function of the program.
        169, "func string(s []byte) []byte; t := string(s) -> refuse",
        "package main\n"
        "func string(s []byte) []byte { return s }\n"
        "func f(s []byte) int {\n"
        "    t := string(s)\n"
        "    return len(t)\n"
        "}\n",
        "f", { { "t", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The release would do nothing, but a freestanding object cannot link its call.
        170, "s := \"a\"; s = \"b\", only literals -> refuse, no call to goo_release",
        "package main\n"
        "func f(n int) int {\n"
        "    s := \"abc\"\n"
        "    if n > 3 { s = \"defgh\" }\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The other side of row 170.
        171, "s := \"a\"; s = string(b), one value is new -> RELEASE",
        "package main\n"
        "func f(b []byte) int {\n"
        "    s := \"abc\"\n"
        "    if len(b) > 3 { s = string(b) }\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_OK } }, 1
    },
    {
        // A nil slice is not memory either.
        172, "var s []int; s = nil -> refuse, nothing was ever in it",
        "package main\n"
        "func f(n int) int {\n"
        "    var s []int\n"
        "    if n > 3 { s = nil }\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // The same with one binding.
        173, "var s []int, never written -> refuse",
        "package main\n"
        "func f(n int) int {\n"
        "    var s []int\n"
        "    return len(s) + n\n"
        "}\n",
        "f", { { "s", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        // No recorded value names the array of a self-append.
        174, "var s []int; s = nil; s = append(s, n) -> RELEASE, the append made an array",
        "package main\n"
        "func f(n int) int {\n"
        "    var s []int\n"
        "    s = nil\n"
        "    s = append(s, n)\n"
        "    return len(s)\n"
        "}\n",
        "f", { { "s", RELEASE_OK } }, 1
    },
    {
        // CONDITION 7 FOR THE LOCAL ITSELF. has_alias skipped each value of the local,
        // so the second store freed the node that the new node holds: the program
        // printed 5 and not 103. Fixture tests/arc_uaf/own_literal_rebind.goo.
        175, "head = &Node{next: head} -> refuse, the new node holds the old one",
        "package main\n"
        "type Node struct {\n    val int\n    next *Node\n}\n"
        "func f() int {\n"
        "    head := &Node{val: 100}\n"
        "    head = &Node{val: 1, next: head}\n"
        "    return head.next.val\n"
        "}\n",
        "f", { { "head", RELEASE_NO_ALIASED } }, 1
    },
    {
        // The old value is deeper in the literal.
        176, "xs = []T{T{kids: xs[1:]}} -> refuse",
        "package main\n"
        "type T struct {\n    val int\n    kids []T\n}\n"
        "func f() int {\n"
        "    xs := []T{T{val: 6}, T{val: 7}}\n"
        "    xs = []T{T{val: 1, kids: xs[1:]}}\n"
        "    return xs[0].kids[0].val\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        // A literal that reads a number of the old value keeps nothing of it.
        177, "p = &P{x: p.x + 1} -> RELEASE, the literal holds a number only",
        "package main\n"
        "type P struct {\n    x int\n    next *P\n}\n"
        "func f(n int) int {\n"
        "    p := &P{x: 1}\n"
        "    for i := 0; i < n; i++ {\n"
        "        p = &P{x: p.x + 1}\n"
        "    }\n"
        "    return p.x\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },
    {
        // local_escape does not mark xs for a store of its own element, also when xs names other
        // memory then (local_escape_test row 100). So each way to get other memory must be a
        // refusal here: this row and the next three.
        178, "t := xs[0]; xs = h.xs; xs[0] = t -> refuse",
        "package main\n"
        "type H struct { xs []string }\n"
        "func f(h *H) {\n"
        "    xs := []string{\"a\", \"b\"}\n"
        "    t := xs[0]\n"
        "    xs = h.xs\n"
        "    xs[0] = t\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        179, "the same with a receive in a select -> refuse",
        "package main\n"
        "type H struct { xs []string }\n"
        "func f(c chan []string) {\n"
        "    xs := []string{\"a\", \"b\"}\n"
        "    t := xs[0]\n"
        "    select {\n"
        "    case xs = <-c:\n"
        "    }\n"
        "    xs[0] = t\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        180, "the same with a store through the address -> refuse",
        "package main\n"
        "type H struct { xs []string }\n"
        "func f(h *H) {\n"
        "    xs := []string{\"a\", \"b\"}\n"
        "    t := xs[0]\n"
        "    q := &xs\n"
        "    *q = h.xs\n"
        "    xs[0] = t\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_ALIASED } }, 1
    },
    {
        181, "the same with a multiple assignment in a loop -> refuse",
        "package main\n"
        "type H struct { xs []string }\n"
        "func f(h *H) {\n"
        "    xs := []string{\"a\", \"b\"}\n"
        "    t := xs[0]\n"
        "    n := 0\n"
        "    for i := 0; i < 2; i++ {\n"
        "        xs[1] = t\n"
        "        xs, n = h.xs, i\n"
        "    }\n"
        "    t = t[n:]\n"
        "    xs[0] = t\n"
        "}\n",
        "f", { { "xs", RELEASE_NO_NOT_OWNED } }, 1
    },
    {
        182, "t := xs[0]; xs[0] = xs[1]; xs[0] = t, a swap -> RELEASE",
        "package main\n"
        "type H struct { xs []string }\n"
        "func f(h *H) {\n"
        "    xs := []string{\"a\", \"b\"}\n"
        "    t := xs[0]\n"
        "    xs[0] = xs[1]\n"
        "    xs[0] = t\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // THE VARIABLES OF A RANGE LOOP ARE HOLDERS TOO. A literal holds p, k gets it from
        // there, and s keeps it after the loop. The store then freed what s reads
        // (tests/arc_uaf/range_holds_source.goo). Rows 183 to 191.
        183, "for _, k := range []string{p} { s = k } -> p ALIASED",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    s := \"\"\n"
        "    for _, k := range []string{p} { s = k }\n"
        "    p = a + \"2\"\n"
        "    return len(s) + len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ALIASED } }, 1
    },
    {
        184, "for _, s = range []string{p} -> p ALIASED",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    s := \"\"\n"
        "    for _, s = range []string{p} { }\n"
        "    p = a + \"2\"\n"
        "    return len(s) + len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ALIASED } }, 1
    },
    {
        185, "for k := range map[string]int{p: 1} { s = k } -> p ALIASED",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    s := \"\"\n"
        "    for k := range map[string]int{p: 1} { s = k }\n"
        "    p = a + \"2\"\n"
        "    return len(s) + len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ALIASED } }, 1
    },
    {
        186, "an inner loop gives s the part that holds p -> p ALIASED",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    s := \"\"\n"
        "    for _, k := range [][]string{{p}} {\n"
        "        for _, j := range k { s = j }\n"
        "    }\n"
        "    p = a + \"2\"\n"
        "    return len(s) + len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ALIASED } }, 1
    },
    {
        // k holds j in one pair of loops and j holds k in the other, and a record is one name.
        // A search with no end condition never stops.
        187, "two loop variables that hold each other, and nobody keeps them -> p OK",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    n := 0\n"
        "    for _, k := range []string{p} { for _, j := range []string{k} { n = n + len(j) } }\n"
        "    for _, j := range []string{p} { for _, k := range []string{j} { n = n + len(k) } }\n"
        "    p = a + \"2\"\n"
        "    return n + len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },
    {
        188, "for _, k := range []string{p} that only reads k -> p OK",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    s := \"\"\n"
        "    n := 0\n"
        "    for _, k := range []string{p} { n = n + len(k) }\n"
        "    _ = n\n"
        "    p = a + \"2\"\n"
        "    return len(s) + len(p)\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },
    {
        // The control for rows 183 to 186: s has a copy of the element, and not the array.
        189, "for _, k := range xs { s = k } -> the array of xs is OK",
        "package main\n"
        "func f(a string) int {\n"
        "    xs := []string{a}\n"
        "    s := \"\"\n"
        "    for _, k := range xs { s = k }\n"
        "    xs = []string{\"b\"}\n"
        "    return len(s) + len(xs)\n"
        "}\n",
        "f", { { "xs", RELEASE_OK } }, 1
    },
    {
        // The search for q must visit the loop again, after the search for p.
        190, "for _, k := range []string{p, q} { s = k } -> p and q ALIASED",
        "package main\n"
        "func f(a string) int {\n"
        "    p := a + \"1\"\n"
        "    q := a + \"2\"\n"
        "    s := \"\"\n"
        "    for _, k := range []string{p, q} { s = k }\n"
        "    p = a + \"3\"\n"
        "    q = a + \"4\"\n"
        "    return len(s) + len(p) + len(q)\n"
        "}\n",
        "f", { { "p", RELEASE_NO_ALIASED }, { "q", RELEASE_NO_ALIASED } }, 2
    },
    {
        // n is a number, so it holds no memory of p, and neither does m hold any of k.
        191, "n := p.v, and m := k.v of a loop over p, then a store -> p OK",
        "package main\n"
        "type T struct { v int }\n"
        "func f(a int) int {\n"
        "    p := &T{v: a}\n"
        "    n := p.v\n"
        "    for _, k := range []*T{p} { m := k.v\n n += m }\n"
        "    p = &T{v: n}\n"
        "    return p.v\n"
        "}\n",
        "f", { { "p", RELEASE_OK } }, 1
    },
};

// =============================================================================
// MAP KEY OWNERSHIP — a SECOND table, on purpose
// =============================================================================
//
// The table above asserts one verdict per LOCAL. Key ownership is a property of
// an assignment SITE, so it needs a different assertion shape. Extending
// TestRow with another field would have silently asserted "0 owned keys" on all
// 34 rows above, several of which contain map writes -- a row that starts
// asserting something nobody chose is how a suite drifts.
//
// Counting is enough here and identity is not, because each source below has a
// single key site of interest. `release_plan_key_is_owned` resolves by AST node
// and is exercised end-to-end by examples/arc_release_map_key_probe.goo.
typedef struct {
    int         row;
    const char* description;
    const char* src;
    const char* fn;
    size_t      expect_owned_keys;
} KeyRow;

static KeyRow key_rows[] = {
    {
        // THE ROW THIS CHANGE EXISTS FOR. A fresh shim result as a key: nothing
        // else ever held it, so the map may be its only owner. strings.ToUpper
        // is non_retaining = 1 in shim_signatures.c, audited against
        // goo_strings_map_case, which goo_allocs and writes per byte.
        1, "a fresh non-retaining shim result as a key -> owned",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    m := map[string]int{}\n"
        "    m[strings.ToUpper(s)] = 1\n"
        "    return len(m)\n"
        "}\n",
        "f", 1
    },
    {
        // A NAME IS NEVER HANDED OVER (issue #602). The entry copies the bytes of a
        // string key, so the store takes nothing from `k`, and the program can
        // read it afterwards. `k` gets its own release: see the local rows in
        // map_key_reuse.verdict.txt.
        2, "a bare local as a key -> NOT owned (the local keeps it)",
        "package main\n"
        "func f(s string) int {\n"
        "    m := map[string]int{}\n"
        "    k := s + \"x\"\n"
        "    m[k] = 1\n"
        "    return len(m)\n"
        "}\n",
        "f", 0
    },
    {
        // THE MIXED MAP. Ownership is a property of the store and not of the map:
        // the result of ToUpper has no name, so its store hands it over, and `k`
        // stays with its local.
        3, "a local and a shim result over it -> only the shim result is owned",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    m := map[string]int{}\n"
        "    k := s + \"x\"\n"
        "    m[k] = 1\n"
        "    m[strings.ToUpper(k)] = 2\n"
        "    return len(m)\n"
        "}\n",
        "f", 1
    },
    {
        // A string LITERAL key is not owned. It is not in condition 2's table,
        // and it does not need to be: a literal's data is immortal, so
        // goo_release would no-op on it anyway. Refusing costs nothing and
        // keeps the table's meaning single -- "a fresh allocation".
        4, "a string literal as a key -> NOT owned",
        "package main\n"
        "func f() int {\n"
        "    m := map[string]int{}\n"
        "    m[\"alpha\"] = 1\n"
        "    return len(m)\n"
        "}\n",
        "f", 0
    },
    {
        // THE TWO-LAYER CONTRACT, pinned. This module holds no types, so it
        // cannot tell a SLICE write from a map write and answers "owned" for
        // the index of `arr[...] = v` just the same. That is not a defect and
        // must not be "fixed" here: codegen_map_setter_name refuses every key
        // whose slot is not a pointer, exactly as codegen_arc_note_local
        // refuses a bare i64 slot for the integer `+` arm.
        5, "a slice index is classified too -- codegen is the second half",
        "package main\n"
        "func mk() int {\n"
        "    return 0\n"
        "}\n"
        "func f() int {\n"
        "    arr := []int{1, 2}\n"
        "    arr[mk()] = 7\n"
        "    return arr[0]\n"
        "}\n",
        "f", 1
    },

    // ================== an IDENTIFIER key ======================
    //
    // ADR 0005 let a map own a key that a local names. That was sound while an
    // entry kept the pointer of the program. Since the entry copies the bytes
    // (finding H2), the owning setter frees the original AT THE STORE, and each
    // later read of the local was a use after free (issue #602). No identifier
    // key is owned now, and the local gets the ordinary release.
    //
    // The rows are the functions of examples/arc_map_key_local_probe.goo, one
    // for one, so the unit table and the end-to-end probe cannot disagree.
    {
        // bench/daemon/daemon.goo's exact shape. Its 180,000 bytes come back
        // through the release of `f` at the end of each pass.
        6, "an identifier key in a loop -> NOT owned",
        "package main\n"
        "import \"strings\"\n"
        "func counted(reqs []string) int {\n"
        "    counts := map[string]int{}\n"
        "    for i := 0; i < len(reqs); i++ {\n"
        "        f := strings.TrimSpace(reqs[i])\n"
        "        counts[f] = counts[f] + 1\n"
        "    }\n"
        "    return len(counts)\n"
        "}\n",
        "counted", 0
    },
    {
        // The caller holds the buffer after the map dies.
        7, "an identifier key that also RETURNS -> NOT owned",
        "package main\n"
        "import \"strings\"\n"
        "func escapesByReturn(x string) string {\n"
        "    m := map[string]int{}\n"
        "    s := strings.TrimSpace(x)\n"
        "    m[s] = 1\n"
        "    return s\n"
        "}\n",
        "escapesByReturn", 0
    },
    {
        // Two maps, one buffer: each would free it once.
        8, "an identifier key handed to TWO maps -> NOT owned",
        "package main\n"
        "import \"strings\"\n"
        "func twoMaps(x string) int {\n"
        "    a := map[string]int{}\n"
        "    b := map[string]int{}\n"
        "    s := strings.TrimSpace(x)\n"
        "    a[s] = 1\n"
        "    b[s] = 2\n"
        "    return len(a) + len(b)\n"
        "}\n",
        "twoMaps", 0
    },
    {
        // `v := s[1:]` is a VIEW into a buffer that `s` owns.
        9, "an identifier key bound to a VIEW -> NOT owned",
        "package main\n"
        "import \"strings\"\n"
        "func viewKey(x string) int {\n"
        "    m := map[string]int{}\n"
        "    s := strings.TrimSpace(x)\n"
        "    v := s[1:]\n"
        "    m[v] = 1\n"
        "    return len(m) + len(strings.ToUpper(s))\n"
        "}\n",
        "viewKey", 0
    },
    {
        // The caller owns the buffer of a parameter.
        10, "one owned key and one PARAMETER key in the same map -> exactly 1",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    m := map[string]int{}\n"
        "    m[s] = 1\n"
        "    m[strings.ToUpper(s)] = 2\n"
        "    return len(m)\n"
        "}\n",
        "f", 1
    },
};

// =============================================================================
// SLICE ELEMENT OWNERSHIP
// =============================================================================
//
// Same question as a map key, one container along. The difference is that
// ownership here is ALL OR NOTHING per local: the release site is a single
// `for i < len` walk of the buffer, so it cannot skip a borrowed entry the way
// a per-entry map flag can.
typedef struct {
    int         row;
    const char* description;
    const char* src;
    const char* fn;
    const char* local;
    bool        expect_owns_elems;
} ElemRow;

static ElemRow elem_rows[] = {
    {
        // THE ROW THIS CHANGE EXISTS FOR. Every appended element is a fresh
        // shim result, so the slice is the only thing that can free them.
        1, "appends of fresh shim results -> owns its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f() int {\n"
        "    p := []string{}\n"
        "    p = append(p, strings.TrimSpace(\" a \"))\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // THE DANGEROUS SHAPE, and the reason the end-to-end gate now has a
        // borrowed-element probe. Appending a PARAMETER means the CALLER owns
        // the value, so releasing it with the slice frees memory that outlives
        // this function -- a use-after-free in the caller, not a leak.
        //
        // Rows 2 and 3 below are conservatism rather than safety: their
        // elements are fresh locals with no other owner, so releasing them
        // would in fact be correct. This row is the one where a wrong `true`
        // corrupts memory.
        0, "appending a PARAMETER -> does NOT own its elements (the caller owns it)",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    p = append(p, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // SOUNDNESS. A bare local is borrowed: releasing it with the slice
        // would free memory the local still names.
        2, "appending a LOCAL -> does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    k := s + \"x\"\n"
        "    p := []string{}\n"
        "    p = append(p, k)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // SOUNDNESS, and the one that shows why this is not per entry. ONE
        // borrowed element poisons the whole slice, because the release walks
        // every slot and has nowhere to record an exception.
        3, "one fresh element and one borrowed -> does NOT own its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    k := s + \"x\"\n"
        "    p := []string{}\n"
        "    p = append(p, strings.TrimSpace(s))\n"
        "    p = append(p, k)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A slice nothing is ever stored into owns nothing. Vacuous ownership
        // would be harmless (the walk has zero iterations) but it would make
        // the flag mean two different things.
        4, "no elements stored -> does NOT own its elements",
        "package main\n"
        "func f() int {\n"
        "    p := []string{}\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A LITERAL's own elements count exactly as appended ones do.
        5, "a literal built from fresh results -> owns its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := []string{strings.TrimSpace(s), strings.ToUpper(s)}\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // THE ROW THE SHIM COLUMN EXISTS FOR. Nothing is ever STORED into this
        // slice -- it arrives fully populated from strings.Split, whose runtime
        // body goo_allocs and memcpys every part. Rows 1 to 5 all miss it,
        // because they only see a literal or an append.
        //
        // Worth 273,982 bytes per 2,000 requests on bench/daemon/daemon.goo,
        // measured before and after: 1,225,982 -> 952,000 total lost.
        6, "bound to strings.Split -> owns its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := strings.Split(s, \",\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // SOUNDNESS, and the shape mutant 1 of the end-to-end gate attacks.
        // Split's own parts are owned, the appended PARAMETER is not, and one
        // walk of the buffer cannot tell them apart at runtime. `all_owned`
        // therefore gates the shim source exactly as it gates the stored one.
        //
        // Drop `all_owned` from the expression in release_decision.c and THIS
        // row goes red, before valgrind is ever involved.
        7, "Split, then appending a PARAMETER -> does NOT own its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := strings.Split(s, \",\")\n"
        "    p = append(p, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // THE BIT BELONGS TO A ROW, NOT TO A PACKAGE. strings.Join sits beside
        // Split in the same table and is non_retaining too, but it returns a
        // STRING. shim_signature_returns_owned_elems refuses it on the return
        // kind, so a stray 1 on that row stays inert.
        //
        // Mutant 2 of the gate puts a 1 on Join. This row is where that shows.
        8, "bound to strings.Join -> does NOT own elements (returns a string)",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := strings.Split(s, \",\")\n"
        "    q := strings.Join(p, \"-\")\n"
        "    return len(q)\n"
        "}\n",
        "f", "q", false
    },
    {
        // A GOO CALLEE CANNOT SUPPLY THE ARRIVED HALF. param_escape computes
        // return_escapes, which describes the returned slice VALUE and says
        // nothing about its contents. There is no summary to read, so the
        // answer stays false -- lost reclamation, never an unsafe free.
        9, "bound to a Goo function returning a slice -> does NOT own its elements",
        "package main\n"
        "import \"strings\"\n"
        "func mk(s string) []string {\n"
        "    return strings.Split(s, \",\")\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := mk(s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // THE USE-AFTER-FREE PR A EXISTS FOR (CLAUDE.md, open class 2). The
        // literal's elements are fresh, so before the index store was recorded
        // the slice read as owning them, and the exit walk freed the CALLER's
        // string through slot 0.
        10, "fresh literal, then p[0] = PARAMETER -> does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    p[0] = s\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The same store inside a range body, which the walk reaches by a
        // different statement path than a top-level assignment.
        11, "p[i] = PARAMETER in a range body -> does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    for i := range p {\n"
        "        p[i] = s\n"
        "    }\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A compound store has no AST node for the value it stores, and this
        // module holds no types, so it cannot prove `+=` made a fresh string.
        // Refused, as note_assignment refuses a compound store to a local.
        12, "p[0] += PARAMETER -> does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    p[0] += s\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A multiple assignment pairs each target with its value through a
        // separate walk (the tcount == vcount path), so it gets its own row.
        13, "p[0], n = PARAMETER, 1 -> does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    n := 0\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    p[0], n = s, 1\n"
        "    return len(p) + n\n"
        "}\n",
        "f", "p", false
    },
    {
        // NOT A REFUSAL OF EVERY INDEX STORE. A fresh value stored by index is
        // one more owned element. The element it replaces leaks, which is
        // safe; refusing here would cost reclamation for nothing.
        14, "fresh literal, then p[0] = fresh concat -> owns its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    p[0] = s + \"3\"\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // AN ALIAS SHARES THE ARRAY. q's slot 0 IS p's slot 0, so the store
        // puts the caller's s where p's exit walk frees it.
        15, "q := p; q[0] = PARAMETER -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := p\n"
        "    q[0] = s\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A VIEW shares the array too.
        16, "q := p[0:1]; q[0] = PARAMETER -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := p[0:1]\n"
        "    q[0] = s\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The alias arrives by ASSIGNMENT, not declaration.
        17, "var q; q = p; q[0] = PARAMETER -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    var q []string\n"
        "    q = p\n"
        "    q[0] = s\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A SELF-APPEND on a view writes in place while capacity lasts: q has
        // length 1 and capacity 2, so s lands in p's slot 1.
        18, "q := p[:1]; q = append(q, PARAMETER) -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := p[:1]\n"
        "    q = append(q, s)\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", false
    },
    {
        // An append that is NOT a self-append writes into its first
        // argument's array just the same, here p's slot 1.
        19, "q := append(p[:1], PARAMETER) -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := append(p[:1], s)\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", false
    },
    {
        // ...and so does one whose result nobody binds.
        20, "_ = append(p[:1], PARAMETER) -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    _ = append(p[:1], s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // NOT EVERY HOLDER SHARES THE ARRAY. q is a new slice of fresh values
        // built from p's elements; its appends write q's array, never p's.
        // And passing the STRING w to a callee hands it no array. This is the
        // daemon's shape, so a rule that refuses it costs real reclamation for
        // no safety.
        //
        // No shim here, on purpose: row 6 has the slice that a shim makes.
        21, "q appends fresh values built from p's elements -> p still owns",
        "package main\n"
        "func up(w string) string {\n"
        "    return w + \"!\"\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := []string{}\n"
        "    for _, w := range p {\n"
        "        q = append(q, up(w))\n"
        "    }\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", true
    },
    {
        // A NESTED STORE writes the array of what the root HOLDS. q's own
        // slot 0 is p's slice header, so q[0][0] is p's slot 0.
        22, "q := [][]string{p}; q[0][0] = PARAMETER -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := [][]string{p}\n"
        "    q[0][0] = s\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", false
    },
    {
        // THE FRESH-HOLDER EXEMPTION MUST NOT REACH THIS. b's binding is a
        // fresh struct literal, but b.f is p's array, not b's own.
        23, "b := B{f: p}; b.f[0] = PARAMETER -> p does NOT own its elements",
        "package main\n"
        "type B struct {\n"
        "    f []string\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    b := B{f: p}\n"
        "    b.f[0] = s\n"
        "    return len(p) + len(b.f)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A CALLEE WRITES THE CALLER'S ARRAY. fill's `a[0] = v` is p's slot 0,
        // and nothing in f's own body shows it.
        24, "fill(p, PARAMETER) where fill writes a[0] -> p does NOT own its elements",
        "package main\n"
        "func fill(a []string, v string) {\n"
        "    a[0] = v\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    fill(p, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A view passed to the callee shares the array just the same.
        25, "fill(p[1:], PARAMETER) -> p does NOT own its elements",
        "package main\n"
        "func fill(a []string, v string) {\n"
        "    a[0] = v\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    fill(p[1:], s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A CALLEE GETS EVERYTHING THAT ITS ARGUMENT HOLDS. b is a fresh value, so a store
        // into a slot of b cannot reach p, but the callee writes one level down.
        45, "b := B{f: p}; put(b, PARAMETER) writes b.f[0] -> p does NOT own its elements",
        "package main\n"
        "type B struct { f []string }\n"
        "func put(b B, v string) { b.f[0] = v }\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    b := B{f: p}\n"
        "    put(b, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The same with a slice of slices.
        46, "q := [][]string{p}; put(q, PARAMETER) writes q[0][0] -> p does NOT own its elements",
        "package main\n"
        "func put(q [][]string, v string) { q[0][0] = v }\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := [][]string{p}\n"
        "    put(q, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The control: a []string holds no other array, so the callee reaches q only.
        47, "q holds fresh strings of the elements of p, readOnly(q) -> p still owns its elements",
        "package main\n"
        "func readOnly(a []string) int { return len(a) }\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := []string{}\n"
        "    for _, e := range p {\n"
        "        q = append(q, e + \"!\")\n"
        "    }\n"
        "    return readOnly(q)\n"
        "}\n",
        "f", "p", true
    },
    {
        // THE COST OF THE CONSERVATIVE RULE, pinned so it is a choice and not
        // an accident. No summary says what a Goo callee does to a slice's
        // elements, so a callee that only reads them refuses ownership too.
        // Measured: no slice in the census corpus that owned its elements was
        // passed to a Goo function. A summary bit in param_escape would lift
        // this; flip the row when one exists.
        26, "readOnly(p), a Goo callee that only reads -> p does NOT own (conservative)",
        "package main\n"
        "func readOnly(a []string) int {\n"
        "    return len(a[0])\n"
        "}\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    return readOnly(p) + len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // THE ALLOWLIST ROW. strings.Join reads its slice and writes none of
        // it; the daemon's parts and text's kept both reach it, and both own
        // their elements in the measured corpus.
        27, "strings.Join(p, sep) only reads p -> p still owns its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := strings.Split(s, \",\")\n"
        "    q := strings.Join(p, \"-\")\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", true
    },
    {
        // AN ADDRESS THROUGH AN ALIAS. `&q[0]` makes q address-taken, but the
        // slot it names is p's slot 0, so a write through r lands in p's array.
        // Found by review of this branch: valgrind red before the fix.
        28, "q := p[:]; r := &q[0]; *r = PARAMETER -> p does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := p[:]\n"
        "    r := &q[0]\n"
        "    *r = s\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The allowlist is for the PACKAGE strings. A parameter of that name is
        // not the package: its Join is any method at all, and may write the slice.
        29, "strings.Join(p, sep) where strings is a PARAMETER -> p does NOT own",
        "package main\n"
        "type J struct {\n"
        "    n int\n"
        "}\n"
        "func (j J) Join(a []string, v string) string {\n"
        "    a[0] = v\n"
        "    return v\n"
        "}\n"
        "func f(strings J, s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := strings.Join(p, s)\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", false
    },
    {
        // SOUNDNESS. The element release is a plain walk at f's exit, with no
        // count of who else reads the string. A string argument is not an
        // array the callee can write, so no element site refuses p here.
        30, "p := []string{fresh, fresh}; go show(p[1]) -> p does NOT own its elements",
        "package main\n"
        "func show(s string) int { return len(s) }\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    go show(p[1])\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // THE PATH DECIDES, not the name before the dot (#657). An alias of the
        // standard package has the facts of rows 6 and 27.
        61, "st.Split and st.Join of `import st \"strings\"` -> p owns its elements",
        "package main\n"
        "import st \"strings\"\n"
        "func f(s string) int {\n"
        "    p := st.Split(s, \",\")\n"
        "    q := st.Join(p, \"-\")\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", true
    },
    {
        // SOUNDNESS, the other direction of row 61. This Split can return a
        // slice that the package keeps.
        62, "strings.Split of `import strings \"p/mine\"` -> p does NOT own",
        "package main\n"
        "import strings \"p/mine\"\n"
        "func f(s string) int {\n"
        "    p := strings.Split(s, \",\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // SOUNDNESS. This Join can write the slice, as in row 29.
        63, "strings.Join(p, s) of `import strings \"p/mine\"` -> p does NOT own",
        "package main\n"
        "import strings \"p/mine\"\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    q := strings.Join(p, s)\n"
        "    return len(p) + len(q)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The path of the argument names p itself, and no other local holds p.
        31, "put([][]string{p}, PARAMETER) -> p does NOT own its elements",
        "package main\n"
        "func put(a [][]string, v string) { a[0][0] = v }\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    put([][]string{p}, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A path that expr_names_local cannot read counts as naming p.
        32, "fill(e.([]string), PARAMETER), e holds p -> p does NOT own its elements",
        "package main\n"
        "func fill(a []string, v string) { a[0] = v }\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"1\", s + \"2\"}\n"
        "    var e interface{} = p\n"
        "    fill(e.([]string), s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // EACH VALUE COUNTS, not only the first (#698). The caller owns s.
        50, "p = []string{PARAMETER} after p := []string{} -> p does NOT own",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    p = []string{s}\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // No fact says who owns the elements of a Goo callee's slice (#698).
        51, "p := g(), then a fresh append -> p does NOT own (the elements of g are unknown)",
        "package main\n"
        "var kept string\n"
        "func g() []string { return []string{kept} }\n"
        "func f(s string) int {\n"
        "    p := g()\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The same value through an assignment.
        52, "p = g() after p := []string{} -> p does NOT own",
        "package main\n"
        "var kept string\n"
        "func g() []string { return []string{kept} }\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    p = g()\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // Two declarations of one name share one record, so both values count.
        53, "a second p := []string{PARAMETER} in another block -> p does NOT own",
        "package main\n"
        "func f(s string) int {\n"
        "    n := 0\n"
        "    {\n"
        "        p := []string{}\n"
        "        p = append(p, s + \"1\")\n"
        "        n = n + len(p)\n"
        "    }\n"
        "    {\n"
        "        p := []string{s}\n"
        "        p = append(p, s + \"2\")\n"
        "        n = n + len(p)\n"
        "    }\n"
        "    return n\n"
        "}\n",
        "f", "p", false
    },
    {
        // A parallel assignment binds p too.
        54, "p, n = []string{PARAMETER}, 1 -> p does NOT own",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    n := 0\n"
        "    p, n = []string{s}, 1\n"
        "    p = append(p, s + \"1\")\n"
        "    p = append(p, strings.Repeat(\"a\", n))\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // CONTROL. The value of the assignment is readable, and its elements are fresh.
        55, "p = []string{fresh}, then a fresh append -> owns its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    p = []string{s + \"1\"}\n"
        "    p = append(p, s + \"2\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // KNOWN LIMIT, a safe leak. The type argument of make reads as a path that
        // nobody can name, so no slice of the function owns its elements.
        56, "p = make([]string, 0), then a fresh append -> p does NOT own",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    p = make([]string, 0)\n"
        "    p = append(p, s + \"2\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // CONTROL. The table says that the caller owns each part of a Split.
        57, "p = strings.Split(..), then a fresh append -> owns its elements",
        "package main\n"
        "import \"strings\"\n"
        "func f(s string) int {\n"
        "    p := []string{}\n"
        "    p = strings.Split(s, \",\")\n"
        "    p = append(p, s + \"2\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // CONTROL. nil brings no element.
        58, "p = nil, then a fresh append -> owns its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    p := []string{s + \"0\"}\n"
        "    p = nil\n"
        "    p = append(p, s + \"2\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // A range loop binds p, and the walk records NULL for a value that it cannot
        // name. The elements belong to the slice that the loop reads.
        59, "for _, p := range PARAMETER, then a fresh append -> p does NOT own",
        "package main\n"
        "func f(all [][]string, s string) int {\n"
        "    n := 0\n"
        "    for _, p := range all {\n"
        "        p = append(p, s + \"1\")\n"
        "        n = n + len(p)\n"
        "    }\n"
        "    return n\n"
        "}\n",
        "f", "p", false
    },
    {
        // A select assigns a received value, which the record keeps as a flag
        // (has_unsafe_value) and not as a value.
        60, "select { case p = <-c: }, then a fresh append -> p does NOT own",
        "package main\n"
        "func f(c chan []string, s string) int {\n"
        "    p := []string{}\n"
        "    select {\n"
        "    case p = <-c:\n"
        "    }\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // A declaration with no value has no elements, so the appends decide.
        40, "var p []string; appends of fresh strings -> owns its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    var p []string\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        41, "var p []string; append of a PARAMETER -> does NOT own its elements",
        "package main\n"
        "func f(s string) int {\n"
        "    var p []string\n"
        "    p = append(p, s)\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The declaration brings no element, and the literal brings a borrowed one.
        42, "var p []string; p = []string{PARAMETER}; a fresh append -> p does NOT own",
        "package main\n"
        "func f(s string) int {\n"
        "    var p []string\n"
        "    p = []string{s}\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        43, "var p []string; p = g(); a fresh append -> p does NOT own",
        "package main\n"
        "var kept string\n"
        "func g() []string { return []string{kept} }\n"
        "func f(s string) int {\n"
        "    var p []string\n"
        "    p = g()\n"
        "    p = append(p, s + \"1\")\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        44, "var p []string in one block, p := []string{PARAMETER} in the next -> does NOT own",
        "package main\n"
        "func f(s string) int {\n"
        "    n := 0\n"
        "    {\n"
        "        var p []string\n"
        "        p = append(p, s + \"1\")\n"
        "        n = n + len(p)\n"
        "    }\n"
        "    {\n"
        "        p := []string{s}\n"
        "        p = append(p, s + \"2\")\n"
        "        n = n + len(p)\n"
        "    }\n"
        "    return n\n"
        "}\n",
        "f", "p", false
    },
    {
        // A conversion is a fresh value (#826).
        45, "append of string(b) and string(r) -> owns its elements",
        "package main\n"
        "func f(b []byte, r rune) int {\n"
        "    p := []string{string(b)}\n"
        "    p = append(p, string(r))\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", true
    },
    {
        // A part of a conversion points into the middle of its block.
        46, "append of string(b)[1:] -> does NOT own its elements",
        "package main\n"
        "func f(b []byte) int {\n"
        "    p := []string{}\n"
        "    p = append(p, string(b)[1:])\n"
        "    return len(p)\n"
        "}\n",
        "f", "p", false
    },
    {
        // The range variable is an element with a name, and s keeps it (#887). The array
        // can still go, so only the elements stay.
        64, "for _, x := range p { s = x } -> p does NOT own its elements",
        "package main\n"
        "func f(a string) string {\n"
        "    p := []string{a + \"1\"}\n"
        "    s := \"\"\n"
        "    for _, x := range p { s = x }\n"
        "    p = []string{}\n"
        "    return s + a\n"
        "}\n",
        "f", "p", false
    },
    {
        // The range clause assigns to a variable that lives after the loop.
        65, "for _, s = range p -> p does NOT own its elements",
        "package main\n"
        "func f(a string) string {\n"
        "    p := []string{a + \"1\"}\n"
        "    s := \"\"\n"
        "    for _, s = range p { }\n"
        "    p = []string{}\n"
        "    return s + a\n"
        "}\n",
        "f", "p", false
    },
    {
        // The control for rows 64 and 65: n and t hold no part of x.
        66, "for _, x := range p that only reads x -> owns its elements",
        "package main\n"
        "func f(a string) int {\n"
        "    p := []string{a + \"1\"}\n"
        "    n := 0\n"
        "    t := \"\"\n"
        "    for i, x := range p { n = n + len(x) + i\n"
        "        t = x + a }\n"
        "    p = []string{}\n"
        "    return n + len(t)\n"
        "}\n",
        "f", "p", true
    },
};

// =============================================================================
// WHICH `go` CALL HOLDS WHICH LOCAL — a FOURTH table
// =============================================================================
//
// RELEASE_OK for a local that a goroutine can read is safe only because codegen
// retains the local's object at that `go` call. So a wrong `false` here frees
// live memory, and a wrong `true` only keeps an object until the goroutine
// ends. `call` is the index of the `go` statement among f's own statements.
typedef struct {
    int         row;
    const char* description;
    const char* src;
    int         call;
    const char* local;
    bool        expect_holds;
} GoRow;

#define GO_PRELUDE \
    "package main\n" \
    "type Job struct { m []int }\n" \
    "func fill(m []int, k int) { m[k] = 1 }\n" \
    "func run(j Job) { j.m[0] = 1 }\n" \
    "func same(m []int) []int { return m }\n"

static GoRow go_rows[] = {
    {
        1, "go fill(m, 0) holds m",
        GO_PRELUDE
        "func f(n int) {\n"
        "    m := make([]int, n)\n"
        "    go fill(m, 0)\n"
        "}\n",
        0, "m", true
    },
    {
        // PRECISION: a long goroutine must not keep a buffer it never sees.
        2, "go fill(a, 0); go fill(b, 0): the first call does not hold b",
        GO_PRELUDE
        "func f(n int) {\n"
        "    a := make([]int, n)\n"
        "    b := make([]int, n)\n"
        "    go fill(a, 0)\n"
        "    go fill(b, 0)\n"
        "}\n",
        0, "b", false
    },
    {
        3, "the second call holds b",
        GO_PRELUDE
        "func f(n int) {\n"
        "    a := make([]int, n)\n"
        "    b := make([]int, n)\n"
        "    go fill(a, 0)\n"
        "    go fill(b, 0)\n"
        "}\n",
        1, "b", true
    },
    {
        // SOUNDNESS: the argument is a pointer INTO m's array, which has no
        // header of its own. m is the local that must be held.
        4, "go fill(m[1:], 0) holds m",
        GO_PRELUDE
        "func f(n int) {\n"
        "    m := make([]int, n)\n"
        "    go fill(m[1:], 0)\n"
        "}\n",
        0, "m", true
    },
    {
        5, "v := m[1:]; go fill(v, 0) holds m through v",
        GO_PRELUDE
        "func f(n int) {\n"
        "    m := make([]int, n)\n"
        "    v := m[1:]\n"
        "    go fill(v, 0)\n"
        "}\n",
        0, "m", true
    },
    {
        6, "go run(Job{m: m}) holds m through the struct",
        GO_PRELUDE
        "func f(n int) {\n"
        "    m := make([]int, n)\n"
        "    go run(Job{m: m})\n"
        "}\n",
        0, "m", true
    },
    {
        7, "go fill(same(m), 0) holds m through the callee's result",
        GO_PRELUDE
        "func f(n int) {\n"
        "    m := make([]int, n)\n"
        "    go fill(same(m), 0)\n"
        "}\n",
        0, "m", true
    },
};

// The call of the n-th `go` statement in the body of `fn`, or NULL.
static const ASTNode* nth_go_call(const ASTNode* program, const char* fn, int n) {
    for (const ASTNode* d = ((const ProgramNode*)program)->decls; d; d = d->next) {
        if (d->type != AST_FUNC_DECL || strcmp(((const FuncDeclNode*)d)->name, fn) != 0) {
            continue;
        }
        const ASTNode* body = ((const FuncDeclNode*)d)->body;
        for (const ASTNode* st = ((const BlockStmtNode*)body)->statements; st; st = st->next) {
            if (st->type == AST_GO_STMT && n-- == 0) {
                return ((const GoStmtNode*)st)->call;
            }
        }
    }
    return NULL;
}

// The plan of the plain function with this name in the source.
static const ReleasePlanFunction* plan_of(const ReleasePlan* plan, const char* name) {
    for (size_t i = 0; i < plan->count; i++) {
        const FuncDeclNode* decl = plan->functions[i].decl;
        if (strcmp(decl->name, name) == 0) { return release_plan_find(plan, decl); }
    }
    return NULL;
}

typedef struct {
    const char*    fn;
    const char*    local;
    ReleaseVerdict with_both;    // the two files as one package
    ReleaseVerdict alone;        // the file of `fn` alone
} UnitExpectation;

static ReleasePlan* plan_of_files(ASTNode* const* files, size_t file_count) {
    ParamEscapeResult* escapes = param_escape_analyze_files(files, file_count, NULL);
    LocalEscapeResult* locals = local_escape_analyze_files(files, file_count, escapes);
    ReleasePlan* plan = release_plan_build(escapes, locals);
    local_escape_result_free(locals);
    param_escape_result_free(escapes);
    return plan;
}

// The files of a package are one unit. Each local here depends on a function of the other
// file, in both directions, and `ping` and `pong` call each other over the border.
static void run_unit_row(int row) {
    goo_check_row(row, "a function reads the other files of its package");
    static const char* const kSources[2] = {
        "package main\n"
        "func caller(b []byte) int { t := string(b); return reads(t) }\n"
        "func keeper(b []byte) { t := string(b); keep(t) }\n"
        "func user(n int) int { s := build(n); return len(s) }\n"
        "func ping(t string, n int) int { if n == 0 { return 0 }; return pong(t, n - 1) }\n"
        "func again(t string, n int) { if n > 0 { store(t, n - 1) } }\n"
        "func main() { }\n",
        "package main\n"
        "var kept string\n"
        "func reads(s string) int { return len(s) }\n"
        "func keep(s string) { kept = s }\n"
        "func build(n int) string { s := \"x\"; s = s + \"y\"; return s }\n"
        "func pong(t string, n int) int { return ping(t, n) }\n"
        "func store(t string, n int) { if n == 0 { kept = t }; again(t, n) }\n"
        "func circle(b []byte) int { t := string(b); return ping(t, 3) }\n"
        "func spiral(b []byte) { t := string(b); again(t, 3) }\n",
    };
    static const UnitExpectation expect[] = {
        { "caller", "t", RELEASE_OK, RELEASE_NO_ESCAPES },
        { "keeper", "t", RELEASE_NO_ESCAPES, RELEASE_NO_ESCAPES },
        { "user",   "s", RELEASE_OK, RELEASE_NO_NOT_OWNED },
        { "circle", "t", RELEASE_OK, RELEASE_NO_ESCAPES },
        { "spiral", "t", RELEASE_NO_ESCAPES, RELEASE_NO_ESCAPES },
    };

    ASTNode* files[2] = { NULL, NULL };
    for (size_t i = 0; i < 2U; i++) {
        ast_root = NULL;
        goo_check(parse_input(kSources[i], "unit.goo") == 0 && ast_root != NULL, "a file parses");
        files[i] = ast_root;
        ast_root = NULL;
    }
    TypeChecker* checker = type_checker_new();
    const bool checked = checker && files[0] && files[1] && type_check_program_files(checker, files, 2);
    goo_check(checked, "the two files are a valid package");
    if (!checked) { return; }

    ReleasePlan* unit = plan_of_files(files, 2);
    ReleasePlan* halves[2] = { plan_of_files(&files[0], 1), plan_of_files(&files[1], 1) };
    goo_check(unit && halves[0] && halves[1] && unit->count == halves[0]->count + halves[1]->count,
              "the unit has the functions of both files");
    for (size_t i = 0; i < sizeof(expect) / sizeof(expect[0]); i++) {
        const UnitExpectation* e = &expect[i];
        char ctx[160];
        const ReleaseVerdict got = release_plan_verdict(plan_of(unit, e->fn), e->local);
        snprintf(ctx, sizeof(ctx), "both files: %s.%s is %s, expected %s", e->fn, e->local,
                 release_verdict_name(got), release_verdict_name(e->with_both));
        goo_check(got == e->with_both, ctx);
        const ReleasePlanFunction* half = plan_of(halves[0], e->fn);
        const ReleaseVerdict one = release_plan_verdict(half ? half : plan_of(halves[1], e->fn), e->local);
        snprintf(ctx, sizeof(ctx), "one file: %s.%s is %s, expected %s", e->fn, e->local,
                 release_verdict_name(one), release_verdict_name(e->alone));
        goo_check(one == e->alone, ctx);
    }
    release_plan_free(unit);
    release_plan_free(halves[0]);
    release_plan_free(halves[1]);
    type_checker_free(checker);
    ast_node_free(files[0]);
    ast_node_free(files[1]);
}

int main(void) {
    // Four row populations, not one: verdicts, map keys, slice elements, and
    // `go` calls, and one row with two files. The declaration adds all of them, so
    // dropping a loop reports BROKEN rather than a quietly smaller test.
    size_t nrows  = sizeof(rows) / sizeof(rows[0]);
    size_t nkeys  = sizeof(key_rows) / sizeof(key_rows[0]);
    size_t nelems = sizeof(elem_rows) / sizeof(elem_rows[0]);
    size_t ngo    = sizeof(go_rows) / sizeof(go_rows[0]);
    goo_check_expect((int)(nrows + nkeys + nelems + ngo + 1U));

    char ctx[320];

    for (size_t i = 0; i < nrows; i++) {
        TestRow* row = &rows[i];
        goo_check_row(row->row, row->description);

        int parse_rc = parse_input(row->src, "row.goo");
        snprintf(ctx, sizeof(ctx), "row %d: the fixture parses (rc=%d)", row->row, parse_rc);
        goo_check(parse_rc == 0 && ast_root != NULL, ctx);
        if (parse_rc != 0 || !ast_root) continue;
        TypeChecker* checker = type_checker_new();
        if (checker) {
            seed_imports(checker, ast_root);
            type_check_program(checker, ast_root);  // rc ignored, as the siblings do
        }

        ReleasePlan* plan = release_plan_analyze(ast_root);
        goo_check(plan != NULL, "release_plan_analyze returned a plan");
        if (!plan) {
            if (checker) type_checker_free(checker);
            ast_node_free(ast_root);
            ast_root = NULL;
            continue;
        }

        for (int j = 0; j < row->expect_count; j++) {
            ReleaseVerdict got = release_plan_verdict(plan_of(plan, row->fn), row->expect[j].local);
            ReleaseVerdict want = row->expect[j].verdict;
            snprintf(ctx, sizeof(ctx), "row %d: local '%s' verdict=%s, expected %s",
                     row->row, row->expect[j].local,
                     release_verdict_name(got), release_verdict_name(want));
            goo_check(got == want, ctx);

            // The boolean and the verdict must never disagree, or a caller and a
            // test could read different answers from the same plan.
            bool should = release_plan_should_release(plan_of(plan, row->fn), row->expect[j].local);
            snprintf(ctx, sizeof(ctx),
                     "row %d: local '%s' should_release=%d disagrees with verdict %s",
                     row->row, row->expect[j].local, (int)should, release_verdict_name(want));
            goo_check(should == (want == RELEASE_OK), ctx);
        }

        // A miss must be conservative, checked once per row rather than assumed.
        snprintf(ctx, sizeof(ctx), "row %d: unknown function returned should_release=true", row->row);
        goo_check(!release_plan_should_release(NULL, "x"), ctx);

        release_plan_free(plan);
        if (checker) type_checker_free(checker);
        ast_node_free(ast_root);
        ast_root = NULL;
    }

    // ---------------- map key ownership ----------------
    for (size_t i = 0; i < nkeys; i++) {
        KeyRow* row = &key_rows[i];
        snprintf(ctx, sizeof(ctx), "key row: %s", row->description);
        goo_check_row(row->row, ctx);

        int parse_rc = parse_input(row->src, "keyrow.goo");
        snprintf(ctx, sizeof(ctx), "key row %d: the fixture parses (rc=%d)", row->row, parse_rc);
        goo_check(parse_rc == 0 && ast_root != NULL, ctx);
        if (parse_rc != 0 || !ast_root) continue;
        TypeChecker* checker = type_checker_new();
        if (checker) {
            seed_imports(checker, ast_root);
            type_check_program(checker, ast_root);
        }

        ReleasePlan* plan = release_plan_analyze(ast_root);
        goo_check(plan != NULL, "release_plan_analyze returned a plan");
        if (!plan) {
            if (checker) type_checker_free(checker);
            ast_node_free(ast_root);
            ast_root = NULL;
            continue;
        }

        const ReleasePlanFunction* fn = plan_of(plan, row->fn);
        const int found_fn = fn != NULL;
        const size_t got = fn ? fn->owned_key_count : 0U;

        // One check, two ways to fail: the function must be in the plan AND
        // carry the expected count. Kept as one so the count matches the
        // pre-goo_check.h suite exactly.
        if (!found_fn) {
            snprintf(ctx, sizeof(ctx), "key row %d: function '%s' absent from the plan",
                     row->row, row->fn);
        } else {
            snprintf(ctx, sizeof(ctx), "key row %d: owned keys = %zu, expected %zu",
                     row->row, got, row->expect_owned_keys);
        }
        goo_check(found_fn && got == row->expect_owned_keys, ctx);

        // A miss must be conservative. Asserted on every row, because "returns
        // false on an unknown function" is the property the whole two-layer
        // guard leans on.
        snprintf(ctx, sizeof(ctx), "key row %d: unknown function returned key_is_owned=true", row->row);
        goo_check(!release_plan_key_is_owned(NULL, (ASTNode*)plan), ctx);

        release_plan_free(plan);
        if (checker) type_checker_free(checker);
        ast_node_free(ast_root);
        ast_root = NULL;
    }

    // ---------------- slice element ownership ----------------
    for (size_t i = 0; i < nelems; i++) {
        ElemRow* row = &elem_rows[i];
        snprintf(ctx, sizeof(ctx), "elem row: %s", row->description);
        goo_check_row(row->row, ctx);

        int parse_rc = parse_input(row->src, "elemrow.goo");
        snprintf(ctx, sizeof(ctx), "elem row %d: the fixture parses (rc=%d)", row->row, parse_rc);
        goo_check(parse_rc == 0 && ast_root != NULL, ctx);
        if (parse_rc != 0 || !ast_root) continue;
        TypeChecker* checker = type_checker_new();
        if (checker) {
            seed_imports(checker, ast_root);
            type_check_program(checker, ast_root);
        }

        ReleasePlan* plan = release_plan_analyze(ast_root);
        goo_check(plan != NULL, "release_plan_analyze returned a plan");
        if (!plan) {
            if (checker) type_checker_free(checker);
            ast_node_free(ast_root);
            ast_root = NULL;
            continue;
        }

        bool got = release_plan_slice_owns_elems(plan_of(plan, row->fn), row->local);
        snprintf(ctx, sizeof(ctx), "elem row %d: local '%s' owns_elems=%d, expected %d",
                 row->row, row->local, (int)got, (int)row->expect_owns_elems);
        goo_check(got == row->expect_owns_elems, ctx);

        // A miss must be conservative, asserted on every row.
        snprintf(ctx, sizeof(ctx), "elem row %d: unknown function returned owns_elems=true", row->row);
        goo_check(!release_plan_slice_owns_elems(NULL, row->local), ctx);

        release_plan_free(plan);
        if (checker) type_checker_free(checker);
        ast_node_free(ast_root);
        ast_root = NULL;
    }

    // ---------------- which go call holds which local ----------------
    for (size_t i = 0; i < ngo; i++) {
        GoRow* row = &go_rows[i];
        snprintf(ctx, sizeof(ctx), "go row: %s", row->description);
        goo_check_row(row->row, ctx);

        int parse_rc = parse_input(row->src, "gorow.goo");
        snprintf(ctx, sizeof(ctx), "go row %d: the fixture parses (rc=%d)", row->row, parse_rc);
        goo_check(parse_rc == 0 && ast_root != NULL, ctx);
        if (parse_rc != 0 || !ast_root) continue;
        TypeChecker* checker = type_checker_new();
        if (checker) {
            seed_imports(checker, ast_root);
            type_check_program(checker, ast_root);
        }

        ReleasePlan* plan = release_plan_analyze(ast_root);
        const ASTNode* call = nth_go_call(ast_root, "f", row->call);
        goo_check(plan != NULL && call != NULL, "the plan and the fixture's go call exist");
        if (plan && call) {
            bool got = release_plan_go_call_holds(plan_of(plan, "f"), call, row->local);
            snprintf(ctx, sizeof(ctx), "go row %d: call %d holds '%s'=%d, expected %d",
                     row->row, row->call, row->local, (int)got, (int)row->expect_holds);
            goo_check(got == row->expect_holds, ctx);

            // A miss must read as HOLDS: codegen retains on true, and a retain
            // too few is the use-after-free.
            snprintf(ctx, sizeof(ctx), "go row %d: a miss answered 'does not hold'", row->row);
            goo_check(release_plan_go_call_holds(plan_of(plan, "f"), ast_root, row->local)
                      && release_plan_go_call_holds(plan_of(plan, "f"), call, "__no_such_local__")
                      && release_plan_go_call_holds(NULL, call, row->local),
                      ctx);
        }

        release_plan_free(plan);
        if (checker) type_checker_free(checker);
        ast_node_free(ast_root);
        ast_root = NULL;
    }

    run_unit_row((int)(nrows + nkeys + nelems + ngo) + 1);
    return goo_check_done("release-decision-test");
}
