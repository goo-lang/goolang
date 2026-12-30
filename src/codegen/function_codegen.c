#include "codegen.h"
#include "extern_codegen.h"
#include "comptime.h"
#include "value_scope.h"
#include "local_escape.h"
#include "param_escape.h"
#include "embedding.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/coerce.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/no_heap.h"
#include "src/codegen/nullable.h"
#include "src/codegen/scope_exit.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/codegen/wasm.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Function and declaration code generation

// ---- Address-of promotion pre-pass (M8b, then C1) ---------------------------
//
// A local lives in an entry-block alloca unless its address may outlive the
// frame. C1: until this pass consulted local_escape, it threw its result away
// in every function with no `go` statement, so `return &x` returned a
// dangling stack pointer.
//
// A local moves to the heap when BOTH are true:
//   1. Its address is taken: `&x`, `&x.f` or `&x[i]` appears in the body, and
//      no pointer and no slice is on the path. This walk collects those roots.
//   2. The address may outlive the frame. local_escape gives `&x` the taint
//      of `x` itself, so "x escapes for any reason" over-approximates "the
//      address of x escapes". A function with a `go` statement promotes every
//      root, as M8b did.
// Decision D1(b): requiring (1) keeps an escaping value-only local, such as a
// string passed to fmt.Println, on the stack. No release path frees a
// promoted slot, so promoting those would leak in almost every program.
//
// A local that a LOOP declares has a second way to (2): Go gives it a new
// variable in each iteration, and one stack slot cannot be two variables. So it
// also moves when its address may outlive the ITERATION, that is, when a local
// that lives longer may hold it (escape_outlives_iteration).
//
// SOUNDNESS IS ASYMMETRIC, as in include/escape_core.h. An extra promotion
// leaks one slot. A missed one dangles. So this walk must reach every node
// that can hold `&x`, and an unknown node kind sets `all_roots` rather than
// being skipped.
//
// AN ADDRESS BEHIND A POINTER OR A SLICE. `&p.f` and `&s[i]` are addresses in the
// object behind p or s, so p or s stays on the stack. The walk still records the
// name, because the object must not be released while such an address is in use
// (codegen_object_address_lives_on).
//
// File-static, because function codegen does not re-enter except for a
// function literal, and codegen_generate_func_lit saves and restores the whole
// struct around its own pre-pass.

#define ESCAPE_MAX_NAMES 256
#define ESCAPE_NO_LOOP (-1)
typedef struct {
    const char* name;  // borrowed from the AST
    // The innermost loop that makes this variable again in each iteration, as an
    // index into loop_parent, or ESCAPE_NO_LOOP.
    int loop;
    // A header variable of a three-clause loop: the next iteration starts with
    // its value, so what it holds lives as long as the loop.
    bool carried;
    bool may_hold_address;
} EscapeDecl;

typedef struct {
    const char* names[ESCAPE_MAX_NAMES];  // roots of `&x`, borrowed from the AST
    // An address is in the slot of the root. False: each one is in an object that
    // the root points to.
    bool in_slot[ESCAPE_MAX_NAMES];
    // The root goes to the heap whatever local_escape says. Set for the
    // receiver of a pointer-receiver method call when param_escape gives
    // evidence (or no answer) that the method keeps or returns the receiver.
    bool forced[ESCAPE_MAX_NAMES];
    size_t count;
    // Every name counts as a root: the walk met a node kind it does not know,
    // or `names` overflowed. Either way a root may be missing.
    bool all_roots;
    bool has_go;
    // Every local that the walk saw a declaration of. A name that is absent, and
    // every name once a table is full (decls_incomplete), counts as a variable
    // of a loop when it is a root and as a longer-lived one when it is a holder.
    EscapeDecl decls[ESCAPE_MAX_NAMES];
    size_t decl_count;
    int loop_parent[ESCAPE_MAX_NAMES];
    int loop_count;
    int loop;             // the loop that the walk is in, or ESCAPE_NO_LOOP
    bool in_loop_init;
    bool decls_incomplete;
    // The declaration whose local_escape verdicts apply, or NULL when there is
    // none (a function literal, which local_escape does not analyse as a unit).
    // NULL makes every root escape.
    const FuncDeclNode* decl;
    // The receiver rule needs the static type of a receiver expression.
    CodeGenerator* codegen;
    TypeChecker* checker;
} EscapePrepass;
static EscapePrepass g_escape;

// Is a field or an element of `base` in an object that `base` only points to?
// A type that is not known, or that is a type parameter, answers false: the
// caller then promotes, which leaks and never dangles.
static bool escape_is_indirect(const ASTNode* base) {
    const Type* type = base ? base->node_type : NULL;
    return type && (type->kind == TYPE_POINTER || type->kind == TYPE_SLICE);
}

// The root of an lvalue whose address is taken: descend through selector (`x.f`)
// and index (`x[i]`) to the underlying identifier. (Parens are folded away by the
// parser — there is no paren-expr node — and AST_PAREN_EXPR is a repurposed slot
// for map literals, which are not addressable lvalues.) `name` is NULL when there
// is no root.
//
// addr_target (returns_fresh.c) answers a different question, the owner of the
// storage, so it counts `&s[i]` for s.
typedef struct {
    const char* name;
    bool in_slot;
} EscapeRoot;

static EscapeRoot escape_root_local(const ASTNode* lv) {
    EscapeRoot root = {.name = NULL, .in_slot = true};
    while (lv) {
        const ASTNode* base = NULL;
        switch (lv->type) {
            case AST_IDENTIFIER:
                root.name = ((const IdentifierNode*)lv)->name;
                return root;
            case AST_SELECTOR_EXPR: base = ((const SelectorExprNode*)lv)->expr; break;
            case AST_INDEX_EXPR:    base = ((const IndexExprNode*)lv)->expr; break;
            default: return root;
        }
        if (escape_is_indirect(base)) { root.in_slot = false; }
        lv = base;
    }
    return root;
}

static void escape_add(EscapeRoot root, bool forced) {
    if (!root.name) return;
    for (size_t i = 0; i < g_escape.count; i++) {
        if (strcmp(g_escape.names[i], root.name) != 0) { continue; }
        g_escape.forced[i] = g_escape.forced[i] || forced;  // dedup
        g_escape.in_slot[i] = g_escape.in_slot[i] || root.in_slot;
        return;
    }
    if (g_escape.count >= (size_t)ESCAPE_MAX_NAMES) {
        // Dropping a root would leave it on the stack: fail closed instead.
        g_escape.all_roots = true;
        return;
    }
    g_escape.forced[g_escape.count] = forced;
    g_escape.in_slot[g_escape.count] = root.in_slot;
    g_escape.names[g_escape.count++] = root.name;
}

// A nesting limit for the walk over struct fields. Past it, the answer is "yes".
#define ESCAPE_MAX_TYPE_DEPTH 32

static bool type_may_hold_address(const Type* type, int depth) {
    if (!type || depth >= ESCAPE_MAX_TYPE_DEPTH) { return true; }
    switch (type->kind) {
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
        case TYPE_STRING:
        case TYPE_CHAR:
            return false;
        case TYPE_ARRAY:
            return type_may_hold_address(type->data.array.element_type, depth + 1);
        case TYPE_STRUCT:
            // No field can also mean a type that is not complete here.
            if (type->data.struct_type.field_count == 0U) { return true; }
            for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
                if (type_may_hold_address(type->data.struct_type.fields[i].type, depth + 1)) {
                    return true;
                }
            }
            return false;
        default:
            return true;
    }
}

static void escape_note_decl(const char* name, const Type* type) {
    if (!name) { return; }
    if (g_escape.decl_count >= (size_t)ESCAPE_MAX_NAMES) {
        g_escape.decls_incomplete = true;
        return;
    }
    // The instances of a generic function share one AST. A node keeps the type
    // parameter there, which counts as "holds an address".
    g_escape.decls[g_escape.decl_count++] = (EscapeDecl){
        .name = name,
        .loop = g_escape.loop,
        .carried = g_escape.in_loop_init,
        .may_hold_address = type_may_hold_address(type, 0),
    };
}

// Rule 1: the range variables, with the types that type_check_for_stmt gives
// them. A type that is not known stays NULL, which counts as "holds an address".
static void escape_note_range_decls(const ForStmtNode* s) {
    const Type* key = NULL;
    const Type* value = NULL;
    const Type* range = s->range_expr ? s->range_expr->node_type : NULL;
    if (range) {
        const Type* index = type_checker_get_builtin(g_escape.checker, TYPE_INT64);
        switch (range->kind) {
            case TYPE_SLICE:
                key = index;
                value = range->data.slice.element_type;
                break;
            case TYPE_ARRAY:
                key = index;
                value = range->data.array.element_type;
                break;
            case TYPE_STRING:
                key = index;
                value = type_checker_get_builtin(g_escape.checker, TYPE_INT32);
                break;
            case TYPE_MAP:
                key = range->data.map.key_type;
                value = range->data.map.value_type;
                break;
            case TYPE_CHANNEL:
                key = range->data.channel.element_type;
                break;
            case TYPE_POINTER: {
                const Type* array = range->data.pointer.pointee_type;
                if (array && array->kind == TYPE_ARRAY) {
                    key = index;
                    value = array->data.array.element_type;
                }
                break;
            }
            default:
                if (type_is_integer(range)) { key = range; }
                break;
        }
    }
    escape_note_decl(s->key_name, key);
    escape_note_decl(s->value_name, value);
}

static void escape_walk(ASTNode* n);

static void escape_walk_loop(ForStmtNode* s) {
    const int outer_loop = g_escape.loop;
    const bool outer_init = g_escape.in_loop_init;
    escape_walk(s->range_expr);
    if (g_escape.loop_count < ESCAPE_MAX_NAMES) {
        g_escape.loop_parent[g_escape.loop_count] = outer_loop;
        g_escape.loop = g_escape.loop_count++;
    } else {
        g_escape.decls_incomplete = true;
    }
    g_escape.in_loop_init = true;
    escape_walk(s->init);
    g_escape.in_loop_init = false;
    escape_note_range_decls(s);
    escape_walk(s->condition);
    escape_walk(s->post);
    escape_walk(s->body);
    g_escape.loop = outer_loop;
    g_escape.in_loop_init = outer_init;
}

// `x.m()` or `x.m` where m has a pointer receiver and `x` is an addressable
// VALUE: Go takes `&x` with no `&` in the source, so the explicit-`&` walk
// cannot see it. C1: `t.reg()` with `func (t *T) reg() { G = t }` dangled.
//
// A method VALUE (`f := t.reg`, not called here) is a root two ways. Like
// `&t`, local_escape gives `t.reg` the taint of `t`, so the verdict follows
// wherever `f` goes. And like a CALL, the method runs whenever `f()` does,
// with `&t` as its receiver -- but local_escape never marks a call through
// a local (`f()`, an identifier callee, row 29), so a method that keeps its
// receiver is invisible there: `f := t.reg; f()` with `G = t` dangled.
// So the value is forced exactly when the call would be: param_escape says
// the method keeps or returns its receiver, or has no answer.
// `go x.m()` runs the method after the statement, and possibly after the function
// returns, so it keeps the receiver whatever the method does (runs_later).
//
// A CALL is decided by param_escape, not by local_escape: local_escape marks
// every receiver CALLEE_VALUE without evidence, and promoting on that would
// leak almost every local with a method call.
static void escape_note_receiver(SelectorExprNode* sel, bool called, bool runs_later) {
    const EscapeRoot root = escape_root_local(sel->expr);
    if (!root.name || !g_escape.checker) { return; }
    Type* ast_recv = sel->expr->node_type;
    const Type* recv = ast_recv;
    if (recv && g_escape.codegen) {
        recv = codegen_resolve_type(g_escape.codegen, recv);
    }
    if (!recv) {
        // A package-qualified call (`fmt.Println`) has no local root type.
        // Anything else without a type is unknown, so fail closed -- a method
        // value as much as a call, since it runs the same method later.
        escape_add(root, true);
        return;
    }
    if (recv->kind == TYPE_POINTER || recv->kind == TYPE_INTERFACE ||
        recv->kind == TYPE_PACKAGE) return;
    if (recv->kind == TYPE_PARAM) {
        escape_add(root, true);
        return;
    }
    const char* tn = type_receiver_name(recv);
    if (!tn) { return; }  // no method set: a field read or a builtin type
    char* mangled = type_method_mangled_name(tn, sel->selector);
    Variable* mv = mangled
        ? type_checker_lookup_method(g_escape.checker, recv, sel->selector, mangled)
        : NULL;
    free(mangled);
    if (mv && mv->type && mv->type->kind == TYPE_FUNCTION) {
        if (mv->type->data.function.param_count == 0U) { return; }
        const Type* rp = mv->type->data.function.param_types[0];
        if (!rp || rp->kind != TYPE_POINTER) { return; }  // a value receiver copies
        const bool keeps =
            runs_later || param_escape_method_keeps_receiver(
                              g_escape.codegen ? g_escape.codegen->param_escape : NULL,
                              mv->func_decl_node);
        if (!called) { escape_add(root, keeps); return; }
        if (keeps) { escape_add(root, true); }
        return;
    }
    // Not a direct method. A method promoted through an embedded field may
    // take the address of that field, and no summary describes it.
    if (recv->kind != TYPE_STRUCT) { return; }
    // embedding_resolve takes a mutable Type*. A type that resolution replaced
    // (a type parameter bound to a struct) has no mutable handle here, so fail
    // closed: promote, which leaks and never dangles.
    if (recv != ast_recv) {
        escape_add(root, true);
        return;
    }
    EmbedResult er = embedding_resolve(g_escape.checker, ast_recv, sel->selector);
    // No summary describes a promoted method, so a call AND a method value
    // both fail closed: the value runs the same method whenever it is called.
    if (er.kind == EMBED_METHOD && !er.via_interface) { escape_add(root, true); }
}

// Recursively visit a node and its `next`-chained siblings, recording any `&`
// address-of root local and noting whether a `go` statement appears.
static void escape_walk(ASTNode* n) {
    for (; n; n = n->next) {
        switch (n->type) {
            case AST_GO_STMT: {
                g_escape.has_go = true;
                ASTNode* call = ((GoStmtNode*)n)->call;
                ASTNode* callee = (call && call->type == AST_CALL_EXPR)
                    ? ((CallExprNode*)call)->function : NULL;
                if (callee && callee->type == AST_SELECTOR_EXPR) {
                    escape_note_receiver((SelectorExprNode*)callee, true, true);
                }
                escape_walk(((GoStmtNode*)n)->call);
                break;
            }
            case AST_UNARY_EXPR: {
                UnaryExprNode* u = (UnaryExprNode*)n;
                if (u->operator == TOKEN_BIT_AND)
                    escape_add(escape_root_local(u->operand), false);
                escape_walk(u->operand);
                break;
            }
            case AST_BLOCK_STMT: escape_walk(((BlockStmtNode*)n)->statements); break;
            case AST_EXPR_STMT:  escape_walk(((ExprStmtNode*)n)->expr); break;
            case AST_IF_STMT: {
                IfStmtNode* s = (IfStmtNode*)n;
                escape_walk(s->condition); escape_walk(s->then_stmt); escape_walk(s->else_stmt);
                break;
            }
            case AST_IF_LET_STMT: {
                IfLetStmtNode* s = (IfLetStmtNode*)n;
                escape_note_decl(s->var_name, NULL);
                escape_walk(s->nullable_expr); escape_walk(s->then_stmt); escape_walk(s->else_stmt);
                break;
            }
            case AST_FOR_STMT: escape_walk_loop((ForStmtNode*)n); break;
            case AST_RETURN_STMT: escape_walk(((ReturnStmtNode*)n)->values); break;
            case AST_VAR_DECL: {
                VarDeclNode* v = (VarDeclNode*)n;
                for (size_t i = 0; i < v->name_count; i++) {
                    escape_note_decl(v->names[i], v->name_count == 1U ? n->node_type : NULL);
                }
                escape_walk(v->values);
                break;
            }
            case AST_DEFER_STMT:  escape_walk(((DeferStmtNode*)n)->call); break;
            case AST_BINARY_EXPR: {
                BinaryExprNode* b = (BinaryExprNode*)n;
                escape_walk(b->left); escape_walk(b->right);
                break;
            }
            case AST_POSTFIX_EXPR: escape_walk(((PostfixExprNode*)n)->operand); break;
            case AST_CALL_EXPR: {
                CallExprNode* c = (CallExprNode*)n;
                if (c->function && c->function->type == AST_SELECTOR_EXPR) {
                    SelectorExprNode* sel = (SelectorExprNode*)c->function;
                    escape_note_receiver(sel, true, false);
                    escape_walk(sel->expr);
                } else {
                    escape_walk(c->function);
                }
                escape_walk(c->args);
                break;
            }
            case AST_INDEX_EXPR: {
                IndexExprNode* ix = (IndexExprNode*)n;
                escape_walk(ix->expr); escape_walk(ix->index);
                break;
            }
            case AST_SELECTOR_EXPR: {
                SelectorExprNode* sel = (SelectorExprNode*)n;
                escape_note_receiver(sel, false, false);
                escape_walk(sel->expr);
                break;
            }
            case AST_SWITCH_STMT: {
                SwitchStmtNode* s = (SwitchStmtNode*)n;
                escape_walk(s->tag); escape_walk(s->cases);
                break;
            }
            case AST_CASE_CLAUSE: {
                CaseClauseNode* c = (CaseClauseNode*)n;
                escape_walk(c->exprs); escape_walk(c->body);
                break;
            }
            case AST_SELECT_STMT: escape_walk(((SelectStmtNode*)n)->cases); break;
            case AST_SELECT_CASE: {
                SelectCaseNode* c = (SelectCaseNode*)n;
                if (c->is_declare == 1) { escape_note_decl(c->bind_name, NULL); }
                escape_walk(c->comm); escape_walk(c->body);
                break;
            }
            // match expression: scrutinee + list of MatchCaseNode siblings
            case AST_MATCH_EXPR: {
                MatchExprNode* m = (MatchExprNode*)n;
                escape_walk(m->expr); escape_walk(m->cases);
                break;
            }
            // match case: pattern, optional guard, body
            case AST_MATCH_CASE: {
                MatchCaseNode* mc = (MatchCaseNode*)n;
                escape_walk(mc->pattern); escape_walk(mc->guard); escape_walk(mc->body);
                break;
            }
            // try/catch: walk the inner expression and, for catch, the catch body
            case AST_TRY_EXPR:  escape_walk(((TryExprNode*)n)->expr); break;
            case AST_CATCH_EXPR: {
                CatchExprNode* ce = (CatchExprNode*)n;
                escape_note_decl(ce->error_var, NULL);
                escape_walk(ce->expr); escape_walk(ce->catch_body);
                break;
            }
            // unsafe block: recurse into its body
            case AST_UNSAFE_STMT: escape_walk(((UnsafeStmtNode*)n)->body); break;
            // slice literal [e1, e2, …]: recurse into element list
            case AST_SLICE_EXPR: escape_walk(((SliceLitNode*)n)->elements); break;
            // struct literal: recurse into field value expressions so &x inside
            // Box{p: &x} is detected and x is promoted.
            case AST_STRUCT_LITERAL: escape_walk(((StructLiteralNode*)n)->field_values); break;
            // defensive: parser currently emits AST_UNARY_EXPR for & but guard
            // against a future AST_ADDR_OF path reaching here.
            case AST_ADDR_OF: {
                AddrOfNode* a = (AddrOfNode*)n;
                escape_add(escape_root_local(a->operand), false);
                escape_walk(a->operand);
                break;
            }
            // C1: the kinds below were once left to the default no-op. That
            // was harmless while promotion only ran beside a `go` statement,
            // and it would now leave `a, b := &x, 1` or `[]*T{&x}` dangling.
            case AST_MULTI_ASSIGN: {
                MultiAssignNode* m = (MultiAssignNode*)n;
                for (const ASTNode* t = m->is_short_decl ? m->targets : NULL; t; t = t->next) {
                    if (t->type == AST_IDENTIFIER) {
                        escape_note_decl(((const IdentifierNode*)t)->name, t->node_type);
                    }
                }
                escape_walk(m->targets); escape_walk(m->values);
                break;
            }
            case AST_ARRAY_LITERAL: escape_walk(((ArrayLitNode*)n)->elements); break;
            case AST_KEYED_ELEMENT: {
                KeyedElementNode* k = (KeyedElementNode*)n;
                escape_walk(k->key); escape_walk(k->value);
                break;
            }
            case AST_PAREN_EXPR: {  // a map literal (MapLitNode), not a paren
                MapLitNode* ml = (MapLitNode*)n;
                escape_walk(ml->keys); escape_walk(ml->values);
                break;
            }
            case AST_SLICE_INDEX_EXPR: {
                SliceIndexExprNode* se = (SliceIndexExprNode*)n;
                escape_walk(se->expr); escape_walk(se->low); escape_walk(se->high);
                break;
            }
            case AST_TYPE_ASSERT:     escape_walk(((TypeAssertNode*)n)->expr); break;
            case AST_SLICE_CONVERSION: escape_walk(((SliceConvNode*)n)->operand); break;
            case AST_TYPE_SWITCH: {
                TypeSwitchNode* ts = (TypeSwitchNode*)n;
                if (ts->bind_name && ts->bind_name->type == AST_IDENTIFIER) {
                    escape_note_decl(((const IdentifierNode*)ts->bind_name)->name, NULL);
                }
                escape_walk(ts->expr); escape_walk(ts->cases);
                break;
            }
            case AST_TYPE_CASE:   escape_walk(((TypeCaseNode*)n)->body); break;
            case AST_ARENA_BLOCK: escape_walk(((ArenaBlockNode*)n)->body); break;
            case AST_LABEL_STMT:  escape_walk(((LabelStmtNode*)n)->stmt); break;
            case AST_COMPTIME_BLOCK: escape_walk(((ComptimeBlockNode*)n)->body); break;
            case AST_ASSERT_STMT: {
                AssertStmtNode* as = (AssertStmtNode*)n;
                escape_walk(as->condition); escape_walk(as->message);
                break;
            }
            case AST_ASSUME_STMT: escape_walk(((AssumeStmtNode*)n)->condition); break;
            case AST_GUARD_CONDITION: escape_walk(((GuardConditionNode*)n)->condition); break;
            // Leaves: nothing below them can take an address of THIS frame's
            // locals. A function literal is its own frame with its own
            // pre-pass, and a local it captures is heap-allocated at its
            // declaration (VarDeclNode->is_captured).
            case AST_IDENTIFIER:
            case AST_LITERAL:
            case AST_FUNC_LIT:
            case AST_PATTERN:  // a literal, a binding name or sub-patterns
            case AST_CONST_DECL:
            case AST_TYPE_DECL:
            case AST_BREAK_STMT:
            case AST_CONTINUE_STMT:
            case AST_BREAK_LABEL_STMT:
            case AST_CONTINUE_LABEL_STMT:
            case AST_GOTO_STMT:
            case AST_FALLTHROUGH_STMT:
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
                break;
            default:
                // A kind this walk does not know may hold `&x`, or a
                // declaration.
                g_escape.all_roots = true;
                g_escape.decls_incomplete = true;
                break;
        }
    }
}

static void escape_prepass_compute(CodeGenerator* codegen, TypeChecker* checker,
                                   ASTNode* body, const FuncDeclNode* decl) {
    g_escape.count = 0;
    g_escape.all_roots = false;
    g_escape.has_go = false;
    g_escape.decl_count = 0;
    g_escape.loop_count = 0;
    g_escape.loop = ESCAPE_NO_LOOP;
    g_escape.in_loop_init = false;
    g_escape.decls_incomplete = false;
    g_escape.decl = decl;
    g_escape.codegen = codegen;
    g_escape.checker = checker;
    escape_walk(body);
}

// Is an address in the slot of `name` taken?
static bool escape_is_root(const char* name) {
    if (g_escape.all_roots) { return true; }
    for (size_t i = 0; i < g_escape.count; i++) {
        if (g_escape.in_slot[i] && strcmp(g_escape.names[i], name) == 0) { return true; }
    }
    return false;
}

// Is an address in the slot of `name`, or in the object behind it, taken?
static bool escape_is_root_or_behind(const char* name) {
    if (g_escape.all_roots) { return true; }
    for (size_t i = 0; i < g_escape.count; i++) {
        if (strcmp(g_escape.names[i], name) == 0) { return true; }
    }
    return false;
}

// Is `name` bound by the signature (receiver, parameter, named result)?
// local_escape seeds only names that the BODY declares, so it has no verdict
// for these. Worse, a body local with the same name would lend its verdict to
// the parameter, so a signature name never reads local_escape at all.
static bool escape_is_signature_name(const FuncDeclNode* fd, const char* name) {
    for (const ASTNode* p = fd->params; p; p = p->next) {
        if (p->type == AST_IDENTIFIER) {
            if (strcmp(((const IdentifierNode*)p)->name, name) == 0) { return true; }
            continue;
        }
        if (p->type != AST_VAR_DECL) { continue; }
        const VarDeclNode* vd = (const VarDeclNode*)p;
        for (size_t i = 0; i < vd->name_count; i++) {
            if (vd->names[i] && strcmp(vd->names[i], name) == 0) { return true; }
        }
    }
    for (const ASTNode* f = result_list_fields(fd->return_type); f; f = f->next) {
        if (f->type != AST_VAR_DECL) { continue; }
        const VarDeclNode* vd = (const VarDeclNode*)f;
        for (size_t i = 0; i < vd->name_count; i++) {
            if (vd->names[i] && strcmp(vd->names[i], name) == 0) { return true; }
        }
    }
    return false;
}

static bool program_declares(const ASTNode* program, const FuncDeclNode* fd) {
    if (!program || program->type != AST_PROGRAM) { return false; }
    for (const ASTNode* d = ((const ProgramNode*)program)->decls; d; d = d->next) {
        if (d == (const ASTNode*)fd) { return true; }
    }
    return false;
}

// May the value of local `name` in `fd` outlive the function? local_escape
// keys its summaries by bare function name, and two methods can share one, so
// this unions every summary with that name. A miss anywhere answers true.
static bool escape_local_may_escape(const CodeGenerator* codegen, const FuncDeclNode* fd,
                                    const char* name) {
    const LocalEscapeResult* le = codegen->local_escape;
    if (!le || !fd->name) { return true; }
    // A monomorphised template from an imported package is emitted under this
    // program's analysis. A same-named function here must not lend it a verdict.
    if (!program_declares(codegen->local_escape_program, fd)) { return true; }
    bool found = false;
    for (size_t i = 0; i < le->count; i++) {
        const LocalEscapeSummary* s = &le->summaries[i];
        if (!s->function_name || strcmp(s->function_name, fd->name) != 0) { continue; }
        bool local_found = false;
        for (size_t j = 0; j < s->local_count; j++) {
            if (!s->local_names[j] || strcmp(s->local_names[j], name) != 0) { continue; }
            if (s->reasons[j] != ESCAPE_REASON_NONE) { return true; }
            local_found = true;
        }
        if (!local_found) { return true; }
        found = true;
    }
    return !found;
}

static bool escape_loop_is_inside(int loop, int outer) {
    while (loop != ESCAPE_NO_LOOP && loop != outer) { loop = g_escape.loop_parent[loop]; }
    return loop != ESCAPE_NO_LOOP;
}

// Is every variable `holder` unable to keep the address of `source` after the
// iteration that made `source`? `source` is NULL for a declaration that the walk
// did not see.
//
// local_escape merges the variables of one name, so this examines each
// declaration of `holder`. One can harm only when its scope ENCLOSES the loop of
// `source`. A declaration in a loop inside that one dies before the iteration
// does. In a DISJOINT loop, no expression can see both variables, and a value
// that goes from one to the other passes through a longer-lived variable. That
// variable is a holder too (the taint is transitive), and this function examines
// it under its own name.
static bool escape_holder_is_harmless(const char* holder, const EscapeDecl* source) {
    if (!source || g_escape.decls_incomplete) { return false; }
    bool found = false;
    for (size_t i = 0; i < g_escape.decl_count; i++) {
        const EscapeDecl* d = &g_escape.decls[i];
        if (strcmp(d->name, holder) != 0) { continue; }
        found = true;
        if (!d->may_hold_address) { continue; }
        const bool encloses =
            (d->loop == ESCAPE_NO_LOOP) || escape_loop_is_inside(source->loop, d->loop);
        // In the loop of `source` itself, only a header variable gives its value
        // to the next iteration.
        if (encloses && ((d->loop != source->loop) || d->carried)) { return false; }
    }
    return found;
}

static bool escape_is_held_past_iteration(const CodeGenerator* codegen, const FuncDeclNode* fd,
                                          const char* name, const EscapeDecl* source) {
    const LocalEscapeResult* le = codegen->local_escape;
    for (size_t i = 0; i < le->count; i++) {
        const LocalEscapeSummary* s = &le->summaries[i];
        if (!s->function_name || strcmp(s->function_name, fd->name) != 0) { continue; }
        const size_t held = local_escape_local_index(s, name);
        for (size_t j = 0; j < s->local_count; j++) {
            if (local_escape_may_hold_at(s, j, held) &&
                !escape_holder_is_harmless(s->local_names[j], source)) {
                return true;
            }
        }
    }
    return false;
}

// Does a loop declare `name`, and may the address of `name` outlive the iteration
// that made it? local_escape cannot say so: its boundary is the function.
static bool escape_outlives_iteration(const CodeGenerator* codegen, const FuncDeclNode* fd,
                                      const char* name) {
    if (g_escape.loop_count == 0) { return false; }
    bool seen = false;
    for (size_t i = 0; i < g_escape.decl_count; i++) {
        const EscapeDecl* d = &g_escape.decls[i];
        if (strcmp(d->name, name) != 0) { continue; }
        seen = true;
        if (d->loop != ESCAPE_NO_LOOP && escape_is_held_past_iteration(codegen, fd, name, d)) {
            return true;
        }
    }
    return (!seen || g_escape.decls_incomplete) &&
           escape_is_held_past_iteration(codegen, fd, name, NULL);
}

// Should the local `name` of the function now being emitted live on the heap?
static bool escape_is_forced(const char* name) {
    for (size_t i = 0; i < g_escape.count; i++) {
        if (g_escape.forced[i] && strcmp(g_escape.names[i], name) == 0) { return true; }
    }
    return false;
}

// May the address of the root `name` be in use after the function, or after the
// iteration that made the variable?
static bool escape_address_lives_on(const CodeGenerator* codegen, const char* name) {
    if (escape_is_forced(name)) { return true; }
    const FuncDeclNode* fd = g_escape.decl;
    if (!fd || escape_is_signature_name(fd, name)) { return true; }
    return escape_local_may_escape(codegen, fd, name) ||
           escape_outlives_iteration(codegen, fd, name);
}

static bool escape_is_promoted(const CodeGenerator* codegen, const char* name) {
    if (!name || !escape_is_root(name)) { return false; }
    return g_escape.has_go || escape_address_lives_on(codegen, name);
}

// May an address in the object behind the pointer or slice `name` be in use after
// the variable? Then ARC must not release the object with the variable.
//
// This is a second barrier behind release_decision. `*p.f.m() = v` and
// `q := &p.f; g := q.in.m` read RELEASE_OK until local_escape saw the call in an
// assignment target and the base of each method value. The fixture
// addr_through_pointer_kept has the shapes, and no known program needs both checks.
bool codegen_object_address_lives_on(const CodeGenerator* codegen, const char* name) {
    return name && escape_is_root_or_behind(name) &&
           (g_escape.has_go || escape_address_lives_on(codegen, name));
}

// A slot on the heap for a loop variable: must each iteration get a new one? A
// name that is no root is on the heap because a closure captures it. A function
// with a `go` statement puts each root on the heap, also one whose address dies
// with the iteration, and that one slot serves all iterations.
bool codegen_loop_var_needs_new_slot(const CodeGenerator* codegen, const char* name) {
    return !escape_is_root(name) || escape_address_lives_on(codegen, name);
}

// ---- defer pre-pass (file-static; mirrors the M8b escape pre-pass
// immediately above — function codegen is non-reentrant) ---
//
// Since #528 EVERY function with a `defer` uses a goo_defer_frame_t, so a
// panic can find its deferred calls. The pre-pass answers two questions:
//   1. does the body hold a `defer` at all (then it needs a frame), and
//   2. can one `defer` statement run more than once in a single call (then
//      its env must be heap allocated, because one stack slot cannot hold the
//      values of two executions). That is true for a `defer` lexically nested
//      under a for/range loop, and for any `defer` in a function that holds a
//      `goto`, because a backward jump repeats a statement with no loop.
// Only real iteration counts as "loop-nested" — switch/select/
// if/match/try/catch/unsafe/arena/label do not repeat their body, so a
// defer under one of THOSE alone is exactly as expressible as a defer under
// a plain `if` (one conditional execution, no per-iteration multiplication)
// and keeps the inline env. `for_depth` therefore only increments
// across AST_FOR_STMT (ForStmtNode covers both C-style and range `for` —
// range_expr non-NULL selects the range-desugared form — so one case
// handles both).
//
// COVERAGE / MAINTENANCE CONTRACT: this walker must reach EVERY statement
// list a function body can transitively contain — including statement
// bodies nested inside EXPRESSIONS (`catch { ... }` bodies, match-case
// bodies), which is why the expression node kinds are walked too, not just
// statement containers. A container missed here makes a loop-nested defer
// under it silently take the static single-slot path — historically a
// silent run-once-with-last-snapshot miscompile (review finding 2026-07-10:
// AST_ARENA_BLOCK, AST_LABEL_STMT, and CatchExprNode.catch_body were all
// missing). Two defenses exist: (1) any NEW node type that carries a
// statement list, a wrapped statement, or expression children MUST be added
// to this switch, and (2) defer_place_env (statement_codegen.c) re-checks the
// real loop frames of cfctx and refuses an inline env inside a loop — an
// "internal" error, never a silent miscompile — so a future gap here
// surfaces at compile time.
// AST_FUNC_LIT is the one deliberate non-recursion: a literal is codegen'd
// as its own function with its OWN pre-pass call (codegen_generate_func_lit),
// so its defers are that function's concern, not the enclosing one's.
static int g_defer_seen;       // the body holds at least one `defer`
static int g_defer_count;      // how many `defer` statements the body holds
static int g_defer_in_loop;    // a `defer` sits under a for/range loop
static int g_defer_has_goto;   // the body holds a `goto`

static void defer_prepass_walk(ASTNode* n, int for_depth) {
    for (; n; n = n->next) {
        switch (n->type) {
            case AST_GOTO_STMT: g_defer_has_goto = 1; break;
            case AST_DEFER_STMT:
                g_defer_seen = 1;
                g_defer_count++;
                if (for_depth > 0) g_defer_in_loop = 1;
                // The deferred call's arguments can themselves contain a
                // statement-bearing expression (a catch body) — keep walking.
                defer_prepass_walk(((DeferStmtNode*)n)->call, for_depth);
                break;
            case AST_FOR_STMT: {
                ForStmtNode* s = (ForStmtNode*)n;
                // init and range_expr evaluate once, at the loop's own
                // depth; condition/post re-evaluate per iteration and the
                // body runs per iteration — those three at depth + 1.
                defer_prepass_walk(s->init, for_depth);
                defer_prepass_walk(s->range_expr, for_depth);
                defer_prepass_walk(s->condition, for_depth + 1);
                defer_prepass_walk(s->post, for_depth + 1);
                defer_prepass_walk(s->body, for_depth + 1);
                break;
            }

            // --- statement containers ---
            case AST_BLOCK_STMT: defer_prepass_walk(((BlockStmtNode*)n)->statements, for_depth); break;
            case AST_EXPR_STMT:  defer_prepass_walk(((ExprStmtNode*)n)->expr, for_depth); break;
            case AST_IF_STMT: {
                IfStmtNode* s = (IfStmtNode*)n;
                defer_prepass_walk(s->condition, for_depth);
                defer_prepass_walk(s->then_stmt, for_depth);
                defer_prepass_walk(s->else_stmt, for_depth);
                break;
            }
            case AST_IF_LET_STMT: {
                IfLetStmtNode* s = (IfLetStmtNode*)n;
                defer_prepass_walk(s->nullable_expr, for_depth);
                defer_prepass_walk(s->then_stmt, for_depth);
                defer_prepass_walk(s->else_stmt, for_depth);
                break;
            }
            case AST_SWITCH_STMT: {
                SwitchStmtNode* s = (SwitchStmtNode*)n;
                defer_prepass_walk(s->tag, for_depth);
                defer_prepass_walk(s->cases, for_depth);
                break;
            }
            case AST_CASE_CLAUSE: {
                CaseClauseNode* c = (CaseClauseNode*)n;
                defer_prepass_walk(c->exprs, for_depth);
                defer_prepass_walk(c->body, for_depth);
                break;
            }
            case AST_TYPE_SWITCH: {
                TypeSwitchNode* s = (TypeSwitchNode*)n;
                defer_prepass_walk(s->expr, for_depth);
                defer_prepass_walk(s->cases, for_depth);
                break;
            }
            case AST_TYPE_CASE:   defer_prepass_walk(((TypeCaseNode*)n)->body, for_depth); break;
            case AST_SELECT_STMT: defer_prepass_walk(((SelectStmtNode*)n)->cases, for_depth); break;
            case AST_SELECT_CASE: {
                SelectCaseNode* c = (SelectCaseNode*)n;
                defer_prepass_walk(c->comm, for_depth);
                defer_prepass_walk(c->body, for_depth);
                break;
            }
            case AST_UNSAFE_STMT:    defer_prepass_walk(((UnsafeStmtNode*)n)->body, for_depth); break;
            case AST_ARENA_BLOCK:    defer_prepass_walk(((ArenaBlockNode*)n)->body, for_depth); break;
            case AST_COMPTIME_BLOCK: defer_prepass_walk(((ComptimeBlockNode*)n)->body, for_depth); break;
            case AST_CONTRACT_BLOCK: defer_prepass_walk(((ContractBlockNode*)n)->clauses, for_depth); break;
            case AST_LABEL_STMT:     defer_prepass_walk(((LabelStmtNode*)n)->stmt, for_depth); break;
            case AST_GO_STMT:        defer_prepass_walk(((GoStmtNode*)n)->call, for_depth); break;
            case AST_RETURN_STMT:    defer_prepass_walk(((ReturnStmtNode*)n)->values, for_depth); break;
            case AST_VAR_DECL:       defer_prepass_walk(((VarDeclNode*)n)->values, for_depth); break;
            case AST_CONST_DECL:     defer_prepass_walk(((ConstDeclNode*)n)->values, for_depth); break;
            case AST_MULTI_ASSIGN: {
                MultiAssignNode* m = (MultiAssignNode*)n;
                defer_prepass_walk(m->targets, for_depth);
                defer_prepass_walk(m->values, for_depth);
                break;
            }

            // --- expressions: can carry a statement body directly (catch/
            // match) or reach one through their children ---
            case AST_BINARY_EXPR: {
                BinaryExprNode* b = (BinaryExprNode*)n;
                defer_prepass_walk(b->left, for_depth);
                defer_prepass_walk(b->right, for_depth);
                break;
            }
            case AST_UNARY_EXPR:   defer_prepass_walk(((UnaryExprNode*)n)->operand, for_depth); break;
            case AST_POSTFIX_EXPR: defer_prepass_walk(((PostfixExprNode*)n)->operand, for_depth); break;
            case AST_CALL_EXPR: {
                CallExprNode* c = (CallExprNode*)n;
                defer_prepass_walk(c->function, for_depth);
                defer_prepass_walk(c->args, for_depth);
                break;
            }
            case AST_INDEX_EXPR: {
                IndexExprNode* ix = (IndexExprNode*)n;
                defer_prepass_walk(ix->expr, for_depth);
                defer_prepass_walk(ix->index, for_depth);
                break;
            }
            case AST_SELECTOR_EXPR: defer_prepass_walk(((SelectorExprNode*)n)->expr, for_depth); break;
            case AST_SLICE_EXPR:    defer_prepass_walk(((SliceLitNode*)n)->elements, for_depth); break;
            case AST_SLICE_INDEX_EXPR: {
                SliceIndexExprNode* s = (SliceIndexExprNode*)n;
                defer_prepass_walk(s->expr, for_depth);
                defer_prepass_walk(s->low, for_depth);
                defer_prepass_walk(s->high, for_depth);
                break;
            }
            case AST_ARRAY_LITERAL: defer_prepass_walk(((ArrayLitNode*)n)->elements, for_depth); break;
            case AST_KEYED_ELEMENT: {
                KeyedElementNode* k = (KeyedElementNode*)n;
                defer_prepass_walk(k->key, for_depth);
                defer_prepass_walk(k->value, for_depth);
                break;
            }
            // AST_PAREN_EXPR is a repurposed map-literal slot (MapLitNode).
            case AST_PAREN_EXPR: {
                MapLitNode* m = (MapLitNode*)n;
                defer_prepass_walk(m->keys, for_depth);
                defer_prepass_walk(m->values, for_depth);
                break;
            }
            case AST_STRUCT_LITERAL: defer_prepass_walk(((StructLiteralNode*)n)->field_values, for_depth); break;
            case AST_TRY_EXPR:       defer_prepass_walk(((TryExprNode*)n)->expr, for_depth); break;
            case AST_CATCH_EXPR: {
                // catch_body is a full statement list nested inside an
                // EXPRESSION — the reason this walker recurses into
                // expressions at all (verified miscompile shape before this
                // coverage: `x := f() catch e { for { defer ... } ... }`).
                CatchExprNode* ce = (CatchExprNode*)n;
                defer_prepass_walk(ce->expr, for_depth);
                defer_prepass_walk(ce->catch_body, for_depth);
                break;
            }
            case AST_MATCH_EXPR: {
                MatchExprNode* m = (MatchExprNode*)n;
                defer_prepass_walk(m->expr, for_depth);
                defer_prepass_walk(m->cases, for_depth);
                break;
            }
            case AST_MATCH_CASE: {
                MatchCaseNode* mc = (MatchCaseNode*)n;
                defer_prepass_walk(mc->guard, for_depth);
                defer_prepass_walk(mc->body, for_depth);
                break;
            }
            case AST_TYPE_ASSERT: defer_prepass_walk(((TypeAssertNode*)n)->expr, for_depth); break;
            case AST_ADDR_OF:     defer_prepass_walk(((AddrOfNode*)n)->operand, for_depth); break;

            default: break;  // leaves (identifier, literal, type nodes) and
                             // AST_FUNC_LIT (deliberate — see contract above)
        }
    }
}

// Must equal GOO_DEFER_INLINE_ENTRIES (include/runtime.h), which codegen does
// not include. src/runtime/defer.c holds a _Static_assert on the frame size, so
// a drift between the two fails the build of the runtime.
#define DEFER_FRAME_INLINE_ENTRIES 4

// Build the LLVM type for goo_defer_frame_t (include/runtime.h). Only its
// size and alignment matter to codegen: the runtime owns every field. A
// literal (unnamed) struct type is interned per LLVMContext, so every call
// gets the SAME LLVMTypeRef.
//   { prev, state, entries : ptr; len, cap : i64;
//     inline_entries : [DEFER_FRAME_INLINE_ENTRIES x { fn, env : ptr; env_heap : i32 }] }
LLVMTypeRef codegen_get_defer_frame_type(CodeGenerator* codegen) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef size_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef entry_fields[] = { ptr_ty, ptr_ty, LLVMInt32TypeInContext(ctx) };
    LLVMTypeRef entry_ty = LLVMStructTypeInContext(ctx, entry_fields, 3, 0);
    LLVMTypeRef fields[] = { ptr_ty, ptr_ty, ptr_ty, size_ty, size_ty,
                             LLVMArrayType(entry_ty, DEFER_FRAME_INLINE_ENTRIES) };
    return LLVMStructTypeInContext(ctx, fields, 6, 0);
}

// Give this function a defer frame when its body holds a `defer`, and link the
// frame into the goroutine's chain. Must run in the entry block, before any
// body code, so that every exit site generated later finds the frame.
// The link stores below reset every header field, so codegen stores no zero
// over the frame: that would be a 136-byte memset on the path of every call.
// A function with no `defer` is left unchanged.
void codegen_setup_defer_frame(CodeGenerator* codegen, FunctionInfo* func_info,
                                    ASTNode* body) {
    // Once for each function: a second call would make a second frame and
    // orphan the records pushed on the first.
    GOO_ASSERT(func_info->defer_frame == NULL);
    g_defer_seen = 0;
    g_defer_count = 0;
    g_defer_in_loop = 0;
    g_defer_has_goto = 0;
    defer_prepass_walk(body, 0);
    func_info->has_defer = g_defer_seen;
    func_info->defer_inline_env = g_defer_seen && !g_defer_in_loop && !g_defer_has_goto;
    // Each defer statement runs at most once, so at most DEFER_FRAME_INLINE_ENTRIES
    // of them fill the frame's own array and a push never needs to grow it.
    func_info->defer_inline_push = func_info->defer_inline_env &&
                                   g_defer_count <= DEFER_FRAME_INLINE_ENTRIES;
    if (!func_info->has_defer) return;

    LLVMContextRef ctx = codegen->context;
    LLVMBuilderRef b = codegen->builder;
    LLVMTypeRef frame_ty = codegen_get_defer_frame_type(codegen);
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMValueRef frame = LLVMBuildAlloca(b, frame_ty, "defer_frame");
    func_info->defer_frame = frame;

    // Link the frame into the chain in IR, the same fields goo_defer_enter sets
    // (src/runtime/defer.c). One runtime call instead of one call plus a
    // frame reset: the runtime is built without -O, so each call is expensive.
    // goo_defer_state_t keeps `head` at offset 0, so a plain ptr load/store
    // reaches it.
    LLVMTypeRef state_fn_ty = LLVMFunctionType(ptr_ty, NULL, 0, 0);
    LLVMValueRef state_fn = LLVMGetNamedFunction(codegen->module, "goo_defer_current_state");
    if (!state_fn) state_fn = LLVMAddFunction(codegen->module, "goo_defer_current_state", state_fn_ty);
    LLVMValueRef st = LLVMBuildCall2(b, state_fn_ty, state_fn, NULL, 0, "defer_state");

    LLVMValueRef old_head = LLVMBuildLoad2(b, ptr_ty, st, "defer_old_head");
    LLVMBuildStore(b, old_head, LLVMBuildStructGEP2(b, frame_ty, frame, 0, "defer_prev"));
    LLVMBuildStore(b, st, LLVMBuildStructGEP2(b, frame_ty, frame, 1, "defer_state_p"));
    LLVMBuildStore(b, LLVMBuildStructGEP2(b, frame_ty, frame, 5, "defer_inline"),
                   LLVMBuildStructGEP2(b, frame_ty, frame, 2, "defer_entries"));
    LLVMBuildStore(b, LLVMConstInt(i64_ty, 0, 0), LLVMBuildStructGEP2(b, frame_ty, frame, 3, "defer_len"));
    LLVMBuildStore(b, LLVMConstInt(i64_ty, DEFER_FRAME_INLINE_ENTRIES, 0),
                   LLVMBuildStructGEP2(b, frame_ty, frame, 4, "defer_cap"));
    LLVMBuildStore(b, frame, st);
}

// Allocate storage for a named local: heap (goo_alloc, leaked) if the local
// is EITHER address-escape-promoted (escape_is_promoted, name-based,
// `force_promote=0` callers) OR forced by the caller (Closures Task 2: a
// var-decl/param whose VarDeclNode->is_captured is set — a nested func
// literal reads or writes it, so its slot must outlive this frame; see
// codegen_alloc_local's callers in codegen_generate_var_decl/
// store_parameter/bind_named_result/codegen_generate_func_lit). Else a stack
// entry alloca. Under opaque pointers both return `ptr`, so all downstream
// loads/stores (which carry explicit types via ValueInfo->goo_type, never
// LLVMGetAllocatedType) are unchanged — this is the design's core
// "uniformity trick": a promoted slot's value-table entry is IDENTICAL in
// shape (a `ptr`, is_lvalue=1) to an alloca'd one.
//
// A promoted slot is never freed. ARC's release path acts only on an alloca
// slot (codegen_arc_note_local), so a promoted slot also gets no release.
static LLVMValueRef codegen_alloc_local_promoted(CodeGenerator* codegen, LLVMTypeRef type,
                                                 const char* name, int force_promote) {
    if (!force_promote && !escape_is_promoted(codegen, name)) {
        return codegen_create_entry_alloca(codegen, type, name);
    }

    // DECL-SITE allocation, for BOTH kinds of promotion. The slot is minted
    // at the declaration (the current insert position), NOT hoisted to the
    // entry block. This is what gives a local declared inside a loop body
    // Go's per-iteration variable semantics: the declaration executes once
    // per iteration, so each iteration's goo_alloc mints a FRESH slot, and
    // each iteration's closure env or `&x` takes that iteration's address
    // (the ONE call instruction yields a different pointer on each dynamic
    // execution, and every in-body use consumes that same dominating SSA
    // value). Entry-hoisting shares ONE slot across all iterations: it gave
    // 6 instead of Go's 3 on the three-closure copy-capture probe, and the
    // C1 fixtures tests/arc_uaf/addr_loop_*.goo and loop_addr_closure.goo
    // pin the same failure for `&x`. Dominance is safe: a declaration
    // lexically precedes every use of its name, so the call instruction
    // dominates all uses the same way the decl's zero-init/initializer store
    // (emitted at this same position by every caller) always has.
    LLVMValueRef slot = codegen_emit_alloc(codegen, LLVMSizeOf(type), ALLOC_KIND_DEFAULT, NULL);
    no_heap_note_local(codegen, slot, name);
    return slot;
}

// Public entry point (declared in codegen.h; called from every codegen file
// that allocates a named local) — escape-promotion only, the pre-Task-2
// behavior. codegen_alloc_local_promoted's `force_promote=1` path (closure
// capture) is used only by the handful of call sites in THIS file that have
// a VarDeclNode to check ->is_captured on.
LLVMValueRef codegen_alloc_local(CodeGenerator* codegen, LLVMTypeRef type, const char* name) {
    return codegen_alloc_local_promoted(codegen, type, name, 0);
}

#if LLVM_AVAILABLE
// The function `<base><suffix>`, which has no body when this call made it. The name is
// the only key of a thunk, so it must be complete: a symbol holds an import path and
// has no longest length.
static LLVMValueRef get_or_add_thunk(CodeGenerator* codegen, const char* base, const char* suffix,
                                     LLVMTypeRef type) {
    char* name = xmalloc(strlen(base) + strlen(suffix) + 1U);
    (void)stpcpy(stpcpy(name, base), suffix);
    LLVMValueRef thunk = LLVMGetNamedFunction(codegen->module, name);
    if (!thunk) {
        thunk = LLVMAddFunction(codegen->module, name, type);
        LLVMSetLinkage(thunk, LLVMInternalLinkage);
    }
    free(name);
    return thunk;
}
#endif

// Get-or-create the value-thunk for named function `name` (Goo type
// `fn_type`, LLVM global `named_fn`): `<name>.__thunk(env, params...) =
// named_fn(params...)`. `env` (thunk param 0) is ignored — a named function
// captures nothing — but MUST be present and FIRST: every indirect call site
// (codegen_generate_call_expr, call_codegen.c) calls through the universal
// `{ fn_ptr, env_ptr }` pair as `fn_ptr(env_ptr, args...)`, so any callable
// stored in that pair — including a bare named function's thunk — must share
// this exact ABI (env-FIRST is a change-together contract Branch B's
// closures build on unseen; see docs/superpowers/specs/
// 2026-07-03-closures-design.md "Representation").
//
// Mirrors two established get-or-create-thunk conventions in this codebase:
// PR #30's goroutine thunk (statement_codegen.c's codegen_generate_go_stmt —
// per-call-site synthesis, block save/restore) and interface_codegen.c's
// build_thunk (the closer structural analog — a reusable, name-cached,
// get-or-create thunk). interface_codegen.c itself is not modified by this
// task (outside its file allowlist); only its convention is mirrored here.
//
// Cached via LLVMGetNamedFunction on the thunk's own symbol name — idempotent:
// a second call for the same function returns the existing thunk, matching
// the spec's "once per (function, module)" requirement. The thunk's base
// name is taken from named_fn's OWN LLVM symbol (not the bare `name` param)
// so a package-mangled function (goo_pkg__<path>__<base>) gets a correctly
// disambiguated thunk instead of colliding with a same-named function in
// another package; `name` is used only as a defensive fallback if that
// lookup is empty.
LLVMValueRef codegen_get_func_thunk(CodeGenerator* codegen, TypeChecker* checker,
                                    Type* fn_type, LLVMValueRef named_fn,
                                    const char* name) {
#if !LLVM_AVAILABLE
    (void)checker;
    (void)fn_type;
    (void)named_fn;
    (void)name;
    return NULL;
#else
    (void)checker;  // no re-type-checking needed inside a thunk body
    if (!codegen || !fn_type || fn_type->kind != TYPE_FUNCTION || !named_fn || !name) return NULL;

    size_t base_len = 0;
    const char* llvm_name = LLVMGetValueName2(named_fn, &base_len);
    const char* base_name = (llvm_name && base_len > 0) ? llvm_name : name;

    LLVMTypeRef thunk_ty = codegen_get_funcval_call_type(codegen, fn_type);
    LLVMTypeRef named_fn_ty = codegen_get_function_type(codegen, fn_type);
    if (!thunk_ty || !named_fn_ty) return NULL;

    LLVMValueRef thunk = get_or_add_thunk(codegen, base_name, ".__thunk", thunk_ty);
    if (LLVMCountBasicBlocks(thunk) > 0U) return thunk;

    // Emit the thunk body, saving/restoring the outer insert point.
    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, thunk, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    // Thunk param 0 is env (ignored); the wrapped function's real params
    // start at thunk param index 1.
    size_t np = fn_type->data.function.param_count;
    LLVMValueRef* call_args = np ? malloc(sizeof(LLVMValueRef) * np) : NULL;
    for (size_t i = 0; i < np; i++) call_args[i] = LLVMGetParam(thunk, (unsigned)(i + 1));

    LLVMTypeRef ret_llvm = LLVMGetReturnType(thunk_ty);
    int is_void = LLVMGetTypeKind(ret_llvm) == LLVMVoidTypeKind;
    LLVMValueRef call = LLVMBuildCall2(codegen->builder, named_fn_ty, named_fn,
                                       call_args, (unsigned)np, is_void ? "" : "thunk_call");
    free(call_args);

    if (is_void) {
        LLVMBuildRetVoid(codegen->builder);
    } else {
        LLVMBuildRet(codegen->builder, call);
    }

    if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return thunk;
#endif
}

// P3.6 (method values): get-or-create the BOUND thunk for method `T__m`
// (Goo type `method_type`, receiver spliced as params[0]; `stripped_type` is
// the same signature minus that receiver — the method VALUE's own type,
// already computed by the checker's value-position selector arm,
// expression_checker.c): `<mangled>.__bound_thunk(env, args...) =
// <mangled>(<recv loaded from env>, args...)`.
//
// Unlike codegen_get_func_thunk's env-IGNORING body (a named function
// captures nothing), THIS thunk's whole purpose is to read the bound
// receiver out of env — a goo_alloc'd heap cell built at bind time
// (codegen_generate_selector_expr's method arm, composite_codegen.c) typed
// EXACTLY as the receiver parameter itself (`T` for a value receiver, `*T`
// for a pointer receiver — LLVM's opaque pointers make both a same-shaped
// `ptr` load, so one code path here covers both; which one was stored is
// entirely the bind site's concern, not this thunk's).
//
// Cached via LLVMGetNamedFunction on "<mangled>.__bound_thunk", idempotent —
// mirrors codegen_get_func_thunk's "once per (function, module)" discipline,
// scoped here to "once per (type, method)" since `mangled_name` already
// encodes the receiver type (type_method_mangled_name).
LLVMValueRef codegen_get_method_bound_thunk(CodeGenerator* codegen, Type* stripped_type,
                                            Type* method_type, LLVMValueRef named_method_fn,
                                            const char* mangled_name) {
#if !LLVM_AVAILABLE
    (void)stripped_type;
    (void)method_type;
    (void)named_method_fn;
    (void)mangled_name;
    return NULL;
#else
    if (!codegen || !stripped_type || !method_type || !named_method_fn || !mangled_name) return NULL;
    if (method_type->kind != TYPE_FUNCTION || stripped_type->kind != TYPE_FUNCTION) return NULL;
    if (method_type->data.function.param_count == 0) return NULL;  // no receiver: not a method

    LLVMTypeRef thunk_ty = codegen_get_funcval_call_type(codegen, stripped_type);
    LLVMTypeRef method_llvm_ty = codegen_get_function_type(codegen, method_type);
    if (!thunk_ty || !method_llvm_ty) return NULL;

    LLVMValueRef thunk = get_or_add_thunk(codegen, mangled_name, ".__bound_thunk", thunk_ty);
    if (LLVMCountBasicBlocks(thunk) > 0U) return thunk;

    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, thunk, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    // Thunk param 0 is env; load the bound receiver back out of it, typed
    // exactly as the method's own receiver parameter (see doc comment).
    Type* recv_type = method_type->data.function.param_types[0];
    LLVMTypeRef recv_llvm = codegen_type_to_llvm(codegen, recv_type);
    if (!recv_llvm) {
        if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
        return NULL;
    }
    LLVMValueRef env_param = LLVMGetParam(thunk, 0);
    LLVMValueRef recv_arg = LLVMBuildLoad2(codegen->builder, recv_llvm, env_param, "bound_recv");

    // The wrapped method's real params start at thunk param index 1 — same
    // shift as codegen_get_func_thunk, plus the receiver prepended.
    size_t np = stripped_type->data.function.param_count;
    LLVMValueRef* call_args = malloc(sizeof(LLVMValueRef) * (np + 1));
    if (!call_args) {
        if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
        return NULL;
    }
    call_args[0] = recv_arg;
    for (size_t i = 0; i < np; i++) call_args[i + 1] = LLVMGetParam(thunk, (unsigned)(i + 1));

    LLVMTypeRef ret_llvm = LLVMGetReturnType(thunk_ty);
    int is_void = LLVMGetTypeKind(ret_llvm) == LLVMVoidTypeKind;
    LLVMValueRef call = LLVMBuildCall2(codegen->builder, method_llvm_ty, named_method_fn,
                                       call_args, (unsigned)(np + 1), is_void ? "" : "bound_call");
    free(call_args);

    if (is_void) {
        LLVMBuildRetVoid(codegen->builder);
    } else {
        LLVMBuildRet(codegen->builder, call);
    }

    if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return thunk;
#endif
}

#if LLVM_AVAILABLE
// The end of a body with no `return`. The checker accepts some bodies that get
// here, for example a loop with a `break` in a catch handler. The zero value of
// a !T is a success, so a !T function gives an error instead.
static void return_at_end_of_body(CodeGenerator* codegen, LLVMTypeRef llvm_type,
                                  const Type* type) {
    if (LLVMGetTypeKind(llvm_type) == LLVMVoidTypeKind) {
        LLVMBuildRetVoid(codegen->builder);
        return;
    }
    LLVMValueRef value = LLVMConstNull(llvm_type);
    if (type_is_error_union(type)) {
        const char* const message = "function did not return";
        value = codegen_create_error_union_error(
            codegen, llvm_type, codegen_const_string_value(codegen, message, strlen(message)));
    }
    LLVMBuildRet(codegen->builder, value);
}
#endif

// Closures Branch B, Task 1: emit a func literal `func(params) result {body}`
// as its own LLVM function `__goo_lit_<n>` (module-unique via
// codegen->func_lit_counter — see its doc comment in codegen.h) with the
// env-first calling convention (codegen_get_funcval_call_type): env is LLVM
// parameter 0, present but UNUSED in T1 (no captures; Branch B's Task 2
// wires the env struct through it). The literal's VALUE is the universal
// fat-pointer pair `{__goo_lit_n, NULL}` — same InsertValue-into-ConstNull
// shape as the named-function identifier arm (expression_codegen.c's
// codegen_generate_identifier).
//
// Unlike every other function-emitting entry point in this file, this one
// runs MID-EXPRESSION: the ENCLOSING function's body is still being
// generated when this is called, so this is a NESTED (not sequential)
// function emission. Every piece of ambient CodeGenerator/TypeChecker state
// that codegen_generate_function_decl normally owns for the FULL DURATION
// of a function's emission must therefore be saved before entering the
// literal and restored after, mirroring codegen_generate_global_init_
// function's save/restore discipline (this file) with three ADDITIONS that
// only matter for a nested (not sequential) emission:
//   - value_table_function_start: codegen_enter_function OVERWRITES this
//     with the literal's own start offset; without saving/restoring it, the
//     OUTER function's eventual codegen_exit_function would truncate the
//     value table back to the LITERAL's start instead of the outer's own,
//     leaking the literal's locals past its exit.
//   - the escape-promotion state (g_escape, an EscapePrepass, file-static
//     above): escape_prepass_compute OVERWRITES the promoted-name set from
//     whatever body it is given (it is not accumulative), so leaving it as
//     the literal's set would misroute goroutine-escape promotion for any
//     code emitted AFTER the literal in the enclosing function.
//   - codegen->cfctx (ControlFlowContext, codegen_cfctx.h — Codegen
//     hardening R1; formerly loop_depth/loop_break_bb/loop_continue_bb/
//     loop_label/loop_is_loop from gofmt-syntax-b Task 1 and goto_label_
//     count/goto_label_names/goto_label_blocks from Task 2, as separate
//     CodeGenerator fields): none of this state self-resets for a NESTED
//     emission the way codegen_enter_function resets it for a sequential
//     one — the loop/break stack self-balances via push/pop WITHIN one
//     function's own codegen, so a literal nested inside an outer loop/
//     switch/select would otherwise inherit the OUTER's frames on the SAME
//     stack (any push the literal's own body makes would land on top of
//     them at a non-zero depth), and the goto-label table holds
//     LLVMBasicBlockRef values scoped to the OUTER function. Left
//     unhandled, two distinct failure modes follow: a labeled `break`/
//     `continue` inside the literal could walk past the literal's own
//     frames and match an OUTER label (a cross-function branch, only
//     caught by the LLVM verifier with no source position); and a bare
//     `break`/`continue`/`goto` with no enclosing construct of its own
//     inside the literal would silently target the OUTER function's
//     blocks instead of erroring. cfctx_save takes a snapshot of the
//     WHOLE struct in one assignment (see its doc comment,
//     codegen_cfctx.h, for why this — not a per-field memcpy enumeration —
//     is the fix), loop_depth is reset to 0 for the literal's own
//     emission (codegen_enter_function, next, resets goto_label_count via
//     cfctx_reset), and cfctx_restore puts the outer function's entire
//     saved state back afterward.
// The type-checker scope mirror below CHAINS onto the enclosing scope (T1
// rooted it at package/global instead — no captures) and marks the pushed
// scope is_function_boundary=1, mirroring type_check_func_lit's real (non-
// stand-in) T2 behavior exactly, so a stray re-check from codegen (e.g.
// type_check_binary_expr on `n + 1` inside a captured-variable expression)
// resolves an enclosing local correctly instead of failing.
//
// Closures Task 2 (capture): a captured variable's storage was ALREADY
// promoted to the heap at its declaration/param-binding site (codegen_alloc_
// local_promoted, keyed off VarDeclNode->is_captured — see
// codegen_generate_var_decl / store_parameter / bind_named_result), so its
// value-table entry is a `ptr` with is_lvalue=1 — IDENTICAL in shape to an
// ordinary alloca'd local (the design's "uniformity trick": no load/store
// path anywhere in this codebase special-cases LLVMIsAAllocaInst or calls
// LLVMGetAllocatedType, verified by grep and by reading codegen_generate_
// identifier's load path and codegen_emit_lvalue_address's store path,
// expression_codegen.c). This function does two more things beyond T1:
//   - PROLOGUE (right after param binding, below): for each name in
//     lit->captured_names, load the slot POINTER from env (LLVM param 0,
//     GEP field i) and codegen_add_value it with is_lvalue=1 — shadowing
//     any same-named entry still visible from the enclosing function's
//     region of codegen's flat, unscoped value table (critical: that outer
//     entry's llvm_value is an SSA value defined in a DIFFERENT LLVM
//     function and would be invalid IR if read directly from inside this
//     one). This is also what makes a TRANSITIVE capture "just work": a
//     nested literal built later in THIS body sees this rebound entry via
//     the ordinary codegen_lookup_value path when IT builds its own env.
//   - ENV BUILD (at the pair-construction site, after ambient state is
//     restored to the ENCLOSING function): if captured_count > 0, goo_alloc
//     a struct of captured_count opaque pointers and, for each name in
//     lit->captured_names (SAME array, SAME order as the prologue — a
//     change-together contract), store that name's CURRENT slot address
//     (codegen_lookup_value in the ENCLOSING function's context) into the
//     matching field.
ValueInfo* codegen_generate_func_lit(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_FUNC_LIT) return NULL;
    FuncLitNode* lit = (FuncLitNode*)expr;

    Type* fn_type = expr->node_type;
    if (!fn_type || fn_type->kind != TYPE_FUNCTION) {
        codegen_error(codegen, expr->pos, "internal: func literal missing resolved type");
        return NULL;
    }

    char lit_name[64];
    snprintf(lit_name, sizeof(lit_name), "__goo_lit_%lu", codegen->func_lit_counter++);

    LLVMTypeRef lit_llvm_ty = codegen_get_funcval_call_type(codegen, fn_type);
    LLVMTypeRef llvm_return_type = codegen_type_to_llvm(codegen, fn_type->data.function.return_type);
    if (!lit_llvm_ty || !llvm_return_type) {
        codegen_error(codegen, expr->pos, "internal: failed to build func literal signature");
        return NULL;
    }

    LLVMValueRef lit_fn = LLVMAddFunction(codegen->module, lit_name, lit_llvm_ty);
    LLVMSetLinkage(lit_fn, LLVMInternalLinkage);

    FunctionInfo* func_info = function_info_new(lit_name, lit_fn, fn_type->data.function.return_type);
    if (!func_info) {
        codegen_error(codegen, expr->pos, "Failed to create function info for func literal");
        return NULL;
    }
    func_info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, lit_fn, "entry");

    // Save every piece of ambient state this nested emission touches.
    LLVMValueRef saved_function = codegen->current_function;
    FunctionInfo* saved_function_info = codegen->current_function_info;
    LLVMBasicBlockRef saved_block = LLVMGetInsertBlock(codegen->builder);
    size_t saved_value_table_function_start = codegen->value_table_function_start;
    EscapePrepass saved_escape = g_escape;
    Type* saved_return_type = checker->current_return_type;
    Scope* enclosing_scope = checker->current_scope;

    // The ARENA STACK is ambient state too, and leaving it visible here was a
    // real defect: a closure body is a SEPARATE LLVM function, but it inherited
    // the enclosing function's arena_depth, so the closure's own `return` ran
    // the arena-free path and emitted `goo_arena_free(%arena_new)` against an
    // SSA value defined in the OUTER function.
    //
    // Symptom before this save: any capturing closure inside an `arena { }`
    // block failed module verification with "Referring to an instruction in
    // another function", so the construct did not compile at all. Had it
    // linked it would also have been a double free, since the enclosing
    // function frees the same arena on fall-through.
    //
    // The whole ARRAY is saved, not just the depth. Zeroing the depth alone
    // would let a closure that contains its own `arena { }` push at index 0
    // and clobber the outer function's live entries.
    LLVMValueRef saved_arena_stack[16];
    int saved_arena_loop_depth[16];
    memcpy(saved_arena_stack, codegen->arena_stack, sizeof(saved_arena_stack));
    memcpy(saved_arena_loop_depth, codegen->arena_loop_depth, sizeof(saved_arena_loop_depth));
    int saved_arena_depth = codegen->arena_depth;
    codegen->arena_depth = 0;   // the closure body starts with no active arena

    // Codegen hardening R1: save the outer function's ENTIRE control-flow
    // state (loop/break stack, goto-label table, pending label,
    // fallthrough stack) in one struct assignment — see this function's
    // top doc comment and cfctx_save's own (codegen_cfctx.h). Must happen
    // BEFORE codegen_enter_function zeroes goto_label_count below (via
    // cfctx_reset). loop_depth is reset to 0 explicitly here (unlike
    // goto_label_count, nothing else resets it per-function — it self-
    // balances via push/pop within one function's own codegen) for the
    // literal's own emission.
    ControlFlowContext saved_cfctx;
    cfctx_save(&saved_cfctx, &codegen->cfctx);
    codegen->cfctx.loop_depth = 0;

    codegen_enter_function(codegen, func_info);
    codegen_set_insert_point(codegen, func_info->entry_block);

    // P3.4: decide (and, if needed, set up) THIS LITERAL's own static/stack
    // defer fork, scoped to its own body — a defer inside a loop in the
    // ENCLOSING function is that function's concern, not this nested
    // literal's, and vice versa. Must run before any body statement is
    // generated (a defer statement checks func_info->has_defer) and
    // while the entry block is still the insert point (the frame's zero-
    // store must precede every possible exit site).
    codegen_setup_defer_frame(codegen, func_info, lit->body);

    // M8b/C1: compute which of the LITERAL's OWN locals must live on the
    // heap — scoped fresh per the doc comment above (restored below, not left
    // applied to the enclosing function's remaining codegen). No declaration:
    // local_escape has no unit for a literal, so every root is promoted.
    escape_prepass_compute(codegen, checker, lit->body, NULL);

    // Mirror the type-checker scope for re-invocations of type_check_* from
    // inside body codegen (same pattern as codegen_generate_function_decl).
    // Closures Task 2: chain directly onto the enclosing scope (checker-
    // >current_scope is already `enclosing_scope`, untouched) instead of
    // T1's "walk to package/global root" — see the doc comment above.
    scope_push(checker);
    checker->current_scope->is_function_boundary = 1;
    checker->current_return_type = fn_type->data.function.return_type;

    // Bind parameters. LLVM param 0 is env (T1: unused); the literal's OWN
    // params start at LLVM index 1.
    size_t param_count = fn_type->data.function.param_count;
    if (lit->params && param_count > 0) {
        ASTNode* param = lit->params;
        size_t param_index = 0;
        while (param && param_index < param_count) {
            const char* param_name = NULL;
            int param_is_captured = 0;
            if (param->type == AST_VAR_DECL) {
                VarDeclNode* pd = (VarDeclNode*)param;
                if (pd->name_count > 0 && pd->names) param_name = pd->names[0];
                param_is_captured = pd->is_captured;
            }
            if (param_name) {
                Type* pgoo_type = fn_type->data.function.param_types[param_index];
                LLVMTypeRef p_llvm_type = codegen_type_to_llvm(codegen, pgoo_type);
                if (p_llvm_type) {
                    LLVMValueRef param_value = LLVMGetParam(lit_fn, (unsigned)(param_index + 1));
                    // Closures Task 2: this literal's OWN param may itself be
                    // captured by a literal NESTED within it — promote the
                    // same way a named function's captured param is.
                    LLVMValueRef param_alloca = codegen_alloc_local_promoted(
                        codegen, p_llvm_type, param_name, param_is_captured);
                    LLVMBuildStore(codegen->builder, param_value, param_alloca);

                    ValueInfo* param_info = value_info_new(param_name, param_alloca, pgoo_type);
                    param_info->is_lvalue = 1;
                    param_info->is_initialized = 1;
                    vscope_add_param(codegen, param_info);

                    Variable* pv = variable_new(param_name, pgoo_type, param->pos);
                    if (pv) {
                        pv->is_initialized = 1;
                        pv->decl_node = param;  // Closures Task 2
                        scope_add_variable(checker->current_scope, pv);
                    }
                }
                param_index++;
            }
            param = param->next;
        }
    }

    // Closures Task 2: closure prologue — rebind each captured name (SAME
    // order as lit->captured_names — the BUILD ORDER = PROLOGUE ORDER
    // contract with the env-build site below, near this function's return)
    // to the slot pointer loaded from env (LLVM param 0). See this
    // function's top doc comment for why shadowing via codegen_add_value is
    // required here (not optional): codegen's value table is flat and
    // unscoped, so without this an outer-function SSA value would otherwise
    // still be "visible" here — invalid IR across a function boundary.
    if (lit->captured_count > 0) {
        LLVMTypeRef vp = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        LLVMTypeRef* env_fields = malloc(sizeof(LLVMTypeRef) * lit->captured_count);
        for (size_t i = 0; i < lit->captured_count; i++) env_fields[i] = vp;
        LLVMTypeRef env_ty = LLVMStructTypeInContext(codegen->context, env_fields,
                                                     (unsigned)lit->captured_count, 0);
        free(env_fields);
        LLVMValueRef env_param = LLVMGetParam(lit_fn, 0);

        for (size_t i = 0; i < lit->captured_count; i++) {
            const char* cname = lit->captured_names[i];
            // Re-resolve the captured variable's TYPE via the checker
            // mirror scope (now correctly chained onto the enclosing
            // scope, not T1's global-rooted stand-in) — walks up past this
            // literal's own just-pushed scope to wherever the capture was
            // originally declared. The RAW lookup helper is used
            // deliberately (not type_check_identifier): this is a type
            // lookup for codegen's own bookkeeping, not a fresh capture
            // detection — the real capture was already recorded during
            // the type-check pass that produced lit->captured_names.
            Variable* cvar = type_checker_lookup_variable(checker, cname);
            Type* cgoo_type = cvar ? cvar->type : NULL;

            LLVMValueRef field_ptr = LLVMBuildStructGEP2(codegen->builder, env_ty, env_param,
                                                         (unsigned)i, "envfield");
            LLVMValueRef slot_ptr = LLVMBuildLoad2(codegen->builder, vp, field_ptr, cname);

            ValueInfo* cvi = value_info_new(cname, slot_ptr, cgoo_type);
            cvi->is_lvalue = 1;
            cvi->is_initialized = 1;
            vscope_add(codegen, cvi);
        }
    }

    // Generate the body.
    int ok = 1;
    if (lit->body) {
        ok = codegen_generate_statement(codegen, checker, lit->body);
    }

    // Default-return handling per the named-func path
    // (codegen_generate_function_decl): a fall-off-the-end exit runs any
    // registered defers (LIFO) then returns void/zero. No is_entry_main
    // case — a literal is never `main`.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        codegen_emit_deferred_calls(codegen);
        return_at_end_of_body(codegen, llvm_return_type,
                              fn_type->data.function.return_type);
    }

    // Restore every piece of saved ambient state, in the mirror order of
    // the save above.
    checker->current_return_type = saved_return_type;
    scope_pop(checker);
    checker->current_scope = enclosing_scope;

    codegen_exit_function(codegen);
    codegen->value_table_function_start = saved_value_table_function_start;
    codegen->current_function = saved_function;
    codegen->current_function_info = saved_function_info;
    if (saved_block) LLVMPositionBuilderAtEnd(codegen->builder, saved_block);
    g_escape = saved_escape;

    // Restore the enclosing function's arena stack — see the save above.
    memcpy(codegen->arena_stack, saved_arena_stack, sizeof(saved_arena_stack));
    memcpy(codegen->arena_loop_depth, saved_arena_loop_depth, sizeof(saved_arena_loop_depth));
    codegen->arena_depth = saved_arena_depth;

    // Codegen hardening R1: restore the outer function's entire saved
    // control-flow state in one struct assignment — see this function's
    // top doc comment and the save site above.
    cfctx_restore(&codegen->cfctx, &saved_cfctx);

    function_info_free(func_info);

    if (!ok) {
        codegen_error(codegen, expr->pos, "Failed to generate func literal body");
        return NULL;
    }

    // Closures Task 2: build the closure's env in the NOW-RESTORED outer
    // (enclosing-function) builder position — see this function's top doc
    // comment. A non-capturing literal (T1's only case) keeps env NULL.
    LLVMTypeRef vp = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef env_ptr = LLVMConstNull(vp);
    if (lit->captured_count > 0) {
        LLVMTypeRef* env_fields = malloc(sizeof(LLVMTypeRef) * lit->captured_count);
        for (size_t i = 0; i < lit->captured_count; i++) env_fields[i] = vp;
        LLVMTypeRef env_ty = LLVMStructTypeInContext(codegen->context, env_fields,
                                                     (unsigned)lit->captured_count, 0);
        free(env_fields);

        LLVMValueRef env_size = LLVMSizeOf(env_ty);
        // ADR 0002 phase 1a: `expr` IS the FuncLitNode block_escape.c
        // registered as this environment's allocation site (it only registers
        // a literal that captures, which is exactly this branch). Passing it
        // instead of NULL lets codegen_arena_eligible route a provably
        // block-local environment to the enclosing arena. Everything else is
        // unchanged: outside an arena block, or for a literal whose closure
        // escapes, the lookup lands on the same heap path as before.
        //
        // This is the enclosing function's builder position and arena stack —
        // both were restored above — so the environment is charged to the
        // arena the literal was WRITTEN in, not to one the body opened.
        env_ptr = codegen_emit_alloc(codegen, env_size, ALLOC_KIND_DEFAULT, expr);

        for (size_t i = 0; i < lit->captured_count; i++) {
            // Current slot address for this name, in the ENCLOSING
            // function's codegen context (codegen's flat value table — see
            // the prologue's doc comment above for why this is always a
            // valid SSA value HERE: we are back in the function that
            // either declared the promoted slot directly, or — for a
            // TRANSITIVE capture — already rebound it via its OWN
            // prologue). is_lvalue=1 and llvm_value IS the slot address
            // already (a promoted local's ValueInfo, like an alloca's,
            // holds the address, not a loaded value) — no load needed.
            ValueInfo* slot = codegen_lookup_value(codegen, lit->captured_names[i]);
            if (!slot || !slot->is_lvalue) {
                codegen_error(codegen, expr->pos,
                              "internal: captured variable '%s' has no promoted slot",
                              lit->captured_names[i]);
                return NULL;
            }
            LLVMValueRef field_ptr = LLVMBuildStructGEP2(codegen->builder, env_ty, env_ptr,
                                                         (unsigned)i, "envfield");
            LLVMBuildStore(codegen->builder, slot->llvm_value, field_ptr);
        }
    }

    // Build the literal's VALUE — the universal fat-pointer pair
    // `{__goo_lit_n, env_ptr}` — in the NOW-RESTORED outer builder position
    // (the Branch A identifier-arm pattern, expression_codegen.c).
    LLVMTypeRef pair_ty = codegen_get_funcval_pair_type(codegen);
    LLVMValueRef pair = LLVMConstNull(pair_ty);
    pair = LLVMBuildInsertValue(codegen->builder, pair, lit_fn, 0, "funcval_lit");
    pair = LLVMBuildInsertValue(codegen->builder, pair, env_ptr, 1, "funcval_lit_env");
    return value_info_new(lit_name, pair, fn_type);
#endif
}

#if LLVM_AVAILABLE
// os.Args (Task 4): the Goo entry `main` IS the process's actual C entry
// point — the OS/libc hands argc/argv to whatever function is linked as
// `main`, independent of what Goo's `func main()` source declares (always
// zero params). Two extra LLVM-level params are appended past the Goo
// surface's own param_count to receive them; they are never bound as Goo
// locals — store_parameters walks the parameters of the declaration,
// which is empty for main, so it never touches these two. is_entry_main's
// prologue (call_os_args_init) reads them straight off the
// LLVM function via LLVMGetParam and passes them to goo_os_args_init.
// A single helper keeps the predeclare pass and the real definition
// (which must agree byte-for-byte or LLVMGetNamedFunction's reuse below
// would silently keep the WRONG, param-less prototype) from drifting.
static LLVMTypeRef* codegen_append_entry_main_params(CodeGenerator* codegen,
                                                      LLVMTypeRef* param_types,
                                                      int* param_count) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMTypeRef argv_ty = LLVMPointerType(
        LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0), 0);
    param_types = xrealloc(param_types, sizeof(LLVMTypeRef) * (size_t)(*param_count + 2));
    param_types[*param_count]     = i32;
    param_types[*param_count + 1] = argv_ty;
    *param_count += 2;
    return param_types;
}

// Prototype pre-pass (forward-reference support): declare a plain function's
// LLVM prototype in the module BEFORE any body is emitted, so a call to a
// function defined later in the file/package resolves — call sites look the
// callee up with LLVMGetNamedFunction (see expression_codegen.c), so the
// prototype merely needs to exist. This mirrors the type checker's
// hoist_function_signatures. The symbol-name mangling and the LLVM function-type
// construction deliberately parallel name_function and declare_function (which
// now find-or-create the same prototype, before the body is filled in); keeping them
// in step is what makes the two passes agree on name and signature.
//
// An error-union function IS predeclared: its return type lowers to a literal
// struct {i1, {value, error}}, so the prototype and the later definition agree.
// A user struct returned by value is predeclared too: the type checker holds
// one Type* for each named type, so the prototype and the body lower it to
// the same named LLVM struct, and an unnamed struct lowers to a uniqued
// literal (codegen_get_struct_type). Returns 1 on success (including a skip
// for a generic or comptime template), 0 on failure.
// Comptime value params Task 3: does this (non-method) function declaration
// carry any `comptime` parameter? Duplicated (not shared) with codegen.c's
// identically-named static helper — per-TU static helper is this codebase's
// existing idiom for a small single-purpose function with no shared header
// (see e.g. monomorphize.c's str_dup). See that copy's doc comment for the
// method-scoping rationale.
static int func_decl_has_comptime_param(FuncDeclNode* fd) {
    for (ASTNode* p = fd->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) { continue; }
        if (((VarDeclNode*)p)->is_comptime_param) return 1;
    }
    return 0;
}

// ADR 0003 compile-speed work: an imported package's functions are reachable
// only from INSIDE this module. Goo compiles a whole program into one LLVM
// module and has no separate compilation, so nothing outside can reference a
// `goo_pkg__*` symbol.
//
// They were emitted with EXTERNAL linkage anyway, which pinned every one of
// them against globaldce however unreachable it was. A hello-world calling
// `strings.Repeat` once dragged the whole of goostd/strings AND goostd/utf8
// through the -O2 pipeline and into the object: 30 functions, 2,855 IR lines.
// Measured with `opt`, internal linkage cuts the -O2 pass time from 0.24 s to
// 0.02 s and leaves ONE function, because Repeat then inlines into main.
//
// Two things are deliberately NOT touched. `main` and everything in the main
// package (checker->current_package is NULL), so this is a no-op for them. And a
// symbol_override — the seeded-shim method adapters — whose name is chosen to
// be resolvable under the ordinary mangled symbol, which is why the guard
// compares the pointer rather than just testing pkg_mangled for NULL.
//
// ONE owner for this rule, called from both the predeclare pass and the
// definition site. Gated by scripts/dead_package_code_probe.sh, which fails if
// a known-unreachable package function reappears in the -O2 IR or in the
// executable of a build without -O.
static void codegen_set_package_linkage(const TypeChecker* checker, LLVMValueRef fn,
                                        const char* pkg_mangled,
                                        const char* symbol_name) {
    if (!checker->current_package || !fn || !pkg_mangled || symbol_name != pkg_mangled) return;
    LLVMSetLinkage(fn, LLVMInternalLinkage);
}

// NULL: the symbol is EMIT_NAME, the name of the function or `T__m` for a method.
static char* function_symbol_name(const CodeGenerator* codegen, TypeChecker* checker, const FuncDeclNode* func_decl,
                                  const char* emit_name) {
    return func_decl->receiver ? codegen_package_symbol_name(checker, emit_name)
                               : codegen_symbol_name(codegen, checker, emit_name);
}

static int codegen_predeclare_function(CodeGenerator* codegen, TypeChecker* checker,
                                       FuncDeclNode* func_decl) {
    // Function generics Task 4: a generic function template's signature
    // contains TYPE_PARAM (e.g. bare `T`), which type_from_ast below cannot
    // lower on its own (it needs the per-call substitution the monomorphizer
    // performs in M3) — skip the predeclare prototype entirely for a
    // template. Without this guard, a *declared-but-never-called* generic
    // function still reaches this pass (predeclare runs over every decl,
    // unconditionally, before the codegen_generate_declaration loop that
    // Task 4's other guard covers) and re-triggers "Unknown type 'T'" /
    // return-type lowering failures even though type-checking passed.
    if (func_decl->type_params) return 1;
    // Comptime value params Task 3: same reasoning, for the comptime axis —
    // a plain function's `[n]int`-shaped signature/body can't be lowered
    // under the template's own placeholder binding either. Methods are
    // excluded; see codegen.c's identically-scoped skip-guard.
    if (!func_decl->receiver && func_decl_has_comptime_param(func_decl)) return 1;

    Type* return_type = func_decl->return_type
        ? type_from_ast(checker, func_decl->return_type)
        : type_checker_get_builtin(checker, TYPE_VOID);
    if (!return_type) return 1;
    LLVMTypeRef lowered_ret = codegen_type_to_llvm(codegen, return_type);
    if (!lowered_ret) return 1;

    // Method mangling (T__m) then package prefixing (goo_pkg__<path>__...).
    char* mangled = NULL;
    const char* emit_name = func_decl->name;
    if (func_decl->receiver) {
        VarDeclNode* recv = (VarDeclNode*)func_decl->receiver;
        Type* recv_type = recv->type ? type_from_ast(checker, recv->type) : NULL;
        const char* tn = type_receiver_name(recv_type);
        if (tn) {
            mangled = type_method_mangled_name(tn, func_decl->name);
            if (mangled) emit_name = mangled;
        }
    }
    const char* symbol_name = emit_name;
    char* pkg_mangled = function_symbol_name(codegen, checker, func_decl, emit_name);
    if (pkg_mangled) symbol_name = pkg_mangled;

    // Idempotent: only create if not already present (a later reached decl, or a
    // repeat pass, must not add a duplicate that LLVM would rename).
    if (!LLVMGetNamedFunction(codegen->module, symbol_name)) {
        LLVMTypeRef llvm_return_type = lowered_ret;
        int is_entry_main = (!func_decl->receiver &&
                             strcmp(func_decl->name, "main") == 0 &&
                             return_type->kind == TYPE_VOID);
        if (is_entry_main) llvm_return_type = LLVMInt32TypeInContext(codegen->context);

        LLVMTypeRef* param_types = NULL;
        int param_count = 0;
        Variable* func_var = type_checker_lookup_variable(checker, emit_name);
        if (func_var && func_var->type->kind == TYPE_FUNCTION &&
            func_var->type->data.function.param_count > 0) {
            param_count = func_var->type->data.function.param_count;
            param_types = xmalloc(sizeof(LLVMTypeRef) * param_count);
            for (int i = 0; i < param_count; i++) {
                param_types[i] = codegen_type_to_llvm(
                    codegen, func_var->type->data.function.param_types[i]);
            }
        }
        if (is_entry_main) {
            param_types = codegen_append_entry_main_params(codegen, param_types, &param_count);
        }
        if (llvm_return_type) {
            LLVMTypeRef function_type =
                LLVMFunctionType(llvm_return_type, param_types, param_count, 0);
            LLVMValueRef predecl = LLVMAddFunction(codegen->module, symbol_name, function_type);
            codegen_set_package_linkage(checker, predecl, pkg_mangled, symbol_name);
        }
        if (param_types) free(param_types);
    }

    free(mangled);
    free(pkg_mangled);
    return 1;
}
#endif

int codegen_predeclare_functions(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decls) {
    if (!codegen || !checker) return 0;
#if LLVM_AVAILABLE
    for (ASTNode* d = decls; d; d = d->next) {
        if (d->type == AST_FUNC_DECL) {
            if (!codegen_predeclare_function(codegen, checker, (FuncDeclNode*)d)) return 0;
        }
    }
#endif
    return 1;
}

#if LLVM_AVAILABLE
// What the generation of one function or method holds. It owns `mangled`,
// `pkg_mangled`, `param_types` and `func_info`: function_emission_release frees
// them on each path.
typedef struct {
    FuncDeclNode* decl;
    const char* emit_name;    // the name in the checker: the bare name or `T__m`
    const char* symbol_name;  // the name in the LLVM module
    char* mangled;            // `T__m` of a method
    char* pkg_mangled;        // `goo_pkg__<path>__...`
    Type* return_type;
    LLVMTypeRef llvm_return_type;
    bool is_entry_main;
    const Type* signature;  // the function type of the checker, or NULL
    LLVMTypeRef* param_types;
    int param_count;
    LLVMValueRef function;
    FunctionInfo* func_info;
} FunctionEmission;

static void function_emission_release(FunctionEmission* emission) {
    free(emission->mangled);
    free(emission->pkg_mangled);
    free(emission->param_types);
    function_info_free(emission->func_info);
}

// A method is emitted as an ordinary function under its mangled name "T__m"
// (matching the type checker's registration). The receiver is params[0]
// (spliced by the parser), so the parameter binding handles it with no
// special-casing. `emit_name` is the LLVM/symbol name; func_decl->name stays the
// bare method name for diagnostics.
//
// stdlib Phase 0 (Task 4): a non-main package's top-level functions (plain
// AND methods) are emitted under a mangled symbol `goo_pkg__<path>__<base>`
// so they never collide with main's names in the shared module. For the main
// package (checker->current_package == NULL), see codegen_symbol_name. `emit_name`
// (the bare function name, or the method-mangled `T__m`) stays the type-checker
// lookup key; only the LLVM SYMBOL name is package-prefixed. Using emit_name
// as the base means methods are prefixed too (fixes the earlier gap where a
// package method emitted under the bare `T__m` and collided with main).
static void name_function(const CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    FuncDeclNode* func_decl = emission->decl;
    emission->emit_name = func_decl->name;
    if (func_decl->receiver) {
        VarDeclNode* recv = (VarDeclNode*)func_decl->receiver;
        Type* recv_type = recv->type ? type_from_ast(checker, recv->type) : NULL;
        const char* tn = type_receiver_name(recv_type);
        if (tn) {
            emission->mangled = type_method_mangled_name(tn, func_decl->name);
            if (emission->mangled) { emission->emit_name = emission->mangled; }
        }
    }

    emission->symbol_name = emission->emit_name;
    emission->pkg_mangled = function_symbol_name(codegen, checker, func_decl, emission->emit_name);
    if (emission->pkg_mangled) { emission->symbol_name = emission->pkg_mangled; }
    // Function-generics Task 9: a monomorphized instance overrides whatever
    // symbol name was just computed with its mangled instance name (e.g.
    // `Id__int64`) — installed by codegen_generate_function_instance
    // (monomorphize.c) around this exact call, for the duration of stamping
    // one concrete instantiation of a generic template. Checked last so it
    // always wins over both the bare and package-mangled names. `emit_name`
    // itself is untouched, so the type-checker lookup of the signature (which must
    // still find the TEMPLATE's Variable, carrying its TYPE_PARAM-bearing
    // signature) keys on the ordinary bare/method name as usual.
    if (codegen->symbol_override) { emission->symbol_name = codegen->symbol_override; }
}

static bool lower_return_type(CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    FuncDeclNode* func_decl = emission->decl;
    if (func_decl->return_type) {
        emission->return_type = type_from_ast(checker, func_decl->return_type);
    } else {
        emission->return_type = type_checker_get_builtin(checker, TYPE_VOID);
    }
    if (!emission->return_type) {
        codegen_error(codegen, func_decl->base.pos, "Failed to determine function return type");
        return false;
    }

    emission->llvm_return_type = codegen_type_to_llvm(codegen, emission->return_type);
    if (!emission->llvm_return_type) {
        codegen_error(codegen, func_decl->base.pos, "Failed to generate LLVM return type");
        return false;
    }

    // The Goo `main` is the C program entry point: lower a void main to
    // `i32 @main` so it returns 0 on normal completion. Otherwise main emitted
    // `ret void`, leaving the process exit code as a garbage register value.
    emission->is_entry_main = (!func_decl->receiver &&
                               strcmp(func_decl->name, "main") == 0 &&
                               emission->return_type->kind == TYPE_VOID);
    if (emission->is_entry_main) {
        emission->llvm_return_type = LLVMInt32TypeInContext(codegen->context);
    }
    return true;
}

// The LLVM types of the parameters, from the signature that the type checker
// registered. The entry `main` gets argc and argv in addition.
static bool lower_param_types(CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    Variable* func_var = type_checker_lookup_variable(checker, emission->emit_name);
    if (func_var && func_var->type->kind == TYPE_FUNCTION) {
        emission->signature = func_var->type;
    }
    const Type* signature = emission->signature;

    if (signature && signature->data.function.param_count > 0) {
        emission->param_count = signature->data.function.param_count;
        emission->param_types = malloc(sizeof(LLVMTypeRef) * emission->param_count);

        for (int i = 0; i < emission->param_count; i++) {
            emission->param_types[i] = codegen_type_to_llvm(codegen, signature->data.function.param_types[i]);
            if (!emission->param_types[i]) {
                codegen_error(codegen, emission->decl->base.pos,
                              "Failed to generate LLVM type for parameter %d", i);
                return false;
            }
        }
    }

    if (emission->is_entry_main) {
        emission->param_types =
            codegen_append_entry_main_params(codegen, emission->param_types, &emission->param_count);
    }
    return true;
}

// The exports and imports of a WebAssembly target come from the name of the function.
static void add_wasm_linkage(CodeGenerator* codegen, const char* name, LLVMValueRef function) {
    // TODO: attach a "noreturn" enum attribute to a void function only when
    // control-flow analysis shows that it never returns.
    // For now, export main function and any function starting with "export_"
    if (strcmp(name, "main") == 0) {
        codegen_add_wasm_export(codegen, function, "main");
    } else if (strncmp(name, "export_", 7) == 0) {
        // Export with the name without the prefix
        codegen_add_wasm_export(codegen, function, name + 7);
    } else if (strncmp(name, "import_", 7) == 0) {
        // Import function - mark as external
        LLVMSetLinkage(function, LLVMExternalLinkage);
        // TODO: Add proper import module/name parsing
        codegen_add_wasm_import(codegen, function, "env", name + 7);
    }
}

// Creates the LLVM function (mangled symbol for non-main packages; bare for
// main), or reuses the prototype that the forward-reference pre-pass
// (codegen_predeclare_function) declared — a second LLVMAddFunction under the
// same name would make LLVM rename it and break call resolution.
static bool declare_function(CodeGenerator* codegen, const TypeChecker* checker, FunctionEmission* emission) {
    const FuncDeclNode* func_decl = emission->decl;
    LLVMTypeRef function_type = LLVMFunctionType(emission->llvm_return_type, emission->param_types,
                                                 emission->param_count, 0);

    LLVMValueRef function = LLVMGetNamedFunction(codegen->module, emission->symbol_name);
    if (codegen_takes_extern_symbol(codegen, function, func_decl->base.pos)) {
        return false;
    }
    if (!function) {
        function = LLVMAddFunction(codegen->module, emission->symbol_name, function_type);
    }
    // Set here as well as in the predeclare pass: a function the pre-pass did
    // not reach is created for the first time right above, and one it DID
    // reach is re-set to the same value, which is harmless.
    codegen_set_package_linkage(checker, function, emission->pkg_mangled, emission->symbol_name);
    if (codegen_is_wasm_target(codegen)) {
        add_wasm_linkage(codegen, func_decl->name, function);
    }
    emission->function = function;
    return true;
}

static bool create_function_info(CodeGenerator* codegen, const TypeChecker* checker, FunctionEmission* emission) {
    const FuncDeclNode* func_decl = emission->decl;
    // The release plan finds a plain function of package main by its name in the source.
    const bool is_planned = !checker->current_package && !func_decl->receiver && !codegen->symbol_override;
    emission->func_info = function_info_new(is_planned ? emission->emit_name : emission->symbol_name,
                                            emission->function, emission->return_type);
    if (!emission->func_info) {
        codegen_error(codegen, func_decl->base.pos, "Failed to create function info");
        return false;
    }
    emission->func_info->is_planned = is_planned;
    return true;
}

// os.Args (Task 4): stash the OS-provided argc/argv — read straight off
// main's two synthetic LLVM params (codegen_append_entry_main_params;
// never Goo locals) — before ANY user or global-init code runs,
// so os.Args is available even from a global initializer. This is
// the first instruction in main's body; global-init (next) runs after it.
static void call_os_args_init(CodeGenerator* codegen, const FunctionEmission* emission) {
    LLVMValueRef args_init_fn = LLVMGetNamedFunction(codegen->module, "goo_os_args_init");
    if (!args_init_fn) { return; }
    LLVMValueRef argc_param = LLVMGetParam(emission->function, (unsigned)(emission->param_count - 2));
    LLVMValueRef argv_param = LLVMGetParam(emission->function, (unsigned)(emission->param_count - 1));
    LLVMValueRef init_args[] = { argc_param, argv_param };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(args_init_fn),
                   args_init_fn, init_args, 2, "");
}

// Task 2 / var-init cluster: evaluate deferred (non-constant) global
// initializers before any user code runs — must run ahead of the escape
// pre-pass (which emits no IR, so ordering against it doesn't
// matter) and everything else user-authored. The symbol only exists if
// a package-level var initializer was deferred (codegen_defer_global_init
// creates the prototype at the first one, and every const and var
// declaration is generated before this body) — main's
// own prologue never creates it, only looks it up, so a program with no
// such initializer emits no call and no goo.global_init at all. (goo_init
// in runtime_functions.def is a separate, still-unrelated symbol: it is
// declared but never called from codegen.)
static void call_global_init(CodeGenerator* codegen) {
    LLVMValueRef global_init_fn = LLVMGetNamedFunction(codegen->module, "goo.global_init");
    if (!global_init_fn) { return; }
    LLVMTypeRef void_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), NULL, 0, 0);
    LLVMBuildCall2(codegen->builder, void_ty, global_init_fn, NULL, 0, "");
}

// Creates the entry block, enters the function and generates all that must come
// before the first statement of the body.
static void open_function(CodeGenerator* codegen, TypeChecker* checker, const FunctionEmission* emission) {
    FuncDeclNode* func_decl = emission->decl;
    FunctionInfo* func_info = emission->func_info;
    func_info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, emission->function, "entry");

    // Enter function scope
    codegen_enter_function(codegen, func_info);
    codegen_set_insert_point(codegen, func_info->entry_block);

    if (emission->is_entry_main) {
        if (!codegen->emit_qir) {
            call_os_args_init(codegen, emission);
        }
        call_global_init(codegen);
    }

    // P3.4: decide (and, if needed, set up) this function's static/stack
    // defer fork before any body statement is generated (a defer statement
    // checks func_info->has_defer) and while the entry block is
    // still the insert point (the frame's zero-store must precede every
    // possible exit site, including the global-init call and os.Args
    // prologue above — harmless either way since those never call defer).
    codegen_setup_defer_frame(codegen, func_info, func_decl->body);

    // M8b/C1: compute which locals' addresses may outlive this frame.
    escape_prepass_compute(codegen, checker, func_decl->body, func_decl);
}

// Comptime value params Task 3: this instance's concrete value for a `comptime`
// parameter — see codegen_generate_comptime_function_instance's doc comment
// (monomorphize.c). Binds the SAME field set type_check_function_decl's template
// pass binds to a placeholder (type_checker.c); this mirror Variable's binding is
// what goo_fold_const_int_ctx actually resolves during THIS instance's codegen
// (e.g. codegen_generate_var_decl's array-length re-fold).
static void bind_comptime_value(Variable* pv, int64_t v) {
    pv->has_const_int_value = 1;
    pv->const_int_value = (uint64_t)v;
    pv->const_int_sign = v < 0 ? GOO_CONST_NEG : GOO_CONST_NONNEG;
    pv->comptime_value = comptime_value_new(COMPTIME_VALUE_INT);
    if (pv->comptime_value) { pv->comptime_value->int_value = v; }
}

// `comptime_idx` is the number of comptime parameters before this one.
static void mirror_parameter(const CodeGenerator* codegen, TypeChecker* checker, VarDeclNode* pd,
                             size_t comptime_idx) {
    Type* pt = pd->type ? type_from_signature(checker, pd->type)
                        : type_checker_get_builtin(checker, TYPE_INT32);
    // Task 2: mirror declare_function_signature's []T wrap for a
    // variadic param so re-invoked type-check calls during codegen
    // (e.g. `for _, n := range nums`) see the same slice type the
    // signature and body-binding passes already agree on.
    if (pd->is_variadic_param && pt) { pt = type_slice(pt); }
    for (size_t i = 0; pt && i < pd->name_count; i++) {
        Variable* pv = variable_new(pd->names[i], pt, pd->base.pos);
        if (!pv) { continue; }
        pv->is_initialized = 1;
        // Closures Task 2: backref to the SAME VarDeclNode the
        // original type-check pass used, so a captured-param
        // re-resolution here (type_check_identifier) stamps the
        // real AST node instead of tripping the "unsupported
        // binding form" rejection against a mirror-only NULL.
        pv->decl_node = (struct ASTNode*)pd;
        // Guarded on the index staying in range — always true once a
        // comptime-param function only ever reaches here via
        // codegen_generate_comptime_function_instance (codegen.c's
        // skip-guard keeps it off the ordinary single-emission path);
        // out-of-range is a silent no-op rather than a crash if that
        // invariant is ever violated.
        if (pd->is_comptime_param && comptime_idx < codegen->active_comptime_value_n) {
            bind_comptime_value(pv, codegen->active_comptime_values[comptime_idx]);
        }
        scope_add_variable(checker->current_scope, pv);
    }
}

// Mirror the type-checker scope so re-invocations of type_check_*
// from inside codegen (e.g. type_check_binary_expr at
// expression_codegen.c:208) can resolve `a` and `b` inside the
// function body. Without this the type-checker scope is whatever
// was last left around (usually global) and any identifier lookup
// from codegen fails. Mirror only the params; the body's nested
// blocks will push their own scopes the same way the type-check
// pass did. emit_function pops the scope.
static void push_mirror_scope(const CodeGenerator* codegen, TypeChecker* checker, const FunctionEmission* emission) {
    scope_push(checker);
    // Closures Task 2: mark this mirror scope as a function boundary too —
    // codegen's own re-invocations of type_check_identifier (e.g. via
    // type_check_binary_expr) must see the SAME boundary shape the
    // original type-check pass did, or a captured variable's re-resolution
    // here would spuriously fail to find it / miscount crossings. See
    // type_check_function_decl's identical marking (type_checker.c).
    checker->current_scope->is_function_boundary = 1;
    // Comptime value params Task 3: which comptime parameter (0-based,
    // declaration order) the next is_comptime_param entry binds —
    // matches CallExprNode.comptime_value_args' own compact ordering
    // (ast.h) and codegen->active_comptime_values' indexing (codegen.h),
    // both set up by codegen_generate_comptime_function_instance
    // (monomorphize.c) before this function's body is walked.
    size_t comptime_idx = 0;
    for (ASTNode* p = emission->decl->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) { continue; }
        VarDeclNode* pd = (VarDeclNode*)p;
        mirror_parameter(codegen, checker, pd, comptime_idx);
        if (pd->is_comptime_param) { comptime_idx++; }
    }
}

// Stores the argument `param_index` in a local slot with the name of `param`.
// Returns false, and stores nothing, when `param` has no name.
static bool store_parameter(CodeGenerator* codegen, const FunctionEmission* emission, ASTNode* param,
                            int param_index, size_t comptime_idx) {
    const char* param_name = NULL;
    int param_is_captured = 0;
    int param_is_comptime = 0;
    if (param->type == AST_VAR_DECL) {
        VarDeclNode* pd = (VarDeclNode*)param;
        if (pd->name_count > 0 && pd->names) { param_name = pd->names[0]; }
        param_is_captured = pd->is_captured;
        param_is_comptime = pd->is_comptime_param;
    } else if (param->type == AST_IDENTIFIER) {
        // Defensive: keep the old path working for any path that
        // builds params as bare identifiers.
        param_name = ((IdentifierNode*)param)->name;
    }
    if (!param_name) { return false; }
    LLVMValueRef param_value = LLVMGetParam(emission->function, param_index);

    // M2-B2 (Task 4b): this monomorphized instance's own
    // comptime parameter is still an ordinary runtime SSA value
    // at this point (LLVMGetParam above) — the call-site ABI is
    // deliberately unchanged (only the SYMBOL is specialized per
    // value, not the signature; see codegen_generate_function_
    // instance's doc comment). That means every loop bound /
    // branch derived from this parameter reads a non-constant
    // i64 as far as LLVM is concerned, so SCCP/loop-unroll/
    // vectorize never see a compile-time trip count even though
    // the *value* is fixed and known for this instance (it is
    // literally baked into the mangled symbol, e.g. __n2).
    // Substitute the value STORED into this parameter's own
    // alloca with that known instance constant — the same
    // codegen->active_comptime_values[comptime_idx] source that
    // mirror_parameter uses to constant-fold comptime array
    // lengths. The incoming SSA argument is
    // simply never stored, so from the first optimization pass
    // onward this slot is a store-of-constant that SROA+SCCP
    // propagate through the whole body at -O1+. Every call site
    // that resolves to THIS mangled symbol passes exactly this
    // literal value by construction (a comptime argument is
    // rejected at type-check unless it folds to a compile-time
    // constant, and mono_instantiate/comptime_instantiate mangle
    // a distinct symbol per distinct value — see monomorphize.c)
    // — so this substitution changes no computed value, only
    // what LLVM can see at compile time. Does NOT touch the
    // function's signature, LLVMGetParam count, or any call
    // site: purely a body-local value substitution.
    if (param_is_comptime && codegen->active_comptime_value_n > 0 &&
        comptime_idx < codegen->active_comptime_value_n) {
        int64_t v = codegen->active_comptime_values[comptime_idx];
        param_value = LLVMConstInt(emission->param_types[param_index], (uint64_t)v, 1);
    }

    // Closures Task 2: a captured param's slot must outlive this
    // call frame (a closure returned/stored may read it after
    // this function returns) — force the heap-allocated path
    // regardless of M8b's escape-name promotion.
    LLVMValueRef param_alloca = codegen_alloc_local_promoted(
        codegen, emission->param_types[param_index], param_name, param_is_captured);
    LLVMBuildStore(codegen->builder, param_value, param_alloca);

    ValueInfo* param_info = value_info_new(param_name, param_alloca,
                                           emission->signature->data.function.param_types[param_index]);
    param_info->is_lvalue = 1;
    param_info->is_initialized = 1;
    vscope_add_param(codegen, param_info);
    return true;
}

// Generate function parameters as local variables. The parser builds
// params as AST_VAR_DECL nodes (see parser.y::func_param creating
// VarDeclNode with names[0]/name_count=1), not AST_IDENTIFIER as
// this loop previously assumed. The mismatched check meant the loop
// body never ran and `a` / `b` in any function body resolved to
// "Undefined identifier" — every user function with parameters was
// broken end-to-end.
static void store_parameters(CodeGenerator* codegen, const FunctionEmission* emission) {
    int param_index = 0;
    // M2-B2 (Task 4b, comptime specialization fold): which comptime
    // parameter (0-based, declaration order) this iteration is looking
    // at — same indexing discipline as push_mirror_scope (matches
    // CallExprNode.comptime_value_args' compact ordering, ast.h, and
    // codegen->active_comptime_values' indexing, codegen.h), incremented
    // once per AST_VAR_DECL param node regardless of param_name
    // resolution, mirroring that loop's placement exactly.
    size_t comptime_idx = 0;

    for (ASTNode* param = emission->decl->params; param && param_index < emission->param_count;
         param = param->next) {
        if (store_parameter(codegen, emission, param, param_index, comptime_idx)) {
            param_index++;
        }
        if (param->type == AST_VAR_DECL && ((const VarDeclNode*)param)->is_comptime_param) {
            comptime_idx++;
        }
    }
}

// Binds one named result as a zero-initialized in-scope local. Returns false
// for a field that gives no local.
static bool bind_named_result(CodeGenerator* codegen, TypeChecker* checker, VarDeclNode* fd,
                              NamedResult* bound) {
    if (fd->name_count == 0 || !fd->names) { return false; }
    if (is_synthetic_result_name(fd->names[0])) { return false; }
    const char* rname = fd->names[0];
    Type* ft = fd->type ? type_from_signature(checker, fd->type) : NULL;
    if (!ft) { return false; }
    LLVMTypeRef llvm_ft = codegen_type_to_llvm(codegen, ft);
    if (!llvm_ft) { return false; }
    // Closures Task 2: a captured named-return can be read/written
    // from a closure that outlives this call (e.g. a deferred or
    // returned literal touching it) — force heap promotion the same
    // as any other captured local/param.
    LLVMValueRef slot = codegen_alloc_local_promoted(codegen, llvm_ft, rname, fd->is_captured);
    LLVMBuildStore(codegen->builder, LLVMConstNull(llvm_ft), slot);
    ValueInfo* vi = value_info_new(rname, slot, ft);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add_param(codegen, vi);
    // Mirror into the type-checker scope so re-checks from codegen
    // (e.g. binary-expr type resolution) can resolve the name.
    Variable* rv = variable_new(rname, ft, fd->base.pos);
    if (rv) {
        rv->is_initialized = 1;
        rv->decl_node = (struct ASTNode*)fd;  // Closures Task 2 (see mirror_parameter)
        scope_add_variable(checker->current_scope, rv);
    }
    *bound = (NamedResult){ .name = xstrdup(rname), .slot = slot, .type = llvm_ft };
    return true;
}

// Named return parameters (P3-5): bind each named result as a
// zero-initialized in-scope local (its own alloca), mirror it into the
// type-checker scope, and record its name on the FunctionInfo in field
// order. Assignments in the body write through these allocas, and every
// `return` goes through them (codegen_emit_return). The parser encodes
// named results as an inline
// StructTypeNode; anonymous tuple results use synthetic `_N` names and
// are skipped (they are produced by explicit `return a, b`).
static void bind_named_results(CodeGenerator* codegen, TypeChecker* checker, const FunctionEmission* emission) {
    ASTNode* const result_list = result_list_fields(emission->decl->return_type);
    if (!result_list) { return; }
    size_t cap = 0;
    for (const ASTNode* f = result_list; f; f = f->next) {
        if (f->type == AST_VAR_DECL) { cap++; }
    }
    NamedResult* results = xcalloc(cap ? cap : 1U, sizeof(*results));
    size_t nnamed = 0;
    for (ASTNode* f = result_list; f; f = f->next) {
        if (f->type != AST_VAR_DECL) { continue; }
        NamedResult bound;
        if (bind_named_result(codegen, checker, (VarDeclNode*)f, &bound)) {
            GOO_ASSERT(nnamed < cap); // each field that binds here was counted above
            results[nnamed++] = bound;
        }
    }
    emission->func_info->named_results = results;
    emission->func_info->named_result_count = nnamed;
}

// The return that the source does not write.
static void end_function_body(CodeGenerator* codegen, const FunctionEmission* emission) {
    if (LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) { return; }
    // Go-parity main exit (P3.3, user decision 2026-07-10): main's
    // return ends the process, abandoning running goroutines — exactly
    // like Go. This REPLACES the former M8 implicit wait-all join
    // (goo_scheduler_wait emitted here), which was inconsistent anyway:
    // an explicit `return` in main always bypassed it, and a busy-loop
    // goroutine hung the program forever. Programs that need goroutine
    // side effects must synchronize (channels, and sync.WaitGroup once
    // P4.7 lands), as in Go. goo_scheduler_wait stays in the runtime
    // for the C stress tests; the deadlock detector's in-main path
    // (sched_main_instant_check_locked) is independent of it and still active.
    //
    // Run any registered defers (LIFO) on the fall-off-the-end exit path.
    codegen_emit_deferred_calls(codegen);
    return_at_end_of_body(codegen, emission->llvm_return_type, emission->return_type);
}

// Generates the function of `emission->decl`. 0 means that a step failed.
static int emit_function(CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    name_function(codegen, checker, emission);
    if (!lower_return_type(codegen, checker, emission)) { return 0; }
    if (!lower_param_types(codegen, checker, emission)) { return 0; }
    if (!declare_function(codegen, checker, emission)) { return 0; }
    if (!create_function_info(codegen, checker, emission)) { return 0; }

    open_function(codegen, checker, emission);
    if (emission->decl->no_heap) { no_heap_mark_function(codegen, emission->decl); }
    push_mirror_scope(codegen, checker, emission);
    store_parameters(codegen, emission);
    bind_named_results(codegen, checker, emission);
    no_heap_note_position(codegen, emission->decl->base.pos);

    // Generate function body
    int result = 1;
    if (emission->decl->body) {
        result = codegen_generate_statement(codegen, checker, emission->decl->body);
    }
    end_function_body(codegen, emission);

    // Exit function scope (codegen value table and mirrored type-check scope)
    codegen_exit_function(codegen);
    scope_pop(checker);
    return result;
}
#endif

int codegen_generate_function_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, decl->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !decl || decl->type != AST_FUNC_DECL) { return 0; }

    FunctionEmission emission = {.decl = (FuncDeclNode*)decl};
    const int result = emit_function(codegen, checker, &emission);
    function_emission_release(&emission);
    return result;
#endif
}

#if LLVM_AVAILABLE
// Task 2b: recursive all-constant-elements check over a composite literal's
// element tree. Answers: will composite_codegen.c's module-scope
// "all-constant fast path" handle every element builder-free? Constant
// shapes:
//   - any bare literal (int/float/string/bool/char/nil);
//   - an identifier that resolves to a registered CONSTANT global (a
//     package-level `const` — codegen_generate_const_decl registers these
//     as is_lvalue=0 globals with LLVMSetGlobalConstant; identifier codegen
//     then returns the INITIALIZER constant without any load, i.e.
//     builder-free). This case is REQUIRED by the goostd lookup tables —
//     utf8's `first`/`acceptRanges` and their like are composed of const
//     identifiers (`as`, `xx`, `locb`, ...), and they must stay on the
//     immediate path (bits/utf8 goldens are the guard). An identifier that
//     resolves to a VAR needs an LLVMBuildLoad2 — not constant;
//   - a keyed element `k: v` whose key folds via goo_fold_const_int and
//     whose value is recursively constant;
//   - a nested composite (incl. the elided `{locb, hicb}` form) whose
//     elements are all recursively constant.
// Everything else — var identifiers, calls (incl. conversions: deferral
// evaluates them correctly, so no special exemption is needed), binary and
// unary expressions, selectors, indexing — is NOT constant, so the
// enclosing composite defers to goo.global_init (main package) or hits the
// package-scope clean rejection (imported packages, where nothing needs it
// today).
//
// An identifier is constant only when its const is ALREADY generated, so the
// const and var declarations must be generated in dependency order
// (codegen_generate_unit_value_decls).
static int global_init_elem_is_const(CodeGenerator* codegen, ASTNode* e) {
    if (!e) return 0;
    switch (e->type) {
        case AST_LITERAL:
            return 1;
        case AST_IDENTIFIER: {
            ValueInfo* vi = codegen_lookup_value(codegen, ((IdentifierNode*)e)->name);
            if (!vi || vi->is_lvalue || !vi->llvm_value) return 0;
            if (!LLVMIsAGlobalVariable(vi->llvm_value) ||
                !LLVMIsGlobalConstant(vi->llvm_value)) return 0;
            // Mirror identifier codegen's builder-free const fast path
            // exactly: it substitutes the initializer, so one must exist.
            LLVMValueRef init = LLVMGetInitializer(vi->llvm_value);
            return init && LLVMIsConstant(init);
        }
        case AST_KEYED_ELEMENT: {
            KeyedElementNode* ke = (KeyedElementNode*)e;
            uint64_t k;
            if (!goo_fold_const_int(ke->key, &k)) return 0;
            return global_init_elem_is_const(codegen, ke->value);
        }
        case AST_SLICE_EXPR: {
            for (ASTNode* el = ((SliceLitNode*)e)->elements; el; el = el->next)
                if (!global_init_elem_is_const(codegen, el)) return 0;
            return 1;
        }
        case AST_ARRAY_LITERAL: {
            for (ASTNode* el = ((ArrayLitNode*)e)->elements; el; el = el->next)
                if (!global_init_elem_is_const(codegen, el)) return 0;
            return 1;
        }
        case AST_STRUCT_LITERAL: {
            for (ASTNode* fv = ((StructLiteralNode*)e)->field_values; fv; fv = fv->next)
                if (!global_init_elem_is_const(codegen, fv)) return 0;
            return 1;
        }
        default:
            return 0;
    }
}

// Task 2 / var-init cluster: module-scope initializer classification. Can
// `expr` (a package-level var's initializer) be evaluated NOW, with no
// positioned LLVM builder, as a true module constant? Trusted to skip the
// builder entirely: a bare literal (or nil), and a composite literal whose
// element tree is recursively all-constant (global_init_elem_is_const —
// the goostd lookup-table shape, handled by composite_codegen.c's constant
// fast path). Everything else — identifiers, calls, binary/unary
// expressions, selectors, indexing, composites with any non-constant
// element (Task 2b fix: `var t = []int{a}` used to SIGSEGV on this path) —
// is deferred to goo.global_init(), which runs with a real positioned
// builder before user main. This subsumes the old call-rejection guard: a
// call is now deferred rather than cleanly rejected — fixing the SIGSEGV
// root cause (module-scope codegen_generate_expression touching an
// unpositioned builder), since we never attempt generation for these
// shapes at module scope at all.
//
// Nullable carve-out (Task 2b widened, review m4): ANY non-nil initializer
// into a `?T` global defers — not just cross-KIND literals. The module-
// scope nullable-wrap fallback is a bare InsertValue with no coercion, so
// a literal whose LLVM type mismatches the base slot in WIDTH alone
// (`var g ?float32 = 2.5`: double into float; `var h ?int32 = 5`: i64 into
// i32) built a malformed constant that died in the LLVM emitter with a
// location-less "invalid number of bytes". Deferral routes these through
// codegen_create_nullable_with_value, which width- and kind-coerces first.
// `?T = nil` stays immediate: the nil intercept in codegen_generate_var_decl
// builds the {has_value=0, zero} constant without the builder.
static int global_init_should_defer(CodeGenerator* codegen, ASTNode* expr, Type* var_type) {
    if (!expr) return 0;

    if (expr->type == AST_LITERAL &&
        ((LiteralNode*)expr)->literal_type == TOKEN_NIL) {
        return 0;
    }

    if (var_type && var_type->kind == TYPE_NULLABLE) return 1;

    if (expr->type == AST_ARRAY_LITERAL || expr->type == AST_SLICE_EXPR ||
        expr->type == AST_STRUCT_LITERAL) {
        // All-constant composites MUST stay immediate: deferring them would
        // break the imported goostd packages (bits/utf8 lookup tables),
        // whose codegen_generate_program passes share this one module and
        // cannot own a second goo.global_init — see the package-scope
        // rejection in codegen_generate_var_decl below.
        return !global_init_elem_is_const(codegen, expr);
    }

    return expr->type != AST_LITERAL;
}

// Append a module-scope initializer that global_init_should_defer flagged to
// the deferred list, to be evaluated later by
// codegen_generate_global_init_function. Growable array; mirrors
// codegen_add_value's realloc pattern in values.c. Returns 0 on allocation
// failure.
//
// The FIRST deferral creates the prototype of goo.global_init (issue #506).
// main's prologue calls the function only if LLVMGetNamedFunction finds it,
// so the prototype must exist before main's body is generated. It does:
// every const and var declaration of every file is generated before any
// function body, and this is the only place a deferral is recorded. An
// earlier design predicted the need from one file's AST before generation.
// The prediction read only the file in hand, so a var in a LATER file than
// main got no prototype, and it had to over-approximate. Creating the
// prototype here needs no prediction.
static int codegen_defer_global_init(CodeGenerator* codegen, LLVMValueRef global,
                                     ASTNode* expr, Type* declared_type, Position pos) {
    if (!LLVMGetNamedFunction(codegen->module, "goo.global_init")) {
        LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context),
                                             NULL, 0, 0);
        LLVMAddFunction(codegen->module, "goo.global_init", fn_ty);
    }
    if (codegen->deferred_global_init_count >= codegen->deferred_global_init_capacity) {
        size_t new_cap = codegen->deferred_global_init_capacity == 0
                        ? 8 : codegen->deferred_global_init_capacity * 2;
        DeferredGlobalInit* grown = realloc(codegen->deferred_global_inits,
                                            sizeof(DeferredGlobalInit) * new_cap);
        if (!grown) return 0;
        codegen->deferred_global_inits = grown;
        codegen->deferred_global_init_capacity = new_cap;
    }
    DeferredGlobalInit* entry = &codegen->deferred_global_inits[codegen->deferred_global_init_count++];
    entry->global = global;
    entry->expr = expr;
    entry->declared_type = declared_type;
    entry->pos = pos;
    return 1;
}

// Shared local-scope initializer pipeline (DRY: previously inlined four
// times — once per transform — at the bottom of codegen_generate_var_decl's
// per-name loop; #101's reviews flagged the duplication risk of copying it
// again for goo.global_init). Used by BOTH an ordinary function-body `var`
// declaration and each deferred global initializer evaluated inside the
// synthesized goo.global_init() (codegen_generate_global_init_function).
// Applies, in order: lvalue auto-load, nullable auto-wrap, interface box,
// width-coerce. Pure code-motion extraction — behavior (including the
// module-scope constant-rebuild arms of steps 2 and 4, reachable only via a
// STALE positioned builder left by an earlier function, since a fresh
// module-scope caller is now filtered out by global_init_should_defer
// before ever reaching this helper) is unchanged from the pre-extraction
// inline code. On failure, init_value is freed and 0 is returned — callers
// must not free it again. On success, returns 1 with init_value mutated in
// place, ready to store.
static int codegen_apply_local_init_pipeline(CodeGenerator* codegen, TypeChecker* checker,
                                              Type* var_type, LLVMTypeRef llvm_type,
                                              ValueInfo* init_value, Position pos) {
    // 1. Auto-load an lvalue initializer to its rvalue. An index/selector
    // initializer (e.g. `tmp := s[i]`, `x := p.field`) returns the element
    // ADDRESS with is_lvalue=1; the store later — and the nullable/
    // interface/sext transforms before it — all expect a VALUE.
    if (init_value->is_lvalue && init_value->goo_type) {
        LLVMTypeRef load_ty = codegen_type_to_llvm(codegen, init_value->goo_type);
        if (load_ty) {
            init_value->llvm_value = LLVMBuildLoad2(codegen->builder, load_ty,
                                                    init_value->llvm_value, "init_load");
            init_value->is_lvalue = 0;
        }
    }

    // 2. Auto-wrap a plain value into a nullable struct when the declared
    // type is TYPE_NULLABLE.
    if (var_type && var_type->kind == TYPE_NULLABLE &&
        init_value->goo_type && init_value->goo_type->kind != TYPE_NULLABLE) {
        if (codegen->current_function) {
            // Positioned builder: route through the shared nullable-wrap
            // helper, which coerces the value to the slot's element type
            // first (fixes e.g. a typed int value into a float nullable
            // slot).
            init_value->llvm_value = codegen_create_nullable_with_value(
                codegen, var_type, init_value->llvm_value, init_value->goo_type);
        } else {
            // No positioned builder (reachable only via a stale block left
            // by an earlier function — see this function's header comment):
            // keep the original inline InsertValue pair, which does not
            // coerce the value's width/kind first.
            LLVMValueRef agg = LLVMGetUndef(llvm_type);
            LLVMValueRef tag = codegen_nullable_flag_const(codegen, 0);
            agg = LLVMBuildInsertValue(codegen->builder, agg, tag, 0, "null_tag");
            agg = LLVMBuildInsertValue(codegen->builder, agg, init_value->llvm_value, 1, "null_val");
            init_value->llvm_value = agg;
        }
        init_value->goo_type = var_type;
    }

    // 3. Box a concrete value into an interface value (P4-5) when the
    // declared type is an interface.
    if (codegen_needs_interface_box(codegen, var_type, init_value->goo_type)) {
        LLVMValueRef boxed = codegen_interface_box(codegen, checker, var_type,
                                                   init_value->goo_type,
                                                   init_value->llvm_value, pos);
        if (!boxed) { value_info_free(init_value); return 0; }
        init_value->llvm_value = boxed;
        init_value->goo_type = var_type;
    }

    // 4. Match the initializer's width to the declared type (narrowing,
    // widening, and float-width coercion — see the pre-extraction comment
    // this replaced for the full narrowing/widening/float rationale).
    {
        LLVMTypeRef init_ty = LLVMTypeOf(init_value->llvm_value);
        if (init_ty != llvm_type) {
            int use_sext = init_value->goo_type
                         ? type_is_signed(init_value->goo_type) : 1;
            if (codegen->current_function) {
                init_value->llvm_value = codegen_coerce_to_type(
                    codegen, init_value->llvm_value, use_sext, llvm_type);
            } else if (LLVMIsConstant(init_value->llvm_value)) {
                // No positioned builder (see step 2's comment): rebuild the
                // constant at the target width directly instead of calling
                // the builder-requiring coercion helper.
                LLVMTypeKind fk = LLVMGetTypeKind(init_ty);
                LLVMTypeKind tk = LLVMGetTypeKind(llvm_type);
                if (fk == LLVMIntegerTypeKind && tk == LLVMIntegerTypeKind) {
                    unsigned long long raw = use_sext
                        ? (unsigned long long)LLVMConstIntGetSExtValue(init_value->llvm_value)
                        : LLVMConstIntGetZExtValue(init_value->llvm_value);
                    init_value->llvm_value = LLVMConstInt(llvm_type, raw, use_sext);
                } else if ((fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind) &&
                           (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
                    LLVMBool loses_info;
                    double d = LLVMConstRealGetDouble(init_value->llvm_value, &loses_info);
                    init_value->llvm_value = LLVMConstReal(llvm_type, d);
                } else if (fk == LLVMIntegerTypeKind &&
                           (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
                    double d = use_sext
                        ? (double)LLVMConstIntGetSExtValue(init_value->llvm_value)
                        : (double)(unsigned long long)LLVMConstIntGetZExtValue(init_value->llvm_value);
                    init_value->llvm_value = LLVMConstReal(llvm_type, d);
                }
            }
        }
    }
    return 1;
}
#endif

#if LLVM_AVAILABLE
// Is `value` a call whose !T error arm is a fresh message that nothing else
// holds? The destructure below boxes that arm with goo_error_from_string,
// which COPIES it, so a fresh arm is garbage once boxed and an unfreed one
// leaks on every failed call.
//
// Only os.ReadFile qualifies today. Each of goo_os_read_file's error paths
// builds its message with goo_os_io_error, a goo_alloc block (src/runtime/
// io.c). The other !T shims do not: ReadLine's EOF message is a static C
// string with no ARC header. A user !T function may return a string it
// shares, so a Goo callee never qualifies.
//
static bool error_arm_is_fresh_message(const ASTNode* value) {
    if (!value || value->type != AST_CALL_EXPR) {
        return false;
    }
    const CallExprNode* call = (const CallExprNode*)value;
    if (!call->function || call->function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const SelectorExprNode* sel = (const SelectorExprNode*)call->function;
    return sel->package_path && strcmp(sel->package_path, "os") == 0 &&
           strcmp(sel->selector, "ReadFile") == 0;
}
#endif

#if LLVM_AVAILABLE
// Returns the declared type that type_node has in this comptime instance, or
// NULL after a message.
static Type* annotated_instance_type(CodeGenerator* codegen, TypeChecker* checker,
                                     const ASTNode* decl, ASTNode* type_node) {
    Type* fresh = type_from_ast(checker, type_node);
    // Fix round 3 (minor 3): a failed re-derivation is a HARD
    // codegen failure, not a fall-back to the placeholder type.
    // type_from_ast already emitted the real, positioned diagnostic
    // (e.g. "array length must be non-negative" for a negative
    // comptime instance value) — but on the CHECKER's error counter,
    // which codegen success doesn't consult; continuing with the
    // placeholder previously emitted a placeholder-sized binary
    // with exit 0 despite the printed error.
    if (!fresh) {
        codegen_error(codegen, decl->pos,
            "cannot instantiate declared type for this comptime instance");
        return NULL;
    }
    return fresh;
}

// Returns the type that an inferred declaration has in this comptime instance,
// or NULL after a message.
//
// Fix round 5 (C-r4): an INFERRED declaration (`c := a`) has no
// AST type node anywhere — neither an annotation nor an
// array-literal RHS — so without this step
// `c`'s alloca silently kept the template-cached PLACEHOLDER
// type while `a` (already re-derived) carried the real length:
// compiled clean, bounds-panicked at runtime on the first
// c[1] access. Resolve the RHS expression's type against the
// mirror scope instead: an identifier RHS resolves to the
// mirror Variable's already-re-derived type, and a general
// expression re-checks against the same instance-bound scope
// (the established codegen re-invocation pattern). Chained
// inference (`d := c`) works because each fixed decl registers
// its mirror Variable and ValueInfo with the re-derived type.
// Scoped to single-name decls (multi-name destructures
// never bind a whole comptime-length array to one name — their
// node_type is a struct/error-union, which the contains-array
// gate of the caller already filters out; the guard is belt and
// braces). Same hard-fail contract as the annotation branch:
// never fall back to the placeholder.
static Type* inferred_instance_type(CodeGenerator* codegen, TypeChecker* checker,
                                      ASTNode* decl) {
    VarDeclNode* var_decl = (VarDeclNode*)decl;
    Type* fresh = type_check_expression(checker, var_decl->values);
    if (!fresh || !goo_type_contains_array(fresh)) {
        codegen_error(codegen, decl->pos,
            "cannot resolve inferred type for this comptime instance");
        return NULL;
    }
    return fresh;
}

// Returns the type of the declaration in the function that codegen emits now:
// var_type itself, or a new one in a comptime instance. NULL means that a
// message was given.
//
// Comptime value params Task 3 (generalized in fix round 2): `decl->
// node_type` was resolved ONCE during the template body-check pass
// (type_check_function_decl), with any comptime parameter bound to
// Step 3's PLACEHOLDER value — so an array length depending on it
// (`var buf [n]int`, `var m [2][n]int`, `buf := [n]int{}`) is baked
// into this cached Type with the placeholder, shared by every
// monomorphized instance of this function since they all codegen from
// the SAME template AST node (this exact VarDeclNode). Whenever a
// comptime instance is active (active_comptime_value_n > 0 — set by
// codegen_generate_comptime_function_instance, monomorphize.c, which
// rebinds each comptime param's mirror Variable to THIS instance's
// concrete value in push_mirror_scope, before
// the body is walked), re-derive the FULL declared type fresh from its
// AST type node via type_from_ast against the checker's CURRENT scope:
// its AST_ARRAY_TYPE case folds every length (at every nesting depth)
// with goo_fold_const_int_ctx, which now resolves the comptime param to
// this instance's literal. This is the array-length analogue of
// codegen_type_to_llvm's TYPE_PARAM substitution (type_mapping.c),
// which re-resolves a generic template's types per instance for the
// exact same "one shared cached Type, many instances" reason. Round 1's
// narrower version rebuilt only the OUTERMOST length of an explicit
// `[expr]elem` annotation — `var m [2][n]int` kept its placeholder
// INNER length and `buf := [n]int{}` (no annotation; the type rides on
// the literal, handled in codegen_generate_array_lit) got nothing, both
// compiling clean and then bounds-panicking at runtime. Gated (fix
// round 6, C-r5) on the cached type containing a comptime_length-FLAGGED
// array (goo_type_contains_comptime_array) — NOT just any array: an
// unflagged array's template resolution was never placeholder-tainted
// (its length doesn't reference the comptime param), and re-deriving it
// here against the MIRROR scope split-brained under a block-local
// `const n = 3` shadowing the param — the checker had resolved the
// shadow, the mirror-scope re-derivation resolved the PARAM (the mirror
// pre-registers params before any body statement, so at re-derivation
// time the shadow may not even exist yet in the mirror chain). A
// flagged array's length references the param by construction, so its
// mirror-scope resolution is exactly right. The new type goes only to
// the caller's local, never to decl->node_type: the template node is shared
// across instances.
static Type* comptime_instance_var_type(CodeGenerator* codegen, TypeChecker* checker,
                                        ASTNode* decl, Type* var_type) {
    if (codegen->active_comptime_value_n == 0 || !goo_type_contains_comptime_array(var_type)) {
        return var_type;
    }
    VarDeclNode* var_decl = (VarDeclNode*)decl;
    ASTNode* type_node = var_decl->type;
    // Short decl with the type riding on an array literal
    // (`buf := [n]int{}`): re-derive from the literal's own type node.
    if (!type_node && var_decl->values &&
        var_decl->values->type == AST_ARRAY_LITERAL) {
        type_node = ((ArrayLitNode*)var_decl->values)->array_type;
    }
    if (type_node) {
        return annotated_instance_type(codegen, checker, decl, type_node);
    }
    if (var_decl->values && var_decl->name_count == 1) {
        return inferred_instance_type(codegen, checker, decl);
    }
    return var_type;
}
#endif

#if LLVM_AVAILABLE
// One variable declaration while codegen emits it. type is the type in this
// function instance, which can differ from decl->node_type.
typedef struct {
    ASTNode* decl;
    VarDeclNode* node;
    Type* type;
} VarDeclSite;

// name0 of `n, err := <!T>` = unwrapped value arm (mirrors catch/try:
// ExtractValue 1 then 0).
static void bind_error_union_value(CodeGenerator* codegen, TypeChecker* checker,
                                   const VarDeclSite* site, ValueInfo* rhs,
                                   LLVMValueRef is_error) {
    VarDeclNode* var_decl = site->node;
    Type* value_type = site->type->data.error_union.value_type;
    const char* nm0 = var_decl->names[0];
    LLVMValueRef value = codegen_error_union_get_value(codegen, rhs->llvm_value);
    LLVMTypeRef value_llvm = codegen_type_to_llvm(codegen, value_type);
    // Go semantics: name0 is the zero value when the union holds an error.
    // The error arm leaves the value slot undef (the error constructor only
    // writes the error slot), so `n, err := Atoi("bad")` must read 0 for n,
    // not poison. select(is_error, zero(T), value) — mirrors the err_ptr
    // select of name1 and the spec's preferred form for the value arm.
    value = LLVMBuildSelect(codegen->builder, is_error,
        LLVMConstNull(value_llvm), value, "val_zero_on_err");
    // Closures Task 2: is_captured is a single flag on the shared
    // VarDeclNode covering both destructured names — if EITHER n or err
    // is captured, promote both (safe over-promotion via the same
    // uniformity trick; see codegen_alloc_local_promoted).
    LLVMValueRef val_alloca = codegen_alloc_local_promoted(codegen, value_llvm, nm0, var_decl->is_captured);
    LLVMBuildStore(codegen->builder, value, val_alloca);
    ValueInfo* vi0 = value_info_new(nm0, val_alloca, value_type);
    vi0->is_lvalue = 1;
    vi0->is_initialized = 1;
    vscope_add(codegen, vi0);
    Variable* tv0 = variable_new(nm0, value_type, site->decl->pos);
    if (tv0) {
        tv0->is_initialized = 1;
        tv0->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv0);
    }
}

// The error now holds a copy of the message, so release a fresh one. A NULL
// release plan is the GOO_ARC_RELEASE=0 kill switch, which emits no release
// at all.
static void release_boxed_message(CodeGenerator* codegen, const VarDeclSite* site,
                                  LLVMValueRef arm) {
    if (!codegen->release_plan || !error_arm_is_fresh_message(site->node->values)) {
        return;
    }
    LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef rel_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), &i8pt, 1, 0);
    LLVMValueRef rel_fn = LLVMGetNamedFunction(codegen->module, "goo_release");
    if (!rel_fn) {
        rel_fn = LLVMAddFunction(codegen->module, "goo_release", rel_ty);
    }
    GOO_ASSERT(rel_fn != NULL);  // the call needs the callee
    // Field 0 is the data pointer only of the {data, length} string
    // shape that default_arm promised; anything else is a bug here.
    GOO_ASSERT(LLVMGetTypeKind(LLVMTypeOf(arm)) == LLVMStructTypeKind);
    LLVMValueRef msg_data = LLVMBuildExtractValue(codegen->builder, arm, 0, "err.msg.data");
    LLVMBuildCall2(codegen->builder, rel_ty, rel_fn, &msg_data, 1, "");
}

// Returns the i8* handle of the error arm of the union, or NULL after a
// message. Codegen is in the block that runs only for an error.
//
// Box the arm only when it is string-shaped (goo_string_t {i8*, i64}).
// That's true both when error_type == NULL (falls back to the default
// TYPE_STRING, per codegen_get_error_union_type/type_mapping.c:272-277)
// AND when error_type is explicitly the builtin TYPE_STRING — which is
// what strconv.Atoi's `!int` return actually carries (expression_checker.c
// ~1243: `type_error_union(int_t, err_t)` with err_t = builtin TYPE_STRING,
// not NULL). Checking only `== NULL` misclassifies that real case as
// "non-default" and segfaults destructure_error_msg_probe (the marker
// path replaces the boxed message, so .Error() dereferences inttoptr(1)
// as if it were a goo_error). A genuinely non-string explicit error arm
// (e.g. a custom !T error type — not constructible in current v1 syntax)
// isn't a goo_string, so codegen_error_union_get_error/goo_error_from_string
// would build invalid IR for it; keep a non-null marker instead (spec
// Task 5's promised degradation): `err != nil` still holds, .Error()
// yields "" (no message).
static LLVMValueRef box_error_arm(CodeGenerator* codegen, const VarDeclSite* site,
                                  ValueInfo* rhs) {
    Type* err_arm_type = site->type->data.error_union.error_type;
    int default_arm = (err_arm_type == NULL) || (err_arm_type->kind == TYPE_STRING);
    if (!default_arm) {
        // Explicit non-string error arm: not goo_string, can't box a message in v1.
        // Keep a non-null marker so `err != nil` holds; .Error() yields "" (no message).
        LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        return LLVMBuildIntToPtr(codegen->builder,
            LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 1, 0), i8pt, "err_marker");
    }
    LLVMValueRef arm = codegen_error_union_get_error(codegen, rhs->llvm_value);
    LLVMValueRef from_str = LLVMGetNamedFunction(codegen->module, "goo_error_from_string");
    if (!from_str) {
        codegen_error(codegen, site->decl->pos, "goo_error_from_string not found in module");
        return NULL;
    }
    LLVMValueRef fargs[] = { arm };
    LLVMValueRef boxed = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(from_str),
                                        from_str, fargs, 1, "err.boxed");
    release_boxed_message(codegen, site, arm);
    return boxed;
}

// Returns the pointer that `err` holds: null, or the boxed message when
// is_error. NULL means that a message was given.
static LLVMValueRef build_error_pointer(CodeGenerator* codegen, const VarDeclSite* site,
                                        ValueInfo* rhs, LLVMValueRef is_error) {
    LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);

    // Branch: box the union's goo_string error arm only when is_error (keeps the
    // common success path allocation-free). PHI the resulting i8* handle.
    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMBasicBlockRef box_bb   = LLVMAppendBasicBlockInContext(codegen->context, fn, "err.box");
    LLVMBasicBlockRef merge_bb = LLVMAppendBasicBlockInContext(codegen->context, fn, "err.box.merge");
    LLVMBasicBlockRef entry_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildCondBr(codegen->builder, is_error, box_bb, merge_bb);

    codegen_set_insert_point(codegen, box_bb);
    LLVMValueRef boxed = box_error_arm(codegen, site, rhs);
    if (!boxed) {
        return NULL;
    }
    LLVMBuildBr(codegen->builder, merge_bb);
    LLVMBasicBlockRef box_exit = LLVMGetInsertBlock(codegen->builder);

    // merge_bb: PHI null (success) vs boxed (error).
    codegen_set_insert_point(codegen, merge_bb);
    LLVMValueRef err_ptr = LLVMBuildPhi(codegen->builder, i8pt, "err_ptr");
    LLVMValueRef null_ptr = LLVMConstNull(i8pt);
    LLVMAddIncoming(err_ptr, &null_ptr, &entry_bb, 1);
    LLVMAddIncoming(err_ptr, &boxed, &box_exit, 1);
    return err_ptr;
}

// name1 of `n, err := <!T>` = ?error {i1 has_value, i8*}. nil ⟺ !is_error, so
// the has_value flag IS is_error, and `err != nil` (which lowers to
// has_value) is true exactly when is_error is true. Returns 0 after a message.
static int bind_error_union_error(CodeGenerator* codegen, TypeChecker* checker,
                                  const VarDeclSite* site, ValueInfo* rhs,
                                  LLVMValueRef is_error) {
    VarDeclNode* var_decl = site->node;
    const char* nm1 = var_decl->names[1];
    Type* err_type = type_checker_error_type(checker);
    LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
    LLVMValueRef err_ptr = build_error_pointer(codegen, site, rhs, is_error);
    if (!err_ptr) {
        return 0;
    }

    LLVMValueRef err_val = LLVMGetUndef(err_llvm);
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, is_error, 0, "err.has_value");
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, err_ptr, 1, "err.ptr");
    LLVMValueRef err_alloca = codegen_alloc_local_promoted(codegen, err_llvm, nm1, var_decl->is_captured);
    LLVMBuildStore(codegen->builder, err_val, err_alloca);
    ValueInfo* vi1 = value_info_new(nm1, err_alloca, err_type);
    vi1->is_lvalue = 1;
    vi1->is_initialized = 1;
    vscope_add(codegen, vi1);
    Variable* tv1 = variable_new(nm1, err_type, site->decl->pos);
    if (tv1) {
        tv1->is_initialized = 1;
        tv1->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv1);
    }
    return 1;
}

// Go-style error-union destructure `n, err := <!T>` — evaluate the !T
// once, then bind name0 to the unwrapped value arm and name1 to a `?error`
// ({i1 has_value, i8*}) that is nil exactly when the union holds no error.
// Must run before the generic struct-destructure: a !T is a 2-field
// {i1 is_error, union} aggregate, and ExtractValue'ing its raw fields would
// hand the is_error flag to name0 and the union payload to name1.
static bool check_error_union_destructure(CodeGenerator* codegen, TypeChecker* checker,
                                          const VarDeclSite* site, int* result) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        site->type->kind != TYPE_ERROR_UNION || !var_decl->values) {
        return false;
    }
    ValueInfo* rhs = codegen_generate_expression(codegen, checker, var_decl->values);
    if (!rhs) {
        codegen_error(codegen, site->decl->pos, "Failed to generate !T destructure RHS");
        *result = 0;
        return true;
    }

    // is_error flag (struct index 0) drives both the value arm and the
    // ?error nil polarity.
    LLVMValueRef is_error = codegen_error_union_is_error(codegen, rhs->llvm_value);
    bind_error_union_value(codegen, checker, site, rhs, is_error);
    *result = bind_error_union_error(codegen, checker, site, rhs, is_error);
    value_info_free(rhs);
    return true;
}
#endif

#if LLVM_AVAILABLE
// Calls goo_map_get_sv_ok for `v, ok := m[k]` and returns the {V, i1}
// aggregate of the answer. NULL means that a message was given.
static LLVMValueRef build_comma_ok_map_lookup(CodeGenerator* codegen, TypeChecker* checker,
                                              const VarDeclSite* site, ValueInfo* map_val,
                                              ValueInfo* key_val) {
    IndexExprNode* idx_expr = (IndexExprNode*)site->node->values;
    Type* key_type = idx_expr->expr->node_type->data.map.key_type;
    Type* val_type = idx_expr->expr->node_type->data.map.value_type;

    // Obtain goo_map_get_sv_ok; it is pre-declared by runtime_functions.def.
    LLVMValueRef ok_fn = LLVMGetNamedFunction(codegen->module, "goo_map_get_sv_ok");
    if (!ok_fn) {
        codegen_error(codegen, site->decl->pos, "goo_map_get_sv_ok missing from module");
        return NULL;
    }

    // Alloca output slots in the entry block (mem2reg-friendly).
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef i32t = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef out_slot   = codegen_create_entry_alloca(codegen, i64t, "commaok_out");
    LLVMValueRef found_slot = codegen_create_entry_alloca(codegen, i32t, "commaok_found");

    // Box a concrete key into an interface-typed map key BEFORE
    // slot-packing (Task 2) — no-op for every non-interface-keyed
    // map.
    if (!codegen_box_map_key_if_needed(codegen, checker, key_val, key_type, site->decl->pos)) {
        return NULL;
    }
    // Pack the key into its i64 slot (string keys: char* ptrtoint,
    // never the value-boxing path — codegen_map_key_to_slot).
    LLVMValueRef kp = codegen_map_key_to_slot(codegen, checker, key_val, key_type);

    // Call goo_map_get_sv_ok(map, key, &out, &found).
    LLVMValueRef call_args[4] = { codegen_map_handle(codegen, map_val), kp, out_slot, found_slot };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(ok_fn),
                   ok_fn, call_args, 4, "");

    // Load the raw i64 slot and convert to V (handles sign/zero-ext).
    LLVMValueRef raw_slot = LLVMBuildLoad2(codegen->builder, i64t, out_slot, "commaok_slot");
    LLVMValueRef val = codegen_map_slot_to_value(codegen, raw_slot, val_type);

    // Load found (i32) and truncate to i1 for the bool field.
    LLVMValueRef found_i32 = LLVMBuildLoad2(codegen->builder, i32t, found_slot, "commaok_fi");
    LLVMTypeRef  i1t       = LLVMInt1TypeInContext(codegen->context);
    LLVMValueRef ok_bit    = LLVMBuildTrunc(codegen->builder, found_i32, i1t, "commaok_ok");

    // Pack into {V, i1} struct; the ExtractValue of each name unpacks it.
    LLVMTypeRef val_llvm = codegen_type_to_llvm(codegen, val_type);
    LLVMTypeRef agg_fields[2] = { val_llvm, i1t };
    LLVMTypeRef agg_type = LLVMStructTypeInContext(codegen->context, agg_fields, 2, 0);
    LLVMValueRef agg = LLVMGetUndef(agg_type);
    agg = LLVMBuildInsertValue(codegen->builder, agg, val,    0, "commaok_v");
    agg = LLVMBuildInsertValue(codegen->builder, agg, ok_bit, 1, "commaok_agg");
    return agg;
}

// comma-ok map read: `v, ok := m[k]` — call goo_map_get_sv_ok to get both the
// value slot and a found flag, then pack them into a {V, i1} aggregate so the
// generic ExtractValue of each name can bind name0→V and name1→ok without any
// special per-name logic. Sets *rhs only for this form. Returns false after a
// failure.
static bool generate_comma_ok_map(CodeGenerator* codegen, TypeChecker* checker,
                                  const VarDeclSite* site, ValueInfo** rhs) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        var_decl->values->type != AST_INDEX_EXPR) {
        return true;
    }
    IndexExprNode* idx_expr = (IndexExprNode*)var_decl->values;
    if (!idx_expr->expr || !idx_expr->expr->node_type ||
        idx_expr->expr->node_type->kind != TYPE_MAP) {
        return true;
    }

    // Evaluate the map pointer and the key expression, after their calls.
    const struct HeldValue* outer = codegen->held;
    if (!codegen_hold_operands(codegen, checker, var_decl->values)) {
        return false;
    }
    ValueInfo* map_val = codegen_generate_expression(codegen, checker, idx_expr->expr);
    ValueInfo* key_val = codegen_generate_expression(codegen, checker, idx_expr->index);
    codegen_drop_held(codegen, outer);
    if (!map_val || !key_val) {
        codegen_error(codegen, site->decl->pos, "Failed to evaluate comma-ok map operands");
        value_info_free(map_val);
        value_info_free(key_val);
        return false;
    }

    LLVMValueRef agg = build_comma_ok_map_lookup(codegen, checker, site, map_val, key_val);
    value_info_free(map_val);
    value_info_free(key_val);
    if (!agg) {
        return false;
    }
    *rhs = value_info_new(NULL, agg, site->type);
    return true;
}

// Returns the interface value that `x.(T)` reads, or NULL after a message.
static LLVMValueRef load_assert_operand(CodeGenerator* codegen, TypeChecker* checker,
                                        const VarDeclSite* site, const Type* iface_type) {
    TypeAssertNode* ta = (TypeAssertNode*)site->node->values;
    ValueInfo* iv = codegen_generate_expression(codegen, checker, ta->expr);
    if (!iv) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to evaluate comma-ok type assertion operand");
        return NULL;
    }
    LLVMValueRef iface_val = iv->llvm_value;
    if (iv->is_lvalue) {
        LLVMTypeRef ity = codegen_type_to_llvm(codegen, iface_type);
        if (ity) {
            iface_val = LLVMBuildLoad2(codegen->builder, ity, iface_val, "ta.operand");
        }
    }
    value_info_free(iv);
    return iface_val;
}

// The operand and the target of one comma-ok type assertion. match is the i1
// that the builder of the value sets.
typedef struct {
    LLVMValueRef operand;
    Type* iface_type;
    Type* target;
    LLVMTypeRef target_llvm;
    LLVMValueRef match;
} CommaOkAssert;

// Interface-target RTTI, Task 2: `v, ok := x.(I)` where I is
// an interface reuses codegen_interface_target_match — its
// `built` output is ALREADY the zero target-interface value
// on a miss (the primitive's own nil-guard + per-candidate
// select phi, interface_codegen.c), so {v, ok} is just
// {built, match} directly. No ta.load/ta.done block dance
// (the unbox+zero-phi shape is for a CONCRETE target
// only — unboxing a concrete value out of `data` makes no
// sense when the target itself is an interface).
// Returns v, or NULL after a message.
static LLVMValueRef build_interface_assert(CodeGenerator* codegen, const VarDeclSite* site,
                                           CommaOkAssert* assert_op) {
    LLVMValueRef built = NULL;
    assert_op->match = codegen_interface_target_match(codegen, assert_op->operand,
                                                      assert_op->target, &built);
    if (!assert_op->match || !built) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to build comma-ok interface-target assertion");
        return NULL;
    }
    return built;
}

// The concrete target: branch/phi between the unboxed value (match) and T's
// zero value (miss — no panic, unlike single-return), mirroring
// codegen_map_slot_to_value's zero-guard shape (codegen.c ~574-601).
// Returns v, or NULL after a message.
static LLVMValueRef build_concrete_assert(CodeGenerator* codegen, TypeChecker* checker,
                                          const VarDeclSite* site, CommaOkAssert* assert_op) {
    LLVMValueRef ta_data = NULL;
    assert_op->match = codegen_interface_assert_match(codegen, checker, assert_op->operand,
                                                      assert_op->iface_type, assert_op->target,
                                                      &ta_data, site->decl->pos);
    if (!assert_op->match) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to build comma-ok type assertion compare");
        return NULL;
    }

    // Branch/phi: on miss go straight to ta_done (V = zero,
    // no unbox attempted); on match, unbox in ta_load, then
    // join.
    LLVMBasicBlockRef ta_entry_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef ta_fn = LLVMGetBasicBlockParent(ta_entry_bb);
    LLVMBasicBlockRef ta_load_bb = LLVMAppendBasicBlockInContext(codegen->context, ta_fn, "ta.load");
    LLVMBasicBlockRef ta_done_bb = LLVMAppendBasicBlockInContext(codegen->context, ta_fn, "ta.done");
    LLVMBuildCondBr(codegen->builder, assert_op->match, ta_load_bb, ta_done_bb);

    codegen_set_insert_point(codegen, ta_load_bb);
    LLVMValueRef ta_loaded = codegen_interface_assert_unbox(codegen, assert_op->target, ta_data);
    if (!ta_loaded) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to unbox comma-ok type assertion value");
        return NULL;
    }
    LLVMBuildBr(codegen->builder, ta_done_bb);
    LLVMBasicBlockRef ta_load_exit_bb = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, ta_done_bb);
    LLVMValueRef ta_phi = LLVMBuildPhi(codegen->builder, assert_op->target_llvm, "ta.v");
    LLVMValueRef ta_zero = LLVMConstNull(assert_op->target_llvm);
    LLVMValueRef ta_inc_vals[2] = { ta_zero, ta_loaded };
    LLVMBasicBlockRef ta_inc_bbs[2] = { ta_entry_bb, ta_load_exit_bb };
    LLVMAddIncoming(ta_phi, ta_inc_vals, ta_inc_bbs, 2);
    return ta_phi;
}

// comma-ok type assertion: `v, ok := x.(T)` — sibling of the
// comma-ok map read (Task 2 of type assertions). Compute the
// vtable-pointer match via codegen_interface_assert_match (shared
// with the single-return arm in expression_codegen.c and Task 3's
// type switch). Pack {v, ok} into the same {V, i1} aggregate
// the generic ExtractValue of each name binds name0→v, name1→ok.
// Sets *rhs only for this form. Returns false after a failure.
static bool generate_comma_ok_assert(CodeGenerator* codegen, TypeChecker* checker,
                                     const VarDeclSite* site, ValueInfo** rhs) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        var_decl->values->type != AST_TYPE_ASSERT) {
        return true;
    }
    TypeAssertNode* ta = (TypeAssertNode*)var_decl->values;
    CommaOkAssert assert_op = { NULL, ta->expr->node_type, NULL, NULL, NULL };
    assert_op.target = codegen_instance_type(codegen, var_decl->values->node_type);
    if (!assert_op.iface_type || !assert_op.target) {
        return true;
    }
    assert_op.operand = load_assert_operand(codegen, checker, site, assert_op.iface_type);
    if (!assert_op.operand) {
        return false;
    }

    assert_op.target_llvm = codegen_type_to_llvm(codegen, assert_op.target);
    if (!assert_op.target_llvm) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to lower comma-ok type assertion target type");
        return false;
    }

    LLVMValueRef ta_v = assert_op.target->kind == TYPE_INTERFACE
        ? build_interface_assert(codegen, site, &assert_op)
        : build_concrete_assert(codegen, checker, site, &assert_op);
    if (!ta_v) {
        return false;
    }

    LLVMTypeRef ta_i1t = LLVMInt1TypeInContext(codegen->context);
    LLVMTypeRef ta_agg_fields[2] = { assert_op.target_llvm, ta_i1t };
    LLVMTypeRef ta_agg_type = LLVMStructTypeInContext(codegen->context, ta_agg_fields, 2, 0);
    LLVMValueRef ta_agg = LLVMGetUndef(ta_agg_type);
    ta_agg = LLVMBuildInsertValue(codegen->builder, ta_agg, ta_v, 0, "ta_commaok_v");
    ta_agg = LLVMBuildInsertValue(codegen->builder, ta_agg, assert_op.match, 1, "ta_commaok_agg");

    *rhs = value_info_new(NULL, ta_agg, site->type);
    return true;
}

// Task #9: auto-load an lvalue channel operand — a struct-field
// or index selector (`v, ok := <-b.ch`) returns the channel's
// storage ADDRESS, not the pointer value goo_chan_recv expects.
// Same guard as codegen_generate_channel_recv/send
// (lowlevel_codegen.c) and the close() builtin (call_codegen.c).
static void load_receive_channel(CodeGenerator* codegen, ValueInfo* channel_val) {
    if (!channel_val->is_lvalue || !channel_val->goo_type) {
        return;
    }
    LLVMTypeRef ct = codegen_type_to_llvm(codegen, channel_val->goo_type);
    if (ct) {
        channel_val->llvm_value = LLVMBuildLoad2(codegen->builder, ct,
                                                 channel_val->llvm_value, "commaok_chan_load");
        channel_val->is_lvalue = 0;
    }
}

// Emits the one and only goo_chan_recv call of the statement. Returns the
// received value and sets *status.
static LLVMValueRef build_receive_call(CodeGenerator* codegen, ValueInfo* channel_val,
                                       LLVMTypeRef element_type, LLVMValueRef* status) {
    LLVMValueRef result_alloca = codegen_create_entry_alloca(codegen, element_type, "recv_result");
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef result_ptr = LLVMBuildBitCast(codegen->builder, result_alloca, void_ptr_type, "result_as_void_ptr");

    LLVMTypeRef param_types_recv[] = { void_ptr_type, void_ptr_type };
    LLVMTypeRef recv_func_type = LLVMFunctionType(LLVMInt32TypeInContext(codegen->context), param_types_recv, 2, 0);
    LLVMValueRef recv_func = LLVMGetNamedFunction(codegen->module, "goo_chan_recv");
    if (!recv_func) {
        recv_func = LLVMAddFunction(codegen->module, "goo_chan_recv", recv_func_type);
    }

    LLVMValueRef recv_args[] = { channel_val->llvm_value, result_ptr };
    *status = LLVMBuildCall2(codegen->builder, recv_func_type, recv_func,
                             recv_args, 2, "commaok_recv_status");
    return LLVMBuildLoad2(codegen->builder, element_type, result_alloca, "commaok_received_value");
}

// comma-ok channel receive: `v, ok := <-ch` (Task 5) — sibling of the
// comma-ok map and type-assert forms. Calls goo_chan_recv EXACTLY
// ONCE (the pre-fix behavior fell through to the generic single-LHS
// loop, which evaluates var_decl->values once per name — for
// name_count==2 that is TWICE — so the second call blocked on the
// now-drained channel and the runtime aborted with a spurious
// deadlock). Its i32 status return feeds `ok` (truncated to i1) and
// its void* out-param feeds `v`, packed into the same {V, i1}
// aggregate the generic ExtractValue of each name unpacks.
//
// Deliberately NOT routed through codegen_generate_channel_recv
// (lowlevel_codegen.c) — that helper discards the status and is the
// single-value receive's only caller (expression_codegen.c); reusing
// it here would need either a second call (the bug) or an ABI change
// that risks perturbing the single-value receive's IR, which must
// stay byte-identical (FROZEN, Task 5 brief). Duplicating the small
// alloca/call/load sequence at this destructuring site keeps that
// path untouched — the same trade-off the map/type-assert forms
// already made. Sets *rhs only for this form. Returns false after a failure.
static bool generate_comma_ok_receive(CodeGenerator* codegen, TypeChecker* checker,
                                      const VarDeclSite* site, ValueInfo** rhs) {
    VarDeclNode* var_decl = site->node;
    if (var_decl->name_count != 2 || !var_decl->is_short_decl ||
        var_decl->values->type != AST_UNARY_EXPR ||
        ((UnaryExprNode*)var_decl->values)->operator != TOKEN_ARROW) {
        return true;
    }
    UnaryExprNode* unary = (UnaryExprNode*)var_decl->values;

    ValueInfo* channel_val = codegen_generate_expression(codegen, checker, unary->operand);
    if (!channel_val) {
        codegen_error(codegen, site->decl->pos, "Failed to evaluate comma-ok channel receive operand");
        return false;
    }
    load_receive_channel(codegen, channel_val);

    Type* chan_goo = channel_val->goo_type;
    Type* elem_goo = (chan_goo && chan_goo->kind == TYPE_CHANNEL)
                     ? chan_goo->data.channel.element_type : NULL;
    LLVMTypeRef element_type = elem_goo
        ? codegen_type_to_llvm(codegen, elem_goo)
        : LLVMInt32TypeInContext(codegen->context);  // fallback, mirrors codegen_generate_channel_recv

    LLVMValueRef status = NULL;
    LLVMValueRef received_value = build_receive_call(codegen, channel_val, element_type, &status);
    value_info_free(channel_val);

    // goo_chan_recv returns 1 on success, 0 on failure (runtime.c:
    // closed channel with no data parked). No `close()` builtin
    // reaches user code in v1 yet, so on every currently-reachable
    // path this receive either delivers a value (status=1, ok=true)
    // or blocks forever — status=0/ok=false is wired correctly for
    // when close() ships but is not exercised by any v1 program.
    LLVMTypeRef i1t = LLVMInt1TypeInContext(codegen->context);
    LLVMValueRef ok_bit = LLVMBuildTrunc(codegen->builder, status, i1t, "commaok_recv_ok");

    LLVMTypeRef agg_fields[2] = { element_type, i1t };
    LLVMTypeRef agg_type = LLVMStructTypeInContext(codegen->context, agg_fields, 2, 0);
    LLVMValueRef agg = LLVMGetUndef(agg_type);
    agg = LLVMBuildInsertValue(codegen->builder, agg, received_value, 0, "commaok_recv_v");
    agg = LLVMBuildInsertValue(codegen->builder, agg, ok_bit,         1, "commaok_recv_agg");

    *rhs = value_info_new(NULL, agg, site->type);
    return true;
}

// Returns the struct value on the right side of `a, b := x`, or NULL after a
// message.
static ValueInfo* generate_struct_source(CodeGenerator* codegen, TypeChecker* checker,
                                         const VarDeclSite* site) {
    ValueInfo* rhs = NULL;
    if (!generate_comma_ok_map(codegen, checker, site, &rhs)) {
        return NULL;
    }
    if (!generate_comma_ok_assert(codegen, checker, site, &rhs)) {
        return NULL;
    }
    if (!generate_comma_ok_receive(codegen, checker, site, &rhs)) {
        return NULL;
    }
    // No comma-ok form: generic struct-return destructure (e.g. `a, b := f()`).
    if (!rhs) {
        rhs = codegen_generate_expression(codegen, checker, site->node->values);
    }
    if (!rhs) {
        codegen_error(codegen, site->decl->pos, "Failed to generate multi-LHS RHS");
    }
    return rhs;
}

// Binds name i of a struct destructure to field i of the value.
static void bind_struct_field(CodeGenerator* codegen, TypeChecker* checker,
                              const VarDeclSite* site, ValueInfo* rhs, size_t i) {
    VarDeclNode* var_decl = site->node;
    const char* nm = var_decl->names[i];
    Type* field_type = site->type->data.struct_type.fields[i].type;
    LLVMTypeRef field_llvm = codegen_type_to_llvm(codegen, field_type);
    LLVMValueRef field_val = LLVMBuildExtractValue(codegen->builder, rhs->llvm_value, (unsigned)i, nm);
    // Closures Task 2: see the error-union destructure —
    // one is_captured flag covers every destructured name.
    LLVMValueRef field_alloca = codegen_alloc_local_promoted(codegen, field_llvm, nm, var_decl->is_captured);
    LLVMBuildStore(codegen->builder, field_val, field_alloca);
    ValueInfo* vi = value_info_new(nm, field_alloca, field_type);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add(codegen, vi);
    Variable* tv = variable_new(nm, field_type, site->decl->pos);
    if (tv) {
        tv->is_initialized = 1;
        tv->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv);
    }
}

// Multi-LHS short var decl `a, b := f()` — evaluate RHS once,
// destructure via ExtractValue. Per-name types come from the
// struct's fields.
static bool check_struct_destructure(CodeGenerator* codegen, TypeChecker* checker,
                                     const VarDeclSite* site, int* result) {
    const VarDeclNode* var_decl = site->node;
    if (var_decl->name_count <= 1 || site->type->kind != TYPE_STRUCT ||
        !var_decl->values || site->type->data.struct_type.field_count < var_decl->name_count) {
        return false;
    }
    ValueInfo* rhs = generate_struct_source(codegen, checker, site);
    if (!rhs) {
        *result = 0;
        return true;
    }
    for (size_t i = 0; i < var_decl->name_count; i++) {
        bind_struct_field(codegen, checker, site, rhs, i);
    }
    value_info_free(rhs);
    *result = 1;
    return true;
}
#endif

#if LLVM_AVAILABLE
// The storage of one name of a declaration: its LLVM type and its alloca, or
// its global for a package variable.
typedef struct {
    const char* name;
    LLVMTypeRef llvm_type;
    LLVMValueRef slot;
} VarStorage;

// Zero-initialize on alloca so `var p Point`
// (no explicit initializer) behaves like Go's zero value
// semantics. Without this, struct fields read as garbage
// from the stack.
static void store_local_zero(CodeGenerator* codegen, Type* var_type,
                             LLVMTypeRef llvm_type, LLVMValueRef slot) {
    if (!var_type || var_type->kind != TYPE_NULLABLE) {
        codegen_build_store(codegen, LLVMConstNull(llvm_type), slot);
        return;
    }
    // For a `?T` local with no initializer, the Go-style zero value
    // must be nil ({has_value=0, zero}). That is all zero bits, the
    // same as LLVMConstNull, but route to the shared null-nullable
    // builder so the encoding stays in one place. Falls back to
    // ConstNull if it cannot be built (defensive; should not
    // happen for valid ?T).
    LLVMValueRef null_init = codegen_create_nullable_null(
        codegen, llvm_type, var_type->data.nullable.base_type);
    if (null_init) {
        LLVMBuildStore(codegen->builder, null_init, slot);
    } else {
        LLVMBuildStore(codegen->builder, LLVMConstNull(llvm_type), slot);
    }
}

// Returns the alloca of a local variable, with its zero value when the
// declaration has no initializer.
static LLVMValueRef create_local_var(CodeGenerator* codegen, const VarDeclSite* site,
                                     LLVMTypeRef llvm_type, const char* var_name) {
    // Closures Task 2: promote to the heap if a nested func literal
    // captures this declaration (checker-stamped is_captured) — its
    // slot must outlive this frame.
    LLVMValueRef slot = codegen_alloc_local_promoted(codegen, llvm_type, var_name,
                                                     site->node->is_captured);
    if (slot && !site->node->values) {
        store_local_zero(codegen, site->type, llvm_type, slot);
    }
    return slot;
}

// Returns the global of a package variable, with its zero initializer.
static LLVMValueRef create_global_var(CodeGenerator* codegen, TypeChecker* checker,
                                      const VarDeclSite* site, LLVMTypeRef llvm_type,
                                      const char* var_name) {
    // The symbol of a package variable is its name, and C can read it (--target).
    // A constant that LLVM named first ("str") gives way.
    LLVMValueRef holder = LLVMGetNamedGlobal(codegen->module, var_name);
    if (holder && (LLVMGetLinkage(holder) != LLVMExternalLinkage)) {
        LLVMSetValueName2(holder, "", 0);
    }
    // The variables of an imported package get its prefix, as its functions do.
    // Two packages can have the same name, and C must read the one of main.
    char* symbol = codegen_symbol_name(codegen, checker, var_name);
    LLVMValueRef global = LLVMAddGlobal(codegen->module, llvm_type, symbol ? symbol : var_name);
    free(symbol);
    Type* var_type = site->type;
    if (!var_type || var_type->kind != TYPE_NULLABLE) {
        LLVMSetInitializer(global, LLVMConstNull(llvm_type));
        return global;
    }
    // Same nil-default rule as locals, but globals need a *constant*
    // initializer, so build {has_value=0, zero_of_base} directly.
    Type* base_type = var_type->data.nullable.base_type;
    LLVMTypeRef base_llvm = base_type ? codegen_type_to_llvm(codegen, base_type) : NULL;
    LLVMValueRef fields[2];
    fields[0] = codegen_nullable_flag_const(codegen, 1);
    fields[1] = base_llvm ? LLVMConstNull(base_llvm)
                          : LLVMConstNull(LLVMInt32TypeInContext(codegen->context));
    LLVMSetInitializer(global,
                       LLVMConstStructInContext(codegen->context, fields, 2, 0));
    return global;
}

// Queues a module-scope initializer for goo.global_init. Returns 0 after a
// message.
static int queue_global_initializer(CodeGenerator* codegen, const TypeChecker* checker,
                                    const VarDeclSite* site, const VarStorage* storage) {
    if (checker->current_package) {
        // Defensive boundary (see global_init_should_defer's
        // header comment): deferral only works for a SINGLE
        // program-wide goo.global_init, populated exclusively
        // during main's codegen_generate_program pass. No
        // current goostd package needs this (every package-
        // level var is a constant composite literal, which is
        // not deferred), but a future one might — fail
        // cleanly here instead of silently colliding with (or
        // reprocessing stale entries alongside) another
        // package's goo.global_init.
        codegen_error(codegen, site->decl->pos,
            "Package-level variable '%s' in an imported package requires a "
            "constant initializer (non-constant globals are supported in the "
            "main package only; per-package init is not yet implemented)",
            storage->name);
        return 0;
    }
    if (codegen->freestanding) {
        // Nothing would call goo.global_init, and the variable would
        // stay zero with no message.
        codegen_error(codegen, site->decl->pos,
            "the initialiser of '%s' needs code at start, and a freestanding "
            "object has no start code", storage->name);
        return 0;
    }
    if (!codegen_defer_global_init(codegen, storage->slot, site->node->values,
                                   site->type, site->decl->pos)) {
        codegen_error(codegen, site->decl->pos,
            "Failed to queue deferred initializer for global '%s'", storage->name);
        return 0;
    }
    return 1;
}

// Returns the value of the initializer, or NULL.
//
// `var b ?T = nil` — intercept here so codegen_generate_null_literal
// receives the declared ?T type and emits {has_value=0, zero_value}.
// Without this intercept the generic nil fallback (a void* null pointer)
// lands in the auto-wrap of the local pipeline and causes an LLVM type
// mismatch.
// P2.2 option A: same intercept, widened to a bare (non-?T)
// pointer/slice/map/channel/function declared type — e.g.
// `var p *Node = nil` — for the same reason (a slice/func's
// aggregate representation mismatches the untyped fallback).
static ValueInfo* generate_initial_value(CodeGenerator* codegen, TypeChecker* checker,
                                         const VarDeclSite* site) {
    Type* var_type = site->type;
    ASTNode* values = site->node->values;
    if (var_type &&
        (var_type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(var_type)) &&
        values->type == AST_LITERAL &&
        ((LiteralNode*)values)->literal_type == TOKEN_NIL) {
        return codegen_generate_null_literal(codegen, checker, var_type);
    }
    return codegen_generate_expression(codegen, checker, values);
}

// Fix round 6 (M-r5b): instance-time enforcement of the
// array-length compatibility the checker DEFERRED for a
// comptime-length array initializer (`var b [4]int = a` —
// is_comptime_length_deferred). Both types
// here are instance-real; a genuine mismatch is a clean,
// instance-named compile failure instead of an invalid-IR
// store. Mirrors the assignment arm (expression_codegen.c)
// and the call-argument arm (call_codegen.c) exactly.
// Returns false after a message.
static bool comptime_array_lengths_agree(CodeGenerator* codegen, const VarDeclSite* site,
                                         const ValueInfo* init_value) {
    const Type* var_type = site->type;
    const Type* init_type = init_value->goo_type;
    if (!var_type || !init_type ||
        var_type->kind != TYPE_ARRAY || init_type->kind != TYPE_ARRAY ||
        (!var_type->data.array.comptime_length && !init_type->data.array.comptime_length) ||
        var_type->data.array.length == init_type->data.array.length) {
        return true;
    }
    codegen_error(codegen, site->decl->pos,
        "cannot initialize [%zu]-length array from [%zu]-length array in comptime instance '%s'",
        var_type->data.array.length,
        init_type->data.array.length,
        codegen->symbol_override ? codegen->symbol_override : "?");
    return false;
}

// Stores the initial value in a local, or makes it the initializer of a
// global. Returns 0 after a message.
static int store_initial_value(CodeGenerator* codegen, const VarDeclSite* site,
                               const VarStorage* storage, const ValueInfo* init_value) {
    if (codegen->current_function) {
        codegen_build_store(codegen, init_value->llvm_value, storage->slot);
        return 1;
    }
    if (!LLVMIsConstant(init_value->llvm_value)) {
        codegen_error(codegen, site->decl->pos,
                      "Global variable '%s' requires constant initializer", storage->name);
        return 0;
    }
    LLVMSetInitializer(storage->slot, init_value->llvm_value);
    return 1;
}

// Emits the initializer of one name now, or queues it for goo.global_init.
// Returns 0 after a message.
static int generate_var_initializer(CodeGenerator* codegen, TypeChecker* checker,
                                    const VarDeclSite* site, const VarStorage* storage) {
    // Task 2 / var-init cluster: a module-scope initializer that
    // global_init_should_defer flags (anything but a bare
    // literal/nil or an all-constant composite, plus any non-nil
    // nullable init) cannot be safely generated now — see that
    // function's header comment for the SIGSEGV root cause. Queue
    // it and let codegen_generate_global_init_function evaluate it
    // later, with a real positioned builder, in a synthesized
    // goo.global_init() called before user main. The order in
    // which the type checker finished the declarations becomes the
    // evaluation order, so `var p = q` before `var q = f()` runs q
    // first, as Go does. Deviation from Go: a dependency through a
    // function BODY is not seen (examples/decl_order_probe.goo).
    if (!codegen->current_function &&
        global_init_should_defer(codegen, site->node->values, site->type)) {
        return queue_global_initializer(codegen, checker, site, storage);
    }

    ValueInfo* init_value = generate_initial_value(codegen, checker, site);
    if (!init_value) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to generate initializer for variable '%s'", storage->name);
        return 0;
    }
    if (!comptime_array_lengths_agree(codegen, site, init_value)) {
        value_info_free(init_value);
        return 0;
    }
    // Shared local-scope pipeline (lvalue auto-load, nullable
    // auto-wrap, interface box, width-coerce) — see
    // codegen_apply_local_init_pipeline. On failure it has already
    // freed init_value.
    if (!codegen_apply_local_init_pipeline(codegen, checker, site->type, storage->llvm_type,
                                           init_value, site->decl->pos)) {
        return 0;
    }
    int stored = store_initial_value(codegen, site, storage, init_value);
    value_info_free(init_value);
    return stored;
}

// Adds the name to the scope of codegen and to the scope of the type checker.
// Returns 0 after a message.
static int declare_var_name(CodeGenerator* codegen, TypeChecker* checker,
                            const VarDeclSite* site, const VarStorage* storage) {
    VarDeclNode* var_decl = site->node;
    ValueInfo* value_info = value_info_new(storage->name, storage->slot, site->type);
    if (!value_info) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to create value info for variable '%s'", storage->name);
        return 0;
    }

    value_info->is_lvalue = 1;
    // Mirror the type-checker rule: a var with an explicit declared
    // type is zero-initialized at codegen alloca time, so it counts
    // as initialized even without an explicit `= …` initializer.
    value_info->is_initialized = (var_decl->values != NULL) || (var_decl->type != NULL);

    if (!vscope_add(codegen, value_info)) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to add variable '%s' to symbol table", storage->name);
        value_info_free(value_info);
        return 0;
    }

    // Mirror to the type-checker scope so later expressions inside
    // the function body that re-invoke type_check_* (e.g. via
    // codegen_generate_binary_expr → type_check_binary_expr) can
    // resolve this identifier. See function_codegen.c::function_decl
    // for the broader story on why codegen and type-checker scopes
    // need to stay in sync.
    Variable* tv = variable_new(storage->name, site->type, site->decl->pos);
    if (tv) {
        tv->is_initialized = value_info->is_initialized;
        tv->decl_node = (struct ASTNode*)var_decl;  // Closures Task 2
        scope_add_variable(checker->current_scope, tv);
    }
    return 1;
}

// Emits one name of a normal declaration: its storage, its initial value and
// its entries in the scopes. Returns 0 after a message.
static int generate_named_var(CodeGenerator* codegen, TypeChecker* checker,
                              const VarDeclSite* site, const char* var_name) {
    VarStorage storage = { var_name, codegen_type_to_llvm(codegen, site->type), NULL };
    if (!storage.llvm_type) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to convert type for variable '%s'", var_name);
        return 0;
    }
    storage.slot = codegen->current_function
        ? create_local_var(codegen, site, storage.llvm_type, var_name)
        : create_global_var(codegen, checker, site, storage.llvm_type, var_name);
    if (!storage.slot) {
        codegen_error(codegen, site->decl->pos,
                      "Failed to create storage for variable '%s'", var_name);
        return 0;
    }
    if (site->node->values && !generate_var_initializer(codegen, checker, site, &storage)) {
        return 0;
    }
    return declare_var_name(codegen, checker, site, &storage);
}
#endif

int codegen_generate_var_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, decl->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !decl || decl->type != AST_VAR_DECL) return 0;
    
    VarDeclNode* var_decl = (VarDeclNode*)decl;

    // Get type from AST node (set during type checking)
    Type* var_type = decl->node_type;
    if (!var_type) {
        codegen_error(codegen, decl->pos, "Variable declaration has no type information");
        return 0;
    }

    var_type = comptime_instance_var_type(codegen, checker, decl, var_type);
    if (!var_type) {
        return 0;
    }

    VarDeclSite site = { decl, var_decl, var_type };
    int result = 0;
    if (check_error_union_destructure(codegen, checker, &site, &result)) {
        return result;
    }

    if (check_struct_destructure(codegen, checker, &site, &result)) {
        return result;
    }

    for (size_t i = 0; i < var_decl->name_count; i++) {
        if (!generate_named_var(codegen, checker, &site, var_decl->names[i])) {
            return 0;
        }
    }

    return 1;
#endif
}

// Task 2 / var-init cluster: fill in goo.global_init()'s body from the
// deferred global-initializer list (see global_init_should_defer /
// codegen_defer_global_init). No-op if codegen_program_needs_global_init
// found nothing to defer — the prototype was never pre-created by
// codegen_generate_program, so LLVMGetNamedFunction finds nothing and there
// is nothing to fill in. Each deferred entry runs the SAME local-scope
// pipeline an ordinary function-body var-decl uses
// (codegen_apply_local_init_pipeline), just against a fresh entry generated
// here instead of one inlined in codegen_generate_var_decl. Entries run in
// the order they were deferred, which is the order in which the type checker
// finished the declarations: a var comes after each var its initializer
// names. A dependency through a function body is not seen, where Go would
// order by it (examples/decl_order_probe.goo's header).
int codegen_generate_global_init_function(CodeGenerator* codegen, TypeChecker* checker) {
#if !LLVM_AVAILABLE
    (void)checker;
    return codegen ? 1 : 0;
#else
    if (!codegen || !checker) return 0;

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo.global_init");
    if (!fn) {
        // Nothing was deferred, so no prototype exists and there is nothing
        // to fill in: codegen_defer_global_init creates the prototype with
        // the first entry. Assert that anyway (Task 2b m6): silently
        // returning with pending entries would DROP initializers.
        if (codegen->deferred_global_init_count > 0) {
            codegen_error(codegen, codegen->deferred_global_inits[0].pos,
                "Internal error: %zu deferred global initializer(s) with no "
                "goo.global_init prototype",
                codegen->deferred_global_init_count);
            return 0;
        }
        return 1;
    }

    // Double-fill guard (Task 2b m6): a body means a previous pass already
    // filled this function. With nothing newly deferred that's a benign
    // repeat call; with pending entries, appending a second entry block (or
    // silently returning) would miscompile — refuse loudly instead.
    if (LLVMCountBasicBlocks(fn) != 0) {
        if (codegen->deferred_global_init_count == 0) return 1;
        codegen_error(codegen, codegen->deferred_global_inits[0].pos,
            "Internal error: goo.global_init already has a body; refusing to "
            "drop %zu newly deferred global initializer(s)",
            codegen->deferred_global_init_count);
        return 0;
    }

    FunctionInfo* func_info = function_info_new("goo.global_init", fn, NULL);
    if (!func_info) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "Failed to create function info for goo.global_init");
        return 0;
    }
    func_info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, fn, "entry");

    // Save the ambient codegen state so this synthesis — which runs after
    // every ordinary declaration has already been generated — leaves it
    // exactly as it found it. Defensive: codegen_generate_program calls
    // this last today, but preserving the invariant costs nothing and
    // avoids surprises for any future caller.
    LLVMValueRef saved_function = codegen->current_function;
    FunctionInfo* saved_function_info = codegen->current_function_info;
    LLVMBasicBlockRef saved_block = LLVMGetInsertBlock(codegen->builder);

    codegen_enter_function(codegen, func_info);
    codegen_set_insert_point(codegen, func_info->entry_block);

    int ok = 1;
    for (size_t i = 0; i < codegen->deferred_global_init_count; i++) {
        DeferredGlobalInit* d = &codegen->deferred_global_inits[i];
        Type* var_type = d->declared_type;
        LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, var_type);
        if (!llvm_type) {
            codegen_error(codegen, d->pos, "Failed to convert type for deferred global initializer");
            ok = 0;
            break;
        }

        ValueInfo* init_value;
        if (var_type &&
            (var_type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(var_type)) &&
            d->expr->type == AST_LITERAL &&
            ((LiteralNode*)d->expr)->literal_type == TOKEN_NIL) {
            init_value = codegen_generate_null_literal(codegen, checker, var_type);
        } else {
            init_value = codegen_generate_expression(codegen, checker, d->expr);
        }
        if (!init_value) {
            codegen_error(codegen, d->pos, "Failed to generate deferred global initializer");
            ok = 0;
            break;
        }

        if (!codegen_apply_local_init_pipeline(codegen, checker, var_type, llvm_type, init_value, d->pos)) {
            ok = 0;
            break;
        }

        LLVMBuildStore(codegen->builder, init_value->llvm_value, d->global);

        // Nothing marks the value as "never free". Ownership is a proof about
        // the local that a release belongs to (returns_fresh.c), and a value
        // that comes from a package variable never has that proof. A mark is
        // also not possible here: the value can be a view with no header.
        value_info_free(init_value);
    }

    if (ok) {
        LLVMBuildRetVoid(codegen->builder);
        // Consume the queue (Task 2b m6): the entries are now compiled into
        // the body, so a hypothetical later pass must see an empty list —
        // paired with the double-fill guard above, re-processing (or
        // silently dropping) them becomes impossible.
        codegen->deferred_global_init_count = 0;
    }

    codegen_exit_function(codegen);

    // Restore ambient state.
    codegen->current_function = saved_function;
    codegen->current_function_info = saved_function_info;
    if (saved_block) LLVMPositionBuilderAtEnd(codegen->builder, saved_block);

    function_info_free(func_info);
    return ok;
#endif
}

#if LLVM_AVAILABLE
// The checker Variable of the const that is declared HERE, or NULL.
//
// At package level that is the Variable the type checker made, found through
// the scope chain. In a function body the checker's own scopes are gone by
// codegen time, and codegen registers each local const again in the scope it
// pushed for the enclosing block. There only that scope counts: a lookup
// through the chain finds a package const (or a const of an outer block) of
// the same name, and the local then took its type, and a later
// `const m = N * 2` folded the outer value.
static Variable* const_decl_own_variable(const CodeGenerator* codegen, TypeChecker* checker,
                                         const char* name) {
    if (!codegen->current_function) {
        return type_checker_lookup_variable(checker, name);
    }
    GOO_ASSERT(checker->current_scope != NULL);
    for (Variable* v = checker->current_scope->variables; v != NULL; v = v->next) {
        if (strcmp(v->name, name) == 0) {
            return v;
        }
    }
    return NULL;
}

// The value of a constant, or NULL after an error.
static ValueInfo* constant_value(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl) {
    ValueInfo* value = codegen_generate_expression(codegen, checker, decl->values);
    if (!value) {
        codegen_error(codegen, decl->base.pos, "Failed to generate constant value");
        return NULL;
    }
    // The address of a package variable is a constant for LLVM, but the value at
    // the address is not.
    if (!value->is_lvalue && LLVMIsConstant(value->llvm_value)) {
        return value;
    }
    if (decl->comptime_refusal) {
        codegen_error(codegen, decl->comptime_refusal_pos, "Constant '%s' has no compile-time value: %s",
                      decl->names[0], decl->comptime_refusal);
    } else {
        codegen_error(codegen, decl->base.pos, "Constant value must be compile-time constant");
    }
    value_info_free(value);
    return NULL;
}

// A value that is not constant needs instructions, and LLVM crashes on an instruction
// with no block. So a temporary function holds them until the check refuses the value.
static ValueInfo* package_constant_value(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl) {
    LLVMTypeRef type = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), NULL, 0, 0);
    LLVMValueRef holder = LLVMAddFunction(codegen->module, "goo.constant_value", type);
    FunctionInfo* info = function_info_new("goo.constant_value", holder, NULL);
    info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, holder, "entry");
    codegen_enter_function(codegen, info);
    LLVMPositionBuilderAtEnd(codegen->builder, info->entry_block);
    codegen->in_package_constant = true;
    ValueInfo* value = constant_value(codegen, checker, decl);
    codegen->in_package_constant = false;
    LLVMClearInsertionPosition(codegen->builder);
    codegen_exit_function(codegen);
    function_info_free(info);
    LLVMDeleteFunction(holder);
    return value;
}

static LLVMValueRef add_constant_global(CodeGenerator* codegen, TypeChecker* checker, LLVMTypeRef type,
                                        const char* name, LLVMValueRef value) {
    char* symbol = codegen_symbol_name(codegen, checker, name);
    LLVMValueRef global = LLVMAddGlobal(codegen->module, type, symbol ? symbol : name);
    free(symbol);
    LLVMSetInitializer(global, value);
    LLVMSetGlobalConstant(global, 1);
    return global;
}

// One name of a constant declaration, and the type of its global.
typedef struct {
    const char* name;
    Position pos;
    Type* type;
    LLVMTypeRef llvm_type;
} NamedConst;

// The type of one name of a folded integer constant.
static Type* folded_int_const_type(TypeChecker* checker, ConstDeclNode* decl, const Variable* known,
                                   const GooConstInt* folded) {
    Type* ct = known ? known->type : NULL;
    // Arc 11 (q): honor the DECLARED type before falling back
    // to the untyped default — a LOCAL typed const's checker
    // Variable is torn down by codegen time (known == NULL), so
    // `const k int8 = 5` would be mirrored into the checker scope
    // as int64 and every codegen-phase re-check (call args,
    // returns) saw the wrong kind. Package consts never hit this
    // (their Variable survives, ct != NULL).
    if (!ct && decl->type) {
        ct = type_from_ast(checker, decl->type);
    }
    if (!ct) {
        // Untyped int const default type is `int` (int64 here);
        // a value past int64's signed range takes uint64.
        // Mirrors type_check_const_decl.
        ct = goo_const_int_needs_uint64(folded, decl->values)
                 ? type_checker_get_builtin(checker, TYPE_UINT64)
                 : type_checker_get_builtin(checker, TYPE_INT64);
    }
    return ct;
}

// The LLVM constant of a folded integer in the type of `named`, or NULL after an
// error.
static LLVMValueRef folded_int_constant(CodeGenerator* codegen, const NamedConst* named,
                                        const GooConstInt* folded) {
    // The checker-aware fold may resolve a const identifier, so
    // the folded type must always be a lowered, non-null type.
    GOO_ASSERT(named->type != NULL && named->llvm_type != NULL);
    if (!type_is_float(named->type)) {
        return LLVMConstInt(named->llvm_type, (unsigned long long)folded->bits,
                            type_is_signed(named->type));
    }
    // A float-typed const folds through the INTEGER folder when its
    // RHS is a pure integer expression (`const n float64 = 3 / 2`:
    // Go divides as untyped ints, then converts, so n is 1.0).
    // LLVMConstInt on a float type builds an invalid `i0` value,
    // so convert the folded integer to a real constant instead.
    // The folded sign says how to read the bits. An UNKNOWN sign
    // means the value left [-2^63, 2^64): refuse it loudly, never
    // convert a wrapped pattern.
    GOO_ASSERT(LLVMGetTypeKind(named->llvm_type) == LLVMFloatTypeKind ||
               LLVMGetTypeKind(named->llvm_type) == LLVMDoubleTypeKind);
    if (folded->sign == GOO_CONST_SIGN_UNKNOWN) {
        codegen_error(codegen, named->pos,
                      "float constant '%s' is outside the supported "
                      "integer constant range", named->name);
        return NULL;
    }
    double rv = folded->sign == GOO_CONST_NEG
                    ? (double)(int64_t)folded->bits : (double)folded->bits;
    return LLVMConstReal(named->llvm_type, rv);
}

// The global of a folded integer constant and its entry in the codegen scope.
static bool add_folded_int_value(CodeGenerator* codegen, TypeChecker* checker, const NamedConst* named,
                                 LLVMValueRef value) {
    LLVMValueRef g = add_constant_global(codegen, checker, named->llvm_type, named->name, value);
    ValueInfo* vi = value_info_new(named->name, g, named->type);
    if (!vi) {
        codegen_error(codegen, named->pos, "value info alloc failed");
        return false;
    }
    vi->is_lvalue = 0;
    vi->is_initialized = 1;
    if (!vscope_add(codegen, vi)) {
        codegen_error(codegen, named->pos,
                      "Failed to add constant '%s' to symbol table", named->name);
        value_info_free(vi);
        return false;
    }
    return true;
}

// Registers a folded integer constant in the scope of the checker.
static void mirror_folded_int_const(TypeChecker* checker, const NamedConst* named,
                                    const GooConstInt* folded) {
    Variable* tcv = variable_new(named->name, named->type, named->pos);
    if (!tcv) {
        return;
    }
    tcv->is_initialized = 1;
    // Arc 11 (q): cache the folded value on the
    // re-registered Variable, exactly as
    // type_check_const_decl does on the original — the
    // codegen-phase re-checks' const gates (call args,
    // returns, multi-assign) resolve identifiers through
    // this Variable via goo_fold_const_int_ctx, and an
    // uncached one made every such fold fail (fit == 0,
    // false-rejecting a representable local const).
    tcv->has_const_int_value = 1;
    tcv->const_int_value = folded->bits;
    tcv->const_int_sign = folded->sign;
    scope_add_variable(checker->current_scope, tcv);
}

static bool emit_folded_int_name(CodeGenerator* codegen, TypeChecker* checker, ConstDeclNode* decl,
                                 const char* name, const GooConstInt* folded) {
    const Variable* known = const_decl_own_variable(codegen, checker, name);
    NamedConst named = { .name = name, .pos = decl->base.pos };
    named.type = folded_int_const_type(checker, decl, known, folded);
    named.llvm_type = codegen_type_to_llvm(codegen, named.type);
    if (!named.llvm_type) {
        codegen_error(codegen, named.pos,
                      "Failed to convert type for constant '%s'", name);
        return false;
    }
    LLVMValueRef value = folded_int_constant(codegen, &named, folded);
    if (!value || !add_folded_int_value(codegen, checker, &named, value)) {
        return false;
    }
    if (!known) {
        mirror_folded_int_const(checker, &named, folded);
    }
    return true;
}

// Compile-time integer constant folding (128-bit): a mask like `1<<32 - 1`
// must evaluate to its true value (4294967295), but codegen_generate_
// expression would emit a width-truncated `shl i32 1, 32` and get it
// wrong. Fold pure integer constant expressions here and emit the value
// directly. Works for both package and local consts (no type-checker
// Variable required — a local const's is already torn down by codegen time).
static bool check_folded_int_const(CodeGenerator* codegen, TypeChecker* checker, ConstDeclNode* decl,
                                   int* result) {
    GooConstInt folded;
    if (!goo_fold_const_int_signed(checker, decl->values, &folded)) {
        return false;
    }
    *result = 0;
    for (size_t i = 0; i < decl->name_count; i++) {
        if (!emit_folded_int_name(codegen, checker, decl, decl->names[i], &folded)) {
            return true;
        }
    }
    *result = 1;
    return true;
}

// The global of a folded string constant and its entry in the codegen scope.
static bool add_string_const_value(CodeGenerator* codegen, TypeChecker* checker, const NamedConst* named,
                                   LLVMValueRef value) {
    LLVMValueRef g = add_constant_global(codegen, checker, named->llvm_type, named->name, value);
    ValueInfo* vi = value_info_new(named->name, g, named->type);
    if (!vi) {
        codegen_error(codegen, named->pos, "value info alloc failed");
        return false;
    }
    vi->is_lvalue = 0;
    vi->is_initialized = 1;
    if (!vscope_add(codegen, vi)) {
        codegen_error(codegen, named->pos,
                      "Failed to add constant '%s' to symbol table", named->name);
        value_info_free(vi);
        return false;
    }
    return true;
}

// Registers a folded string constant in the scope of the checker.
static bool mirror_string_const(CodeGenerator* codegen, TypeChecker* checker, const NamedConst* named,
                                const char* bytes, size_t len) {
    Variable* tcv = variable_new(named->name, named->type, named->pos);
    // The cache is what lets a later const name this one. A
    // Variable with no cache would shadow the outer const and
    // then refuse the fold, so register both or neither.
    if (tcv && !variable_set_const_string(tcv, bytes, len)) {
        variable_free(tcv);
        tcv = NULL;
    }
    if (!tcv) {
        codegen_error(codegen, named->pos,
                      "out of memory recording string constant '%s'", named->name);
        return false;
    }
    tcv->is_initialized = 1;
    scope_add_variable(checker->current_scope, tcv);
    return true;
}

// Emits each name of a constant declaration with the folded string `bytes`.
static bool emit_string_const(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl,
                              const char* bytes, size_t len) {
    LLVMValueRef value = codegen_const_string_value(codegen, bytes, len);
    Type* st = type_checker_get_builtin(checker, TYPE_STRING);
    LLVMTypeRef lt = codegen_type_to_llvm(codegen, st);
    for (size_t i = 0; i < decl->name_count; i++) {
        const NamedConst named = { .name = decl->names[i], .pos = decl->base.pos,
                                   .type = st, .llvm_type = lt };
        if (!add_string_const_value(codegen, checker, &named, value)) {
            return false;
        }
        if (!const_decl_own_variable(codegen, checker, named.name) &&
            !mirror_string_const(codegen, checker, &named, bytes, len)) {
            return false;
        }
    }
    return true;
}

// Compile-time string constant folding: a const initialised by string-
// literal concatenation ("" + "\x00..." + ...) — the math/bits table shape.
// Fold it to one byte buffer and emit a constant goo_string global, so the
// const is compile-time. The `+` otherwise lowers to a runtime
// goo_string_concat call, which is not an LLVM constant (constant_value
// rejects it with "must be compile-time constant"). Works at both
// package and local scope.
static bool check_folded_string_const(CodeGenerator* codegen, TypeChecker* checker,
                                      ConstDeclNode* decl, int* result) {
    char* sbuf = NULL;
    size_t slen = 0;
    // A const NAME as an operand resolves through the checker's scope
    // chain. In a function body that chain is the one codegen rebuilt.
    // The paths for a folded integer, a folded string and a value each
    // register their local const in it, so a local that shadows a package
    // const is found first.
    if (!goo_fold_const_string_ctx(checker, decl->values, &sbuf, &slen)) {
        return false;
    }
    *result = emit_string_const(codegen, checker, decl, sbuf, slen) ? 1 : 0;
    free(sbuf);
    return true;
}

// Emits one name of a comptime integer constant from the value on `var`.
static bool emit_comptime_int_name(CodeGenerator* codegen, TypeChecker* checker, Position pos,
                                   const char* name, Variable* var) {
    LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, var->type);
    if (!llvm_type) {
        codegen_error(codegen, pos,
                      "Failed to convert type for comptime constant '%s'",
                      name);
        return false;
    }
    LLVMValueRef llvm_const = LLVMConstInt(
        llvm_type,
        (unsigned long long)var->comptime_value->int_value,
        1 /* sign-extend */);
    LLVMValueRef global_const = add_constant_global(codegen, checker, llvm_type, name, llvm_const);

    ValueInfo* value_info = value_info_new(name, global_const, var->type);
    if (!value_info) {
        codegen_error(codegen, pos,
                      "Failed to create value info for comptime constant '%s'",
                      name);
        return false;
    }
    value_info->is_lvalue = 0;
    value_info->is_initialized = 1;
    if (!vscope_add(codegen, value_info)) {
        codegen_error(codegen, pos,
                      "Failed to add comptime constant '%s' to symbol table",
                      name);
        value_info_free(value_info);
        return false;
    }
    return true;
}

// M11-codegen-const: comptime fast path. If type_check_const_decl
// attached a comptime-evaluated value to the Variable (see
// include/types.h Variable.comptime_value + lesson-1778812208-594aea),
// emit it directly as an LLVM constant. Bypasses
// codegen_generate_expression entirely — important because that
// path would refuse any RHS LLVM can't fold itself (call
// expressions, etc.) at the LLVMIsConstant check in constant_value.
//
// Only int-typed comptime values are handled here for the MVP.
// Float/bool/string fall through to the next path. Comptime
// consts whose RHS the engine couldn't evaluate
// (var->comptime_value == NULL) also fall through, to the error
// in constant_value rather than to a silent miscompile.
static bool check_comptime_int_const(CodeGenerator* codegen, TypeChecker* checker,
                                     const ConstDeclNode* decl, int* result) {
    if (!decl->is_comptime || decl->name_count == 0) {
        return false;
    }
    const Variable* probe = type_checker_lookup_variable(checker, decl->names[0]);
    if (!probe || !probe->comptime_value || probe->comptime_value->type != COMPTIME_VALUE_INT) {
        return false;
    }
    for (size_t i = 0; i < decl->name_count; i++) {
        const char* const_name = decl->names[i];
        Variable* var = type_checker_lookup_variable(checker, const_name);
        if (!var || !var->comptime_value || var->comptime_value->type != COMPTIME_VALUE_INT) {
            // Defensive: multi-name comptime const where some
            // names lack an attached value. Shouldn't happen
            // given type_check_const_decl's copy-per-name
            // pattern, but bail to the next path rather than
            // crash.
            return false;
        }
        if (!emit_comptime_int_name(codegen, checker, decl->base.pos, const_name, var)) {
            *result = 0;
            return true;
        }
    }
    *result = 1;
    return true;
}

// Mirrors a constant into the type-checker scope so codegen-time
// re-type-checks of later expressions that reference it resolve the
// name. Codegen re-invokes type_check_* for e.g. a binary operand
// (`n - 1`), and only params are mirrored into the type-checker scope on
// function entry — a LOCAL const would otherwise read as "Undefined
// variable". A package-level const's Variable already persists from the
// type-check pass, so the caller registers only when the name is not
// already in scope (avoids a duplicate). "In scope" is the const's OWN
// scope: a local that shadows an outer const must be registered too, or a
// later const that names it folds the outer value.
static void mirror_constant(TypeChecker* checker, const char* name, Type* type, Position pos) {
    Variable* tcv = variable_new(name, type, pos);
    if (tcv) {
        tcv->is_initialized = 1;
        scope_add_variable(checker->current_scope, tcv);
    }
}

// Emits one name of a constant declaration from the value of its initializer.
static bool emit_value_name(CodeGenerator* codegen, TypeChecker* checker, Position pos,
                            const char* name, ValueInfo* const_value) {
    // Get the constant's type. A package-level const has a persisted
    // type-checker Variable; a LOCAL const (inside a function body) does not
    // — its type-check scope was torn down after that function was checked —
    // so fall back to the type inferred for the initializer during codegen.
    const Variable* var = const_decl_own_variable(codegen, checker, name);
    Type* const_type = var ? var->type : const_value->goo_type;
    if (!const_type) {
        codegen_error(codegen, pos, "Cannot determine type for constant '%s'", name);
        return false;
    }

    // Convert type to LLVM type
    LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, const_type);
    if (!llvm_type) {
        codegen_error(codegen, pos, "Failed to convert type for constant '%s'", name);
        return false;
    }

    // Create global constant
    LLVMValueRef global_const =
        add_constant_global(codegen, checker, llvm_type, name, const_value->llvm_value);

    // Add to symbol table
    ValueInfo* value_info = value_info_new(name, global_const, const_type);
    if (!value_info) {
        codegen_error(codegen, pos, "Failed to create value info for constant '%s'", name);
        return false;
    }

    value_info->is_lvalue = 0;  // Constants are not lvalues
    value_info->is_initialized = 1;

    if (!vscope_add(codegen, value_info)) {
        codegen_error(codegen, pos, "Failed to add constant '%s' to symbol table", name);
        value_info_free(value_info);
        return false;
    }

    if (!var) {
        mirror_constant(checker, name, const_type, pos);
    }
    return true;
}

// The constants whose value the code generator makes from the initializer.
static bool emit_value_const(CodeGenerator* codegen, TypeChecker* checker, const ConstDeclNode* decl) {
    ValueInfo* const_value = LLVMGetInsertBlock(codegen->builder)
        ? constant_value(codegen, checker, decl)
        : package_constant_value(codegen, checker, decl);
    if (!const_value) {
        return false;
    }

    bool emitted = true;
    for (size_t i = 0; emitted && i < decl->name_count; i++) {
        emitted = emit_value_name(codegen, checker, decl->base.pos, decl->names[i], const_value);
    }

    value_info_free(const_value);
    return emitted;
}

static int generate_const_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
    if (!codegen || !checker || !decl || decl->type != AST_CONST_DECL) {
        return 0;
    }

    ConstDeclNode* const_decl = (ConstDeclNode*)decl;

    // Constants must have initializers
    if (!const_decl->values) {
        codegen_error(codegen, decl->pos, "Constant declaration must have initializer");
        return 0;
    }

    int result = 0;
    if (check_folded_int_const(codegen, checker, const_decl, &result)) {
        return result;
    }

    // This check comes after the integer fold, so int constants (which never
    // fold as strings) keep their own path.
    if (check_folded_string_const(codegen, checker, const_decl, &result)) {
        return result;
    }

    if (check_comptime_int_const(codegen, checker, const_decl, &result)) {
        return result;
    }

    return emit_value_const(codegen, checker, const_decl) ? 1 : 0;
}

// See Variable.emitted_constant.
static void publish_constants(CodeGenerator* codegen, const Package* package, const ConstDeclNode* decl) {
    for (size_t i = 0; i < decl->name_count; i++) {
        Variable* exported = scope_lookup_variable(package->exports, decl->names[i]);
        if (!exported) { continue; }  // the name is not exported
        const ValueInfo* constant = codegen_lookup_value(codegen, decl->names[i]);
        GOO_ASSERT(constant != NULL && LLVMIsAGlobalVariable(constant->llvm_value));
        exported->emitted_constant = LLVMGetInitializer(constant->llvm_value);
    }
}
#endif

int codegen_generate_const_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, decl->pos, "LLVM support not available");
    return 0;
#else
    if (!generate_const_decl(codegen, checker, decl)) { return 0; }
    const bool is_package_level = codegen->current_function == NULL;
    if (is_package_level && checker->current_package) {
        publish_constants(codegen, checker->current_package, (const ConstDeclNode*)decl);
    }
    return 1;
#endif
}

