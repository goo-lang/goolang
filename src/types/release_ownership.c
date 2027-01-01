// Decides whether a value is new memory that its local owns (condition 2).

#include "param_escape.h"
#include "nonretaining.h"
#include "shim_signatures.h"
#include "types.h"
#include <string.h>
#include "src/types/release_decision_internal.h"

// ---------------------------------------------------------------------------
// Condition 2 — ownership, decided at the binding site
// ---------------------------------------------------------------------------

static bool is_new_call(ASTNode* expr) {
    if (!expr || expr->type != AST_CALL_EXPR) return false;
    CallExprNode* call = (CallExprNode*)expr;
    return call->function && call->function->type == AST_IDENTIFIER &&
           strcmp(((IdentifierNode*)call->function)->name, "new") == 0;
}

bool release_is_addr_of_composite(const ASTNode* expr) {
    if (!expr || expr->type != AST_UNARY_EXPR) return false;
    const UnaryExprNode* u = (const UnaryExprNode*)expr;
    return u->operator == TOKEN_BIT_AND && u->operand &&
           u->operand->type == AST_STRUCT_LITERAL;
}

// A selector callee whose base names one of THIS function's locals is a method
// call on that local, not a package call. Without this guard a local named
// `strings` would collect the strings package's whitelist -- the same hole
// selector_base_is_local closes in escape_core.c, and param_escape row 23 pins.
static bool selector_base_is_local(Collected* c, ASTNode* selector) {
    if (!selector || selector->type != AST_SELECTOR_EXPR) return false;
    ASTNode* base = ((SelectorExprNode*)selector)->expr;
    if (!base || base->type != AST_IDENTIFIER) return false;
    return find_record(c, ((IdentifierNode*)base)->name) != NULL;
}

static bool call_result_is_owned(Collected* c, const ParamEscapeResult* pe, ASTNode* expr) {
    CallExprNode* call = (CallExprNode*)expr;
    if (!call->function) return false;

    if (call->function->type == AST_IDENTIFIER) {
        const char* name = ((IdentifierNode*)call->function)->name;
        // A local, a parameter or a named result spelled like a function is a
        // func VALUE. Its call reaches whatever it holds, not the summary.
        if (find_record(c, name) || release_decl_binds_name(c->decl, name)) return false;
        // Owned only on a positive proof (finding C2). `!return_escapes` was
        // used here, and it says only that the result derives from no
        // PARAMETER: a callee returning a global, or a value it also stored in
        // a container, passed that test and the caller freed live memory.
        //
        // The helper also requires !return_escapes, because has_alias prunes
        // an owned call result whole: fresh memory that holds an argument
        // (`return &Holder{p: b}`) must not count as free of our locals. It
        // skips method summaries, since a bare call never calls a method, and
        // a miss -- a package-level func variable, an external -- is false.
        return param_escape_call_result_is_owned(pe, name);
    }

    if (call->function->type == AST_SELECTOR_EXPR) {
        if (selector_base_is_local(c, call->function)) return false;
        const SelectorExprNode* sel = (const SelectorExprNode*)call->function;
        // Goo source answers for itself, and a method never owns its result here.
        if (sel->func_decl) { return param_escape_function_result_is_owned(pe, sel->func_decl); }
        if (!sel->expr || sel->expr->type != AST_IDENTIFIER || !sel->selector) return false;
        const char* pkg = sel->package_path;
        // `qir.Qubit` and `qir.Result` are non-ARC opaque QIR handles (no
        // GOO_OBJ_HEADER_SIZE prefix); never classify a `qir.*` call result as
        // an ARC-owned heap buffer.
        if (!pkg || strcmp(pkg, "qir") == 0) {
            return false;
        }
        return shim_signature_is_non_retaining(pkg, sel->selector) != 0;
    }

    return false;
}

// Does local `name`'s DECLARATION hand it a slice whose elements it owns?
//
// The element sites collected during the walk cover the two ways a program
// STORES into a slice it already has -- a literal's elements, and an append.
// They cannot cover the third way a slice gets its contents, which is arriving
// fully populated from a call. `fields := strings.Split(req, ",")` records no
// element site at all, so before this the slice owned nothing and its parts
// leaked. Measured on bench/daemon/daemon.goo: 273,982 bytes per 2,000
// requests, the largest single item left after PR #274.
//
// Only a SHIM can answer, and only from a table. A Goo callee would need a
// summary saying "the slice I return owns its elements", which param_escape
// does not compute -- return_escapes is about the slice VALUE, not its
// contents. So a Goo call reaches the final `return false` here, and row 10
// pins that.
static bool call_returns_owned_elems(Collected* c, const ASTNode* v) {
    if (!v || v->type != AST_CALL_EXPR) return false;

    ASTNode* fn = ((const CallExprNode*)v)->function;
    if (!fn || fn->type != AST_SELECTOR_EXPR) return false;

    // A method call on a LOCAL is not a package call, and the table is keyed by
    // package. Same guard call_result_is_owned makes, for the same reason.
    if (selector_base_is_local(c, fn)) return false;

    const SelectorExprNode* sel = (const SelectorExprNode*)fn;
    if (!sel->expr || sel->expr->type != AST_IDENTIFIER || !sel->selector) return false;

    return shim_signature_returns_owned_elems(sel->package_path, sel->selector) != 0;
}

// Does `name` hold the elements of such a call?
//
// BOUND ONCE IS REQUIRED, not inherited. The verdict's condition 4 already
// refuses a rebound local, and codegen emits no element release without a
// buffer release to hang it on -- but owns_elems is documented as INDEPENDENT
// of the verdict, so it must answer honestly on its own. A local rebound away
// from its Split result no longer holds those elements.
bool binding_returns_owned_elems(Collected* c, const char* name) {
    if (!c || !name) return false;

    const LocalRecord* r = find_record(c, name);
    if (!r || !r->declared) return false;
    if (r->binding_count != 1) return false;   // see the comment above
    return call_returns_owned_elems(c, r->bound_value);
}

// `make([]T, n)` and `make(map[K]V)` are fresh allocations, lowered through
// goo_slice_alloc and the map literal's path (call_codegen.c), so the same
// ARC block a literal gets. Without this a make'd slice was never released,
// and an MNIST trainer kept every per-sample slice. A CHANNEL is left out on
// purpose: it is shared by design and nothing here proves its last user.
static bool is_owned_make(Collected* c, ASTNode* expr) {
    if (!expr || expr->type != AST_CALL_EXPR) {
        return false;
    }
    CallExprNode* call = (CallExprNode*)expr;
    if (!call_is_named(c, call, NULL, "make") || !call->args) {
        return false;
    }
    ASTNodeType kind = call->args->type;
    return kind == AST_SLICE_TYPE || kind == AST_MAP_TYPE;
}

// `string(b)` and `string(r)`. As with `[]byte(s)`, the result is new memory, and it
// aliases nothing even when b is borrowed.
static bool is_string_conversion(Collected* c, const ASTNode* expr) {
    if (!expr || expr->type != AST_CALL_EXPR) {
        return false;
    }
    const CallExprNode* call = (const CallExprNode*)expr;
    return call_is_named(c, call, NULL, "string") && goo_call_makes_string(call);
}

// A METHOD VALUE (`g := t.get`) is a fresh allocation: codegen builds a
// goo_alloc'd environment cell holding the receiver (composite_codegen.c,
// codegen_generate_method_value), and nothing else points at it. A
// func-typed FIELD read (`g := s.cb`) is NOT one -- it copies a pair whose
// environment belongs to the struct -- so this mirrors codegen's own
// field-versus-method test exactly, and refuses anything it cannot place.
// A promoted field or method is rewritten by the checker until the leaf is a
// direct member of its owner (expression_checker.c, embed_wrap_base), so the
// direct field list is the whole question. Rows 109-110 and 117-118.
bool is_method_value(const ASTNode* expr) {
    if (!expr || expr->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const Type* vt = expr->node_type;
    if (!vt || vt->kind != TYPE_FUNCTION) {
        return false;
    }
    const SelectorExprNode* sel = (const SelectorExprNode*)expr;
    const Type* bt = sel->expr ? sel->expr->node_type : NULL;
    if (bt && bt->kind == TYPE_POINTER) {
        bt = bt->data.pointer.pointee_type;
    }
    if (!bt || !sel->selector) {
        return false;
    }
    if (bt->kind == TYPE_STRUCT) {
        // A missed field would read a func FIELD as an owned method value
        // and free the struct's closure environment.
        return !type_struct_has_field(bt, sel->selector);
    }
    // A named non-struct type has no fields, so an accepted selector on it is
    // a method. Only kinds that can carry a method set qualify; a package, an
    // interface (dispatched through its vtable, no bound env) and `error` do
    // not.
    if (!bt->name || type_is_error(bt)) {
        return false;
    }
    switch (bt->kind) {
        case TYPE_BOOL: case TYPE_STRING: case TYPE_CHAR:
        case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64:
        case TYPE_UINT8: case TYPE_UINT16: case TYPE_UINT32: case TYPE_UINT64:
        case TYPE_FLOAT32: case TYPE_FLOAT64:
        case TYPE_ARRAY: case TYPE_SLICE: case TYPE_MAP:
            return true;
        default:
            return false;
    }
}

bool binding_is_owned(Collected* c, const ParamEscapeResult* pe, ASTNode* value) {
    if (!value) return false;

    if (is_new_call(value) || release_is_addr_of_composite(value)) return true;
    if (is_owned_make(c, value)) {
        return true;
    }
    if (is_method_value(value)) {
        return true;
    }
    if (is_string_conversion(c, value)) {
        return true;
    }

    switch (value->type) {
        // `var xs []T`, see LocalRecord.values. The local owns the nil slice as
        // it owns the empty one of `xs := []T{}`: nobody else can free it.
        case AST_VAR_DECL:
            return true;

        // A fresh composite is a fresh allocation, so the local owns it.
        case AST_STRUCT_LITERAL:
        case AST_SLICE_EXPR:      // a slice literal (SliceLitNode)
        case AST_ARRAY_LITERAL:
        case AST_PAREN_EXPR:      // a map literal (MapLitNode)
            return true;

        // `[]byte(s)` COPIES. The checker admits only a string operand here
        // (expression_checker.c), and codegen lowers every one to
        // goo_bytes_from_string, which allocates and memcpy's. So the result
        // aliases nothing, even when s is borrowed. A slice-to-slice
        // conversion, which would share its array, never reaches this node.
        case AST_SLICE_CONVERSION:
            // The grammar's `slice_type ( expression )` always fills operand.
            GOO_ASSERT(((SliceConvNode*)value)->operand != NULL);
            return true;

        case AST_CALL_EXPR:
            return call_result_is_owned(c, pe, value);

        // CONCATENATION IS AN ALLOCATION. `s := a + b` on strings lowers to
        // goo_string_concat (src/runtime/runtime.c:523), which always returns
        // fresh goo_alloc memory -- or {NULL, 0} when both operands are empty,
        // and goo_release is a no-op on NULL. It COPIES both operands, so the
        // result aliases neither and a parameter operand is as safe as a local
        // one. That is the whole difference from borrowView's `s[1:]`, which
        // returns a view and stays refused by AST_SLICE_INDEX_EXPR below.
        //
        // WITHOUT THIS ARM THE STRING RELEASE IS WORTH LITTLE: the only owned
        // string bindings left are a Goo call, a non-retaining shim and a
        // conversion, and concatenation is how ordinary Goo code builds a string.
        //
        // AN INTEGER `+` REACHES HERE TOO, and that is deliberate. This module is
        // pure AST and holds no type information, so it cannot tell the two
        // apart. Approving both costs nothing, because the decision is only HALF
        // the guard: codegen_arc_note_local refuses every slot that is not a
        // pointer, a 3-field slice or a 2-field string, and an int's slot is a
        // bare i64. Do NOT narrow this arm to "recover" precision -- the
        // two-layer split is what keeps each layer simple. Pinned by rows 22-25.
        //
        // ONLY `+`. No other binary operator yields a heap value in Go: the
        // comparisons and the logical operators yield a bool, and the remaining
        // arithmetic operators are numeric.
        case AST_BINARY_EXPR:
            return ((BinaryExprNode*)value)->operator == TOKEN_PLUS;

        // A VIEW into something this local does not own. `c := s[1:]` is the
        // shape include/local_escape.h names, and it needs no call to be wrong.
        case AST_SLICE_INDEX_EXPR:
        case AST_INDEX_EXPR:
        case AST_SELECTOR_EXPR:
            return false;

        // An alias. Only ONE owner may release, or the buffer is freed twice.
        case AST_IDENTIFIER:
            return false;

        default:
            // Includes a literal, which owns no heap object worth releasing, and
            // every construct not listed above.
            return false;
    }
}

// ---------------------------------------------------------------------------
// The REBOUND path: releasing at the store instead of refusing outright
// ---------------------------------------------------------------------------

// Is this one value safe for a store to release?
//
// binding_is_owned answers "does this local OWN the value", which is the right
// question for the single release at scope exit. The store site asks a WIDER
// one, because at run time it frees whatever the slot holds and cannot tell the
// values apart: "would releasing this value ever free memory somebody else
// owns?" Two shapes answer no without being owned:
//
//   A LITERAL. Not owned, and not borrowed either. A string literal's global
//   carries a real header whose count is GOO_RC_IMMORTAL, and goo_release_with
//   checks that sentinel BEFORE the fetch_sub and returns (src/runtime/
//   runtime.c). So the release is a proven no-op, not a gamble.
//   include/runtime.h names `last := ""` in bench/daemon as the exact shape that
//   work was done for -- without this arm the daemon's local is refused by its
//   own initialiser and this whole path reclaims nothing.
//
//   NULL is NOT such a shape -- see LocalRecord.values for why it is refused.
static bool value_is_release_safe(Collected* c, const ParamEscapeResult* pe,
                                  ASTNode* value) {
    if (!value) return false;
    if (value->type == AST_LITERAL) return true;
    return binding_is_owned(c, pe, value);
}

// Does `value`, given to a whole slice local, bring only elements that the local
// owns? nil and a declaration with no value bring none. A value whose elements
// this module cannot read, such as the result of a Goo callee, answers false: the
// element release walks the whole buffer, so one borrowed element is a use after
// free (#698).
static bool value_elems_are_owned(Collected* c, const ParamEscapeResult* pe,
                                  const ASTNode* value) {
    if (!value) {
        return false;
    }
    if (value->type == AST_LITERAL || value->type == AST_VAR_DECL) {
        return true;
    }
    if (value->type != AST_SLICE_EXPR) {
        return call_returns_owned_elems(c, value);
    }
    for (ASTNode* e = ((const SliceLitNode*)value)->elements; e; e = e->next) {
        if (!binding_is_owned(c, pe, e)) {
            return false;
        }
    }
    return true;
}

// EVERY value that `name` ever held, not only the first. The appends and the
// index stores are element sites, and they say nothing about the elements that
// an assignment or a second declaration of the name brought. A received value
// (`case xs = <-c`) has no node here, only the flag has_unsafe_value.
bool bound_elems_are_owned(Collected* c, const ParamEscapeResult* pe,
                           const char* name) {
    const LocalRecord* r = find_record(c, name);
    if (!r || !r->declared || r->has_unsafe_value) {
        return false;
    }
    for (size_t i = 0; i < r->value_count; i++) {
        if (!value_elems_are_owned(c, pe, r->values[i])) {
            return false;
        }
    }
    return true;
}

// Every value that ever reached this slot is safe to release.
//
// ALL OR NOTHING, and that is forced rather than chosen: the release site is the
// store, one instruction with no idea which of the values the slot is holding on
// this iteration. One borrowed value therefore poisons the local.
bool all_values_release_safe(Collected* c, const ParamEscapeResult* pe,
                             const LocalRecord* r) {
    if (r->has_unsafe_value) return false;
    if (r->value_count == 0) return false;   // nothing recorded: fail closed
    for (size_t i = 0; i < r->value_count; i++) {
        if (!value_is_release_safe(c, pe, r->values[i])) return false;
    }
    return true;
}

// A struct, slice, array or map literal, or the address of one: owned memory
// whose elements can be pointers the literal copied in.
bool is_composite_value(const ASTNode* v) {
    if (!v) return false;
    switch (v->type) {
        case AST_STRUCT_LITERAL:
        case AST_SLICE_EXPR:      // a slice literal (SliceLitNode)
        case AST_ARRAY_LITERAL:
        case AST_PAREN_EXPR:      // a map literal (MapLitNode)
            return true;
        default:
            return release_is_addr_of_composite(v);
    }
}
