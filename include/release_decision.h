#ifndef RELEASE_DECISION_H
#define RELEASE_DECISION_H

// T4: which locals may codegen emit `goo_release` for at function exit?
//
// FOURTH module in the ARC leg, and the FIRST that a consumer acts on by FREEING
// memory. param_escape, block_escape and local_escape all answer "may this value
// outlive a boundary". None of them answers whether a release is SAFE, and
// include/local_escape.h says so explicitly:
//
//     "This module answers 'does the value outlive F', NOT 'does the local own
//      the value'. A release consumer needs BOTH."
//
// This module is that consumer's decision procedure. It lives in src/types/ and
// not in codegen for the same reason its three siblings do: it is pure, it needs
// no LLVM, and it is therefore table-testable. Codegen only READS a verdict, the
// way it already reads block_escape's.
//
// =============================================================================
// FOUR CONDITIONS, ALL OF WHICH MUST HOLD
// =============================================================================
//
// Every one of these was established by MEASUREMENT, not by reasoning. See
// docs/adr/0002-measurements/t4_condition2_findings.md.
//
//   1. NON-ESCAPING. local_escape says the value does not outlive the function.
//
//      ONE ESCAPE IS PERMITTED, and only because it is COUNTED. A value whose
//      whole reason set is ESCAPE_REASON_GO_SHARED goes to a goroutine that
//      drops it when its function returns. Codegen retains the object at the
//      `go` statement and releases it at the end of the goroutine, so this
//      function's release takes away only its own reference (issue #597,
//      release_plan_go_call_holds). Conditions 2 to 8 still apply: the retain
//      reads the local's SLOT, so the slot must hold an object that the local
//      owns, and the object that the argument was made from.
//
//   2. OWNED. The local holds a value it owns, not a borrowed view. Measured:
//      `b := borrowView(s)` where borrowView returns `s[1:]` reads as
//      non-escaping, and releasing it frees the CALLER's buffer. This is decided
//      at the BINDING SITE, per the table below.
//
//      NOTE what condition 2 is NOT. ADR 0004 proposed "origin-emptiness" -- an
//      empty TaintSet meaning the value aliases nothing. That is CONSTANT-FALSE
//      here: local_escape's slots ARE local indices and a local keeps its own
//      bit for life, so no local's taint is ever empty. Worse, a local borrows
//      FROM a parameter, and parameters are not in that slot space at all.
//
//   3. NOT ARENA-ROUTED. A local declared inside `arena { }` can hold an arena
//      pointer, which carries no object header, so `goo_release` would compute
//      `ptr - GOO_OBJ_HEADER_SIZE` on an interior pointer and hand it to free().
//      local_escape's boundary is the FUNCTION, so such a local reads as
//      non-escaping and nothing else stops it.
//
//   4. BOUND ONCE. A local rebound after its declaration holds a different
//      object at exit than the one condition 2 classified.
//
//      THE LOOP HALF OF THIS CONDITION IS RELAXED, and condition 6 replaces it.
//      It used to refuse every local declared inside a loop, because a release
//      at FUNCTION exit frees the value held at that instant -- one of N -- and
//      leaks the rest. That is a placement defect, not an ownership one, and
//      codegen now releases such a local at ITERATION end instead
//      (codegen_emit_loop_scope_releases, arc_locals.c). What remains is
//      the question condition 6 answers.
//
//      "Bound once" also rules out RE-ASSIGNMENT, which is a separate hazard and
//      not merely a lost optimisation. `a := new(int)` followed by
//      `a = t.borrowedField` leaves `a` holding a value it does not own, so a
//      release at exit frees someone else's memory even though the DECLARATION
//      site was a clean allocation. Condition 2 reads the binding site, so only
//      counting bindings catches this.
//
//      This condition used to be why T4 did NOT target `err`. Measured on
//      bench/daemon/daemon.goo: `n, err := strconv.Atoi(f)` is inside handle's
//      loop, and at FUNCTION exit `err` is nil for the benchmark's input, so a
//      release there frees ZERO bytes rather than the 5.8% originally
//      projected. Released per ITERATION it frees a real error every time the
//      parse fails, which is the reclamation condition 6 unblocks.
//
//   6. DOES NOT OUTLIVE ITS ITERATION. Applies ONLY to a local whose
//      declaration is inside a loop, and it is the one genuinely new soundness
//      question in the loop-scoped release. See the block below.
//
// A FIFTH CONDITION EXISTED AND IS RETIRED. It refused any local declared inside
// a conditional block, because codegen_alloc_local_promoted hoists the alloca to
// the entry block while the initialising store stays at the DECLARATION SITE --
// so an unexecuted declaration left the slot undef, and goo_release read, and
// through __atomic_fetch_sub WROTE, through garbage. That was a LIVE BUG,
// reachable through a plain `if` (PR #265).
//
// codegen_arc_zero_slot (src/codegen/arc_locals.c) now stores NULL into
// every release candidate's slot immediately after its alloca, and goo_release is
// a no-op on NULL, so the premise is gone. The guarantee is FAIL-CLOSED: codegen
// records no release site at all unless that store was emitted.
//
// =============================================================================
// CONDITION 6 -- the loop-carried store, and why conditions 1-3 do not cover it
// =============================================================================
//
// Established by MEASUREMENT before a line of it was written. See
// docs/adr/0002-measurements/loop_carried_store_findings.md, which recorded
// that the HAZARD and the CONTROL were indistinguishable: `last = s` with
// `last` declared outside the loop, and a loop-local nothing retains, BOTH read
// RELEASE_NO_LOOP_SCOPE. Condition 4 refused both on a syntactic property they
// share, so relaxing it alone frees `s` while `last` still points at the buffer.
//
// WHAT THE OTHER CONDITIONS ALREADY COVER, so this one does not repeat them:
//
//   passed to a callee that retains it   condition 1, via param_escape
//   returned                             condition 1
//   captured by go / defer / a closure   condition 1
//   stored into a map or a global        condition 1 -- measured: the daemon's
//                                        `f` reads RELEASE_NO_ESCAPES because
//                                        `counts[f]` makes it escape
//
// THE ONE GAP is a store into a name whose lifetime is longer than the
// iteration but SHORTER than the function, because local_escape's boundary is
// the function and it therefore answers, correctly and uselessly, that nothing
// escaped. `last = s` is that shape.
//
// THE RULE, and it is a VALUE-FLOW test, not a MENTION test: a local declared
// at break-scope depth D is refused when local_escape's final taint says that
// some local declared at a depth shallower than D may hold its value. The taint
// follows the value through views (`x[1:]`, `parts[i]`, a field) and through
// any chain of locals.
//
// WHY NOT A MENTION TEST, which is what this was until finding C4. The old rule
// refused a local only when its NAME appeared in the right-hand side of a store
// into a longer-lived target. `y := x[1:]; outer = y` names only `y` in that
// store, because `y` is declared in the same iteration as `x`. So `x` was
// released at iteration end while `outer` still pointed into its buffer --
// measured as invalid reads under valgrind (tests/arc_uaf/loop_view_*.goo).
//
// WHAT THE OTHER TARGETS COST. A store into a field, an index, a dereference,
// a parameter, a named result or a global is a SINK in local_escape, so its
// source already escapes the function and condition 1 refuses it first. Only a
// store into a plain local needs this rule, and local_escape's taint covers
// every such store, because that engine walks every statement or marks every
// local escaping.
//
// FAIL CLOSED: an unknown function, an unknown holder or an unknown source
// reads as "may hold" (local_escape_may_hold).
//
// TWO LOCALS OF ONE NAME ARE ONE RECORD, and that is NOT automatically safe.
// For the TAINT it is: the two share one row, so each may hold what either
// holds, which over-approximates. For the DEPTH it is not: a record that kept
// only its first declaration's depth UNDER-states how long a later, shallower
// declaration lives, and a holder declared first inside an earlier loop let a
// view be released under it (tests/arc_uaf/loop_view_shadowed_holder.goo). So
// the rule folds every declaration: a holder is compared by its SHALLOWEST
// declaration, a source by its DEEPEST, and the record itself is a candidate
// holder. A loop-header declaration lives across every iteration of its own
// depth, so it counts as longer-lived at that depth too.
//
// THE PRECISION IT GIVES UP, named so the next reader does not rediscover it:
// the taint is flow-insensitive, so a holder that took the value on one path
// only still refuses, and a name reused at two depths refuses wherever the
// shallower local may hold the deeper one's value.
//
// =============================================================================
// CONDITION 2 -- the binding-site table
// =============================================================================
//
//   Bound to                                  Owned?
//   ----------------------------------------  -------------------------------
//   new(T), &T{}                              YES, the site is an allocation
//   a struct/slice/array/map literal          YES, a fresh allocation
//   a call to a Goo function                  iff EVERY non-method summary
//                                             with its name has returns_fresh
//                                             and not return_escapes
//   a call to a C shim                        iff shim_signature_is_non_retaining
//   ONE result of a multi-value Goo call      NO -- two results can be one object
//   ONE result of a multi-value shim call     as for the shim: an error union
//   a slice, index or selector expression      NO -- a view into something else
//   another local, or any identifier           NO -- an alias; one owner only
//   anything not listed                        NO -- conservative
//
// `returns_fresh` is a POSITIVE proof that every return path gives fresh
// memory. It replaced `!return_escapes`, which says only that the result
// derives from no PARAMETER -- a global, or a value the callee also stored in
// a container, passed that test and was freed (finding C2). The shim column is
// justified in src/types/shim_signatures.c against each runtime body, and that
// audit is explicit that every whitelisted `strings` entry COPIES -- the table
// even notes TrimSpace copies where Go's returns a slice of its argument.
// errors.Unwrap is 0 precisely because it returns a pointer INTO its argument.
//
// =============================================================================
// SOUNDNESS INVARIANT -- asymmetric, and the opposite way round from its siblings
// =============================================================================
//
// In the three escape passes, `true` (escapes) is the safe answer. Here the safe
// answer is `false` (do not release). A wrong `true` FREES LIVE MEMORY. Every
// construct this module does not precisely understand must therefore return
// false, with a reason that says why.

#include "ast.h"
#include "escape_core.h"   // EscapeReasons, for the diagnostic field below
#include "local_escape.h"
#include "param_escape.h"
#include <stdbool.h>
#include <stddef.h>

// Why a local was refused. Carried so a caller -- and a test row -- can assert
// the CAUSE and not merely the verdict. A row that passes for the wrong reason
// measures nothing, which this arc has now been bitten by twice.
typedef enum {
    RELEASE_OK = 0,             // all four conditions hold
    RELEASE_NO_ESCAPES,         // condition 1: may outlive the function, with
                                // no reference of its own that keeps it alive
    RELEASE_NO_NOT_OWNED,       // condition 2: a borrowed view, or an alias
    RELEASE_NO_ARENA,           // condition 3: declared inside `arena { }`
    RELEASE_NO_LOOP_SCOPE,      // condition 4: declared inside a loop body
    // DEAD SINCE THE REASSIGN RELEASE (#285), AND THIS COMMENT USED TO CLAIM
    // OTHERWISE. It read "condition 4: assigned again after declaration", which
    // describes a rule the code no longer has: nothing in src/ ever assigns this
    // verdict -- grep finds only this line, the name-table case, and comments.
    // MEASURED 2026-08-03 over the 600-program corpus: reported ZERO times,
    // while a rebound local (`x := mk(); x = mk()`) reads RELEASE_OK and
    // reclaims BOTH allocations. See docs/adr/0005-measurements/verdict-census.md.
    //
    // IT IS KEPT RATHER THAN DELETED because the name table is what makes a
    // resurrected producer readable, and removing a member renumbers the ones
    // after it. What must not come back is the old comment: it cost a handoff
    // item, which planned work against "a loop-declared rebound local" and named
    // a cause that does not exist.
    RELEASE_NO_REBOUND,         // DEAD: no producer in src/, 0 rows in the corpus
    // condition 7, asked of a rebound or a self-appended local: another local
    // names this one's value, or a `range` over it has a store to it in its body
    RELEASE_NO_ALIASED,
    RELEASE_NO_BLOCK_ESCAPE,    // condition 6: stored into something outliving the iteration
    // condition 8: `&L` appears, and no named local's record holds that
    // address, so a write through it can put into L's slot a value that no
    // binding records -- a value someone else owns
    RELEASE_NO_ADDR_TAKEN,
    RELEASE_NO_NO_BINDING,      // no binding site found for the name
    RELEASE_NO_UNKNOWN,         // a statement kind this module cannot read
} ReleaseVerdict;

typedef struct ReleaseDecision {
    char*           local_name;  // owned
    ReleaseVerdict  verdict;

    // Does this local's slice own the values stored in it? True only when every
    // value that reached its slots was a fresh temporary by condition 2's
    // table. One borrowed element makes it false, because the release is a
    // single walk of the whole buffer and cannot skip an entry.
    //
    // TWO SOURCES, both gated by that all-or-nothing rule:
    //   STORED   -- a slice literal's elements, or an append's arguments.
    //   ARRIVED  -- the declaration bound the local to a SHIM CALL whose table
    //               row carries returns_owned_elems, meaning the runtime body
    //               allocated every element. `fields := strings.Split(s, ",")`
    //               stores nothing, so before this it owned nothing and its
    //               parts leaked -- 273,982 bytes per 2,000 requests on
    //               bench/daemon/daemon.goo, the largest item left after #274.
    //
    // A Goo callee cannot supply the ARRIVED half. param_escape's
    // return_escapes describes the returned VALUE, not its contents, so there
    // is no summary to read and the answer stays false.
    //
    // ALWAYS FALSE FOR A LOCAL THAT A GOROUTINE MAY HOLD. The array has a
    // reference count and its elements do not: the element release is a plain
    // walk at the function's exit, under a goroutine that still reads them.
    //
    // Independent of `verdict`. A local that refuses to release still gets a
    // meaningful answer here, and the caller must check BOTH -- there is no
    // element release without a buffer release to hang it on.
    bool            owns_elems;

    // WHY the escape passes marked this local, for GOO_ARC_DEBUG. Captured on
    // the same line as `verdict`, from the same LocalEscapeResult `decide`
    // reads, so it records the set the verdict was taken from.
    //
    // DIAGNOSTIC ONLY. NOTHING MAY BRANCH ON THIS FIELD. It is a second copy of
    // state local_escape already owns, and two pieces of state that must agree
    // while different code maintains them is the exact shape of #278's
    // use-after-free. A copy that is only ever PRINTED cannot cause that: the
    // worst a stale value can do is mislead a reader. The moment a decision
    // reads it, that argument stops holding — ask local_escape directly
    // instead, which is what `decide` does.
    //
    // WHY A COPY AT ALL. Codegen holds the plan and not the LocalEscapeResult,
    // which release_plan_analyze frees. Threading the result through codegen to
    // make a debug line work would be a far larger change than the line is
    // worth, and it would put a live analysis result somewhere no analysis runs.
    EscapeReasons   diagnostic_reasons;
} ReleaseDecision;

typedef struct ReleaseGoCall {
    const ASTNode* call;   // the call node of the `go` statement, borrowed
    bool*          held;   // owned, one entry per decision
} ReleaseGoCall;

typedef struct ReleasePlanFunction {
    const FuncDeclNode* decl;         // borrowed
    ReleaseDecision*  decisions;      // owned, one per local of this function
    size_t            count;

    // Key expressions of index assignments that are FRESH TEMPORARIES, so a map
    // written through one may take ownership of the key. Borrowed AST pointers
    // into the same tree codegen walks, never freed here.
    //
    // Condition 2's table, applied to a key instead of a binding. Nothing else
    // ever held the value, so exactly one owner exists and the map may be it.
    const ASTNode**   owned_keys;     // owned array, borrowed elements
    size_t            owned_key_count;

    // Operands of a `+` that are FRESH TEMPORARIES, so the concat that consumes
    // one may release it. Borrowed AST pointers, same as owned_keys.
    //
    // Condition 2's table again, applied to an operand. goo_string_concat COPIES
    // both operands into fresh memory, so an operand nothing else names is
    // unreachable the instant the call returns.
    const ASTNode**   owned_concat_operands;   // owned array, borrowed elements
    size_t            owned_concat_count;

    // Every `go` call of this function, with a flag for each entry of
    // `decisions`: may an argument hold that local's value? Read it through
    // release_plan_go_call_holds.
    ReleaseGoCall*    go_calls;       // owned
    size_t            go_call_count;
} ReleasePlanFunction;

typedef struct ReleasePlan {
    ReleasePlanFunction* functions;   // one per plain function, none for a method
    size_t               count;
} ReleasePlan;

// The plan of one package, from the results of param_escape and local_escape for its files.
// Fills ParamEscapeSummary.returns_fresh, which the decision reads. Keeps neither result.
// Returns NULL only on allocation failure. Without a result the plan is empty, and an empty
// plan releases nothing.
ReleasePlan* release_plan_build(ParamEscapeResult* escapes, const LocalEscapeResult* locals);
// The same for a package of one file that calls into no other one. Runs both analyses.
ReleasePlan* release_plan_analyze(ASTNode* program);
void         release_plan_free(ReleasePlan* plan);

// The record of one function, or NULL. The declaration finds it and not the name: a method, or
// a function of another package, can have the name of this function. A question about no record
// (NULL) gets the safe answer.
const ReleasePlanFunction* release_plan_find(const ReleasePlan* plan, const FuncDeclNode* decl);

// True ONLY when all four conditions hold. Conservative on every miss -- an
// unknown function or an unknown local returns false, because the caller frees
// on a true.
bool release_plan_should_release(const ReleasePlanFunction* fn, const char* local);

// The verdict, for a plan dump or a test that asserts the cause. Returns
// RELEASE_NO_NO_BINDING on an unknown function or local.
ReleaseVerdict release_plan_verdict(const ReleasePlanFunction* fn, const char* local);

// Stable, human-readable name for a verdict. Never NULL.
const char* release_verdict_name(ReleaseVerdict v);

// May a map take ownership of the key written by this index assignment?
//
// `key_expr` is the INDEX node of an assignment target — the `k` of `m[k] = v`.
// True only when that expression is a fresh temporary by condition 2's table,
// so no name ever held it. An IDENTIFIER is never owned: a map copies the bytes
// of a string key and the owning setter frees the original at the store, while
// the program can still read the local (issue #602).
//
// HALF THE GUARD, exactly like condition 2 itself. This module holds no type
// information, so it cannot tell a map write from a slice write, and it cannot
// tell a pointer key from an inline one. The caller must confirm BOTH before it
// emits goo_map_set_sv_owning. Codegen has the type and does that.
//
// Conservative on every miss: an unknown function or an unrecorded node returns
// false, and false means the key stays borrowed, which is what every program
// did before key ownership existed.
bool release_plan_key_is_owned(const ReleasePlanFunction* fn, const ASTNode* key_expr);

// Does this local's slice own its ELEMENTS, so releasing the buffer should
// release each of them first?
//
// True only when the local has stored elements and every one was a fresh
// temporary. HALF THE GUARD, as always: this module holds no types, so the
// caller must confirm the local really is a slice and that its element shape
// puts a releasable pointer at offset 0. Codegen does that.
//
// Conservative on every miss. False means the elements stay, which is what
// every program did before this existed.
bool release_plan_slice_owns_elems(const ReleasePlanFunction* fn, const char* local);

// WHY the escape passes marked this local, for GOO_ARC_DEBUG only.
//
// NOTHING MAY BRANCH ON THIS. It exists so a reader can see the CAUSE beside
// the verdict — `RELEASE_NO_ESCAPES` alone does not distinguish "a map-key
// store marked it" from "it leaves the function", and those want opposite
// actions. That distinction is what ADR 0005 exists for, and this is how a
// person reads it on a real program without adding a probe.
//
// Returns ESCAPE_REASON_ALL on a miss, matching local_escape's fail-closed
// contract, so an unknown local never reads as "escapes for no reason".
EscapeReasons release_plan_diagnostic_reasons(const ReleasePlanFunction* fn, const char* local);

// May the concat that consumes this operand release it?
//
// `operand` is one side of a `+` node. True only when that expression is a fresh
// temporary by condition 2's table, so no other name ever held it and this
// concat is its single consumer. `goo_string_concat` copies both operands into
// fresh memory, so the result aliases neither and the release is safe the
// instant the call returns.
//
// HALF THE GUARD, as always: this module holds no type information and cannot
// tell a string `+` from an integer one. Codegen has the type and asks only at a
// string-concat site.
//
// Conservative on every miss. False leaves the operand borrowed, which is what
// every program did before this existed.
// Is `rhs` the shape `target = append(target, ...)`?
//
// FOR CODEGEN'S RELEASE-BEFORE-STORE, which must NOT fire here. A self-append
// does not rebind the local to a different object -- it GROWS the existing one,
// and goo_slice_append's realloc frees the old base ITSELF. A release emitted at
// such a store reads a pointer the RHS already freed.
//
// Exported rather than reimplemented: this is the same predicate the rebind rule
// uses, and the two must agree or one of them frees live memory.
bool release_decision_is_self_append(const char* target, ASTNode* rhs);

bool release_plan_concat_operand_is_owned(const ReleasePlanFunction* fn, const ASTNode* operand);

// Must the goroutine that this `go` call starts hold its own reference to
// `local`? True when an argument of the call may hold the local's value.
//
// THIS IS THE OTHER HALF OF RELEASE_OK FOR SUCH A LOCAL. Condition 1 lets a
// function release a value that a goroutine still reads, and only because
// codegen asks this question at each `go` call and retains the object first.
//
// THE SAFE ANSWER IS TRUE, unlike every other lookup here: a reference too many
// keeps an object until the goroutine ends, a reference too few frees it under
// the goroutine. So an unknown function, call or local answers true.
bool release_plan_go_call_holds(const ReleasePlanFunction* fn, const ASTNode* call,
                                const char* local);

#endif // RELEASE_DECISION_H
