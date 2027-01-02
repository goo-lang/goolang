// Arena leg — Task 7a: interprocedural param-escape summaries.
// See include/param_escape.h and
// docs/superpowers/specs/2026-07-07-arena-7a-param-escape-summaries-design.md
// for the design this file implements.
//
// This is a from-scratch module. It intentionally does NOT reuse any of
// src/types/escape_analysis.c's algorithms (that file's EscapeAnalyzer is a
// hollow TODO-stub walker that only handles a handful of node kinds and
// counts *parameter nodes* rather than flattened parameter *names* — wrong
// for the "func f(a, b int)" grouped-name case this task must get right).
// Only the EscapeKind vocabulary name is shared conceptually (this module
// does not even need memory_safety.h — it exposes its own bool escapes[]).

#include "param_escape.h"
#include "escape_core.h"
#include "nonretaining.h"
#include "types.h"
#include "token.h"
#include <stdlib.h>
#include <string.h>

// TaintSet, LocalEnv and the whole body walk now live in
// src/types/escape_core.c. This module keeps only what is its own: the
// function Registry, the interprocedural fixpoint, and the hooks that tell the
// shared engine that a PARAMETER is the source and the FUNCTION is the
// boundary. A slot here is a parameter index.

// are touched — in practice both always share the same n within one
// function's analysis). Returns true if dst changed.

// =============================================================================
// Registry: one FuncInfo per registered AST_FUNC_DECL (ordinary functions and
// methods alike — a method's receiver is already spliced as params[0] by the
// parser, so no special-casing is needed here).
// =============================================================================

typedef struct {
    char*         name;          // owned
    FuncDeclNode* decl;          // borrowed (owned by the AST)
    char**        param_names;   // owned array of owned strings, length param_count
    size_t        param_count;
    bool*         escapes;       // owned, length param_count
    bool          return_escapes;
} FuncInfo;

typedef struct {
    FuncInfo* items;
    size_t    count;
    size_t    capacity;
    // See ParamEscapeResult.text_method_keeps. Only set, never cleared, as each bit of `items`.
    bool      text_method_keeps;
} Registry;

static void registry_free(Registry* reg) {
    if (!reg) return;
    for (size_t i = 0; i < reg->count; i++) {
        FuncInfo* f = &reg->items[i];
        free(f->name);
        for (size_t j = 0; j < f->param_count; j++) free(f->param_names[j]);
        free(f->param_names);
        free(f->escapes);
    }
    free(reg->items);
    reg->items = NULL;
    reg->count = reg->capacity = 0;
}

// Returns false only on allocation failure.
static bool registry_add(Registry* reg, FuncDeclNode* decl) {
    if (reg->count >= reg->capacity) {
        size_t new_cap = reg->capacity ? reg->capacity * 2 : 8;
        FuncInfo* grown = realloc(reg->items, new_cap * sizeof(FuncInfo));
        if (!grown) return false;
        reg->items = grown;
        reg->capacity = new_cap;
    }

    FuncInfo* info = &reg->items[reg->count];
    memset(info, 0, sizeof(*info));
    info->name = xstrdup(decl->name);
    if (!info->name) return false;
    info->decl = decl;

    size_t count = 0;
    for (ASTNode* p = decl->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) continue;
        count += ((VarDeclNode*)p)->name_count;
    }
    info->param_count = count;
    if (count > 0) {
        info->param_names = xcalloc(count, sizeof(char*));
        info->escapes = xcalloc(count, sizeof(bool));
        size_t idx = 0;
        for (ASTNode* p = decl->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* vd = (VarDeclNode*)p;
            for (size_t i = 0; i < vd->name_count; i++) {
                // TWO WALKS OF ONE LIST, and nothing states they must agree.
                // The loop above sized param_names by counting; this one fills
                // it by counting again. If the two ever disagree -- a filter
                // added to one and not the other, an AST mutated in between --
                // this write goes past the end of a calloc'd array. A heap
                // overflow, silent, and shaped like nothing in particular.
                GOO_ASSERT(idx < count);
                info->param_names[idx] = xstrdup(vd->names[i]);
                if (!info->param_names[idx]) return false;
                idx++;
            }
        }
        // The postcondition of the pair: both walks reached the same total.
        // Short is as wrong as long -- it leaves NULL names that every later
        // strcmp reads through.
        GOO_ASSERT(idx == count);
    }
    info->return_escapes = false;
    reg->count++;
    decl->escape_slot = reg->count;
    return true;
}

// The function a bare call `name(...)` reaches. A method is registered under
// its bare name too, and a bare call never calls a method, so a method is
// skipped: taking the first entry NAMED `name` gave `Keep(x, y)` the summary
// of a method Keep declared before the free function, and ARC freed an
// argument the free function had stored (param_escape_test row 31).
static FuncInfo* registry_find_bare_call(Registry* reg, const char* name) {
    if (!reg || !name) return NULL;
    for (size_t i = 0; i < reg->count; i++) {
        if (reg->items[i].decl->receiver) { continue; }
        if (strcmp(reg->items[i].name, name) == 0) { return &reg->items[i]; }
    }
    return NULL;
}

// Registers every top-level AST_FUNC_DECL (ordinary functions and methods).
// Goo has no nested function DECLARATIONS (only func LITERALS, which are not
// AST_FUNC_DECL), so a single walk of the top-level declarations is complete.
// Returns false only on allocation failure; a NULL/non-program AST yields an
// empty (but valid) registry.
static bool collect_functions(Registry* reg, ASTNode* const* files, size_t file_count) {
    FuncCursor at = func_cursor(files, file_count);
    for (FuncDeclNode* fd = func_cursor_next(&at); fd; fd = func_cursor_next(&at)) {
        if (!registry_add(reg, fd)) { return false; }
    }
    return true;
}

// =============================================================================
// Hooks: what makes this pass param_escape rather than one of its siblings
// =============================================================================

// Carried through EscapeCtx.owner. The Registry is here rather than in the
// shared context because only this pass has one.
typedef struct {
    Registry* reg;
    const ParamEscapeResult* earlier;
    bool*     return_escapes;  // accumulator, single bool, only ever set true
} ParamOwner;

// Only a parameter has its own slot here, and it does not get its name through this hook.
// So a bind of that name is a local that shadows it. The environment is flat, and a store
// into the local must not read as a store into the parameter.
static bool param_bind(EscapeCtx* ctx, const char* name, const TaintSet* value) {
    escape_lose_own_slot(ctx, escape_env_find(ctx->env, name));
    return escape_env_add_or_union(ctx->env, name, value);
}

// The interprocedural signal: F returns a value derived from one of its own
// parameters. This is the ONE line by which this pass's walk_stmt differed
// from its two siblings' before the extraction.
static void param_on_return(EscapeCtx* ctx, const TaintSet* value_taint) {
    ParamOwner* own = (ParamOwner*)ctx->owner;
    if (!escape_taint_empty(value_taint)) *own->return_escapes = true;
}

// Read the callee's summary out of the IN-PROGRESS Registry, not out of a
// finished ParamEscapeResult. This pass is computing those summaries, so it
// must see the current iterate of the outer fixpoint — which is exactly why
// this is a hook and not a shared lookup.
static bool param_callee_retention(EscapeCtx* ctx, const char* name,
                                   const bool** out_escapes, size_t* out_count,
                                   bool* out_return_escapes) {
    ParamOwner* own = (ParamOwner*)ctx->owner;
    FuncInfo* callee = registry_find_bare_call(own->reg, name);
    if (!callee) return false;
    *out_escapes = callee->escapes;
    *out_count = callee->param_count;
    *out_return_escapes = callee->return_escapes;
    return true;
}

// The place of `decl` among `count` summaries, or `count`. The declaration can belong to
// another file, so the caller must compare the declaration that it finds there.
static size_t decl_slot(const ASTNode* decl, size_t count) {
    if (!decl || decl->type != AST_FUNC_DECL) { return count; }
    const size_t slot = ((const FuncDeclNode*)decl)->escape_slot;
    return (slot >= 1U && slot <= count) ? slot - 1U : count;
}

// The parameters that the arguments of a call fill. The receiver of a method is parameter 0,
// and it is no argument.
static bool call_arguments(bool is_method, const bool* escapes, size_t param_count,
                           const bool** out_escapes, size_t* out_count) {
    const size_t first = is_method ? (size_t)1 : (size_t)0;
    if (param_count < first) { return false; }
    *out_escapes = (param_count > first) ? &escapes[first] : NULL;
    *out_count = param_count - first;
    return true;
}

// The current iterate for a declaration of this package, as in param_callee_retention.
static bool param_declared_retention(const EscapeCtx* ctx, const ASTNode* decl,
                                     const bool** out_escapes, size_t* out_count,
                                     bool* out_return_escapes) {
    const ParamOwner* own = (const ParamOwner*)ctx->owner;
    const size_t slot = decl_slot(decl, own->reg->count);
    if (slot < own->reg->count && &own->reg->items[slot].decl->base == decl) {
        const FuncInfo* f = &own->reg->items[slot];
        *out_return_escapes = f->return_escapes;
        return call_arguments(f->decl->receiver != NULL, f->escapes, f->param_count, out_escapes,
                              out_count);
    }
    return param_escape_call_arguments(own->earlier, decl, out_escapes, out_count,
                                       out_return_escapes);
}

// Is the summary of `decl` from a time when no text method that keeps its receiver was known?
// True if no package from `last` on has a summary.
static bool summary_is_older(const ParamEscapeResult* last, const ASTNode* decl) {
    for (const ParamEscapeResult* r = last; r; r = r->earlier) {
        if (param_escape_of_decl(r, decl)) { return !r->text_method_keeps; }
    }
    return true;
}

// The current iterate. A function of this package says it in its own summary.
static bool param_text_method_keeps(const EscapeCtx* ctx, const ASTNode* decl) {
    const ParamOwner* own = (const ParamOwner*)ctx->owner;
    if (!own->reg->text_method_keeps && (!own->earlier || !own->earlier->text_method_keeps)) {
        return false;
    }
    const size_t slot = decl_slot(decl, own->reg->count);
    const bool here = slot < own->reg->count && &own->reg->items[slot].decl->base == decl;
    return !decl || (!here && summary_is_older(own->earlier, decl));
}

static const EscapeHooks PARAM_HOOKS = {
    .bind = param_bind,
    // No expression is a source here: the sources are parameter NAMES, seeded
    // into the environment before the walk starts.
    .expr_source_slot = NULL,
    .on_return = param_on_return,
    .callee_retention = param_callee_retention,
    .declared_retention = param_declared_retention,
    .text_method_keeps = param_text_method_keeps,
    // At FUNCTION granularity a defer'd call runs as part of F's own teardown,
    // before the frame is gone, so it is an ordinary call rather than a
    // handover to a possibly-outlasting context. block_escape must answer
    // differently because its boundary closes first.
    .defer_is_like_go = false,
};

// Sink #2 (store to a non-local location). `lhs` is the assignment target;
// `rhs_taint` is the already-computed taint of the value being stored.
// Assigning to a bare identifier that is a plain local of F (a param, or a
// var/:= declared inside F) is PROPAGATION, not escape. The blank identifier
// `_` is a pure discard: neither a sink nor a local. Everything else — a
// global/enclosing-scope identifier, or any non-identifier lvalue (*p,
// obj.field, arr[k], a slice expression, ...) — is conservatively a sink,
// regardless of whether that lvalue's own base happens to itself be a plain
// local (see the design's sink #2 wording; treating every non-identifier
// lvalue as a sink over-approximates a small number of cases where a field
// of a genuinely local struct is stored through — documented as a known
// conservative simplification, not fixed here).

// Sink #5 (retaining call argument) + the call-result taint rule. Also
// applies to a call reached as a bare expression statement (result
// discarded) since the sink fires purely from argument passing.

// Sink #4 (goroutine). Every argument of the launched call escapes
// unconditionally, independent of the callee's own summary. A func-literal
// callee's OWN captures still sink via escape_expr_taint's AST_FUNC_LIT case
// (sink #3) when we evaluate call->function below — that is a distinct
// mechanism from "every argument of this call" and both can fire together.

// A defer'd call executes synchronously as part of F's own teardown, before
// F's frame is gone — unlike `go`, it does not hand the value to a
// possibly-outlasting concurrent context. Not explicitly enumerated as its
// own sink kind in the design; treated the same as an ordinary call
// expression statement (sink #5 only, not the unconditional sink #4
// treatment `go` gets). Documented judgment call — see task report.

// Seeds/updates locals for a VarDeclNode or ConstDeclNode-shaped
// names/name_count/values triple (var_decl, short_var_decl, and const_decl
// all share this shape). A value-list shorter than the name list (grouped
// no-initializer decl, or a single multi-return call destructured across
// several names) is handled by giving every name the UNION of all provided
// values' taint — imprecise when names don't line up 1:1 with values, but
// safe (never under-marks).

// Borrowed pointers into the declaration's AST: the array is owned by the
// caller, the strings are not. Returns the count, and NULL in *out when 0.
// Synthetic `_N` names are the parser's placeholders for UNNAMED results, and
// `_` is a discard, so neither is a variable a bare `return` can read.
static size_t collect_result_names(const FuncDeclNode* decl, char*** out) {
    *out = NULL;
    const ASTNode* const results = decl ? result_list_fields(decl->return_type) : NULL;
    size_t cap = 0;
    for (const ASTNode* fld = results; fld; fld = fld->next) {
        if (fld->type == AST_VAR_DECL) { cap += ((const VarDeclNode*)fld)->name_count; }
    }
    if (cap == 0U) { return 0; }
    char** names = calloc(cap, sizeof(char*));
    // Fail closed is not available here: without the names, a bare return is
    // blind. Abort rather than under-mark.
    GOO_ASSERT(names != NULL);
    size_t n = 0;
    for (const ASTNode* fld = results; fld; fld = fld->next) {
        if (fld->type != AST_VAR_DECL) { continue; }
        const VarDeclNode* vd = (const VarDeclNode*)fld;
        for (size_t i = 0; vd->names && i < vd->name_count; i++) {
            char* nm = vd->names[i];
            if (!nm || strcmp(nm, "_") == 0 || is_synthetic_result_name(nm)) { continue; }
            names[n++] = nm;
        }
    }
    if (n == 0U) {
        free(names);
        return 0;
    }
    *out = names;
    return n;
}

// Runs F's intraprocedural taint analysis to a LOCAL fixpoint (the taint map
// only grows, so repeating the whole-body walk until it stops changing is
// sound — this also handles for-loop back-edges, since a second pass
// re-encounters the loop body with the previous pass's taint already
// applied). Sinks accumulate monotonically into local_reasons/
// local_return_escapes across passes; re-firing an already-fired sink is
// harmless.
static void analyze_function_body(Registry* reg, const ParamEscapeResult* earlier, FuncInfo* f,
                                  EscapeReasons* local_reasons, bool* local_return_escapes) {
    LocalEnv env = {0};
    for (size_t i = 0; i < f->param_count; i++) {
        TaintSet seed = escape_taint_new(f->param_count);
        // escape_taint_new uses a bare calloc and can hand back a NULL bits
        // with a non-zero n. param_count is > 0 here, because this loop ran.
        GOO_ASSERT(seed.bits != NULL);
        seed.bits[i] = true;
        escape_env_add_or_union(&env, f->param_names[i], &seed);
        escape_taint_free(&seed);
        LocalVar* param = escape_env_find(&env, f->param_names[i]);
        if (param) {    // NULL after a failed allocation, and the parameter then has no exemption
            param->own_slot = i;
        }
    }

    // Named results are locals that a bare `return` reads back. Seeding them
    // with an empty taint keeps `r = p` a propagation into `r` instead of a
    // global store, so the taint is still there for the bare return to report.
    char** result_names = NULL;
    size_t result_count = collect_result_names(f->decl, &result_names);
    for (size_t i = 0; i < result_count; i++) {
        TaintSet empty = escape_taint_new(f->param_count);
        escape_env_add_or_union(&env, result_names[i], &empty);
        escape_taint_free(&empty);
    }

    ParamOwner own = {
        .reg = reg,
        .earlier = earlier,
        .return_escapes = local_return_escapes,
    };
    EscapeCtx ctx = {
        .env = &env,
        .slot_count = f->param_count,
        .reasons = local_reasons,
        .hooks = &PARAM_HOOKS,
        .owner = &own,
        .result_names = result_names,
        .result_count = result_count,
    };

    // Defensive backstop, not the termination argument: the taint map is a
    // finite monotone lattice (#locals * #params bits), so the while(changed)
    // loop below always terminates on its own. This cap only guards against
    // an implementation bug turning that into an infinite loop.
    const size_t MAX_LOCAL_PASSES = 4096;
    bool changed = true;
    size_t pass = 0;
    while (changed) {
        changed = false;
        pass++;
        if (pass > MAX_LOCAL_PASSES) {
            for (size_t i = 0; i < f->param_count; i++) local_reasons[i] = ESCAPE_REASON_UNCLASSIFIED;
            *local_return_escapes = true;
            break;
        }
        if (f->decl->body) escape_walk_stmt(&ctx, f->decl->body, &changed);
    }

    free(result_names);
    escape_env_free(&env);
}

// =============================================================================
// Public API
// =============================================================================

// Does fmt call `f` on an argument, and does `f` keep its receiver? A result that comes from the
// receiver (`return e.msg`) goes to fmt, which reads it and keeps nothing.
static bool is_text_method_that_keeps(const FuncInfo* f, const EscapeReasons* reasons) {
    return f->decl->receiver && f->param_count == 1U
           && (strcmp(f->name, "String") == 0 || strcmp(f->name, "Error") == 0)
           && (reasons[0] & ~(EscapeReasons)ESCAPE_REASON_RETURN) != 0U;
}

ParamEscapeResult* param_escape_analyze(ASTNode* program) {
    return param_escape_analyze_files(&program, 1, NULL);
}

ParamEscapeResult* param_escape_analyze_files(ASTNode* const* files, size_t file_count,
                                              ParamEscapeResult* earlier) {
    Registry reg = {0};
    if (!collect_functions(&reg, files, file_count)) {
        registry_free(&reg);
        return NULL;
    }

    size_t total_bits = 0;
    for (size_t i = 0; i < reg.count; i++) total_bits += reg.items[i].param_count;
    // Cap is a bug-catcher, not the termination argument (see design doc):
    // the interprocedural lattice is finite and strictly monotone (only
    // false->true), so at most total_bits + reg.count individual fields can
    // ever flip; one full pass with no flips means we're done. Comfortable
    // margin added on top.
    size_t cap = total_bits + reg.count + 8;

    bool changed = true;
    size_t iterations = 0;
    bool hit_cap = false;
    while (changed) {
        changed = false;
        iterations++;
        bool fail_closed = iterations > cap;
        if (fail_closed) { hit_cap = true; }

        for (size_t fi = 0; fi < reg.count; fi++) {
            FuncInfo* f = &reg.items[fi];
            EscapeReasons* local_reasons = f->param_count ? calloc(f->param_count, sizeof(EscapeReasons)) : NULL;
            if (f->param_count && !local_reasons) {
                registry_free(&reg);
                return NULL;
            }
            bool local_return_escapes = false;

            if (fail_closed) {
                // Cap hit: fail CLOSED — mark every remaining param of every
                // function escaping, never open. This should be
                // unreachable for a correct implementation; see the
                // monotone-bound argument above.
                for (size_t i = 0; i < f->param_count; i++) local_reasons[i] = ESCAPE_REASON_UNCLASSIFIED;
                local_return_escapes = true;
            } else {
                analyze_function_body(&reg, earlier, f, local_reasons, &local_return_escapes);
            }

            for (size_t i = 0; i < f->param_count; i++) {
                if (local_reasons[i] != ESCAPE_REASON_NONE && !f->escapes[i]) {
                    f->escapes[i] = true;
                    changed = true;
                }
            }
            if (!reg.text_method_keeps && is_text_method_that_keeps(f, local_reasons)) {
                reg.text_method_keeps = true;
                changed = true;
            }
            if (local_return_escapes && !f->return_escapes) {
                f->return_escapes = true;
                changed = true;
            }

            free(local_reasons);
        }

        if (fail_closed) break;
    }

    ParamEscapeResult* result = xmalloc(sizeof(ParamEscapeResult));
    if (!result) {
        registry_free(&reg);
        return NULL;
    }
    result->count = reg.count;
    result->earlier = earlier;
    result->text_method_keeps = reg.text_method_keeps || (earlier && earlier->text_method_keeps);
    result->summaries = NULL;
    if (reg.count > 0) {
        result->summaries = calloc(reg.count, sizeof(ParamEscapeSummary));
        if (!result->summaries) {
            free(result);
            registry_free(&reg);
            return NULL;
        }
    }

    for (size_t i = 0; i < reg.count; i++) {
        ParamEscapeSummary* s = &result->summaries[i];
        s->function_name = xstrdup(reg.items[i].name);
        s->param_count = reg.items[i].param_count;
        s->return_escapes = reg.items[i].return_escapes;
        s->is_method = reg.items[i].decl->receiver != NULL;
        s->decl = reg.items[i].decl;
        s->escapes = NULL;
        if (s->param_count > 0) {
            s->escapes = calloc(s->param_count, sizeof(bool));
            if (s->escapes) {
                memcpy(s->escapes, reg.items[i].escapes, s->param_count * sizeof(bool));
            }
        }
        if (!s->function_name || (s->param_count > 0 && !s->escapes)) {
            // Allocation failure partway through: free what we have and bail.
            param_escape_result_free(result);
            registry_free(&reg);
            return NULL;
        }
    }

    // returns_fresh_compute (src/types/returns_fresh.c) reads this and leaves
    // every returns_fresh false: the summaries above are then a fail-closed
    // guess, and false only leaks.
    result->fail_closed = hit_cap;

    registry_free(&reg);
    return result;
}

void param_escape_chain_free(ParamEscapeResult* last) {
    while (last) {
        ParamEscapeResult* earlier = last->earlier;
        param_escape_result_free(last);
        last = earlier;
    }
}

void param_escape_result_free(ParamEscapeResult* result) {
    if (!result) return;
    for (size_t i = 0; i < result->count; i++) {
        free(result->summaries[i].function_name);
        free(result->summaries[i].escapes);
    }
    free(result->summaries);
    free(result);
}

const ParamEscapeSummary* param_escape_lookup(const ParamEscapeResult* result, const char* fn) {
    if (!result || !fn) return NULL;
    for (size_t i = 0; i < result->count; i++) {
        if (result->summaries[i].function_name && strcmp(result->summaries[i].function_name, fn) == 0) {
            return &result->summaries[i];
        }
    }
    return NULL;
}

const ParamEscapeSummary* param_escape_lookup_bare_call(const ParamEscapeResult* result,
                                                        const char* fn) {
    if (!result || !fn) { return NULL; }
    for (size_t i = 0; i < result->count; i++) {
        const ParamEscapeSummary* s = &result->summaries[i];
        if (s->is_method) { continue; }
        if (s->function_name && strcmp(s->function_name, fn) == 0) { return s; }
    }
    return NULL;
}

const ParamEscapeSummary* param_escape_of_decl(const ParamEscapeResult* result,
                                               const ASTNode* decl) {
    if (!result) { return NULL; }
    const size_t slot = decl_slot(decl, result->count);
    const bool found = slot < result->count && &result->summaries[slot].decl->base == decl;
    return found ? &result->summaries[slot] : NULL;
}

bool param_escape_param_escapes(const ParamEscapeResult* result, const char* fn, size_t param_idx) {
    const ParamEscapeSummary* s = param_escape_lookup(result, fn);
    if (!s) return true;              // unknown function: conservative miss
    if (param_idx >= s->param_count) return true; // out of range: conservative miss
    return s->escapes[param_idx];
}

bool param_escape_method_keeps_receiver(const ParamEscapeResult* result, const ASTNode* decl) {
    // Parameter 0 is the receiver, and return_escapes covers `return t`.
    const ParamEscapeSummary* s = param_escape_of_decl(result, decl);
    return !s || !s->is_method || s->param_count == 0U || s->escapes[0] || s->return_escapes;
}

// The summary of `decl` in this package or in an earlier one, or NULL.
static const ParamEscapeSummary* summary_in_packages(const ParamEscapeResult* result,
                                                     const ASTNode* decl) {
    const ParamEscapeSummary* s = NULL;
    for (const ParamEscapeResult* r = result; r && !s; r = r->earlier) {
        s = param_escape_of_decl(r, decl);
    }
    return s;
}

bool param_escape_text_method_keeps(const ParamEscapeResult* result, const ASTNode* decl) {
    return !result || (result->text_method_keeps && (!decl || summary_is_older(result, decl)));
}

bool param_escape_call_arguments(const ParamEscapeResult* result, const ASTNode* decl,
                                 const bool** out_escapes, size_t* out_count,
                                 bool* out_return_escapes) {
    const ParamEscapeSummary* s = summary_in_packages(result, decl);
    if (!s) { return false; }
    *out_return_escapes = s->return_escapes;
    return call_arguments(s->is_method, s->escapes, s->param_count, out_escapes, out_count);
}

bool param_escape_function_returns_fresh(const ParamEscapeResult* result, const ASTNode* decl) {
    const ParamEscapeSummary* s = summary_in_packages(result, decl);
    return s && !s->is_method && s->returns_fresh;
}

bool param_escape_function_result_is_owned(const ParamEscapeResult* result, const ASTNode* decl) {
    const ParamEscapeSummary* s = summary_in_packages(result, decl);
    return s && !s->is_method && s->returns_fresh && !s->return_escapes;
}

// Every summary a bare call `fn()` could mean must pass `want_owned`'s test.
static bool every_bare_callee(const ParamEscapeResult* result, const char* fn, bool want_owned) {
    if (!result || !fn) { return false; }
    bool found = false;
    for (size_t i = 0; i < result->count; i++) {
        const ParamEscapeSummary* s = &result->summaries[i];
        if (s->is_method) { continue; }
        if (!s->function_name || strcmp(s->function_name, fn) != 0) { continue; }
        if (!s->returns_fresh) { return false; }
        if (want_owned && s->return_escapes) { return false; }
        found = true;
    }
    return found;
}

bool param_escape_returns_fresh(const ParamEscapeResult* result, const char* fn) {
    return every_bare_callee(result, fn, false);
}

bool param_escape_call_result_is_owned(const ParamEscapeResult* result, const char* fn) {
    return every_bare_callee(result, fn, true);
}
