#ifndef PARAM_ESCAPE_H
#define PARAM_ESCAPE_H

// Arena leg — Task 7a: interprocedural param-escape summaries.
//
// Pure static analysis: for every user-defined function F, computes one
// boolean per parameter NAME (flattened across grouped-name VarDeclNodes,
// receiver spliced in as parameter 0 for methods):
//
//     escapes[i] == true  =>  a value reachable from parameter i MAY outlive
//                              the call to F.
//
// Soundness invariant: `true` is always a safe answer (worst case: promote
// to heap, lose the arena optimization). `false` asserts "provably does not
// outlive" — so every construct this module does not precisely understand
// must default to `true`. Under-marking is the only bug class that can
// dangle a pointer; over-marking only costs performance.
//
// See docs/superpowers/specs/2026-07-07-arena-7a-param-escape-summaries-design.md
// for the full design (escape sinks, taint rules, interprocedural fixpoint,
// and the 15-row test matrix this module must satisfy).
//
// Explicitly NOT this module's job: no codegen change, no arena free, no
// allocation-site promotion decision (that is task 7b, which consumes these
// summaries). In the AST, this module writes only FuncDeclNode.escape_slot.

#include "ast.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct ParamEscapeSummary {
    char*  function_name;   // owned
    bool*  escapes;         // length param_count; true = may outlive the call
    size_t param_count;     // number of parameter NAMES (flattened)
    bool   return_escapes;  // does F return a value derived from one of its
                             // own params? (interprocedural fixpoint signal;
                             // also exposed for callers/tests that want it)

    // Does the caller OWN every value F returns? Filled by
    // returns_fresh_compute (include/returns_fresh.h), not by
    // param_escape_analyze, which leaves it false. True only on a positive
    // proof: every return path gives a fresh allocation, a literal, an
    // owned-result shim call, a call to a function that is itself
    // returns_fresh, or a local that holds only such values and escapes only
    // by being returned.
    //
    // NOT the negation of return_escapes. A value from a global, or one that
    // F also stored in a container, carries no parameter taint, so
    // return_escapes reads false for it -- and ARC freed it (finding C2).
    // Anything this analysis cannot prove reads false, and false only leaks.
    bool   returns_fresh;

    // F has a receiver. A bare call `name()` never calls a method, so the
    // ownership lookup skips a method summary that shares the name.
    bool   is_method;

    // The declaration that this summary describes. Borrowed from the program.
    FuncDeclNode* decl;
} ParamEscapeSummary;

typedef struct ParamEscapeResult ParamEscapeResult;
struct ParamEscapeResult {
    ParamEscapeSummary* summaries;   // one per user-defined function/method
    size_t count;
    // The fixpoint hit its cap and every summary is a fail-closed guess.
    // returns_fresh_compute then proves nothing.
    bool fail_closed;
    // A method String or Error of this package or of an earlier one keeps its receiver.
    bool text_method_keeps;
    // The packages that were analysed before this one, or NULL. Only
    // param_escape_call_arguments reads it. Borrowed.
    ParamEscapeResult* earlier;
};

// Analyze every function and method of the files of one package (a method's receiver is
// parameter 0). The files are one unit: a function can call into each of them, in both
// directions. `earlier` has the results of the packages that this one can import, or it is
// NULL. The files of `earlier` must stay alive, because a declaration is known by its address.
// Writes only FuncDeclNode.escape_slot. Returns NULL ONLY on allocation failure;
// a NULL/malformed file adds no summary.
ParamEscapeResult* param_escape_analyze_files(ASTNode* const* files, size_t file_count,
                                              ParamEscapeResult* earlier);
// The same for a package of one file that calls into no other one.
ParamEscapeResult* param_escape_analyze(ASTNode* program);
// Frees `last` and each earlier result.
void param_escape_chain_free(ParamEscapeResult* last);
void param_escape_result_free(ParamEscapeResult* result);

// Lookup helpers. Conservative on a miss, per the soundness contract: an
// unrecognized function name, or an out-of-range parameter index, must not
// be silently treated as "does not escape" by any consumer.
//
// param_escape_lookup returns the FIRST summary named `fn`, which may be a
// method's: a method is stored under its bare name. A call site must not use
// it to resolve a bare call `fn(...)`; that is param_escape_lookup_bare_call,
// which skips methods, because a bare call never calls one.
const ParamEscapeSummary* param_escape_lookup(const ParamEscapeResult* result, const char* fn);
const ParamEscapeSummary* param_escape_lookup_bare_call(const ParamEscapeResult* result,
                                                        const char* fn);
bool param_escape_param_escapes(const ParamEscapeResult* result, const char* fn, size_t param_idx);

// Can a call of the function that `decl` declares give an argument to a method String or Error
// that keeps its receiver, and its summary does not say so? fmt calls these methods, and NULL
// stands for a function of fmt. An earlier package has its summaries from a time when no such
// method was known. True if `result` is NULL or if `decl` has no summary.
bool param_escape_text_method_keeps(const ParamEscapeResult* result, const ASTNode* decl);

// The summary of the function or method that the node `decl` declares. Two methods
// of one name are two declarations, so this lookup does not mix their answers.
// NULL when another package declares `decl`. Then nothing is known, and the caller must
// read it as "escapes".
const ParamEscapeSummary* param_escape_of_decl(const ParamEscapeResult* result,
                                               const ASTNode* decl);

// May the method that `decl` declares keep or return its receiver, or a pointer in it?
// True when `decl` has no summary: NULL, or a method of another package. There
// is no lookup by name, because a name says nothing about the type of the receiver:
// a harmless method of the same name was a false proof (#656).
bool param_escape_method_keeps_receiver(const ParamEscapeResult* result, const ASTNode* decl);

// EscapeHooks.declared_retention, from the finished summaries of this package and the earlier
// ones.
bool param_escape_call_arguments(const ParamEscapeResult* result, const ASTNode* decl,
                                 const bool** out_escapes, size_t* out_count,
                                 bool* out_return_escapes);

// Is every value that a bare call `fn()` returns fresh memory? Only a summary
// with no receiver can match, because a bare call never calls a method. The
// answer is true only when EVERY such summary with that name has returns_fresh.
// A miss is false.
bool param_escape_returns_fresh(const ParamEscapeResult* result, const char* fn);

// Does the caller own the result of a bare call `fn()`? That is
// param_escape_returns_fresh AND no matching summary has return_escapes: fresh
// memory that holds an argument (`return &Holder{p: b}`) is owned, but it is
// not free of the caller's locals, and release_decision's alias scan prunes an
// owned call result whole. A miss is false.
bool param_escape_call_result_is_owned(const ParamEscapeResult* result, const char* fn);

// The same two questions for a call `pkg.F()`, where `decl` declares F in this package or in
// an earlier one. A method answers false, and a declaration with no summary too.
bool param_escape_function_returns_fresh(const ParamEscapeResult* result, const ASTNode* decl);
bool param_escape_function_result_is_owned(const ParamEscapeResult* result, const ASTNode* decl);

#endif // PARAM_ESCAPE_H
