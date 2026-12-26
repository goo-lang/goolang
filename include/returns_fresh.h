#ifndef RETURNS_FRESH_H
#define RETURNS_FRESH_H

// returns_fresh: does the caller OWN every value a function returns?
// (finding C2)
//
// Fills ParamEscapeSummary.returns_fresh, which param_escape_analyze leaves
// false. A separate unit because the proof reads local_escape's reasons, and
// local_escape already depends on param_escape: computing it inside
// param_escape_analyze made the two depend on each other.
//
// `pe` and `le` must come from the same `program`, with `le` computed from
// `pe` (local_escape_analyze(program, pe)). local_escape never reads
// returns_fresh, so computing `le` before this call changes nothing.
//
// FAILS CLOSED. Every summary stays false -- and false only leaks -- when `pe`
// or `le` is NULL, when pe->fail_closed is set, or when the program's
// functions do not line up with pe's summaries by count and name.

#include "ast.h"
#include "local_escape.h"
#include "param_escape.h"

void returns_fresh_compute(ASTNode* program, ParamEscapeResult* pe,
                           const LocalEscapeResult* le);

// Every name that `&name` or a closure capture reaches in `decl`'s body, from
// the SAME walk the freshness proof uses, so the two cannot disagree about
// which locals have their address taken. The names are borrowed from the AST;
// the caller frees the array in *names_out.
//
// Returns false when the walk met a node it does not model. Then any name may
// be one, and the caller must treat every local as address-taken. A function
// with no body takes no address and returns true.
bool returns_fresh_addr_taken(FuncDeclNode* decl, const char*** names_out,
                              size_t* count_out);

// Every struct value `s` of which `decl` takes a field address, `&s.f`, from the
// same walk, with the same rules for the result as above. The freshness proof does
// not read this list: a write through `&s.f` cannot replace s, so a constructor
// that fills a field of its result this way still returns a fresh object.
bool returns_fresh_field_addr_taken(FuncDeclNode* decl, const char*** names_out,
                                    size_t* count_out);

// Every call expression in `decl`'s body, wherever it sits in an expression,
// from the same walk. A callee, `append` included, can write into the array of
// a slice it is passed, so a caller that frees an array's elements needs ALL of
// them, not only the ones at statement level. Closure bodies are not walked:
// a captured local is address-taken (returns_fresh_addr_taken), and a local
// that holds a captured one is refused by escape_core's capture taint. The
// nodes are borrowed from the AST; the caller frees the array in *calls_out.
//
// Returns false when the walk met a node it does not model. Then the list may
// be incomplete, and the caller must assume any array may be written.
bool returns_fresh_calls(FuncDeclNode* decl, ASTNode*** calls_out,
                         size_t* count_out);

// The value that the local `name` holds in all of `decl`, or NULL when the walk
// cannot prove it: the name has one binding in the whole function, no parameter
// or result has it, and no address, method call or closure capture can change
// the variable.
// A closure body is not walked, so the answer does not hold for a name there.
// Neither does the walk know a package variable that the local hides.
const ASTNode* returns_fresh_only_value(FuncDeclNode* decl, const char* name);

#endif // RETURNS_FRESH_H
