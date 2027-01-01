#ifndef LOCAL_ESCAPE_H
#define LOCAL_ESCAPE_H

// ARC leg: per-LOCAL escape summaries.
//
// THIRD SOUNDNESS SIBLING of include/param_escape.h and
// include/block_escape.h. All three run the same taint-propagation engine
// with the source and the boundary moved:
//
//   module          source                        boundary
//   --------------  ----------------------------  ----------------
//   param_escape    a function parameter          the function
//   block_escape    an alloc site in `arena {}`    the arena block
//   local_escape    a LOCAL VARIABLE               the function
//
// A soundness fix to that shared shape in ANY of the three MUST be mirrored
// in the other two. Both existing headers say a THIRD consumer justifies
// extracting a shared core — this module is that third consumer, and the
// extraction is owed. It is deliberately NOT done in the same change that
// introduces this module: refactoring the machinery that prevents
// use-after-free is safer with three green row-tables as the net than with
// two. See .handoff.md's ledger.
//
// Why this module exists, when the other two already run: NOTHING today can
// say when an ordinary local dies. block_escape only classifies allocation
// sites lexically inside an `arena {}` block, so outside an arena no value
// has a known lifetime, and ARC therefore cannot release anything. Measured
// on bench/daemon: its 733.9 MB at 400k requests lives in runtime-helper
// allocations bound to LOCALS (`fields := strings.Split(...)`,
// `f := strings.TrimSpace(...)`, `parts` grown by append), and the whole
// program contains exactly ONE codegen-emitted allocation site. Releasing
// codegen sites would therefore move that number by nothing; releasing
// locals is what moves it.
//
// Pure static analysis: for every user-defined function F, computes one
// boolean per LOCAL VARIABLE name declared anywhere in F's body:
//
//     escapes[i] == true  =>  the value held by local i MAY outlive F
//
// The boundary is the FUNCTION, not the enclosing block. A local that
// outlives an inner block but dies with the function is reported as NOT
// escaping, which is exactly what a release-at-function-exit consumer needs,
// and is why `handle` in bench/daemon is the shape this targets: it is
// called once per request and everything it builds dies at its return.
//
// SOUNDNESS INVARIANT, identical to both siblings and asymmetric: `true` is
// always a safe answer (worst case: keep leaking it, as today). `false`
// asserts "provably does not outlive F", and a consumer will free on it —
// so every construct this module does not precisely understand must default
// to `true`. Under-marking is the ONLY bug class that can dangle a pointer.
//
// Explicitly NOT this module's job: no codegen change, no release emission,
// no ownership decision about which locals actually HOLD an owned reference
// (a local bound to a borrowed substring is not this module's problem — see
// the aliasing note below). This module does not mutate the AST.
//
// ALIASING IS NOT ESCAPE, and a consumer must not confuse them. `TrimPrefix`
// returns `s[len(prefix):]`, a view into its argument's buffer
// (goostd/strings/strings.go). A local bound to that value does not own it,
// and releasing it would free the caller's string. This module answers
// "does the value outlive F", NOT "does the local own the value". A release
// consumer needs BOTH.

#include "ast.h"
#include "escape_core.h"
#include "param_escape.h"
#include <stdbool.h>
#include <stddef.h>

// One `go` call of F, and every local that its arguments may hold.
typedef struct LocalGoCall {
    const ASTNode* call;   // the AST_CALL_EXPR node, borrowed
    bool*          held;   // owned, one entry per local, indexed as local_names
} LocalGoCall;

typedef struct LocalEscapeSummary {
    char*  function_name;  // owned
    char** local_names;    // owned array of owned strings, length local_count
    // Length local_count. Non-zero = may outlive F, and the SET says why.
    // ADR 0005: this was a bool array. `escapes` is now `reasons != 0`, which
    // is what local_escape_local_escapes returns, so a consumer that only
    // wants the boolean is unchanged.
    EscapeReasons* reasons;
    size_t local_count;
    // The FINAL taint of every local, local_count x local_count, row-major:
    // holds[h * local_count + s] is true when local h may hold a value that
    // local s was bound to -- `s` itself, a view of it (`s[1:]`, `parts[i]`),
    // or anything built from it, through any chain of locals. Read it through
    // local_escape_may_hold, which fails closed.
    //
    // WHY IT IS EXPORTED. `escapes` answers "does the value outlive the
    // FUNCTION", which is the wrong boundary for a loop-declared local:
    // `y := x[1:]; outer = y` keeps x's buffer alive past the ITERATION while
    // never leaving the function. release_decision's condition 6 asks this
    // matrix instead of re-deriving the flow from names (finding C4).
    bool* holds;
    // Every `go` call in F's own body. Read it through
    // local_escape_go_call_holds, which fails closed.
    LocalGoCall* go_calls;  // owned
    size_t       go_call_count;
    // F has a receiver. A method is stored under its bare name, the same as a
    // free function, so local_escape_find_summary skips it: the free
    // function's name must never reach a method's summary.
    bool is_method;
    // The declaration that this summary describes. Borrowed from the program.
    const FuncDeclNode* decl;
} LocalEscapeSummary;

typedef struct LocalEscapeResult {
    LocalEscapeSummary* summaries;  // one per user-defined function/method
    size_t count;
} LocalEscapeResult;

// Analyze every function and method with a body in the files of one package.
// Pure: does not mutate them. Returns NULL ONLY on allocation failure; a
// NULL/malformed file adds no summary.
//
// `summaries` (from param_escape_analyze) answers "does this callee retain
// that argument". It may be NULL, and every call is then treated as
// external and retaining — still SOUND, just maximally conservative, which
// costs every local passed to any function. Pass real summaries or ARC
// reclaims almost nothing.
LocalEscapeResult* local_escape_analyze_files(ASTNode* const* files, size_t file_count,
                                              const ParamEscapeResult* summaries);
// The same for a package of one file.
LocalEscapeResult* local_escape_analyze(ASTNode* program, const ParamEscapeResult* summaries);
void local_escape_result_free(LocalEscapeResult* result);

// Lookup. Conservative on a miss, per the soundness contract: an unknown
// function name, or an unknown local name, must never be treated as
// "does not escape" by any consumer, so both report true.
bool local_escape_local_escapes(const LocalEscapeResult* result,
                                const char* fn, const char* local);

// The same lookup, answering WHY rather than WHETHER. `escapes` is
// `local_escape_local_reasons(...) != ESCAPE_REASON_NONE`, and the boolean
// lookup above is now written that way.
//
// CONSERVATIVE ON A MISS MEANS ESCAPE_REASON_ALL, NOT ZERO. The boolean form
// fails closed by returning `true`, and the only value that fails closed the
// same way here is the FULL set: a consumer asks "does this escape ONLY via
// X", and every wrong answer must make that test fail. Returning zero would
// read as "escapes for no reason", which is both self-contradictory and the
// one answer that frees live memory.
//
// A REASON IS A SOUND OVER-APPROXIMATION, EXACTLY LIKE THE BIT IT REPLACED.
// The set may name a cause that a more precise engine would drop, and a
// consumer must treat an EXTRA reason as a refusal rather than a defect.
EscapeReasons local_escape_local_reasons(const LocalEscapeResult* result,
                                         const char* fn, const char* local);

// The summary for the free function `fn`, or NULL when there is none. A
// method of the same bare name is never returned (is_method). Look it up
// ONCE per function: a lookup walks every summary, and a caller that asks
// about every pair of locals would otherwise pay that walk for each pair.
const LocalEscapeSummary* local_escape_of_decl(const LocalEscapeResult* result,
                                               const FuncDeclNode* decl);
const LocalEscapeSummary* local_escape_find_summary(const LocalEscapeResult* result,
                                                    const char* fn);

// May local `holder` hold a value that local `source` was bound to? See
// LocalEscapeSummary.holds.
//
// FAILS CLOSED, exactly as the lookups above do: a NULL summary, an unknown
// holder or an unknown source answers TRUE. A consumer frees on `false`, so a
// miss must read as "it may hold it".
//
// A SOUND OVER-APPROXIMATION OF THE FLOW, for the same reasons the reason set
// is one: the flow is flow-insensitive, and two locals of one name share one
// row. A CONSUMER THAT ALSO KEYS ON NAMES must not assume the same of its own
// per-name facts: release_decision once kept a name's FIRST declaration depth,
// which under-states the lifetime of a later, shallower local of that name.
bool local_escape_may_hold(const LocalEscapeSummary* summary,
                           const char* holder, const char* source);

// The same question in two parts, for a caller that asks it for many pairs of
// locals. The index of a name costs a search, so such a caller finds the index
// of each name one time. ESCAPE_NO_SLOT means an unknown name or no summary, and
// local_escape_may_hold_at answers TRUE for it.
size_t local_escape_local_index(const LocalEscapeSummary* summary, const char* local);
bool local_escape_may_hold_at(const LocalEscapeSummary* summary, size_t holder, size_t source);

// May an argument of the `go` call summary->go_calls[go_call] hold a value that
// the local at index `local` was bound to? FAILS CLOSED like the lookups above:
// a call or a local that is not recorded answers TRUE.
bool local_escape_go_call_holds(const LocalEscapeSummary* summary, size_t go_call, size_t local);

#endif // LOCAL_ESCAPE_H
