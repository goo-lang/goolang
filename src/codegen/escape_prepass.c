#include "src/codegen/escape_prepass.h"
#include "embedding.h"
#include "local_escape.h"
#include "param_escape.h"
#include <stdlib.h>
#include <string.h>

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
// One static answer, because function codegen does not re-enter except for a
// function literal, and codegen_generate_func_lit puts escape_prepass_save and
// escape_prepass_restore around its own pre-pass.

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

struct EscapePrepass {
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
};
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
    if (!root.name) { return; }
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
        recv->kind == TYPE_PACKAGE) {
        return;
    }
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
                if (u->operator == TOKEN_BIT_AND) {
                    escape_add(escape_root_local(u->operand), false);
                }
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

void escape_prepass_compute(CodeGenerator* codegen, TypeChecker* checker, ASTNode* body,
                            const FuncDeclNode* decl) {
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

EscapePrepass* escape_prepass_save(void) {
    EscapePrepass* saved = xmalloc(sizeof(*saved));
    *saved = g_escape;
    return saved;
}

void escape_prepass_restore(EscapePrepass* saved) {
    g_escape = *saved;
    free(saved);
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

bool escape_prepass_promotes(const CodeGenerator* codegen, const char* name) {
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
