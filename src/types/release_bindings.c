// Reads the body of one function for the facts that the release decision needs.
//
// WHY A SEPARATE WALK. This module needs three facts the escape passes do not
// record: a local's BINDING SITE expression (condition 2), how many times it is
// bound (condition 4), and the loop/arena nesting at its declaration (conditions
// 3 and 4). LocalEscapeResult is a name plus a boolean, so none of them survives
// there. The walk here is deliberately NOT another copy of escape_core's engine:
// it propagates no taint and applies no sink. It only collects declarations and
// assignments. Where a condition needs a value FLOW -- condition 6 -- it reads
// local_escape's taint rather than deriving one from names here.
//
// CONSERVATIVE ON AN UNREADABLE FUNCTION. If the walk meets a statement kind it
// does not recognise, it cannot know whether that statement assigns to a local,
// and a missed assignment would let a rebound local be released. So the whole
// function is marked unreadable and every local in it refuses with
// RELEASE_NO_UNKNOWN. Missing a DECLARATION is already safe (the local gets no
// binding and refuses); missing an ASSIGNMENT is not, which is why the flag is
// per function rather than per local.

#include "release_decision.h"
#include "returns_fresh.h"
#include "types.h"
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "src/types/release_decision_internal.h"

LocalRecord* find_record(Collected* c, const char* name) {
    for (size_t i = 0; i < c->count; i++) {
        if (strcmp(c->items[i].name, name) == 0) return &c->items[i];
    }
    return NULL;
}

// Returns NULL on allocation failure, which callers treat as "unreadable".
static LocalRecord* intern_record(Collected* c, const char* name) {
    LocalRecord* existing = find_record(c, name);
    if (existing) return existing;
    if (c->count >= c->cap) {
        size_t ncap = c->cap ? c->cap * 2 : 8;
        LocalRecord* grown = realloc(c->items, ncap * sizeof(LocalRecord));
        if (!grown) return NULL;
        c->items = grown;
        c->cap = ncap;
    }
    LocalRecord* r = &c->items[c->count];
    r->name = xstrdup(name);
    if (!r->name) return NULL;
    r->bound_value = NULL;
    r->binding_count = 0;
    r->block_depth = 0;
    r->arena_depth = 0;
    r->declared = false;
    r->block_escapes = false;
    r->taint_slot = ESCAPE_NO_SLOT;
    r->elems_shared = false;
    r->stored_into = false;
    r->written_through_path = false;
    r->loop_header = false;
    r->min_decl_depth = INT_MAX;
    r->max_decl_depth = 0;
    r->min_header_depth = INT_MAX;
    r->values = NULL;
    r->value_count = 0;
    r->value_cap = 0;
    r->has_unsafe_value = false;
    r->self_appended = false;
    c->count++;
    return r;
}

// Appends one bound value. A NULL `value` is recorded deliberately: `var s
// string` leaves the slot zeroed, and goo_release is a no-op on NULL, so it is
// a SAFE entry rather than a missing one.
//
// Returns false on allocation failure only. The caller sets `unreadable`, which
// refuses every local in the function -- losing the record silently would let a
// borrowed value go unseen, and this list decides whether a store may free.
static bool record_value(LocalRecord* r, ASTNode* value) {
    if (r->value_count >= r->value_cap) {
        size_t ncap = r->value_cap ? r->value_cap * 2 : 4;
        ASTNode** grown = realloc(r->values, ncap * sizeof(ASTNode*));
        if (!grown) return false;
        r->values = grown;
        r->value_cap = ncap;
    }
    r->values[r->value_count++] = value;
    return true;
}

// Log one store into `name` for the range rule. A failed append marks the
// function unreadable: a store missing from the log would let a range over the
// stored local pass the rule, and that frees what the loop still reads.
static void log_store(Collected* c, const char* name) {
    if (c->store_count >= c->store_cap) {
        size_t ncap = (c->store_cap != 0U) ? (c->store_cap * 2U) : 8U;
        const char** grown = realloc(c->store_log, ncap * sizeof(*c->store_log));
        if (!grown) { c->unreadable = true; return; }
        c->store_log = grown;
        c->store_cap = ncap;
    }
    c->store_log[c->store_count++] = name;
}

// Record an expression that a NULL-valued binding is a view of. Same failure
// rule as log_store, for the same reason: an alias source that is not recorded
// cannot refuse anything.
static void note_held_expr(Collected* c, ASTNode* expr) {
    if (!expr) {
        return;
    }
    if (c->held_count >= c->held_cap) {
        size_t ncap = (c->held_cap != 0U) ? (c->held_cap * 2U) : 4U;
        ASTNode** grown = realloc(c->held_exprs, ncap * sizeof(*c->held_exprs));
        if (!grown) { c->unreadable = true; return; }
        c->held_exprs = grown;
        c->held_cap = ncap;
    }
    c->held_exprs[c->held_count++] = expr;
}

static void note_held_list(Collected* c, ASTNode* list) {
    for (ASTNode* e = list; e; e = e->next) {
        note_held_expr(c, e);
    }
}

// Record the range loop `loop` whose body's stores are the log entries from
// `begin` to now. Same failure rule as log_store: an unrecorded range cannot
// refuse.
static void note_range_site(Collected* c, const ForStmtNode* loop, size_t begin) {
    if (c->range_count >= c->range_cap) {
        size_t ncap = (c->range_cap != 0U) ? (c->range_cap * 2U) : 4U;
        void* grown = realloc(c->range_sites, ncap * sizeof(*c->range_sites));
        if (!grown) { c->unreadable = true; return; }
        c->range_sites = grown;
        c->range_cap = ncap;
    }
    c->range_sites[c->range_count].expr = loop->range_expr;
    c->range_sites[c->range_count].value_name = loop->value_name;
    c->range_sites[c->range_count].begin = begin;
    c->range_sites[c->range_count].end = c->store_count;
    c->range_count++;
}

// ---------------------------------------------------------------------------
// The concat-operand scanner
// ---------------------------------------------------------------------------

// Record both operands of every `+` in `expr`, then descend.
//
// The default arm is the reason this is safe to extend later: an expression kind
// nobody added records nothing, so its operands stay borrowed. A missed operand
// is a leak we already have.
static void note_concat_operands(WalkCtx* ctx, ASTNode* expr) {
    if (!expr) return;
    Collected* c = ctx->out;

    switch (expr->type) {
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            if (b->operator == TOKEN_PLUS) {
                ASTNode* operands[2] = { b->left, b->right };
                for (int i = 0; i < 2; i++) {
                    if (!operands[i]) continue;
                    if (c->concat_count >= c->concat_cap) {
                        size_t ncap = c->concat_cap ? c->concat_cap * 2 : 8;
                        ASTNode** grown = realloc(c->concat_sites, ncap * sizeof(ASTNode*));
                        // Fail CLOSED, as note_key_site does: an unrecorded
                        // operand is never owned, so nothing frees it.
                        if (!grown) return;
                        c->concat_sites = grown;
                        c->concat_cap = ncap;
                    }
                    c->concat_sites[c->concat_count++] = operands[i];
                }
            }
            note_concat_operands(ctx, b->left);
            note_concat_operands(ctx, b->right);
            return;
        }

        case AST_IDENTIFIER:
        case AST_LITERAL:
            return;

        case AST_UNARY_EXPR:
            note_concat_operands(ctx, ((UnaryExprNode*)expr)->operand);
            return;

        case AST_CALL_EXPR: {
            CallExprNode* call = (CallExprNode*)expr;
            note_concat_operands(ctx, call->function);
            for (ASTNode* a = call->args; a; a = a->next) note_concat_operands(ctx, a);
            return;
        }

        case AST_INDEX_EXPR:
            note_concat_operands(ctx, ((IndexExprNode*)expr)->expr);
            note_concat_operands(ctx, ((IndexExprNode*)expr)->index);
            return;

        case AST_SELECTOR_EXPR:
            note_concat_operands(ctx, ((SelectorExprNode*)expr)->expr);
            return;

        case AST_SLICE_INDEX_EXPR: {
            SliceIndexExprNode* s = (SliceIndexExprNode*)expr;
            note_concat_operands(ctx, s->expr);
            note_concat_operands(ctx, s->low);
            note_concat_operands(ctx, s->high);
            return;
        }

        case AST_SLICE_EXPR:
            for (ASTNode* e = ((SliceLitNode*)expr)->elements; e; e = e->next) {
                note_concat_operands(ctx, e);
            }
            return;

        case AST_ARRAY_LITERAL:
            for (ASTNode* e = ((ArrayLitNode*)expr)->elements; e; e = e->next) {
                note_concat_operands(ctx, e);
            }
            return;

        case AST_PAREN_EXPR: {
            MapLitNode* m = (MapLitNode*)expr;
            for (ASTNode* k = m->keys; k; k = k->next) note_concat_operands(ctx, k);
            for (ASTNode* v = m->values; v; v = v->next) note_concat_operands(ctx, v);
            return;
        }

        case AST_STRUCT_LITERAL:
            for (ASTNode* f = ((StructLiteralNode*)expr)->field_values; f; f = f->next) {
                note_concat_operands(ctx, f);
            }
            return;

        default:
            // Records nothing and marks nothing. This scanner has no
            // conservative direction to take: it only ever ADDS a reclamation,
            // so not reaching an expression costs bytes rather than safety.
            return;
    }
}

// Record every `+` operand in a list of expressions.
static void note_concat_operand_list(WalkCtx* ctx, ASTNode* list) {
    for (ASTNode* e = list; e; e = e->next) note_concat_operands(ctx, e);
}

// Defined below, next to the append collector it pairs with.
static void note_literal_elems(WalkCtx* ctx, const char* target, ASTNode* value);

static void note_declaration(WalkCtx* ctx, const char* name, ASTNode* value) {
    if (!name || strcmp(name, "_") == 0) return;
    LocalRecord* r = intern_record(ctx->out, name);
    if (!r) { ctx->out->unreadable = true; return; }
    if (!r->declared) {
        r->declared = true;
        r->bound_value = value;
        r->block_depth = ctx->block_depth;
        r->loop_header = ctx->in_loop_header;
        // A slice literal's own elements count as stored values, exactly as
        // appended ones do. `[]string{}` records nothing, which is the usual
        // opening move and leaves the appends to decide.
        note_literal_elems(ctx, r->name, value);
    }
    // EVERY declaration, not only the first. See LocalRecord.min_decl_depth.
    // A header declaration anywhere makes the name a header: the release
    // placement that frees a body local at iteration end is wrong for it.
    if (ctx->block_depth < r->min_decl_depth) r->min_decl_depth = ctx->block_depth;
    if (ctx->block_depth > r->max_decl_depth) r->max_decl_depth = ctx->block_depth;
    // One arena declaration is enough: its object has no header to release.
    if (ctx->arena_depth > r->arena_depth) { r->arena_depth = ctx->arena_depth; }
    if (ctx->in_loop_header) {
        r->loop_header = true;
        if (ctx->block_depth < r->min_header_depth) r->min_header_depth = ctx->block_depth;
    }
    if (!record_value(r, value)) { ctx->out->unreadable = true; return; }
    r->binding_count++;
    log_store(ctx->out, r->name);
}

// Is this `L = append(L, ...)` -- a SELF-APPEND?
//
// It matters because such an assignment does not REBIND `L` to a different
// object. It GROWS L's object: append either writes into the existing buffer or
// copies it into a new one, and for an approved L codegen releases the replaced
// buffer at the store (codegen_arc_release_replaced_buffer). One local, one live
// buffer, and ownership never moves. So a release at exit frees exactly the
// buffer `L` still holds, which is correct.
//
// NOT A BINDING, BUT A MID-FUNCTION FREE. That release is why a self-append
// sets LocalRecord.self_appended, and why condition 7 runs for such a local
// although its binding count did not move. See decide().
//
// `t := append(s, x)` is a DIFFERENT and dangerous shape, and it is NOT this
// one. There, t and s can hold the SAME buffer when capacity suffices, and two
// owners means a double free. It stays refused by condition 2, because
// call_result_is_owned finds no summary for `append` and answers false.
//
// The arg-0 identifier must match the assignment target by NAME. `a = append(b,
// x)` is a rebind of `a` to b's buffer, not a self-append.
// Exported for codegen, which must NOT emit a release-before-store at a
// self-append: that walks and frees the ELEMENTS, and the new buffer still
// holds every one of them. When append still realloc'd, that was measured on
// bench/daemon/daemon.goo as 7 invalid reads through goo_slice_release_elems and
// goo_release_with, with the program printing nothing at all. Codegen releases
// only the replaced buffer instead. ONE implementation rather than a second copy
// in codegen: the two must agree, and this is the same predicate the rebind rule
// uses.
static bool is_self_append(const char* target, ASTNode* rhs);

bool release_decision_is_self_append(const char* target, ASTNode* rhs) {
    return is_self_append(target, rhs);
}

static bool is_self_append(const char* target, ASTNode* rhs) {
    if (!target || !rhs || rhs->type != AST_CALL_EXPR) return false;
    CallExprNode* call = (CallExprNode*)rhs;
    if (!call->function || call->function->type != AST_IDENTIFIER) return false;
    if (call->callee_is_declared) {
        return false;   // a user function named append
    }
    if (strcmp(((IdentifierNode*)call->function)->name, "append") != 0) return false;
    ASTNode* first = call->args;
    if (!first || first->type != AST_IDENTIFIER) return false;
    return strcmp(((IdentifierNode*)first)->name, target) == 0;
}

// Record an index-assignment's KEY expression for later classification.
// `m[a][b] = v` records both a and b, because either container could be a map.
static void note_key_site(WalkCtx* ctx, ASTNode* lhs) {
    if (!lhs || lhs->type != AST_INDEX_EXPR) return;
    IndexExprNode* ie = (IndexExprNode*)lhs;
    Collected* c = ctx->out;
    if (c->key_count >= c->key_cap) {
        size_t ncap = c->key_cap ? c->key_cap * 2 : 4;
        ASTNode** grown = realloc(c->key_sites, ncap * sizeof(ASTNode*));
        // Fail CLOSED: an unrecorded site is simply never owned, so the map
        // keeps today's borrow-everything behaviour.
        if (!grown) return;
        c->key_sites = grown;
        c->key_cap = ncap;
    }
    c->key_sites[c->key_count++] = ie->index;
    note_key_site(ctx, ie->expr);
}

// Record one expression stored into slice local `target`. A NULL `expr` is a
// store of a value nobody can name, and it is recorded rather than skipped:
// skipping it would let the slice's other, fresh elements vouch for it.
static bool push_elem_site(Collected* c, const char* target, ASTNode* expr,
                           ASTNode* path, bool holders_only);

static void note_elem_site(WalkCtx* ctx, const char* target, ASTNode* expr) {
    if (!target) {
        return;
    }
    push_elem_site(ctx->out, target, expr, NULL, false);
}

// The local whose OWN array `dest` is, or NULL. A bare local and any slice of
// it (`L`, `L[1:]`, `L[:n][i:]`) share L's array; anything reached through a
// selector or an element index is some other array.
static const char* array_owner_name(ASTNode* dest) {
    while (dest && dest->type == AST_SLICE_INDEX_EXPR) {
        dest = ((SliceIndexExprNode*)dest)->expr;
    }
    if (!dest || dest->type != AST_IDENTIFIER) {
        return NULL;
    }
    return ((IdentifierNode*)dest)->name;
}

// `value` is written into the array `dest` names. NULL value: a value this
// module cannot name, never owned.
static void note_array_write(Collected* c, ASTNode* dest, ASTNode* value) {
    if (!dest) {
        return;
    }
    const char* owner = array_owner_name(dest);
    if (owner) {
        push_elem_site(c, owner, value, NULL, false);
    } else {
        push_elem_site(c, NULL, NULL, dest, false);
    }
}

// Records one site. Returns false, and poisons the function, when it cannot.
static bool push_elem_site(Collected* c, const char* target, ASTNode* expr,
                           ASTNode* path, bool holders_only) {
    if (c->elem_count >= c->elem_cap) {
        size_t ncap = c->elem_cap ? c->elem_cap * 2 : 4;
        void* grown = realloc(c->elem_sites, ncap * sizeof(*c->elem_sites));
        // A dropped site is NOT a safe default: the slice's remaining sites
        // could all be fresh and vouch for the one never seen. So poison the
        // whole function rather than fail open.
        if (!grown) {
            c->elem_sites_lost = true;
            return false;
        }
        c->elem_sites = grown;
        c->elem_cap = ncap;
    }
    c->elem_sites[c->elem_count].target = target;
    c->elem_sites[c->elem_count].expr = expr;
    c->elem_sites[c->elem_count].path = path;
    c->elem_sites[c->elem_count].holders_only = holders_only;
    c->elem_count++;
    return true;
}

// Does `call` name `want`, a builtin or package function, and not a local,
// parameter or named result that shadows it? A shadowed name answers false,
// which only refuses more.
bool call_is_named(Collected* c, const CallExprNode* call, const char* pkg,
                   const char* want) {
    const ASTNode* fn = call->function;
    if (!fn) {
        return false;
    }
    if (fn->type == AST_SELECTOR_EXPR) {
        // The type checker found the package, so no local can shadow it here.
        const SelectorExprNode* sel = (const SelectorExprNode*)fn;
        return pkg && sel->package_path && sel->selector
            && strcmp(sel->package_path, pkg) == 0 && strcmp(sel->selector, want) == 0;
    }
    if (pkg || fn->type != AST_IDENTIFIER) {
        return false;
    }
    const char* name = ((const IdentifierNode*)fn)->name;
    if (!name || strcmp(name, want) != 0) {
        return false;
    }
    if (call->callee_is_declared) {
        return false;   // a function of the program with the name of a builtin
    }
    // A parameter or named result of that name shadows it too, and has no
    // record unless the body assigns it.
    if (release_decl_binds_name(c->decl, want)) {
        return false;
    }
    const LocalRecord* shadow = find_record(c, want);
    return !(shadow && shadow->declared);
}

// A callee that reads the slices it is passed and writes none of their
// elements. DECIDED ONE CALLEE AT A TIME, each with a release_decision_test
// row: no summary says what a callee does to a slice's elements, so every
// other call is assumed to write them. strings.Join is here because the
// daemon's parts and bench/text's kept reach it and own their elements.
static bool call_reads_slices_only(Collected* c, const CallExprNode* call) {
    return call_is_named(c, call, NULL, "len")
        || call_is_named(c, call, NULL, "cap")
        || call_is_named(c, call, "strings", "Join");
}

// THE TWO PLACES WHERE THIS MODULE READS A TYPE, and only to skip. A missing type, or
// any kind that is not in the list, is false: the check can only lose a refusal for a
// value whose type proves that it holds no pointer, or no array.
bool type_has_no_pointer(const Type* t) {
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

// A bool, number or string argument reaches no array, so passing one
// (`strings.ToUpper(w)` with w ranging over xs) must not read as handing the callee
// xs's array, which is what local_escape's "w may hold xs" would otherwise say.
static bool type_holds_no_array(const Type* t) {
    return type_has_no_pointer(t) || (t && t->kind == TYPE_STRING);
}

// A callee can write each array that it can reach through an argument. For a bare
// local or a slice of one, that is the local's own array, a direct site with a
// value nobody can name. It is also each array that the local HOLDS: with
// `w := W{parts: x}`, `lend(w)` can store into x. Only a slice whose elements hold
// no array excludes that. Any other path is a holders-only site, see
// Collected.elem_sites.
static void note_call_arg(Collected* c, ASTNode* arg) {
    const Type* t = arg->node_type;
    if (type_holds_no_array(t)) {
        return;
    }
    const char* owner = array_owner_name(arg);
    if (!owner) {
        push_elem_site(c, NULL, NULL, arg, true);
        return;
    }
    push_elem_site(c, owner, NULL, NULL, false);
    const bool holds_none = t && t->kind == TYPE_SLICE && type_holds_no_array(t->data.slice.element_type);
    LocalRecord* record = find_record(c, owner);
    if (record && !holds_none) {
        record->written_through_path = true;
    }
}

// Every call, wherever it sits, from returns_fresh's complete scan, because
// the statement walk above does not reach every expression.
//
// An append that is NOT a recorded self-append writes its arguments into its
// first argument's array: `q := append(p[:1], s)` puts s in p's slot 1. Any
// other callee may write into the array of a slice it is passed, `fill(xs, v)`
// doing `a[0] = v`, unless it is on the read-only list.
void note_calls(Collected* c, FuncDeclNode* decl) {
    ASTNode** calls = NULL;
    size_t n = 0;
    if (!returns_fresh_calls(decl, &calls, &n)) {
        c->elem_sites_lost = true;   // an incomplete list: any array may be written
    }
    for (size_t i = 0; i < n; i++) {
        CallExprNode* call = (CallExprNode*)calls[i];
        if (!call_is_named(c, call, NULL, "append")) {
            if (call_reads_slices_only(c, call)) {
                continue;
            }
            for (ASTNode* a = call->args; a; a = a->next) {
                note_call_arg(c, a);
            }
            continue;
        }
        bool is_self = false;
        for (size_t k = 0; k < c->self_append_count && !is_self; k++) {
            is_self = (c->self_append_calls[k] == calls[i]);
        }
        if (is_self) {
            continue;
        }
        ASTNode* dest = call->args;
        if (!dest) {
            continue;
        }
        for (ASTNode* a = dest->next; a; a = a->next) {
            // A spread copies the ELEMENTS of `a`, which no node names.
            bool spread = call->has_spread && a->next == NULL;
            note_array_write(c, dest, spread ? NULL : a);
        }
    }
    free(calls);
}

static void note_self_append_call(Collected* c, ASTNode* call) {
    if (c->self_append_count >= c->self_append_cap) {
        size_t ncap = (c->self_append_cap != 0U) ? (c->self_append_cap * 2U) : 4U;
        ASTNode** grown = realloc(c->self_append_calls, ncap * sizeof(ASTNode*));
        // An unrecorded self-append is later read as an OTHER append and its
        // arguments recorded a second time, which only refuses more.
        if (!grown) {
            return;
        }
        c->self_append_calls = grown;
        c->self_append_cap = ncap;
    }
    c->self_append_calls[c->self_append_count++] = call;
}

// Every element expression of a slice literal, or nothing if `value` is not
// one. An EMPTY literal records nothing and is the common opening move --
// `parts := []string{}` -- which leaves ownership decided entirely by the
// appends that follow.
static void note_literal_elems(WalkCtx* ctx, const char* target, ASTNode* value) {
    if (!value || value->type != AST_SLICE_EXPR) return;
    for (ASTNode* e = ((SliceLitNode*)value)->elements; e; e = e->next) {
        note_elem_site(ctx, target, e);
    }
}

// The arguments a self-append adds, which are args 1..n of `append(L, ...)`.
// Arg 0 is L itself and is not a new element.
static void note_append_elems(WalkCtx* ctx, const char* target, ASTNode* rhs) {
    CallExprNode* call = (CallExprNode*)rhs;
    ASTNode* a = call->args;
    if (!a) return;
    for (a = a->next; a; a = a->next) note_elem_site(ctx, target, a);
}

// An ASSIGNMENT, not a declaration. The COUNT is what condition 4 reads, so the
// assigned value needs classifying only far enough to spot a self-append.
// `D[i] = e` puts e in one of the slots of D's array, where an exit walk of
// that array's elements will release it. So e is an element site exactly as an
// appended argument is. When D is L or a slice of L the array is L's own; when
// D is `q[0]` or `b.f` it is an array some local HOLDS, an indirect site.
//
// A map store has the same shape and is recorded too. That is harmless:
// codegen applies owns_elems to TYPE_SLICE locals only, because this module
// holds no types and cannot tell the two apart.
static void note_index_store(WalkCtx* ctx, ASTNode* lhs, ASTNode* rhs, bool plain_assign) {
    if (lhs->type != AST_INDEX_EXPR) {
        return;
    }
    // A compound store's value is `D[i] op rhs`, which has no node to record.
    note_array_write(ctx->out, ((IndexExprNode*)lhs)->expr, plain_assign ? rhs : NULL);
}

static void note_assignment(WalkCtx* ctx, ASTNode* lhs, ASTNode* rhs, bool plain_assign) {
    if (!lhs) return;
    // Before the identifier test below returns: an index target is not a rebind
    // of any local, but its KEY is a candidate for map ownership, and its VALUE
    // becomes an element of the indexed slice.
    note_key_site(ctx, lhs);
    note_index_store(ctx, lhs, rhs, plain_assign);
    if (lhs->type != AST_IDENTIFIER) return;   // a field/index store is not a rebind of the local
    const char* name = ((IdentifierNode*)lhs)->name;
    if (!name || strcmp(name, "_") == 0) return;
    LocalRecord* r = intern_record(ctx->out, name);
    if (!r) { ctx->out->unreadable = true; return; }
    // Every store reaches the log, the self-append included: each one frees
    // what the slot held, the old value or the replaced array.
    log_store(ctx->out, r->name);
    // A self-append grows the same object, so it is not a new binding. Only a
    // plain `=` qualifies; a compound operator is never an append.
    if (plain_assign && is_self_append(name, rhs)) {
        // ...and every argument after arg 0 is a NEW ELEMENT of that object.
        note_append_elems(ctx, r->name, rhs);
        note_self_append_call(ctx->out, rhs);
        r->self_appended = true;
        return;
    }
    // A COMPOUND assignment (`s += x`) stores the result of `lhs op rhs`, NOT
    // `rhs`. There is no AST node for that result to record, and recording NULL
    // would be read as "no initialiser, slot is zeroed, safe" -- which is a lie
    // about a slot that holds a real value.
    //
    // So it is refused by its own flag rather than described badly. `s += x` on
    // strings does store a fresh goo_string_concat buffer and IS releasable in
    // principle; relaxing this needs a row that proves it, not an inference
    // here, because this module holds no types and cannot tell that `+=` from an
    // integer one.
    if (!plain_assign) {
        r->has_unsafe_value = true;
    } else if (!record_value(r, rhs)) {
        ctx->out->unreadable = true;
        return;
    }
    r->binding_count++;
}

static bool is_assign_operator(TokenType op) {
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

// `pkg.Fn(...)` or `x.m(...)`. condition 2 decides whether the base is a
// package and the row is audited; this only keeps a bare Goo call out.
static bool is_call(const ASTNode* v) {
    return v && v->type == AST_CALL_EXPR && ((const CallExprNode*)v)->function;
}

// Seed `names` from a parallel `values` list. The shape `a, b := f(), g()` and
// `var a, b = x, y` share it. When ONE value feeds several names -- the daemon's
// `n, err := strconv.Atoi(f)` shape -- that value is attributed to every target.
// Any OTHER count mismatch is a shape this module does not understand, and the
// safe answer there is still NULL, which condition 2 refuses.
static void seed_names(WalkCtx* ctx, char** names, size_t name_count, ASTNode* values) {
    size_t value_count = 0;
    for (ASTNode* v = values; v; v = v->next) value_count++;

    if (value_count == name_count) {
        ASTNode* v = values;
        for (size_t i = 0; i < name_count; i++) {
            note_declaration(ctx, names[i], v);
            if (v) v = v->next;
        }
        return;
    }
    // COUNTS DIFFER: `a, b := f()`, one call feeding several names, and every
    // name keeps the call.
    //
    // "No result aliases an ARGUMENT" does not make every result owned: two
    // results can be ONE object. A Goo `return b, b` gave the caller two owners
    // of one box, and both released it (finding C2, review C-2). Condition 2
    // therefore asks the callee's returns_fresh, which proves a multi-result
    // function only when every return gives distinct objects
    // (returns_fresh.c, multi_returns_distinct). An unproved callee reads as
    // not owned, so the names are refused as they were when this was NULL.
    //
    // A SHIM call is proved by its audited non_retaining row. Every
    // multi-result shim is an error union (SHIM_RET_ATOI_RESULT,
    // _STRING_RESULT, _BYTES_RESULT, _F64_RESULT): one side is filled and the other is zero on
    // every path, so the two results are never one object.
    // examples/arc_release_tuple_probe.goo pins the bytes.
    ASTNode* single = (value_count == 1 && is_call(values)) ? values : NULL;
    // A NULL value says nothing about what the names now hold, so condition 7
    // reads the right-hand side itself.
    note_held_list(ctx->out, values);
    for (size_t i = 0; i < name_count; i++) note_declaration(ctx, names[i], single);
}

// `var xs []T`: a slice declared with no value.
static bool declares_nil_slice(const VarDeclNode* n) {
    const Type* t = n->base.node_type;
    return !n->values && t && t->kind == TYPE_SLICE;
}

void walk_stmts(WalkCtx* ctx, ASTNode* stmt) {
    for (; stmt; stmt = stmt->next) {
        switch (stmt->type) {
            case AST_BLOCK_STMT:
                walk_stmts(ctx, ((BlockStmtNode*)stmt)->statements);
                break;

            case AST_EXPR_STMT: {
                ASTNode* e = ((ExprStmtNode*)stmt)->expr;
                note_concat_operands(ctx, e);
                if (e && e->type == AST_BINARY_EXPR) {
                    BinaryExprNode* b = (BinaryExprNode*)e;
                    if (is_assign_operator(b->operator)) {
                        note_assignment(ctx, b->left, b->right,
                                        b->operator == TOKEN_ASSIGN);
                    }
                }
                break;
            }

            case AST_VAR_DECL: {
                VarDeclNode* n = (VarDeclNode*)stmt;
                if (declares_nil_slice(n)) {
                    for (size_t i = 0; i < n->name_count; i++) {
                        note_declaration(ctx, n->names[i], stmt);
                    }
                    break;
                }
                note_concat_operand_list(ctx, n->values);
                seed_names(ctx, n->names, n->name_count, n->values);
                break;
            }

            case AST_CONST_DECL: {
                ConstDeclNode* n = (ConstDeclNode*)stmt;
                note_concat_operand_list(ctx, n->values);
                seed_names(ctx, n->names, n->name_count, n->values);
                break;
            }

            case AST_MULTI_ASSIGN: {
                MultiAssignNode* n = (MultiAssignNode*)stmt;
                note_concat_operand_list(ctx, n->values);
                // `targets` is a NODE LIST, not a name array. `a, b := f()`
                // declares, `a, b = x, y` assigns; either way condition 4 only
                // needs the count. When ONE value feeds several names -- the
                // daemon's `n, err := strconv.Atoi(f)` shape -- the call is
                // attributed to every target, and condition 2 asks whether the
                // callee proves its results distinct. See seed_names.
                size_t tcount = 0, vcount = 0;
                for (ASTNode* t = n->targets; t; t = t->next) tcount++;
                for (ASTNode* v = n->values; v; v = v->next) vcount++;
                // Unpaired, the targets record NULL or one shared call, so
                // condition 7 reads the right-hand side itself. See seed_names.
                if (tcount != vcount) {
                    note_held_list(ctx->out, n->values);
                }

                ASTNode* v = n->values;
                for (ASTNode* t = n->targets; t; t = t->next) {
                    if (multi_assign_declares(n, t)) {
                        if (t->type == AST_IDENTIFIER) {
                            note_declaration(ctx, ((IdentifierNode*)t)->name,
                                             (tcount == vcount) ? v
                                                 : ((vcount == 1 && is_call(n->values))
                                                        ? n->values : NULL));
                        }
                    } else {
                        // Hand the rhs over only when the pairing is real.
                        // Everything else note_assignment does -- the binding
                        // count, the key sites -- still runs.
                        note_assignment(ctx, t, (tcount == vcount) ? v : NULL, true);
                    }
                    if (v) v = v->next;
                }
                break;
            }

            case AST_IF_STMT: {
                // CONDITION 5. Both arms are raised, and independently: a local
                // declared in EITHER branch has a slot on every path and a value
                // only on the taken one. See decide() for the measurement.
                IfStmtNode* n = (IfStmtNode*)stmt;
                walk_stmts(ctx, n->then_stmt);
                walk_stmts(ctx, n->else_stmt);
                break;
            }

            case AST_FOR_STMT: {
                ForStmtNode* n = (ForStmtNode*)stmt;
                ctx->block_depth++;
                // The init clause declares INSIDE the loop's own scope (`i` in
                // `for i := 0; ...`), so it is counted at the raised depth.
                //
                // AND IT IS FLAGGED AS THE HEADER, which is what keeps condition
                // 6 from approving it. `i` is bound ONCE for the whole loop and
                // read by every following iteration's condition, so it is not an
                // iteration-scoped value however it is declared. See
                // LocalRecord.loop_header.
                bool saved_header = ctx->in_loop_header;
                ctx->in_loop_header = true;
                walk_stmts(ctx, n->init);
                walk_stmts(ctx, n->post);
                // `for k, v := range xs` binds k and v per ITERATION, and both
                // are views derived from the range expression. Recording them
                // keeps the plan honest; condition 2 refuses them as views and
                // the header flag refuses them again, on purpose -- one reason
                // that holds is not the same as two.
                if (n->range_expr) {
                    if (n->key_name)   note_declaration(ctx, n->key_name, NULL);
                    if (n->value_name) note_declaration(ctx, n->value_name, NULL);
                }
                ctx->in_loop_header = saved_header;
                // The body's stores are the span the range temporary is live
                // across. Header stores are outside it: the range expression
                // is evaluated after the init clause and before any body.
                size_t body_begin = ctx->out->store_count;
                walk_stmts(ctx, n->body);
                if (n->range_expr) {
                    note_range_site(ctx->out, n, body_begin);
                }
                ctx->block_depth--;
                break;
            }

            case AST_ARENA_BLOCK: {
                ctx->arena_depth++;
                walk_stmts(ctx, ((ArenaBlockNode*)stmt)->body);
                ctx->arena_depth--;
                break;
            }

            case AST_UNSAFE_STMT:
                walk_stmts(ctx, ((UnsafeStmtNode*)stmt)->body);
                break;

            // ---- THE PRECISION CLIFF: switch / type switch / select / if let --
            //
            // Before these four arms every one of them fell to `default:` and
            // marked the WHOLE function unreadable, so each local in it refused
            // with RELEASE_NO_UNKNOWN. Row 17 pinned that.
            //
            // A CASE LIST IS NOT A STATEMENT LIST. The cases hang off `next` the
            // same way statements do, so handing them to walk_stmts would send
            // each one to `default:` and undo the whole arm. Iterate here and
            // walk only the BODIES, which is what escape_core.c does.
            //
            // A case node of an unexpected kind marks the function unreadable
            // rather than being skipped. escape_core skips it, because there
            // `escapes = true` is the safe answer; here the safe answer is the
            // other way and an unwalked body can hide an assignment.

            case AST_SWITCH_STMT: {
                SwitchStmtNode* n = (SwitchStmtNode*)stmt;
                // `default:` is an AST_CASE_CLAUSE with NULL exprs -- the parser
                // never builds AST_DEFAULT_CLAUSE -- so one test covers both.
                // A BREAK SCOPE, so the depth rises exactly as cfctx's does.
                ctx->block_depth++;
                for (ASTNode* c = n->cases; c; c = c->next) {
                    if (c->type != AST_CASE_CLAUSE) { ctx->out->unreadable = true; continue; }
                    walk_stmts(ctx, ((CaseClauseNode*)c)->body);
                }
                ctx->block_depth--;
                break;
            }

            case AST_TYPE_SWITCH: {
                TypeSwitchNode* n = (TypeSwitchNode*)stmt;
                // The guard's bind is recorded BEFORE the depth rises, on purpose.
                // `v := x.(type)` is a VIEW of the interface's data pointer, so a
                // NULL binding value makes condition 2 refuse it with NOT_OWNED --
                // the more fundamental cause, and one that no zero-store increment
                // could ever lift. Pinned by row 30.
                // A BREAK SCOPE, and the rise comes BEFORE the bind because
                // codegen_generate_type_switch_stmt pushes its break scope
                // before it generates any case body, and the bind is created
                // inside one. The two counters must agree at every point, which
                // is the invariant the switch defect broke.
                ctx->block_depth++;
                if (n->bind_name && n->bind_name->type == AST_IDENTIFIER) {
                    note_declaration(ctx, ((IdentifierNode*)n->bind_name)->name, NULL);
                    note_held_expr(ctx->out, n->expr);
                }
                for (ASTNode* c = n->cases; c; c = c->next) {
                    if (c->type != AST_TYPE_CASE) { ctx->out->unreadable = true; continue; }
                    walk_stmts(ctx, ((TypeCaseNode*)c)->body);
                }
                ctx->block_depth--;
                break;
            }

            case AST_SELECT_STMT: {
                SelectStmtNode* n = (SelectStmtNode*)stmt;
                // A BREAK SCOPE, as cfctx_push_break_scope makes it.
                ctx->block_depth++;
                for (ASTNode* c = n->cases; c; c = c->next) {
                    if (c->type != AST_SELECT_CASE) { ctx->out->unreadable = true; continue; }
                    SelectCaseNode* sc = (SelectCaseNode*)c;
                    // `comm` IS AN EXPRESSION, NOT A STATEMENT. The grammar builds
                    // every select case from `CASE ... expression COLON case_body`
                    // (src/parser/parser.y), so it holds `<-ch` or `ch <- v`.
                    // Handing it to walk_stmts sent it straight to `default:` and
                    // marked the function unreadable -- measured: row 32 read
                    // RELEASE_NO_UNKNOWN instead of RELEASE_NO_REBOUND with the
                    // select arm otherwise complete. Classify it here instead.
                    //
                    // An assignment is a binary expression in this AST, so that is
                    // the one shape that can rebind a local. Anything else -- a
                    // receive, a send, a call -- binds nothing.
                    if (sc->comm && sc->comm->type == AST_BINARY_EXPR) {
                        BinaryExprNode* cb = (BinaryExprNode*)sc->comm;
                        if (is_assign_operator(cb->operator)) {
                            note_assignment(ctx, cb->left, cb->right,
                                            cb->operator == TOKEN_ASSIGN);
                        }
                    }
                    // is_declare IS THE SOUNDNESS-CRITICAL FIELD (include/ast.h):
                    //   1  `case v := <-ch:` declares, scoped to the case body.
                    //   0  `case v = <-ch:` ASSIGNS INTO AN OUTER LOCAL. Missing
                    //      this leaves a rebound local at a count of 1, so it
                    //      would be released while holding whatever the channel
                    //      delivered -- the declaration site can be a clean
                    //      allocation, so condition 2 alone does not catch it.
                    //      Pinned by row 32.
                    //  -1  `v, ok := <-ch`, which type_check_select_stmt ALWAYS
                    //      rejects (close() is unsupported in v1), so it never
                    //      reaches codegen and no release can be emitted for it.
                    //      bind_name is NULL there, so the guard below covers it.
                    if (sc->bind_name && strcmp(sc->bind_name, "_") != 0) {
                        if (sc->is_declare == 1) {
                            note_declaration(ctx, sc->bind_name, NULL);
                        } else if (sc->is_declare == 0) {
                            LocalRecord* r = intern_record(ctx->out, sc->bind_name);
                            if (!r) ctx->out->unreadable = true;
                            // A value reaches the slot and NO node is recorded
                            // for it, so the values list is incomplete here. The
                            // rebound path must not read that silence as "no
                            // values, nothing unsafe".
                            else    {
                                r->has_unsafe_value = true;
                                r->binding_count++;
                                log_store(ctx->out, r->name);
                            }
                        }
                    }
                    walk_stmts(ctx, sc->body);
                }
                ctx->block_depth--;
                break;
            }

            case AST_IF_LET_STMT: {
                IfLetStmtNode* n = (IfLetStmtNode*)stmt;
                // Recorded before the depth rises, for the reason the type-switch
                // bind is: the unwrapped value aliases whatever the nullable held,
                // so NOT_OWNED is the cause that will never stop being true.
                note_declaration(ctx, n->var_name, NULL);
                note_held_expr(ctx->out, n->nullable_expr);
                walk_stmts(ctx, n->then_stmt);
                walk_stmts(ctx, n->else_stmt);
                break;
            }

            case AST_RETURN_STMT:
                // THE DAEMON'S OWN SHAPE. Its whole reply is built in the return
                // expression, and before this the arm below reached nothing in
                // it. No local is bound here, so the rest of the arm still holds.
                note_concat_operand_list(ctx, ((ReturnStmtNode*)stmt)->values);
                break;

            case AST_BREAK_STMT:
            case AST_CONTINUE_STMT:
            case AST_GO_STMT:
            case AST_DEFER_STMT:
                // None of these binds a local. A `go`/`defer` argument can make a
                // local escape, and condition 1 is what refuses it -- local_escape
                // already treats both as escaping.
                break;

            default:
                // An unrecognised statement kind might assign to a local, and a
                // missed assignment would let a rebound local be released. Refuse
                // the whole function rather than guess. This is the same
                // conservative default the escape passes take, pointed the other
                // way because the safe answer here is `false`.
                ctx->out->unreadable = true;
                break;
        }
    }
}

static bool var_decl_list_has(const ASTNode* list, const char* name) {
    for (const ASTNode* p = list; p; p = p->next) {
        if (p->type != AST_VAR_DECL) continue;
        const VarDeclNode* vd = (const VarDeclNode*)p;
        for (size_t i = 0; vd->names && i < vd->name_count; i++) {
            if (vd->names[i] && strcmp(vd->names[i], name) == 0) return true;
        }
    }
    return false;
}

// Is `name` a parameter (the receiver included) or a named result of `decl`?
// No decl answers true, which refuses: the caller cannot rule the name out.
bool release_decl_binds_name(const FuncDeclNode* decl, const char* name) {
    if (!decl) return true;
    if (var_decl_list_has(decl->params, name)) return true;
    return var_decl_list_has(result_list_fields(decl->return_type), name);
}

void collected_free(Collected* c) {
    for (size_t i = 0; i < c->count; i++) {
        free(c->items[i].name);
        // The elements are borrowed AST nodes; only the array is ours.
        free(c->items[i].values);
    }
    free(c->items);
    c->items = NULL;
    c->count = c->cap = 0;
    // The elements are borrowed AST nodes; only the arrays are ours.
    free(c->key_sites);
    c->key_sites = NULL;
    c->key_count = c->key_cap = 0;
    free(c->concat_sites);
    c->concat_sites = NULL;
    c->concat_count = c->concat_cap = 0;
    free(c->elem_sites);
    c->elem_sites = NULL;
    free(c->self_append_calls);
    c->self_append_calls = NULL;
    c->self_append_count = 0;
    c->self_append_cap = 0;
    c->elem_count = c->elem_cap = 0;
    free(c->held_exprs);
    c->held_exprs = NULL;
    c->held_count = 0;
    c->held_cap = 0;
    free(c->store_log);
    c->store_log = NULL;
    c->store_count = 0;
    c->store_cap = 0;
    free(c->range_sites);
    c->range_sites = NULL;
    c->range_count = 0;
    c->range_cap = 0;
    // The names are borrowed from the AST; only the array is ours.
    free(c->addr_names);
    c->addr_names = NULL;
    c->addr_count = 0;
    free(c->field_addr_names);
    c->field_addr_names = NULL;
    c->field_addr_count = 0;
}
