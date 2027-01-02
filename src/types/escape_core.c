// The taint-propagation engine shared by param_escape, block_escape and
// local_escape. See include/escape_core.h for the contract, the soundness
// invariant, and the two drift defects that motivated the extraction.
//
// PROVENANCE: every function below was lifted from src/types/block_escape.c,
// which held the most complete copy (it is the only pass with expression-level
// sources). The bodies are byte-faithful to it apart from the four hook sites,
// each of which carries its own comment. param_escape.c and local_escape.c
// each held a near-identical copy; the differences were measured before the
// move, and all of them are now hooks:
//
//   walk_stmt         200 lines. param differed by ONE line (the return
//                     signal); local differed only by which bind function it
//                     called, at five sites.
//   expr_taint        param and local differed from block ONLY by block's
//                     three source arms. They have no expression sources.
//   call_taint        differed only by where the callee summary comes from.
//   handle_go_call    byte-identical in all three.
//   assign_to_lvalue  differed only by the slot-count field name.
//   the taint set and LocalEnv helpers were byte-identical in all three.

#include "escape_core.h"
#include "nonretaining.h"
#include "types.h"
#include <stdlib.h>
#include <string.h>

// =============================================================================
// TaintSet
// =============================================================================

TaintSet escape_taint_new(size_t n) {
    TaintSet t;
    t.n = n;
    // EVERY set has storage, an empty one included: xcalloc exits rather than
    // return NULL, and width 0 still gets one byte. Every reader indexes bits
    // with no NULL check, and gcc's analyzer cannot tie a NULL bits to n == 0
    // across the union and mark loops.
    t.bits = xcalloc((n != 0U) ? n : 1U, sizeof(bool));
    return t;
}

void escape_taint_free(TaintSet* t) {
    if (!t) return;
    free(t->bits);
    t->bits = NULL;
    t->n = 0;
}

bool escape_taint_empty(const TaintSet* t) {
    // escape_taint_new uses a bare calloc, so a non-empty set CAN carry a NULL
    // bits pointer if that allocation failed. Every reader below indexes it
    // unconditionally. The loop is safe when n is 0; it is the n > 0 case with
    // no storage that reads through NULL.
    GOO_ASSERT(t->n == 0 || t->bits != NULL);
    for (size_t i = 0; i < t->n; i++) {
        if (t->bits[i]) return false;
    }
    return true;
}

bool escape_taint_union_into(TaintSet* dst, const TaintSet* src) {
    // "Sized to the CURRENT unit's slot count and never resized, so every taint
    // set within one unit's analysis shares that width" -- include/escape_core.h.
    // The min() below is the production fallback that keeps a violation from
    // running off the end. It is ALSO what makes a violation invisible: two sets
    // of different widths union silently and lose the tail. The assert is what
    // notices, and the min is what still protects when it is compiled out.
    GOO_ASSERT(dst->n == src->n);
    GOO_ASSERT((dst->bits != NULL) && (src->bits != NULL));
    bool changed = false;
    size_t n = dst->n < src->n ? dst->n : src->n;
    for (size_t i = 0; i < n; i++) {
        if (src->bits[i] && !dst->bits[i]) {
            dst->bits[i] = true;
            changed = true;
        }
    }
    return changed;
}

TaintSet escape_taint_copy(const TaintSet* src) {
    TaintSet t = escape_taint_new(src->n);
    if (t.bits && src->bits) memcpy(t.bits, src->bits, src->n * sizeof(bool));
    return t;
}

TaintSet escape_taint_all(size_t n) {
    TaintSet t = escape_taint_new(n);
    GOO_ASSERT(n == 0 || t.bits != NULL);
    for (size_t i = 0; i < n; i++) t.bits[i] = true;
    return t;
}

// =============================================================================
// LocalEnv
// =============================================================================

void escape_env_free(LocalEnv* env) {
    for (size_t i = 0; i < env->count; i++) {
        free(env->vars[i].name);
        escape_taint_free(&env->vars[i].taint);
    }
    free(env->vars);
    env->vars = NULL;
    env->count = env->capacity = 0;
}

LocalVar* escape_env_find(LocalEnv* env, const char* name) {
    for (size_t i = 0; i < env->count; i++) {
        if (strcmp(env->vars[i].name, name) == 0) return &env->vars[i];
    }
    return NULL;
}

bool escape_env_add_or_union(LocalEnv* env, const char* name, const TaintSet* value) {
    LocalVar* lv = escape_env_find(env, name);
    if (lv) {
        return escape_taint_union_into(&lv->taint, value);
    }
    if (env->count >= env->capacity) {
        size_t new_cap = env->capacity ? env->capacity * 2 : 8;
        LocalVar* grown = realloc(env->vars, new_cap * sizeof(LocalVar));
        if (!grown) return false;
        env->vars = grown;
        env->capacity = new_cap;
    }
    env->vars[env->count].name = xstrdup(name);
    env->vars[env->count].taint = escape_taint_copy(value);
    env->vars[env->count].own_slot = ESCAPE_NO_SLOT;
    env->count++;
    return true;
}

// =============================================================================
// Accumulator
// =============================================================================

// An empty reason set is raised to UNCLASSIFIED rather than dropped. A mark
// that records no reason would leave the slot reading "does not escape", and a
// release consumer frees on that answer. Losing precision is the safe failure;
// losing the mark is the one that dangles a pointer.
static inline EscapeReasons reason_or_unclassified(EscapeReasons why) {
    // Executable form of the paragraph above. A mark whose reason set came back
    // empty reads as "does not escape" downstream, and release_decision frees
    // on that answer -- which is the dangling-pointer failure, not the
    // imprecise one.
    EscapeReasons out = why ? why : ESCAPE_REASON_UNCLASSIFIED;
    GOO_ASSERT(out != ESCAPE_REASON_NONE);
    return out;
}

// THE ONLY NAME TABLE FOR EscapeReasons. Both readers -- local_escape_test's
// failure output and codegen's GOO_ARC_DEBUG line -- come through here, so a
// reason added to the header without a name here is caught by that test's
// ESCAPE_REASON_ALL case rather than by a reader silently printing a gap.
//
// Order is BIT ORDER, not alphabetical, so a printed set reads the same way
// twice and can be diffed between two runs.
const char* escape_reason_names(EscapeReasons why, char* buf, size_t n) {
    static const struct { EscapeReasons bit; const char* name; } NAMES[] = {
        { ESCAPE_REASON_UNCLASSIFIED,    "UNCLASSIFIED"    },
        { ESCAPE_REASON_RETURN,          "RETURN"          },
        { ESCAPE_REASON_GLOBAL_STORE,    "GLOBAL_STORE"    },
        { ESCAPE_REASON_CONTAINER_STORE, "CONTAINER_STORE" },
        { ESCAPE_REASON_SUBSCRIPT_STORE, "SUBSCRIPT_STORE" },
        { ESCAPE_REASON_CALL_RETAIN,     "CALL_RETAIN"     },
        { ESCAPE_REASON_CALLEE_VALUE,    "CALLEE_VALUE"    },
        { ESCAPE_REASON_GO_ARG,          "GO_ARG"          },
        { ESCAPE_REASON_DEFER_ARG,       "DEFER_ARG"       },
        { ESCAPE_REASON_CHAN_SEND,       "CHAN_SEND"       },
        { ESCAPE_REASON_CLOSURE_CAPTURE, "CLOSURE_CAPTURE" },
        { ESCAPE_REASON_CALL_OPAQUE,     "CALL_OPAQUE"     },
        { ESCAPE_REASON_CALL_VARIADIC,   "CALL_VARIADIC"   },
        { ESCAPE_REASON_GO_SHARED,       "GO_SHARED"       },
    };
    if (!buf || n == 0) return "";
    buf[0] = '\0';

    size_t used = 0;
    const char* sep = "";
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
        if (!(why & NAMES[i].bit)) continue;
        // Truncate rather than overrun: stop the moment the next name plus its
        // separator would not fit, leaving what is already written intact.
        size_t need = strlen(sep) + strlen(NAMES[i].name);
        if (used + need + 1 > n) break;
        memcpy(buf + used, sep, strlen(sep));
        used += strlen(sep);
        memcpy(buf + used, NAMES[i].name, strlen(NAMES[i].name));
        used += strlen(NAMES[i].name);
        buf[used] = '\0';
        sep = "|";
    }
    if (used == 0) {
        // NONE and "the buffer was too small for even the first name" are not
        // the same thing, but both leave nothing to print. NONE is the honest
        // answer for a zero set, and a set this narrow cannot arise from a
        // caller that sized its buffer with ESCAPE_REASON_NAMES_MAX.
        const char* none = (why == ESCAPE_REASON_NONE) ? "NONE" : "?";
        size_t len = strlen(none);
        if (len + 1 <= n) memcpy(buf, none, len + 1);
    }
    return buf;
}

void escape_mark(EscapeCtx* ctx, const TaintSet* t, EscapeReasons why) {
    // ESCAPE_REASON_ALL is (1<<14)-1 (include/escape_core.h). A bit outside it
    // is a reason with no row in the name table, so escape_reasons_name() would
    // print a set that does not mention it, and every census taken from that
    // output would undercount in a way no row check can see.
    GOO_ASSERT((why & ~ESCAPE_REASON_ALL) == 0);
    why = reason_or_unclassified(why);
    // Same width invariant as escape_taint_union_into, and the same trade: the
    // assert notices, the min still protects. A taint set narrower than the
    // context means some slot silently never gets marked, which is the
    // unsound direction -- a missed escape, not a false one.
    GOO_ASSERT(t->n == ctx->slot_count);
    GOO_ASSERT(t->bits != NULL);
    size_t n = t->n < ctx->slot_count ? t->n : ctx->slot_count;
    for (size_t i = 0; i < n; i++) {
        if (t->bits[i]) ctx->reasons[i] |= why;
    }
}

void escape_mark_all(EscapeCtx* ctx, EscapeReasons why) {
    GOO_ASSERT((why & ~ESCAPE_REASON_ALL) == 0);
    why = reason_or_unclassified(why);
    for (size_t i = 0; i < ctx->slot_count; i++) ctx->reasons[i] |= why;
}

// Slot of an expression that is ITSELF a source, or ESCAPE_NO_SLOT.
//
// Only block_escape installs this hook: its sources are allocation sites,
// which are expressions. A parameter and a local are bound to NAMES, so
// param_escape and local_escape leave it NULL and every arm below falls
// through to the ordinary recursion — which is exactly what their hand-written
// copies did.
static size_t source_slot(EscapeCtx* ctx, ASTNode* expr) {
    size_t slot = ESCAPE_NO_SLOT;
    if (ctx->hooks->expr_source_slot
        && ctx->hooks->expr_source_slot(ctx, expr, &slot)) {
        return slot;
    }
    return ESCAPE_NO_SLOT;
}

static bool is_assign_op(TokenType op);
typedef struct StoredValue StoredValue;
static void assign_to_lvalue(EscapeCtx* ctx, ASTNode* lhs, const StoredValue* stored,
                             bool* env_changed);
static TaintSet call_taint(EscapeCtx* ctx, CallExprNode* call);
static void handle_go_call(EscapeCtx* ctx, ASTNode* call_node, EscapeReasons why);
static void handle_defer_call(EscapeCtx* ctx, ASTNode* call_node);
static bool type_is_scalar(const Type* t);

static bool is_assign_op(TokenType op) {
    switch (op) {
        case TOKEN_ASSIGN:
        case TOKEN_PLUS_ASSIGN:
        case TOKEN_MINUS_ASSIGN:
        case TOKEN_MUL_ASSIGN:
        case TOKEN_DIV_ASSIGN:
        case TOKEN_MOD_ASSIGN:
        case TOKEN_AND_ASSIGN:
        case TOKEN_OR_ASSIGN:
        case TOKEN_XOR_ASSIGN:
        case TOKEN_LSHIFT_ASSIGN:
        case TOKEN_RSHIFT_ASSIGN:
        case TOKEN_AND_NOT_ASSIGN:
            return true;
        default:
            return false;
    }
}

// Mark what the PARTS of an assignment target keep: every subscript, and what a
// call keeps. See sink #2b below for why. Recursive so that `m[a][b] = v` marks
// both `a` and `b`, and so that a subscript buried under a field selector
// (`obj.field[k] = v`) is still seen.
//
// A CALL IN THE TARGET RUNS. `*hold(p) = v` and `*p.num() = v` can keep p as any
// other call can, so the call goes to the ordinary walk for its sinks (rows 78 and
// 79). Its result is a place that this statement writes to, and is not stored.
//
// Deliberately marks only the INDEX, never a variable that is the base. `m[k] = v` stores into m,
// which says nothing about whether m itself outlives the boundary — that is
// decided by how m is used elsewhere. Marking the base would over-mark every
// container assignment and cost most of the analysis's precision.
//
// A MAP WITH STRING KEYS KEEPS NOTHING. Each entry has its own copy of the bytes
// (goo_strkey_copy, src/runtime/runtime.c), whichever setter made it. The
// question is about the key type of the MAP. A string in a
// `map[interface{}]int` is boxed with its pointer, and a struct key keeps the
// pointers of its fields, so both still mark. The index is walked in any case,
// because a call in it has sinks of its own.
static bool map_copies_key(const ASTNode* container) {
    const Type* t = container ? container->node_type : NULL;
    if (!t || t->kind != TYPE_MAP) { return false; }
    const Type* key = t->data.map.key_type;
    return key && key->kind == TYPE_STRING;
}

static void mark_lvalue_parts(EscapeCtx* ctx, ASTNode* lhs) {
    if (!lhs) return;
    switch (lhs->type) {
        case AST_INDEX_EXPR: {
            IndexExprNode* ie = (IndexExprNode*)lhs;
            TaintSet idx = escape_expr_taint(ctx, ie->index);
            if (!map_copies_key(ie->expr)) {
                escape_mark(ctx, &idx, ESCAPE_REASON_SUBSCRIPT_STORE);
            }
            escape_taint_free(&idx);
            mark_lvalue_parts(ctx, ie->expr);
            break;
        }
        case AST_SELECTOR_EXPR:
            mark_lvalue_parts(ctx, ((SelectorExprNode*)lhs)->expr);
            break;
        case AST_UNARY_EXPR:
            mark_lvalue_parts(ctx, ((UnaryExprNode*)lhs)->operand);
            break;
        case AST_IDENTIFIER:
            break;
        default: {
            TaintSet place = escape_expr_taint(ctx, lhs);
            escape_taint_free(&place);
            break;
        }
    }
}

static bool var_decl_list_has(const ASTNode* list, const char* name) {
    for (const ASTNode* p = list; p; p = p->next) {
        if (p->type != AST_VAR_DECL) {
            continue;
        }
        const VarDeclNode* vd = (const VarDeclNode*)p;
        for (size_t i = 0; vd->names && i < vd->name_count; i++) {
            if (vd->names[i] && strcmp(vd->names[i], name) == 0) {
                return true;
            }
        }
    }
    return false;
}

// Is `name` a parameter (the receiver included) or a named result of `func`?
// A NULL func answers false. That is right for a pass that seeds these names into
// its own environment (param_escape), or that has no function (block_escape).
static bool func_binds_name(const FuncDeclNode* func, const char* name) {
    if (!func) {
        return false;
    }
    if (var_decl_list_has(func->params, name)) {
        return true;
    }
    return var_decl_list_has(result_list_fields(func->return_type), name);
}

// The environment entry of the variable that `id` names, or NULL when that
// variable is not a plain local of this unit.
//
// THE NAME ALONE DOES NOT ANSWER THIS. The environment is flat, and in
//
//     { g := 1; use(g) }
//     g = x               // the package variable
//
// it holds the inner `g`. A store of x that goes to that entry marks nothing,
// and the release plan then frees x while the package variable holds it. A
// named result has the same problem in a pass that keeps results out of the
// environment (EscapeCtx.func), and so has a local from outside an arena block
// (EscapeCtx.min_arena_depth).
static LocalVar* named_local(EscapeCtx* ctx, const IdentifierNode* id) {
    if (id->arena_depth < ctx->min_arena_depth) { return NULL; }
    switch (id->binding) {
        case IDENT_BLOCK_SCOPE:
            break;
        case IDENT_FUNCTION_SCOPE:
            if (func_binds_name(ctx->func, id->name)) { return NULL; }
            break;
        case IDENT_UNRESOLVED:
        case IDENT_PACKAGE_LEVEL:
        default:
            return NULL;
    }
    return escape_env_find(ctx->env, id->name);
}

// Is `part` the type `whole`, or a part of it that has no pointer before it?
static bool type_has_part(const Type* whole, const Type* part) {
    if (!whole || type_equals(whole, part)) { return true; }
    if (whole->kind == TYPE_ARRAY) { return type_has_part(whole->data.array.element_type, part); }
    if (whole->kind != TYPE_STRUCT) { return false; }
    for (size_t i = 0; i < whole->data.struct_type.field_count; i++) {
        if (type_has_part(whole->data.struct_type.fields[i].type, part)) { return true; }
    }
    return false;
}

// More struct types than this on one path answer "can point".
enum { MAX_POINTED_TYPES = 16 };

// Can a value of type `t` lead to an address inside an array of `elem`? `seen` holds the
// structs of this walk, which can contain themselves. An interface, a function, a channel and
// an unknown type fail closed, because they can hold any value. So does a struct with no
// fields, which can be a type that is not complete yet.
static bool type_may_point_into(const Type* t, const Type* elem, const Type** seen, size_t* seen_count) {
    if (!t) { return true; }
    if (type_is_scalar(t)) { return false; }
    switch (t->kind) {
        case TYPE_STRING:
            return false;
        case TYPE_POINTER:
            return type_has_part(elem, t->data.pointer.pointee_type)
                || type_may_point_into(t->data.pointer.pointee_type, elem, seen, seen_count);
        case TYPE_SLICE:
            return type_has_part(elem, t->data.slice.element_type)
                || type_may_point_into(t->data.slice.element_type, elem, seen, seen_count);
        case TYPE_ARRAY:
            return type_may_point_into(t->data.array.element_type, elem, seen, seen_count);
        case TYPE_MAP:
            return type_may_point_into(t->data.map.key_type, elem, seen, seen_count)
                || type_may_point_into(t->data.map.value_type, elem, seen, seen_count);
        case TYPE_STRUCT:
            for (size_t i = 0; i < *seen_count; i++) {
                if (type_equals(seen[i], t)) { return false; }
            }
            if (*seen_count == MAX_POINTED_TYPES || t->data.struct_type.field_count == 0U) { return true; }
            seen[(*seen_count)++] = t;
            for (size_t i = 0; i < t->data.struct_type.field_count; i++) {
                if (type_may_point_into(t->data.struct_type.fields[i].type, elem, seen, seen_count)) {
                    return true;
                }
            }
            return false;
        default:
            return true;
    }
}

// Can an element of this container hold an address inside the container's own array? After
// `xs[1] = T{sub: xs[:1]}`, an append that moves the elements releases the array that the new
// one still points into (#888). A map has no array that moves, and nothing releases the array
// of an array variable.
static bool may_hold_own_array(const Type* container) {
    if (!container) { return true; }
    if (container->kind != TYPE_SLICE) { return false; }
    const Type* elem = container->data.slice.element_type;
    const Type* seen[MAX_POINTED_TYPES];
    size_t seen_count = 0;
    return !elem || type_may_point_into(elem, elem, seen, &seen_count);
}

// THE SELF-STORE RULE — is `lhs` an index of a plain local, and which one?
//
// `m[k] = m[k] + x` stores m's OWN contents back into m. That says nothing about
// whether m outlives the boundary, but the right side carries m's bit out of the
// AST_INDEX_EXPR arm, and the store sink below marked m on account of it.
// docs/adr/0002-measurements/t4_self_store_findings.md has the measurement.
//
// NULL when the rule does not apply: for a non-index lvalue, for a compound base
// (`obj.field[k]`), for a base that is not a plain local, where marking stays
// conservative, and for a slice that can hold its own array.
static LocalVar* self_store_base(EscapeCtx* ctx, ASTNode* lhs) {
    if (!lhs || lhs->type != AST_INDEX_EXPR) return NULL;
    ASTNode* base = ((IndexExprNode*)lhs)->expr;
    if (!base || base->type != AST_IDENTIFIER || may_hold_own_array(base->node_type)) return NULL;
    return named_local(ctx, (const IdentifierNode*)base);
}

void escape_lose_own_slot(EscapeCtx* ctx, LocalVar* lv) {
    if (lv && lv->own_slot != ESCAPE_NO_SLOT && !ctx->hooks->keeps_own_slot) {
        lv->own_slot = ESCAPE_NO_SLOT;
        ctx->own_slot_lost = true;
    }
}

// The right side of an assignment: its expressions, and everything that they may hold.
struct StoredValue {
    const TaintSet* taint;
    ASTNode*        first;
    bool            is_list;    // `first` starts the value list of a multiple assignment
};

// What the stored value holds APART FROM what is in `base` already.
//
// TWO THINGS ARE EXEMPT: a read of the elements of `base` in this statement, and the own
// slot of `base`, which a value has that came out of it before (`x := m[k]; m[k] = x`).
// Another bit that the base has too is NOT, because a shared bit does not prove a shared
// fate. In
//
//     ys := h.xs                          // memory of the caller
//     if c { ys = []string{a + "x"} }     // and now ys has the bit of a
//     ys[0] = a
//
// the caller keeps a. Such a store lost its mark before, and the release of a, here or
// in the caller, left ys[0] with freed memory (tests/arc_uaf/store_shared_taint.goo).
//
// The sinks inside the value had their full taint in the first walk, and a mark is never
// taken back, so the smaller taint of this walk loses none of them.
static TaintSet taint_apart_from(EscapeCtx* ctx, const LocalVar* base, const StoredValue* stored) {
    GOO_ASSERT(ctx->stored_into == NULL);   // a store is a statement and does not nest
    ctx->stored_into = base;
    TaintSet rest = escape_taint_new(ctx->slot_count);
    for (ASTNode* v = stored->first; v; v = stored->is_list ? v->next : NULL) {
        TaintSet t = escape_expr_taint(ctx, v);
        escape_taint_union_into(&rest, &t);
        escape_taint_free(&t);
    }
    ctx->stored_into = NULL;
    if (rest.bits && base->own_slot < rest.n) {
        rest.bits[base->own_slot] = false;
    }
    return rest;
}

static void assign_to_lvalue(EscapeCtx* ctx, ASTNode* lhs, const StoredValue* stored, bool* env_changed) {
    if (!lhs) {
        escape_mark(ctx, stored->taint, ESCAPE_REASON_UNCLASSIFIED);
        return;
    }
    if (lhs->type == AST_IDENTIFIER) {
        const char* name = ((IdentifierNode*)lhs)->name;
        if (strcmp(name, "_") == 0) {
            return;
        }
        LocalVar* lv = named_local(ctx, (const IdentifierNode*)lhs);
        if (lv) {
            if (escape_taint_union_into(&lv->taint, stored->taint)) *env_changed = true;
            escape_lose_own_slot(ctx, lv);
            return;
        }
        escape_mark(ctx, stored->taint, ESCAPE_REASON_GLOBAL_STORE);
        return;
    }
    const LocalVar* base = self_store_base(ctx, lhs);
    TaintSet rest = { 0 };
    if (base) {
        rest = taint_apart_from(ctx, base, stored);
    }
    // Fail CLOSED. A failed allocation leaves bits NULL with n non-zero, and marking that
    // set marks NOTHING, so take the whole taint then.
    const bool use_rest = base && (rest.n == 0 || rest.bits != NULL);
    escape_mark(ctx, use_rest ? &rest : stored->taint, ESCAPE_REASON_CONTAINER_STORE);
    escape_taint_free(&rest);

    // Sink #2b: a SUBSCRIPT of the target is a stored reference too.
    //
    // `m[k] = v` stores BOTH v and k. Unless the map copies the key (see
    // map_copies_key), the entry keeps the pointers in it, so a map that
    // outlives the boundary holds k for as long as it lives. Marking only
    // rhs_taint leaves k unmarked, which is UNDER-marking — the one bug class
    // that can dangle a pointer. Pinned by local-escape rows 31, 39 and 75.
    //
    // The slice equivalent (row 16) needs no arm of its own, because
    // `append(parts, k)` is an ordinary call and the call sink covers it.
    mark_lvalue_parts(ctx, lhs);
}


// True when the callee is `base.Sel` and `base` is a LOCAL, not a package.
//
// goo_callee_is_non_retaining answers by package name and selector, so a local
// variable that happens to be named `strings` would otherwise collect the
// `strings` package's whitelist and `s.Split(x)` would be treated as not
// retaining x. Membership in ctx->env is the engine's existing definition of
// "a plain local of this unit", so it is exactly the discriminator needed.
//
// Conservative on anything unexpected: a non-identifier base (`pkgs[0].F()`)
// answers true, which only ever DISABLES the whitelist. A plain-identifier
// callee is not a selector at all, so builtins are unaffected.
static bool selector_base_is_local(EscapeCtx* ctx, ASTNode* fn) {
    if (!fn || fn->type != AST_SELECTOR_EXPR) return false;
    ASTNode* base = ((SelectorExprNode*)fn)->expr;
    if (!base || base->type != AST_IDENTIFIER) return true;
    return escape_env_find(ctx->env, ((IdentifierNode*)base)->name) != NULL;
}

// Does `callee` name a variable of the enclosing function? See the callee rule in
// call_taint for why a bare name must not reach a top-level summary then. The type
// checker knows it. The names answer for an identifier without a check. They are not
// sufficient: an arena block does not see the parameters and the outer locals.
static bool callee_is_variable(EscapeCtx* ctx, const IdentifierNode* callee) {
    return callee->binding == IDENT_FUNCTION_SCOPE || callee->binding == IDENT_BLOCK_SCOPE
           || escape_env_find(ctx->env, callee->name) != NULL
           || func_binds_name(ctx->func, callee->name);
}

// The declaration of the method or package function that the call names, or NULL.
static const ASTNode* selected_function(const CallExprNode* call) {
    if (!call->function || call->function->type != AST_SELECTOR_EXPR) { return NULL; }
    return ((const SelectorExprNode*)call->function)->func_decl;
}

// Does a method String or Error of the program get `arg` through this call, and keep it? The
// summary of the callee does not say so for fmt, which has none, and for a function of an
// earlier package, whose summary is older than the method (#842).
static bool text_method_keeps(const EscapeCtx* ctx, const CallExprNode* call, const ASTNode* arg) {
    const ASTNode* selected = selected_function(call);
    return (selected || goo_callee_formats(call->function))
           && goo_type_can_have_text_method(arg->node_type)
           && ctx->hooks->text_method_keeps(ctx, selected);
}

static TaintSet call_taint(EscapeCtx* ctx, CallExprNode* call) {
    size_t n = ctx->slot_count;

    size_t argc = 0;
    for (ASTNode* a = call->args; a; a = a->next) argc++;

    TaintSet* arg_taints = NULL;
    if (argc > 0) arg_taints = xcalloc(argc, sizeof(TaintSet));
    size_t i = 0;
    for (ASTNode* a = call->args; a; a = a->next, i++) {
        arg_taints[i] = escape_expr_taint(ctx, a);
    }

    const char* callee_name = NULL;
    // KEPT ALIVE TO THE RESULT CONSTRUCTION BELOW. An identifier callee leaves
    // this empty, so the union there is a no-op for an ordinary function call.
    TaintSet callee_taint = escape_taint_new(n);
    if (call->function && call->function->type == AST_IDENTIFIER) {
        callee_name = ((IdentifierNode*)call->function)->name;
    } else {
        // The CALLEE's taint escapes, exactly as in handle_go_call above.
        //
        // This used to compute the taint and DISCARD it, which was the same
        // under-marking hole handle_go_call closed for `go p.m()`, left open
        // on the ORDINARY call path: `p.m()` inside an arena block leaves `p`
        // arena-eligible, because a method's receiver is NOT a member of
        // call->args, so the retain-all rule for an unresolved callee below
        // never reaches it. A method that stores its receiver then dangles
        // once the block frees the arena. Verified at the IR level before the
        // fix (`&T{}` emitted goo_arena_alloc, valgrind: invalid read).
        //
        // Only the non-identifier shape is marked. An IDENTIFIER callee keeps
        // the old behaviour on purpose: calling a closure through a local
        // (`c()`) reads its captured cells but cannot leak the environment
        // itself, which is what row 29 pins.
        //
        // param_escape.c carries the identical fix — soundness sibling.
        escape_taint_free(&callee_taint);   // discard the empty set before rebinding
        callee_taint = escape_expr_taint(ctx, call->function);
        escape_mark(ctx, &callee_taint, ESCAPE_REASON_CALLEE_VALUE);
    }
    // Two passes answer this from different tables — param_escape from its own
    // in-progress Registry (it is COMPUTING these summaries and must see the
    // current iterate), the other two from a finished ParamEscapeResult. Same
    // (count, escapes[]) shape either way, so the hook returns that pair.
    //
    // A LOCAL CALLEE IS NOT THE TOP-LEVEL FUNCTION OF THE SAME NAME. `id(x)`
    // where `id` is a local func value calls that value, so neither a summary
    // looked up by the bare name, nor the builtin whitelist, nor the `append`
    // rule describes it. All three are skipped, and the call takes the opaque
    // arm below: every argument retained, every argument in the result.
    //
    // MEASURED: `id := func(s string) string { return s }; return id(x)`
    // beside a top-level `func id(s string) int` read `x` as not escaping, and
    // ARC freed the string the caller printed (valgrind: 3 invalid reads).
    bool callee_is_local = callee_name
                           && callee_is_variable(ctx, (const IdentifierNode*)call->function);
    const bool* callee_escapes = NULL;
    size_t callee_count = 0;
    bool callee_return_escapes = false;
    bool callee = callee_name && !callee_is_local && ctx->hooks->callee_retention
                  && ctx->hooks->callee_retention(ctx, callee_name,
                                                  &callee_escapes, &callee_count,
                                                  &callee_return_escapes);
    const ASTNode* selected = selected_function(call);
    if (selected && ctx->hooks->declared_retention) {
        callee = ctx->hooks->declared_retention(ctx, selected, &callee_escapes, &callee_count,
                                                &callee_return_escapes);
    }
    // 7a' non-retaining whitelist: only for calls that do NOT resolve to a user
    // function. The summary above describes a function of this package, a method, or a
    // function of an imported package. A pass can have no summary for a declared
    // function, so `len(&t)` with a user `len` must then take the opaque arm and not
    // the rule of the builtin.
    const bool callee_is_user = callee || callee_is_local || call->callee_is_declared;
    bool whitelisted = !callee_is_user
                       && !selector_base_is_local(ctx, call->function)
                       && (goo_callee_is_non_retaining(call->function) || goo_call_makes_string(call));

    // `append` DOES NOT RETAIN ITS SLICE ARGUMENT, and until this arm it was
    // treated as an unregistered callee, so arg 0 was marked escaping and every
    // appended slice became unreleasable. That is why the daemon's `parts` stayed
    // refused while `fields` (from strings.Split) did not.
    //
    // The truth: append reads arg 0's buffer and either writes into it or
    // copies it into a new one, and it stores arg 0 NOWHERE that outlives the
    // call. What it does
    // do is RETURN a value that may alias arg 0's buffer -- and the result taint
    // below already unions every argument's taint on the no-callee path, so if
    // that result escapes, arg 0 is marked at THAT sink instead. The information
    // is not lost, only moved to where it is true.
    //
    // The ELEMENTS (args 1..n) keep retains = true. The buffer keeps a copy of
    // each, so a pointer element genuinely outlives the call inside the slice.
    //
    // Guarded the same way the whitelist is: a user function named `append`, or a
    // local shadowing the name, must not collect this rule.
    bool is_append = !callee_is_user && !whitelisted && callee_name
                     && strcmp(callee_name, "append") == 0
                     && !selector_base_is_local(ctx, call->function);

    // EACH ARM NAMES WHY IT MARKS, and the three answers are not the same fact.
    // CALL_RETAIN means param_escape READ the callee and measured retention.
    // CALL_OPAQUE means nobody looked. CALL_VARIADIC means a summary exists and
    // is silent about this position. Only the last two can be removed by making
    // the analysis better, and one bit for all three said nothing about which a
    // reader was facing -- ADR 0005's own argument, applied a second time.
    // Measured before the split: 578 / 86 / 12 locals respectively.
    const ASTNode* arg = call->args;
    for (i = 0; i < argc; i++) {
        bool retains;
        // The default is the EVIDENCED reason, so an arm that forgets to name
        // its cause claims evidence it does not have. That is the wrong
        // direction for a default, and it is caught rather than reasoned about:
        // escape_teeth's reason-call-retain entry mutates this line, and only
        // row 41 -- the one call with a real summary -- keeps it honest.
        EscapeReasons why = ESCAPE_REASON_CALL_RETAIN;
        bool variadic_tail = call->has_spread && (i == argc - 1);
        if (whitelisted) {
            retains = false; // whitelisted external retains no argument (7a')
        } else if (variadic_tail) {
            retains = true;
            why = ESCAPE_REASON_CALL_VARIADIC;   // a spread: no summary reaches it
        } else if (is_append && i == 0) {
            retains = (ctx->hooks->expr_source_slot != NULL);  // append does not store the slice; in block_escape realloc requires heap
        } else if (callee) {
            retains = (i < callee_count) ? callee_escapes[i] : true;
            // Past the summary's parameter count -- a variadic user function.
            // The summary exists, so this is not CALL_OPAQUE.
            if (i >= callee_count) why = ESCAPE_REASON_CALL_VARIADIC;
        } else {
            retains = true; // external/unregistered/no-summaries: pure-conservative
            why = ESCAPE_REASON_CALL_OPAQUE;
        }
        if (retains || text_method_keeps(ctx, call, arg)) {
            escape_mark(ctx, &arg_taints[i], why);
        }
        arg = arg->next;
    }

    TaintSet result = escape_taint_new(n);
    if (whitelisted) {
        // A whitelisted external returns no argument-derived pointer (len/cap ->
        // int, print* -> void/(int,error), Sprintf -> a fresh string), so its
        // result carries none of the arguments' taint.
    } else if (callee) {
        if (callee_return_escapes) {
            for (i = 0; i < argc; i++) escape_taint_union_into(&result, &arg_taints[i]);
        }
    } else {
        for (i = 0; i < argc; i++) escape_taint_union_into(&result, &arg_taints[i]);
    }

    // A METHOD CAN RETURN A VALUE DERIVED FROM ITS RECEIVER, and the receiver is
    // NOT a member of call->args, so every union above is blind to it. That was
    // a use-after-free, not just lost precision.
    //
    // MEASURED. goo_error_message returns `e->message` VERBATIM as the string's
    // data pointer -- no copy. So for
    //     func msgOf(e error) string { return e.Error() }
    // the returned string ALIASES the error's message buffer. `e.Error()` has a
    // non-identifier callee and ZERO arguments, so the result taint came out
    // empty, return_escapes(msgOf) read false, and the caller's `m := msgOf(e)`
    // was approved as owned. Releasing `m` freed the live error's message.
    // valgrind on 100 iterations: 55 errors from 4 contexts, "Invalid read of
    // size 1" in strlen at runtime.c:461, address "16 bytes inside a block of
    // size 67 free'd" -- header plus message, so the error's own header went
    // with it. The direct shape `m := e.Error()` was already safe, because
    // release_decision's selector_base_is_local refuses it; the hole only
    // opened through a Goo helper, which is why no probe had caught it.
    //
    // Unioned for EVERY non-identifier callee rather than only for errors: the
    // engine cannot prove a method does not return part of its receiver.
    // declared_retention answers for the arguments of a method and not for its
    // receiver, and a method of an interface has no declaration to ask.
    // Over-marking costs reclamation on a
    // method-call result; under-marking dangles a pointer. An identifier callee
    // leaves callee_taint empty, so an ordinary function call is unaffected,
    // and a PACKAGE-qualified call resolves its base to nothing in ctx->env,
    // which is why strings.Split and friends are also unaffected.
    escape_taint_union_into(&result, &callee_taint);
    escape_taint_free(&callee_taint);

    for (i = 0; i < argc; i++) escape_taint_free(&arg_taints[i]);
    free(arg_taints);
    return result;
}


// Is argument `i` of `go f(...)` dead when f returns? Only a summary of f that
// reaches this argument proves it. The result of f is discarded, so whether f
// returns the argument does not matter beyond the summary's own answer.
static bool go_callee_drops_arg(EscapeCtx* ctx, const CallExprNode* call, size_t i) {
    if (!call->function || call->function->type != AST_IDENTIFIER || call->has_spread) {
        return false;
    }
    const IdentifierNode* callee = (const IdentifierNode*)call->function;
    const char* name = callee->name;
    if (!name || callee_is_variable(ctx, callee) || !ctx->hooks->callee_retention) {
        return false;
    }
    const bool* escapes = NULL;
    size_t count = 0;
    bool return_escapes = false;
    return ctx->hooks->callee_retention(ctx, name, &escapes, &count, &return_escapes)
           && i < count && !escapes[i];
}

static void handle_go_call(EscapeCtx* ctx, ASTNode* call_node, EscapeReasons why) {
    if (!call_node || call_node->type != AST_CALL_EXPR) {
        TaintSet t = escape_expr_taint(ctx, call_node);
        escape_mark(ctx, &t, why);
        escape_taint_free(&t);
        return;
    }
    CallExprNode* call = (CallExprNode*)call_node;

    // The CALLEE's taint escapes too, not just the arguments.
    //
    // This used to compute the callee's taint and DISCARD it, and for a
    // non-identifier callee that was an under-marking hole: `go p.m()` inside
    // an arena block left `p` arena-eligible, because the call carries no
    // arguments and nothing else marks the receiver. The method body then
    // dereferences `p` after the block has freed it. Verified at the IR level
    // before the fix — the `new(T)` emitted `goo_arena_alloc`.
    //
    // This was once masked by a SEPARATE defect: `go p.m()` failed module
    // verification, so no program of this shape built. That defect is FIXED
    // (the `go` statement handed codegen_generate_method_value a signature
    // that still carried the receiver), and `examples/arena_go_method_probe.goo`
    // is now the end-to-end gate for the marking below. It was confirmed to
    // fail under valgrind with that escape_mark call removed. The old note
    // also said "on a pointer receiver", which was wrong — a value receiver
    // failed identically. Separately, it stops being masked the moment
    // closure environments become allocation sites:
    // `go f()` on a local holding a closure takes the identifier path, which
    // did not even compute the taint.
    //
    // So the taint is now computed and marked for EVERY callee shape,
    // identifier included. A top-level function name resolves to the empty
    // set, making the extra work a no-op there. Over-marking is always safe;
    // under-marking is what dangles a pointer.
    {
        TaintSet ft = escape_expr_taint(ctx, call->function);
        escape_mark(ctx, &ft, why);
        escape_taint_free(&ft);
    }

    bool is_go = (why == ESCAPE_REASON_GO_ARG);
    TaintSet held = escape_taint_new(ctx->slot_count);
    size_t i = 0;
    for (ASTNode* a = call->args; a; a = a->next) {
        TaintSet t = escape_expr_taint(ctx, a);
        bool dropped = is_go && go_callee_drops_arg(ctx, call, i);
        i++;
        escape_mark(ctx, &t, dropped ? ESCAPE_REASON_GO_SHARED : why);
        escape_taint_union_into(&held, &t);
        escape_taint_free(&t);
    }
    if (is_go && ctx->hooks->on_go_call) {
        ctx->hooks->on_go_call(ctx, call_node, &held);
    }
    escape_taint_free(&held);
}


static TaintSet expr_taint_untyped(EscapeCtx* ctx, ASTNode* expr);

// A SCALAR CARRIES NO POINTER. A bool, integer, float or char value cannot
// alias any site -- Goo has no uintptr and no pointer-to-integer conversion --
// so its taint is empty whatever its operands were. Without this the engine
// was type-blind: `g[0] = w[0] * h[0]` on []float64 read as storing h and w
// into g, and a training loop's slices all refused each other
// (CONTAINER_STORE; local_escape_test rows 58-59). The expression is still
// walked first, because a call inside it marks the arguments it retains,
// and that side effect is not the scalar's to discard. A string is a
// pointer and keeps its taint; an untyped node keeps it too (fail closed).
static bool type_is_scalar(const Type* t) {
    if (!t) {
        return false;
    }
    switch (t->kind) {
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_FLOAT32:
        case TYPE_FLOAT64:
        case TYPE_CHAR:
            return true;
        default:
            return false;
    }
}

TaintSet escape_expr_taint(EscapeCtx* ctx, ASTNode* expr) {
    TaintSet t = expr_taint_untyped(ctx, expr);
    if (expr && type_is_scalar(expr->node_type)) {
        escape_taint_free(&t);
        return escape_taint_new(ctx->slot_count);
    }
    return t;
}

// `x.m` as a value, not called here: may a call of it keep x, or a pointer in x?
//
// x can be a VALUE and still lead to a longer-lived object. In `q := &p.f;
// g := q.in.reg` it is in the object of p (row 81), and in `h := H{p: p};
// g := h.keep` it is a copy that holds p (row 82).
//
// For a value, ask for a proof that the method keeps nothing. The slot of a value
// needs that precision, because codegen moves a marked receiver to the heap, where
// nothing frees it (escape_prepass.c, escape_note_receiver).
static bool method_value_may_keep_base(const EscapeCtx* ctx, const SelectorExprNode* sel) {
    const Type* base = sel->expr ? sel->expr->node_type : NULL;
    // A func-typed FIELD read through a pointer is marked too, which only
    // over-approximates.
    if (base && base->kind == TYPE_POINTER) { return true; }
    if (type_struct_has_field(base, sel->selector)) { return false; }
    return !ctx->hooks->method_drops_receiver ||
           !ctx->hooks->method_drops_receiver(ctx, sel->func_decl);
}

// Does `expr` name the container of the element store in progress?
static bool reads_stored_into(EscapeCtx* ctx, const ASTNode* expr) {
    return ctx->stored_into && expr && expr->type == AST_IDENTIFIER
        && named_local(ctx, (const IdentifierNode*)expr) == ctx->stored_into;
}

// READING `m[k]` YIELDS THE STORED VALUE, WHICH CANNOT ALIAS `k`.
//
// The index's taint used to be unioned into the result, so a local
// used as a read key rode the result into whatever sink consumed
// it. That is over-approximation and not soundness: goo_map_get
// stores nothing, and a slice index is an integer.
//
// THE INDEX IS STILL WALKED, and that is the load-bearing half of
// this function. escape_expr_taint applies sinks as it goes -- a call in
// key position still marks its retained arguments, and an
// unrecognised node still hits the default arm. Only the RESULT
// drops the index's bits.
//
// A KEY USED IN A **WRITE** IS UNAFFECTED. mark_lvalue_parts
// handles it from the lvalue side, and `m[k] = k` still marks k
// through the stored value.
static TaintSet index_taint(EscapeCtx* ctx, IndexExprNode* ie) {
    TaintSet base = escape_expr_taint(ctx, ie->expr);
    TaintSet idx = escape_expr_taint(ctx, ie->index);
    escape_taint_free(&idx);
    if (reads_stored_into(ctx, ie->expr)) {
        escape_taint_free(&base);
        return escape_taint_new(ctx->slot_count);
    }
    return base;
}

static TaintSet expr_taint_untyped(EscapeCtx* ctx, ASTNode* expr) {
    size_t n = ctx->slot_count;
    if (!expr) return escape_taint_new(n);

    switch (expr->type) {
        case AST_IDENTIFIER: {
            // A read needs the taint, so here a name that nobody resolved takes
            // the entry of the local. At a store the safe answer is the opposite.
            const IdentifierNode* id = (const IdentifierNode*)expr;
            const LocalVar* lv = id->binding == IDENT_UNRESOLVED
                                     ? escape_env_find(ctx->env, id->name)
                                     : named_local(ctx, id);
            if (lv) return escape_taint_copy(&lv->taint);
            return escape_taint_new(n); // outer-scope/global/unknown identifier => ∅
        }
        case AST_LITERAL:
            return escape_taint_new(n);
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            TaintSet l = escape_expr_taint(ctx, b->left);
            TaintSet r = escape_expr_taint(ctx, b->right);
            escape_taint_union_into(&l, &r);
            escape_taint_free(&r);
            return l;
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* u = (UnaryExprNode*)expr;
            // `&x` names x's SLOT, and a slot is a site whatever its type:
            // the scalar rule would read `&y` on an int as pointing nowhere
            // (local_escape_test row 60). The operand is a place, not a value.
            const bool address_of = u->operator == TOKEN_BIT_AND;
            if (address_of && u->operand && u->operand->type == AST_IDENTIFIER) {
                escape_lose_own_slot(ctx, named_local(ctx, (const IdentifierNode*)u->operand));
            }
            {
                size_t idx = source_slot(ctx, expr);
                if (idx != ESCAPE_NO_SLOT) {
                    // Own site: self-bit UNION the taint carried by any of
                    // the composite's own field values (e.g. row 13's
                    // `&Node{next: n}` — if this composite escapes, so
                    // must the site `n` embedded within it).
                    TaintSet t = escape_taint_new(n);
                    t.bits[idx] = true;
                    TaintSet fields = address_of ? expr_taint_untyped(ctx, u->operand)
                                                 : escape_expr_taint(ctx, u->operand);
                    escape_taint_union_into(&t, &fields);
                    escape_taint_free(&fields);
                    return t;
                }
                // Belongs to a nested unit (or, defensively, is not
                // actually one of THIS unit's registered sites): fall
                // through to the generic recursion below, which still
                // picks up any of THIS unit's own taint referenced inside
                // it without crediting the foreign site's own identity.
            }
            return address_of ? expr_taint_untyped(ctx, u->operand)
                              : escape_expr_taint(ctx, u->operand);
        }
        case AST_POSTFIX_EXPR:
            return escape_expr_taint(ctx, ((PostfixExprNode*)expr)->operand);
        case AST_INDEX_EXPR:
            return index_taint(ctx, (IndexExprNode*)expr);
        case AST_SLICE_INDEX_EXPR: {
            SliceIndexExprNode* se = (SliceIndexExprNode*)expr;
            TaintSet base = escape_expr_taint(ctx, se->expr);
            TaintSet lo = escape_expr_taint(ctx, se->low);
            escape_taint_union_into(&base, &lo);
            escape_taint_free(&lo);
            TaintSet hi = escape_expr_taint(ctx, se->high);
            escape_taint_union_into(&base, &hi);
            escape_taint_free(&hi);
            return base;
        }
        // A selector's BASE is a place too: `y.keep()` on a named int with a
        // pointer receiver passes &y (row 61). The scalar rule still applies
        // to the selector's own value, through escape_expr_taint's wrapper.
        case AST_SELECTOR_EXPR: {
            SelectorExprNode* sel = (SelectorExprNode*)expr;
            // The parser never builds a selector without a base; the guard
            // below is what still holds in a GOO_ASSERT_OFF build.
            GOO_ASSERT(sel->expr != NULL);
            TaintSet t = expr_taint_untyped(ctx, sel->expr);
            // A FUNCTION-valued selector on a POINTER is a method value that
            // binds the pointee (`g := p.reg`, `g := (&t).reg`), and the call
            // that runs it later is through a local (`g()`), which call_taint
            // never examines (row 29). Mark the base here, as call_taint marks
            // the callee of `p.reg()`: rows 62-63, where t's stack slot
            // dangled once reg stored its receiver.
            const Type* vt = expr->node_type;
            if (vt && vt->kind == TYPE_FUNCTION && method_value_may_keep_base(ctx, sel)) {
                escape_mark(ctx, &t, ESCAPE_REASON_CALLEE_VALUE);
            }
            return t;
        }
        case AST_CALL_EXPR: {
            CallExprNode* call = (CallExprNode*)expr;
            {
                size_t idx = source_slot(ctx, expr);
                if (idx != ESCAPE_NO_SLOT) {
                    TaintSet t = escape_taint_new(n);
                    t.bits[idx] = true;
                    return t; // new(T)'s arg is a type, nothing to recurse into
                }
                // Foreign new(...) (nested unit's own site): fall through
                // to call_taint below — harmless, "new" is never a
                // registered user function so this is treated as an
                // ordinary external call, but its type-name "argument"
                // carries no taint either way.
            }
            return call_taint(ctx, call);
        }
        case AST_FUNC_LIT: {
            // Sink #3 (closure capture) — identical to param_escape.c:
            // read captured_names[] as populated by the type checker
            // (type_check_program must run before this analysis), do NOT
            // re-walk the closure body.
            FuncLitNode* lit = (FuncLitNode*)expr;
            TaintSet t = escape_taint_new(n);
            for (size_t i = 0; i < lit->captured_count; i++) {
                LocalVar* lv = escape_env_find(ctx->env, lit->captured_names[i]);
                if (lv) escape_taint_union_into(&t, &lv->taint);
            }
            escape_mark(ctx, &t, ESCAPE_REASON_CLOSURE_CAPTURE);

            // Phase 1a: this literal's own environment is a site (registered
            // by discover_expr above, iff it captures anything). Its self-bit
            // goes in AFTER the escape_mark call, NEVER before — before, the
            // environment would mark ITSELF escaping at its own definition and
            // registering it as a site would achieve nothing at all.
            //
            // Sink #3 is deliberately NOT relaxed by this: the captured values
            // above still escape, whatever the environment's own fate turns
            // out to be. The two are independent, and only the environment's
            // fate is new here. From this point the self-bit rides the
            // ordinary taint engine, so the environment escapes exactly when
            // the closure VALUE does — assignment, return, `go`, `defer`, or a
            // retaining call argument. Calling the closure does not leak it: a
            // body reads its captured cells but cannot store the env itself.
            //
            // find_site_index misses for a nested unit's own literal, which
            // then just contributes its captured taint — same conservative
            // fall-through the &composite and new(T) cases take.
            size_t idx = source_slot(ctx, expr);
            if (idx != ESCAPE_NO_SLOT) t.bits[idx] = true;
            return t;
        }
        case AST_STRUCT_LITERAL: {
            StructLiteralNode* sl = (StructLiteralNode*)expr;
            TaintSet t = escape_taint_new(n);
            for (ASTNode* v = sl->field_values; v; v = v->next) {
                TaintSet vt = escape_expr_taint(ctx, v);
                escape_taint_union_into(&t, &vt);
                escape_taint_free(&vt);
            }
            return t;
        }
        case AST_SLICE_EXPR: { // slice literal (SliceLitNode)
            SliceLitNode* sl = (SliceLitNode*)expr;
            TaintSet t = escape_taint_new(n);
            size_t idx = source_slot(ctx, expr);
            if (idx != ESCAPE_NO_SLOT) {
                // A slot past the set, or a set whose calloc failed, would lose
                // this taint source, and a lost source can free an escaping
                // value. Stop instead of dropping it.
                GOO_ASSERT(t.bits != NULL && idx < t.n);
                t.bits[idx] = true;
            }
            for (ASTNode* e = sl->elements; e; e = e->next) {
                TaintSet et = escape_expr_taint(ctx, e);
                escape_taint_union_into(&t, &et);
                escape_taint_free(&et);
            }
            return t;
        }
        case AST_ARRAY_LITERAL: {
            ArrayLitNode* al = (ArrayLitNode*)expr;
            TaintSet t = escape_taint_new(n);
            for (ASTNode* e = al->elements; e; e = e->next) {
                TaintSet et = escape_expr_taint(ctx, e);
                escape_taint_union_into(&t, &et);
                escape_taint_free(&et);
            }
            return t;
        }
        case AST_KEYED_ELEMENT:
            return escape_expr_taint(ctx, ((KeyedElementNode*)expr)->value);
        case AST_PAREN_EXPR: { // map literal (MapLitNode)
            MapLitNode* ml = (MapLitNode*)expr;
            TaintSet t = escape_taint_new(n);
            for (ASTNode* k = ml->keys; k; k = k->next) {
                TaintSet kt = escape_expr_taint(ctx, k);
                escape_taint_union_into(&t, &kt);
                escape_taint_free(&kt);
            }
            for (ASTNode* v = ml->values; v; v = v->next) {
                TaintSet vt = escape_expr_taint(ctx, v);
                escape_taint_union_into(&t, &vt);
                escape_taint_free(&vt);
            }
            return t;
        }
        // A COPY HOLDS NO TAINT. []byte(s) lowers to goo_bytes_from_string,
        // which copies s into new memory, and the checker admits no other
        // conversion, so the result points at nothing s points at. The
        // operand is still walked, as the index of an IndexExpr is, so any
        // escape a call inside it records is kept; only its taint is dropped.
        case AST_SLICE_CONVERSION: {
            // The grammar's `slice_type ( expression )` always fills operand.
            GOO_ASSERT(((SliceConvNode*)expr)->operand != NULL);
            TaintSet operand = escape_expr_taint(ctx, ((SliceConvNode*)expr)->operand);
            escape_taint_free(&operand);
            return escape_taint_new(n);
        }
        case AST_TYPE_ASSERT:
            return escape_expr_taint(ctx, ((TypeAssertNode*)expr)->expr);
        // A TYPE IS NOT A VALUE: it names no site and holds no pointer.
        // `make([]T, n)` and `new(T)` pass one as an argument, and the default
        // arm below answered "every site" for it, which the opaque call then
        // marked: ONE make refused EVERY local in its function (an MNIST
        // trainer's main kept 70,000 per-sample slices). The make'd value's
        // own escapes are unchanged -- they come from where the result goes
        // (local_escape_test rows 55-57). Same list as returns_fresh's scan.
        case AST_BASIC_TYPE:
        case AST_ARRAY_TYPE:
        case AST_SLICE_TYPE:
        case AST_MAP_TYPE:
        case AST_CHAN_TYPE:
        case AST_FUNC_TYPE:
        case AST_INTERFACE_TYPE:
        case AST_STRUCT_TYPE:
        case AST_POINTER_TYPE:
        case AST_REFERENCE_TYPE:
        case AST_ERROR_UNION_TYPE:
        case AST_NULLABLE_TYPE:
        case AST_UNSAFE_PTR_TYPE:
            return escape_taint_new(n);
        default:
            // Genuinely unhandled expression kind: conservative escape of
            // every site — same rationale as param_escape.c's default arm.
            {
                TaintSet t = escape_taint_all(n);
                escape_mark(ctx, &t, ESCAPE_REASON_UNCLASSIFIED);
                return t;
            }
    }
}


void escape_seed_names_from_values(EscapeCtx* ctx, char** names, size_t name_count,
                                    ASTNode* values, bool* env_changed) {
    TaintSet combined = escape_taint_new(ctx->slot_count);
    for (ASTNode* v = values; v; v = v->next) {
        TaintSet t = escape_expr_taint(ctx, v);
        escape_taint_union_into(&combined, &t);
        escape_taint_free(&t);
    }
    for (size_t i = 0; i < name_count; i++) {
        if (strcmp(names[i], "_") == 0) continue;
        if (ctx->hooks->bind(ctx, names[i], &combined)) *env_changed = true;
    }
    escape_taint_free(&combined);
}


// The body of an EXPRESSION STATEMENT, and of a select case's comm clause.
//
// SHARED ON PURPOSE, and not copied. A select case's comm is an EXPRESSION -- the
// grammar builds every case from `CASE ... expression COLON case_body`
// (src/parser/parser.y) -- so it never reaches the AST_EXPR_STMT arm. The select
// arm used to hand it to escape_walk_stmt, where an expression node fell to
// `default:` and called escape_mark_all. EVERY local in ANY function containing a
// select therefore read as escaping. A precision defect, not a soundness one,
// which is why it survived: the safe answer here is `true`.
//
// THE SEND SINK IS WHY THIS IS A HELPER AND NOT A DELETION. escape_mark_all was
// covering `case ch <- v:` BY ACCIDENT. Measured: routing comm through plain
// escape_expr_taint instead, with no sink, makes local_escape row 26 report `x`
// as NOT escaping -- an under-mark, which is the use-after-free direction. The
// sink has to travel with the change, and sharing this helper is what stops the
// two callers from drifting apart later.
static void escape_walk_expr_stmt(EscapeCtx* ctx, ASTNode* e, bool* env_changed) {
    if (!e) return;
    if (e->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)e;
        if (is_assign_op(b->operator)) {
            TaintSet rhs = escape_expr_taint(ctx, b->right);
            const StoredValue stored = { .taint = &rhs, .first = b->right, .is_list = false };
            assign_to_lvalue(ctx, b->left, &stored, env_changed);
            escape_taint_free(&rhs);
            return;
        }
        if (b->operator == TOKEN_ARROW) {
            // Channel send `ch <- v`: the sent value LEAVES this block — a
            // receiver (another goroutine, or code running after the block) reads
            // it once the arena is already freed. So taint(v) escapes the block,
            // exactly like a goroutine/defer argument (a bare send of an arena
            // value was a use-after-free before this). `<-ch` receive is a UNARY
            // ARROW (a fresh in-bound value), correctly NOT a sink — handled by
            // escape_expr_taint.
            TaintSet lt = escape_expr_taint(ctx, b->left);
            escape_taint_free(&lt);
            TaintSet rhs = escape_expr_taint(ctx, b->right);
            escape_mark(ctx, &rhs, ESCAPE_REASON_CHAN_SEND);
            escape_taint_free(&rhs);
            return;
        }
    }
    TaintSet t = escape_expr_taint(ctx, e);
    escape_taint_free(&t);
}

// Whether the key variable of a range gets a value that the map holds: a pointer, or a
// struct, an array or an interface that can have one (#886). A string key is a new copy. The
// key of a range over another type is an index, or a value from a channel, which escaped when
// the program sent it. A scalar key gets the taint too, and no use of a scalar reads it. A
// node with no type fails closed.
static bool range_key_is_in_map(const ASTNode* range) {
    const Type* t = range->node_type;
    return (!t || t->kind == TYPE_MAP) && !map_copies_key(range);
}

static void walk_select_cases(EscapeCtx* ctx, ASTNode* cases, bool* env_changed) {
    for (ASTNode* c = cases; c; c = c->next) {
        if (c->type != AST_SELECT_CASE) {
            continue;
        }
        SelectCaseNode* sc = (SelectCaseNode*)c;
        // comm is an EXPRESSION, so it goes to the shared helper
        // and NOT to escape_walk_stmt. See that helper for what
        // walking it as a statement used to cost.
        escape_walk_expr_stmt(ctx, sc->comm, env_changed);
        // `case p = <-ch` and `case p := <-ch`. The value escaped at the
        // send, so only the variable changes here.
        if (sc->bind_name) {
            escape_lose_own_slot(ctx, escape_env_find(ctx->env, sc->bind_name));
        }
        escape_walk_stmt(ctx, sc->body, env_changed);
    }
}

void escape_walk_stmt(EscapeCtx* ctx, ASTNode* stmt, bool* env_changed) {
    for (; stmt; stmt = stmt->next) {
        switch (stmt->type) {
            case AST_BLOCK_STMT:
                escape_walk_stmt(ctx, ((BlockStmtNode*)stmt)->statements, env_changed);
                break;

            case AST_EXPR_STMT:
                escape_walk_expr_stmt(ctx, ((ExprStmtNode*)stmt)->expr, env_changed);
                break;

            case AST_IF_STMT: {
                IfStmtNode* n = (IfStmtNode*)stmt;
                TaintSet t = escape_expr_taint(ctx, n->condition);
                escape_taint_free(&t);
                escape_walk_stmt(ctx, n->then_stmt, env_changed);
                escape_walk_stmt(ctx, n->else_stmt, env_changed);
                break;
            }

            case AST_IF_LET_STMT: {
                IfLetStmtNode* n = (IfLetStmtNode*)stmt;
                TaintSet t = escape_expr_taint(ctx, n->nullable_expr);
                if (n->var_name && strcmp(n->var_name, "_") != 0) {
                    if (ctx->hooks->bind(ctx, n->var_name, &t)) *env_changed = true;
                }
                escape_taint_free(&t);
                escape_walk_stmt(ctx, n->then_stmt, env_changed);
                escape_walk_stmt(ctx, n->else_stmt, env_changed);
                break;
            }

            case AST_FOR_STMT: {
                ForStmtNode* n = (ForStmtNode*)stmt;
                if (n->range_expr) {
                    TaintSet t = escape_expr_taint(ctx, n->range_expr);
                    if (n->key_name && strcmp(n->key_name, "_") != 0) {
                        TaintSet empty = escape_taint_new(ctx->slot_count);
                        const TaintSet* key = range_key_is_in_map(n->range_expr) ? &t : &empty;
                        if (ctx->hooks->bind(ctx, n->key_name, key)) *env_changed = true;
                        escape_taint_free(&empty);
                    }
                    if (n->value_name && strcmp(n->value_name, "_") != 0) {
                        if (ctx->hooks->bind(ctx, n->value_name, &t)) *env_changed = true;
                    }
                    escape_taint_free(&t);
                } else {
                    if (n->init) escape_walk_stmt(ctx, n->init, env_changed);
                    if (n->condition) {
                        TaintSet t = escape_expr_taint(ctx, n->condition);
                        escape_taint_free(&t);
                    }
                    if (n->post) escape_walk_stmt(ctx, n->post, env_changed);
                }
                escape_walk_stmt(ctx, n->body, env_changed);
                break;
            }

            case AST_RETURN_STMT: {
                // Sink #1: returning from the enclosing FUNCTION definitely
                // means this value outlives the arena block being exited.
                ReturnStmtNode* n = (ReturnStmtNode*)stmt;
                for (ASTNode* v = n->values; v; v = v->next) {
                    TaintSet t = escape_expr_taint(ctx, v);
                    escape_mark(ctx, &t, ESCAPE_REASON_RETURN);
                    // param_escape records `return_escapes` here — its
                    // interprocedural signal for "F gives back a value made
                    // from one of its own parameters". The other two passes
                    // have no such notion and leave the hook NULL.
                    if (ctx->hooks->on_return) ctx->hooks->on_return(ctx, &t);
                    escape_taint_free(&t);
                }
                // A bare `return` in a function with named results returns
                // those names. It has no `values`, so the loop above saw
                // nothing and the flow from a parameter into the result was
                // hidden from the caller's ARC (finding C3).
                if (!n->values) {
                    for (size_t i = 0; i < ctx->result_count; i++) {
                        LocalVar* lv = escape_env_find(ctx->env, ctx->result_names[i]);
                        if (!lv) { continue; }
                        TaintSet rt = escape_taint_copy(&lv->taint);
                        // A failed copy leaves bits NULL with n non-zero, which
                        // would mark nothing. Fail closed: mark every slot.
                        if (rt.n != 0U && !rt.bits) {
                            escape_mark_all(ctx, ESCAPE_REASON_RETURN);
                            if (ctx->hooks->on_return) {
                                TaintSet all = escape_taint_new(ctx->slot_count);
                                for (size_t k = 0; all.bits && k < all.n; k++) {
                                    all.bits[k] = true;
                                }
                                ctx->hooks->on_return(ctx, &all);
                                escape_taint_free(&all);
                            }
                            continue;
                        }
                        escape_mark(ctx, &rt, ESCAPE_REASON_RETURN);
                        if (ctx->hooks->on_return) { ctx->hooks->on_return(ctx, &rt); }
                        escape_taint_free(&rt);
                    }
                }
                break;
            }

            case AST_GO_STMT:
                handle_go_call(ctx, ((GoStmtNode*)stmt)->call, ESCAPE_REASON_GO_ARG);
                break;

            case AST_DEFER_STMT:
                handle_defer_call(ctx, ((DeferStmtNode*)stmt)->call);
                break;

            case AST_BREAK_STMT:
            case AST_CONTINUE_STMT:
                break;

            case AST_VAR_DECL: {
                VarDeclNode* n = (VarDeclNode*)stmt;
                escape_seed_names_from_values(ctx, n->names, n->name_count, n->values, env_changed);
                break;
            }

            case AST_CONST_DECL: {
                ConstDeclNode* n = (ConstDeclNode*)stmt;
                escape_seed_names_from_values(ctx, n->names, n->name_count, n->values, env_changed);
                break;
            }

            case AST_MULTI_ASSIGN: {
                MultiAssignNode* n = (MultiAssignNode*)stmt;
                TaintSet combined = escape_taint_new(ctx->slot_count);
                for (ASTNode* v = n->values; v; v = v->next) {
                    TaintSet t = escape_expr_taint(ctx, v);
                    escape_taint_union_into(&combined, &t);
                    escape_taint_free(&t);
                }
                const StoredValue stored = { .taint = &combined, .first = n->values, .is_list = true };
                for (ASTNode* tgt = n->targets; tgt; tgt = tgt->next) {
                    if (!multi_assign_declares(n, tgt)) {
                        assign_to_lvalue(ctx, tgt, &stored, env_changed);
                    } else if (tgt->type == AST_IDENTIFIER) {
                        const char* nm = ((IdentifierNode*)tgt)->name;
                        if (strcmp(nm, "_") != 0) {
                            if (ctx->hooks->bind(ctx, nm, &combined)) *env_changed = true;
                        }
                    } else {
                        escape_mark(ctx, &combined, ESCAPE_REASON_UNCLASSIFIED);
                    }
                }
                escape_taint_free(&combined);
                break;
            }

            case AST_SWITCH_STMT: {
                SwitchStmtNode* n = (SwitchStmtNode*)stmt;
                if (n->tag) {
                    TaintSet t = escape_expr_taint(ctx, n->tag);
                    escape_taint_free(&t);
                }
                for (ASTNode* c = n->cases; c; c = c->next) {
                    if (c->type == AST_CASE_CLAUSE) {
                        CaseClauseNode* cc = (CaseClauseNode*)c;
                        for (ASTNode* e = cc->exprs; e; e = e->next) {
                            TaintSet t = escape_expr_taint(ctx, e);
                            escape_taint_free(&t);
                        }
                        escape_walk_stmt(ctx, cc->body, env_changed);
                    }
                }
                break;
            }

            case AST_TYPE_SWITCH: {
                TypeSwitchNode* n = (TypeSwitchNode*)stmt;
                TaintSet t = escape_expr_taint(ctx, n->expr);
                if (n->bind_name && n->bind_name->type == AST_IDENTIFIER) {
                    const char* bn = ((IdentifierNode*)n->bind_name)->name;
                    if (strcmp(bn, "_") != 0) {
                        if (ctx->hooks->bind(ctx, bn, &t)) *env_changed = true;
                    }
                }
                escape_taint_free(&t);
                for (ASTNode* c = n->cases; c; c = c->next) {
                    if (c->type == AST_TYPE_CASE) {
                        escape_walk_stmt(ctx, ((TypeCaseNode*)c)->body, env_changed);
                    }
                }
                break;
            }

            case AST_SELECT_STMT:
                walk_select_cases(ctx, ((SelectStmtNode*)stmt)->cases, env_changed);
                break;

            case AST_UNSAFE_STMT:
                escape_walk_stmt(ctx, ((UnsafeStmtNode*)stmt)->body, env_changed);
                break;

            case AST_ARENA_BLOCK:
                // Transparent pass-through — see this file's header
                // comment: ownership of any site inside was already
                // resolved in Pass 1 by AST node identity, so re-walking
                // a nested block's body here under THIS unit's ctx cannot
                // credit a foreign site to this unit's bit space (see
                // escape_expr_taint's is_new_call/is_addr_of_composite handling).
                escape_walk_stmt(ctx, ((ArenaBlockNode*)stmt)->body, env_changed);
                break;

            case AST_ASSERT_STMT: {
                AssertStmtNode* n = (AssertStmtNode*)stmt;
                TaintSet t = escape_expr_taint(ctx, n->condition);
                escape_taint_free(&t);
                if (n->message) {
                    TaintSet tm = escape_expr_taint(ctx, n->message);
                    escape_taint_free(&tm);
                }
                break;
            }

            case AST_ASSUME_STMT: {
                TaintSet t = escape_expr_taint(ctx, ((AssumeStmtNode*)stmt)->condition);
                escape_taint_free(&t);
                break;
            }

            default:
                // Genuinely unhandled statement kind: conservative escape
                // of every site in this unit.
                escape_mark_all(ctx, ESCAPE_REASON_UNCLASSIFIED);
                break;
        }
    }
    if (ctx->own_slot_lost) {
        ctx->own_slot_lost = false;
        *env_changed = true;
    }
}


// A defer'd call. Which treatment is correct depends on the BOUNDARY, so this
// is a hook rather than a fixed rule — see EscapeHooks.defer_is_like_go in
// include/escape_core.h for why each pass answers the way it does.
static void handle_defer_call(EscapeCtx* ctx, ASTNode* call_node) {
    if (ctx->hooks->defer_is_like_go) {
        handle_go_call(ctx, call_node, ESCAPE_REASON_DEFER_ARG);
        return;
    }
    if (!call_node) return;
    TaintSet t = escape_expr_taint(ctx, call_node);
    escape_taint_free(&t);
}
