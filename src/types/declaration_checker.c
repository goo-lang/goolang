// Checks the declarations of variables, constants and types.
#include "types.h"
#include "comptime.h"
#include "src/types/const_fold.h"
#include "src/types/untyped_const.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/types/type_checker_internal.h"

// Registers a single var-decl name in scope, mirroring the bindings the
// success path has always set (ownership, is_initialized). Both the
// success path and the Task 3 failure-recovery path (below) construct a
// Variable for a var-decl name the same way, so this is the one place
// that does it. `emit_errors` controls whether a construction/
// redeclaration failure reports a diagnostic: the success path wants its
// existing "already declared" message, but the failure-recovery caller
// (register_declared_names_after_failure) must NOT add a new error on top
// of an already-failing declaration — that would defeat the point of the
// recovery.
static int bind_var_decl_name(TypeChecker* checker, VarDeclNode* var_decl,
                               const char* name, Type* type,
                               int is_initialized, int emit_errors) {
    // The blank identifier `_` is a discard, never a binding: it is never
    // registered in scope, so it may repeat freely in one scope
    // (`_, a := f(); _, b := g()`) and can never be read back as a value. Go
    // special-cases `_` this way; without this guard the second `_` collided
    // with the first ("Variable '_' already declared in this scope").
    if (name && strcmp(name, "_") == 0) {
        return 1;
    }

    Variable* var = variable_new(name, type, var_decl->base.pos);
    if (!var) {
        if (emit_errors) {
            type_error(checker, var_decl->base.pos, "Memory allocation failed");
        }
        return 0;
    }

    var->ownership = var_decl->ownership;
    var->is_initialized = is_initialized;
    // Closures Task 2: backref to the declaring VarDeclNode (see the
    // function/literal param registration sites for the same convention) —
    // this is the SINGLE registration path for every ordinary local/global
    // var-decl, including multi-name (`a, b := f()`) decls, which share one
    // VarDeclNode across all of their names.
    var->decl_node = (struct ASTNode*)var_decl;

    if (!scope_add_variable(checker->current_scope, var)) {
        if (emit_errors) {
            type_error(checker, var_decl->base.pos,
                      "Variable '%s' already declared in this scope", name);
        }
        variable_free(var);
        return 0;
    }
    return 1;
}

// Task 3 (stop the error cascade after a rejected declaration): a var-decl
// with an EXPLICIT type (`var b int8 = 300`) that fails type-checking its
// initializer still binds `b` in scope with the declared type before the
// caller returns failure. Without this, every downstream reference to `b`
// also fails as "Undefined variable 'b'" — one real error (the overflow)
// fans out into a cascade (see examples/cascade_reject.goo, and the
// cascade-reject-probe Makefile target). Compilation still fails overall
// (every caller of this still returns 0 right after); this only keeps the
// checker's scope state sane for the rest of the pass so later real
// errors — or their absence — are reported accurately instead of drowned
// out. Registration failures (OOM, genuine redeclaration) are swallowed
// via emit_errors=0: the declaration is already failing, and a failed
// recovery attempt should never inject a NEW error into that failure.
//
// P2.8 T4.2 (cascade suppression): a `:=` short decl has no explicit type to
// fall back on when its RHS fails — the task-3 report's `:=` residual this
// comment used to describe. Register the TYPE_POISON marker instead of
// nothing: the name resolves as a known variable for the rest of the pass
// (no more "Undefined variable" cascade), and the poison-aware choke points
// (type_check_binary_expr) propagate it silently instead of re-erroring.
// This never changes the ROOT diagnostic — that already fired above, and
// this function only runs afterward, on the recovery path — and never
// reaches codegen, since the failure already dooms type_check_program.
static void register_declared_names_after_failure(TypeChecker* checker,
                                                    VarDeclNode* var_decl,
                                                    Type* declared_type) {
    Type* fallback_type = declared_type
        ? declared_type
        : type_checker_get_builtin(checker, TYPE_POISON);
    if (!fallback_type) return;
    for (size_t i = 0; i < var_decl->name_count; i++) {
        bind_var_decl_name(checker, var_decl, var_decl->names[i],
                            fallback_type, 1, /*emit_errors=*/0);
    }
}

// The callee as Go's "assignment mismatch" text names it: `f`, `pkg.F`,
// `x.m`. Anything else is "the call", which keeps the message honest without
// printing a whole expression.
static void callee_text(const ASTNode* call, char* buf, size_t cap) {
    const ASTNode* fn = (call && call->type == AST_CALL_EXPR)
                        ? ((const CallExprNode*)call)->function : NULL;
    if (fn && fn->type == AST_IDENTIFIER) {
        snprintf(buf, cap, "%s", ((const IdentifierNode*)fn)->name);
        return;
    }
    if (fn && fn->type == AST_SELECTOR_EXPR) {
        const SelectorExprNode* sel = (const SelectorExprNode*)fn;
        if (sel->expr && sel->expr->type == AST_IDENTIFIER) {
            snprintf(buf, cap, "%s.%s", ((const IdentifierNode*)sel->expr)->name,
                     sel->selector);
            return;
        }
    }
    snprintf(buf, cap, "the call");
}

// Go's count rule for `names = value` and `names := value` with ONE value on
// the right: the value must be a call with exactly `names` results (or a
// comma-ok form, which the callers synthesize before calling this). Returns 1
// when the shape destructures, 0 after a diagnostic. `vt` is the value's type
// as checked, `value` its node.
int check_single_value_count(TypeChecker* checker, const ASTNode* value,
                             const Type* vt, size_t names) {
    GOO_ASSERT(value != NULL && names >= 2U);
    if (type_is_poison(vt)) {
        return 1;
    }
    if (vt && vt->kind == TYPE_STRUCT && vt->data.struct_type.field_count == names) {
        return 1;
    }
    // `n, err := <!T value>` binds the value arm and the error.
    if (vt && vt->kind == TYPE_ERROR_UNION && names == 2U) {
        return 1;
    }
    if (value->type == AST_CALL_EXPR) {
        size_t results = type_is_result_list(vt) ? vt->data.struct_type.field_count : 1U;
        if (vt && vt->kind == TYPE_ERROR_UNION) {
            results = 2U;   // a !T call is Go's (T, error)
        }
        if (results == names) {
            return 1;
        }
        char callee[128];
        callee_text(value, callee, sizeof callee);
        type_error(checker, value->pos,
                   "assignment mismatch: %zu variables but %s returns %zu value%s",
                   names, callee, results, (results == 1U) ? "" : "s");
        return 0;
    }
    // A named struct VALUE spread across names is a Goo extension that
    // predates this check (`a, b := p`); keep it while the fields suffice.
    if (vt && vt->kind == TYPE_STRUCT && vt->data.struct_type.field_count > names &&
        vt->data.struct_type.name != NULL) {
        return 1;
    }
    type_error(checker, value->pos,
               "assignment mismatch: %zu variables but 1 value", names);
    return 0;
}

// Go's comma-ok forms. Only `:=` reaches the VarDeclNode arms that build their
// {V, bool} pair, so the `=` form is refused by name rather than counted.
int is_comma_ok_shape(const ASTNode* v) {
    if (!v) {
        return 0;
    }
    if (v->type == AST_TYPE_ASSERT) {
        return 1;
    }
    if (v->type == AST_UNARY_EXPR && ((const UnaryExprNode*)v)->operator == TOKEN_ARROW) {
        return 1;
    }
    if (v->type == AST_INDEX_EXPR) {
        const ASTNode* base = ((const IndexExprNode*)v)->expr;
        return base && base->node_type && base->node_type->kind == TYPE_MAP;
    }
    return 0;
}

// Mark the binding `name` in the CURRENT scope only (never a same-named outer
// variable) as a for-loop variable, so a closure capture of it is refused
// (see Variable.is_loop_var).
void mark_loop_var_in_scope(const TypeChecker* checker, const char* name) {
    GOO_ASSERT(checker != NULL && name != NULL);
    for (Variable* v = checker->current_scope->variables; v != NULL; v = v->next) {
        if (strcmp(v->name, name) == 0) {
            v->is_loop_var = 1;
            return;
        }
    }
}

// True when the checker is inside a function or func literal body, where
// `:=` is legal. Package scope has no function-boundary scope above it.
static bool decl_is_in_function(const TypeChecker* checker) {
    for (const Scope* sc = checker->current_scope; sc; sc = sc->parent) {
        if (sc->is_function_boundary) { return true; }
    }
    return false;
}

const Variable* scope_own_variable(const Scope* scope, const char* name) {
    for (const Variable* v = scope ? scope->variables : NULL; v; v = v->next) {
        if (strcmp(v->name, name) == 0) { return v; }
    }
    return NULL;
}

// Whether `:=` finds `name` in the scope it declares into. In Go, the parameters
// and the named results are in the scope of the function body. Here they are in
// the scope around the body block.
bool short_decl_reuses(const TypeChecker* checker, const char* name) {
    const Scope* scope = checker->current_scope;
    GOO_ASSERT(scope != NULL);
    const Scope* outer = scope->parent;
    return scope_own_variable(scope, name) != NULL
           || (outer && outer->is_function_boundary && scope_own_variable(outer, name) != NULL);
}

// A name that no source can spell and that the current scope does not have. The
// number makes it unique, so a long name can lose its end.
static char* short_decl_hidden_name(const TypeChecker* checker, const char* name) {
    char hidden[256];
    unsigned n = 0;
    do {
        n++;
        snprintf(hidden, sizeof hidden, "%.200s.%u", name, n);
    } while (type_name_in_current_scope(checker, hidden));
    return xstrdup(hidden);
}

// `a, k := f()` where the scope already has `k` declares `a` and assigns `k`.
// Write it as `a, k.1 := f()` and `k = k.1`, so that the value passes through
// the checks, the conversions and the releases of an assignment. With no new
// name the statement stays as it is, and the binding below refuses it.
static void short_decl_split_reuse(const TypeChecker* checker, VarDeclNode* decl) {
    bool has_new = false;
    for (size_t i = 0; i < decl->name_count; i++) {
        has_new = has_new || (strcmp(decl->names[i], "_") != 0 && !short_decl_reuses(checker, decl->names[i]));
    }
    if (!has_new) { return; }
    ASTNode* last = &decl->base;
    for (size_t i = 0; i < decl->name_count; i++) {
        if (strcmp(decl->names[i], "_") == 0 || !short_decl_reuses(checker, decl->names[i])) { continue; }
        const Position pos = decl->base.pos;
        char* hidden = short_decl_hidden_name(checker, decl->names[i]);
        BinaryExprNode* assign = ast_binary_expr_new((ASTNode*)ast_identifier_new(decl->names[i], pos), TOKEN_ASSIGN,
                                                     (ASTNode*)ast_identifier_new(hidden, pos), pos);
        ExprStmtNode* stmt = xmalloc(sizeof(ExprStmtNode));
        *stmt = (ExprStmtNode){ .base = { .type = AST_EXPR_STMT, .pos = pos, .next = last->next }, .expr = (ASTNode*)assign };
        free(decl->names[i]);
        decl->names[i] = hidden;
        last->next = &stmt->base;
        last = &stmt->base;
    }
}

// The type of the value in `v, ok :=` of a map read, a type assertion or a
// channel receive. The check of the initializer already stamped the types on
// the nodes, so this reads them back and does not check a second time. False
// when the declaration has none of the three forms.
static bool comma_ok_value_type(VarDeclNode* var_decl, Type** value_type) {
    if (var_decl->name_count != 2 || !var_decl->is_short_decl || !var_decl->values) {
        return false;
    }
    ASTNode* value = var_decl->values;
    if (value->type == AST_INDEX_EXPR) {
        const Type* base_type = ((IndexExprNode*)value)->expr->node_type;
        if (!base_type || base_type->kind != TYPE_MAP) {
            return false;
        }
        *value_type = base_type->data.map.value_type;
        return true;
    }
    // A type assertion can have a concrete or an interface target: the pair has
    // the same shape for both. For `<-ch` the node has the element type of the
    // channel. Without the pair, both names get that type, `ok` is not a bool,
    // and codegen receives from the channel two times.
    if (value->type == AST_TYPE_ASSERT ||
        (value->type == AST_UNARY_EXPR && ((UnaryExprNode*)value)->operator == TOKEN_ARROW)) {
        *value_type = value->node_type;
        return *value_type != NULL;
    }
    return false;
}

// The struct {v value_type, ok bool}, or NULL if there is no memory.
static Type* comma_ok_pair_type(TypeChecker* checker, Type* value_type) {
    Type* pair = type_new(TYPE_STRUCT);
    if (!pair) {
        return NULL;
    }
    pair->data.struct_type.fields = calloc(2, sizeof(StructField));
    if (!pair->data.struct_type.fields) {
        type_free(pair);
        return NULL;
    }
    pair->data.struct_type.field_count = 2;
    pair->data.struct_type.name = NULL;
    pair->data.struct_type.fields[0].name = xstrdup("v");
    pair->data.struct_type.fields[0].type = value_type;
    pair->data.struct_type.fields[0].offset = 0;
    pair->data.struct_type.fields[0].ownership = OWNERSHIP_NONE;
    pair->data.struct_type.fields[0].mutability = MUTABILITY_MUTABLE;
    pair->data.struct_type.fields[1].name = xstrdup("ok");
    pair->data.struct_type.fields[1].type = type_checker_get_builtin(checker, TYPE_BOOL);
    pair->data.struct_type.fields[1].offset = 0;
    pair->data.struct_type.fields[1].ownership = OWNERSHIP_NONE;
    pair->data.struct_type.fields[1].mutability = MUTABILITY_MUTABLE;
    return pair;
}

// The type that the declaration names, or NULL in `*declared_type` if it names
// none. False after a message.
static bool check_declared_type(TypeChecker* checker, VarDeclNode* var_decl, Type** declared_type) {
    if (!var_decl->type) {
        return true;
    }
    *declared_type = type_from_ast(checker, var_decl->type);
    if (!*declared_type) {
        type_error(checker, var_decl->base.pos, "Invalid type in variable declaration");
        return false;
    }
    return true;
}

// Checks the initializer. `*inferred_type` gets its type, which is the type
// after adaption when the declaration names a type. False after a message.
static bool check_initializer(TypeChecker* checker, VarDeclNode* var_decl,
                              Type* declared_type, Type** inferred_type) {
    // Count the errors first: the general message is only for a check that
    // fails with no message of its own. A second line for one failure is noise.
    int errors_before = checker->error_count;
    *inferred_type = type_check_expression(checker, var_decl->values);
    if (!*inferred_type) {
        if (checker->error_count == errors_before) {
            type_error(checker, var_decl->base.pos, "Invalid initializer expression");
        }
        return false;
    }
    if ((*inferred_type)->kind == TYPE_VOID) {
        type_error(checker, var_decl->values->pos, "used as value");
        return false;
    }
    // A comptime-parameterized function is not a first-class value: a variable
    // loses the func_decl_node that type_check_call_expr uses to require a
    // constant argument, so a later call would accept a runtime argument. The
    // adaption below is numeric only and does nothing for a function type.
    if (!reject_comptime_function_value(checker, var_decl->values, *inferred_type,
                                        var_decl->base.pos, "used as a value")) {
        return false;
    }
    // A `:=` declaration has no size to check a constant against.
    if (!declared_type) {
        return true;
    }
    // Reject a constant that does not fit (`var b int8 = 300`) before the
    // compatibility check, which permits int<->int and int->float width
    // mismatches: codegen would then truncate the value.
    if (!untyped_const_adapt_initializer(checker, var_decl->values, declared_type)) {
        return false;
    }
    // Adaption can change the node_type from the default INT64 or FLOAT64
    // (`var b int8 = -128` gives INT8). Read it back for the compatibility check.
    if (var_decl->values->node_type) {
        *inferred_type = var_decl->values->node_type;
    }
    return true;
}

// `var b [4]int = a` with a comptime length on one side: the length at template
// time is a placeholder, so only the element types compare here, as for an
// assignment and a call argument. Codegen checks the length of each instance.
static bool is_comptime_length_deferred(const Type* from, const Type* to) {
    return from->kind == TYPE_ARRAY && to->kind == TYPE_ARRAY &&
           (from->data.array.comptime_length || to->data.array.comptime_length) &&
           type_equals(from->data.array.element_type, to->data.array.element_type);
}

// Checks that the type of the initializer goes into the declared type. False
// after a message.
static bool check_initializer_type(TypeChecker* checker, VarDeclNode* var_decl,
                                   Type* inferred_type, Type* declared_type) {
    // An initializer bound to a declaration that failed (`y := f(); var x int
    // = y`) gives no second message: there is no sound type to compare.
    if (type_is_poison(inferred_type)) {
        return true;
    }
    // An interface target accepts each concrete implementer.
    // check_interface_assign gives its own message.
    if (declared_type->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, inferred_type, declared_type,
                                      var_decl->base.pos) != 0;
    }
    const int assignable = value_assignable(checker, var_decl->values, inferred_type, declared_type);
    if (assignable < 0) {
        return false;
    }
    if (assignable > 0 || is_comptime_length_deferred(inferred_type, declared_type)) {
        return true;
    }
    // A !T in a concrete declared type (`var n int = f()`) does not reach the
    // check for an unhandled error union, so it needs its own remedy here.
    if (inferred_type->kind == TYPE_ERROR_UNION) {
        type_error(checker, var_decl->base.pos,
                  "Cannot assign %s to %s — error union must be "
                  "handled: use try, catch, or v, err := destructuring",
                  type_to_string(inferred_type),
                  type_to_string(declared_type));
    } else {
        type_error(checker, var_decl->base.pos,
                  "Cannot assign %s to %s",
                  type_to_string(inferred_type),
                  type_to_string(declared_type));
    }
    return false;
}

// One name with an initializer whose type is still an error union has no `try`,
// no `catch` and no second name, so nothing requires an unwrap at a later use.
// `var x !int` has no initializer: it is a zero value, and it passes. `v, err :=`
// keeps the union type here, so the name count must be part of the test. False
// after a message; the caller then binds poison and not the union.
static bool check_error_union_handled(TypeChecker* checker, VarDeclNode* var_decl,
                                      const Type* final_type) {
    if (var_decl->name_count != 1 || !var_decl->values ||
        final_type->kind != TYPE_ERROR_UNION) {
        return true;
    }
    // The help binds the user's own name and call text. It stays NULL when the
    // call text cannot be copied, or at package level: no help beats a
    // placeholder or code that does not compile. `:=` is illegal at package
    // level, and the parser rejects `var x, err = f()` there.
    const char* shown = NULL;
    char call_text[160];
    char help[256];
    // `err` as the user's name gives `err, err := ...`, and an `err` already in
    // this scope can have another type: no help.
    if (decl_is_in_function(checker) &&
        strcmp(var_decl->names[0], "err") != 0 &&
        !type_name_in_current_scope(checker, "err") &&
        type_call_help_text(var_decl->values, call_text, sizeof call_text) &&
        type_help_format(help, sizeof help, "%s, err := %s",
                         var_decl->names[0], call_text)) {
        shown = help;
    }
    type_error_help(checker, var_decl->base.pos, shown,
              "error union must be handled: use try, catch, or v, err := destructuring");
    return false;
}

// The type of each name, or NULL when each name gets `final_type`.
static Type** destructured_name_types(TypeChecker* checker, const VarDeclNode* var_decl,
                                      const Type* final_type) {
    // A struct of at least name_count fields gives each name the type of its
    // field. The test of `values` keeps `var p, q P` out: it has nothing to
    // destructure, and p and q have the type P.
    if (var_decl->name_count > 1 && final_type && final_type->kind == TYPE_STRUCT &&
        var_decl->values) {
        if (final_type->data.struct_type.field_count < var_decl->name_count) {
            return NULL;
        }
        Type** types = malloc(sizeof(Type*) * var_decl->name_count);
        if (types) {
            for (size_t i = 0; i < var_decl->name_count; i++) {
                types[i] = final_type->data.struct_type.fields[i].type;
            }
        }
        return types;
    }
    // `n, err := <!T>`: n binds the value and err binds `error`. With the whole
    // union on both names, `err != nil` would not type-check.
    if (var_decl->name_count == 2 && var_decl->is_short_decl &&
        final_type && final_type->kind == TYPE_ERROR_UNION) {
        Type** types = malloc(sizeof(Type*) * 2);
        if (types) {
            types[0] = final_type->data.error_union.value_type;
            types[1] = type_checker_error_type(checker);
        }
        return types;
    }
    return NULL;
}

// Adds each name of the declaration to the scope. 0 after a message.
static int bind_declared_names(TypeChecker* checker, VarDeclNode* var_decl,
                               Type* final_type, int is_initialized) {
    Type** per_name_types = destructured_name_types(checker, var_decl, final_type);
    for (size_t i = 0; i < var_decl->name_count; i++) {
        Type* t = per_name_types ? per_name_types[i] : final_type;
        if (!bind_var_decl_name(checker, var_decl, var_decl->names[i], t,
                                 is_initialized, /*emit_errors=*/1)) {
            free(per_name_types);
            return 0;
        }
    }
    return 1;
}

int type_check_var_decl(TypeChecker* checker, ASTNode* decl) {
    if (!checker || !decl || decl->type != AST_VAR_DECL) return 0;

    VarDeclNode* var_decl = (VarDeclNode*)decl;
    if (var_decl->is_short_decl && var_decl->name_count > 1U) { short_decl_split_reuse(checker, var_decl); }

    Type* declared_type = NULL;
    if (!check_declared_type(checker, var_decl, &declared_type)) {
        return 0;
    }

    // A declaration with a type binds its names with that type after a bad
    // initializer. With `:=` there is no type, so the names get poison.
    Type* inferred_type = NULL;
    if (var_decl->values && !check_initializer(checker, var_decl, declared_type, &inferred_type)) {
        register_declared_names_after_failure(checker, var_decl, declared_type);
        return 0;
    }

    Type* final_type = declared_type ? declared_type : inferred_type;
    if (declared_type && inferred_type &&
        !check_initializer_type(checker, var_decl, inferred_type, declared_type)) {
        register_declared_names_after_failure(checker, var_decl, declared_type);
        return 0;
    }

    if (!final_type) {
        type_error(checker, var_decl->base.pos,
                  "Variable declaration must have either type or initializer");
        return 0;
    }

    if (!check_error_union_handled(checker, var_decl, final_type)) {
        register_declared_names_after_failure(checker, var_decl, NULL);
        return 0;
    }

    // A comma-ok form gives a {v, ok} pair, so that the two names bind to the
    // value and to a bool. A single name (`v := m[k]`) keeps the bare value.
    Type* value_type = NULL;
    if (comma_ok_value_type(var_decl, &value_type)) {
        Type* pair = comma_ok_pair_type(checker, value_type);
        if (pair) {
            final_type = pair;
        }
    }

    // Go's count rule for `a, b, c := f()`: the call must have exactly as
    // many results as there are names. A comma-ok form already turned its one
    // value into a two-field pair.
    if (var_decl->name_count > 1 && var_decl->is_short_decl && var_decl->values &&
        var_decl->values->next == NULL && final_type &&
        !check_single_value_count(checker, var_decl->values, final_type,
                                  var_decl->name_count)) {
        register_declared_names_after_failure(checker, var_decl, NULL);
        return 0;
    }

    // Store the type on the AST node for code generation
    var_decl->base.node_type = final_type;

    // A variable with a declared type gets its zero value without an
    // initializer, so `var p Point` is initialized.
    int is_initialized = (var_decl->values != NULL) || (declared_type != NULL);
    return bind_declared_names(checker, var_decl, final_type, is_initialized);
}

// The node of the first VARIABLE that a const value reads, or NULL. Go
// refuses such a const ("is not constant"), and code generation cannot emit
// it: at package level there is no block to load the variable in, and the
// compiler stopped with a segmentation fault (issue #514).
//
// A variable is a Variable that a VarDeclNode backs (decl_node), and a
// `comptime` parameter is not one: its value is a constant in each
// specialized body. A variable of an imported package (`pkg.Name`) is one
// too: its export copy has no decl_node and carries is_package_var instead
// (#517). The walk reads identifiers and package selectors under unary and
// binary operators only. A call is left to the paths that fold it or refuse
// it, because `len(a)` of an array variable is a constant in Go.
static const ASTNode* const_value_reads_variable(TypeChecker* checker, ASTNode* expr) {
    if (!expr) {
        return NULL;
    }
    switch (expr->type) {
        case AST_IDENTIFIER: {
            const char* name = ((const IdentifierNode*)expr)->name;
            const Variable* var = type_checker_lookup_variable(checker, name);
            if (!var || !var->decl_node || var->decl_node->type != AST_VAR_DECL) {
                return NULL;
            }
            if (((const VarDeclNode*)var->decl_node)->is_comptime_param) {
                return NULL;
            }
            return expr;
        }
        case AST_SELECTOR_EXPR: {
            // goo_lookup_pkg_const answers only for `pkg.Name` with pkg an
            // imported package, so a struct field selector is never matched.
            const Variable* exported = goo_lookup_pkg_const(checker, expr);
            return (exported && exported->is_package_var) ? expr : NULL;
        }
        case AST_UNARY_EXPR:
            return const_value_reads_variable(checker, ((UnaryExprNode*)expr)->operand);
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            const ASTNode* left = const_value_reads_variable(checker, b->left);
            return left ? left : const_value_reads_variable(checker, b->right);
        }
        default:
            return NULL;
    }
}

static void set_comptime_refusal(ConstDeclNode* decl, const char* reason, Position pos) {
    free(decl->comptime_refusal);
    decl->comptime_refusal = xstrdup(reason);
    decl->comptime_refusal_pos = pos;
}

// `const k T = value`: can the value go into a T? False after a message.
static bool check_typed_const(TypeChecker* checker, ConstDeclNode* const_decl, Type* value_type,
                              Type* declared_type) {
    const int assignable = value_assignable(checker, const_decl->values, value_type, declared_type);
    if (assignable == 0) {
        type_error(checker, const_decl->base.pos,
                  "Cannot assign %s to %s",
                  type_to_string(value_type),
                  type_to_string(declared_type));
    }
    if (assignable <= 0) {
        return false;
    }

    // Arc 5 (h): a TYPED integer const decl had NO representability
    // gate — type_compatible accepts each integer, also `const k int8 =
    // 300`, and the two codegen materialization paths then disagreed
    // about the value (a local const emitted at the fold's default
    // width and printed 300, the declared type ignored; a package const
    // emitted at the declared width and silently wrapped to 44). var
    // decls already rejected the literal shape (adapt_untyped_int_
    // operand's range check) — const decls were the asymmetric hole.
    // Judge the FOLDED RHS against the declared type via the shared
    // core (see untyped_const_check_int_fits): unlike the chan-send gate
    // there is no kind-difference precondition, because `const k int64
    // = 18446744073709551615` is a same-kind, value-level hole (the
    // same bare-huge-literal rule the return gate enforces). Not-
    // applicable (0) — non-integer target, unfoldable RHS, comptime-
    // param-tainted — falls through unchanged.
    if (untyped_const_check_int_fits(checker, const_decl->values,
                                  declared_type) < 0) {
        return false;
    }
    return untyped_const_to_float(checker, const_decl->values, value_type, declared_type) != NULL;
}

// Keeps the value of an integer constant on `var`. `folded` is NULL if the fold with no types
// gives no value.
static void cache_const_int(TypeChecker* checker, Variable* var, const GooConstInt* folded, ASTNode* value) {
    if (folded == NULL) {
        goo_cache_typed_const_int(checker, var, value);
        return;
    }
    var->has_const_int_value = 1;
    var->const_int_value = folded->bits;
    var->const_int_sign = folded->sign;
}

int type_check_const_decl(TypeChecker* checker, ASTNode* decl) {
    if (!checker || !decl || decl->type != AST_CONST_DECL) return 0;
    
    ConstDeclNode* const_decl = (ConstDeclNode*)decl;
    
    // Constants must have values
    if (!const_decl->values) {
        type_error(checker, const_decl->base.pos, "Constant declaration must have initializer");
        return 0;
    }
    
    // Type check the value
    Type* value_type = type_check_expression(checker, const_decl->values);
    if (!value_type) {
        return 0;
    }
    if (value_type->kind == TYPE_VOID) {
        type_error(checker, const_decl->values->pos, "used as value");
        return 0;
    }
    
    // Check declared type if present
    Type* declared_type = NULL;
    if (const_decl->type) {
        declared_type = type_from_ast(checker, const_decl->type);
        if (!declared_type) {
            return 0;
        }
        
        if (!check_typed_const(checker, const_decl, value_type, declared_type)) {
            return 0;
        }
        value_type = declared_type;
    }

    // Compile-time integer constant folding: an untyped const whose RHS is a
    // pure integer constant expression takes its type from the folded value's
    // magnitude. Without this `const m = 1<<32 - 1` would be int32 (the width-
    // naive bitwise-op result type), but 4294967295 doesn't fit int32 — so a
    // later `var v uint64 = m` would wrongly see an int32. Matches the value
    // codegen emits (function_codegen.c folds the same expression).
    if (!const_decl->type) {
        GooConstInt folded_ci;
        if (goo_fold_const_int_signed(NULL, const_decl->values, &folded_ci)) {
            // Untyped int const default type is `int` (int64 here) or `rune`; a value past
            // int64's signed range takes uint64. Mirrors function_codegen.c.
            // The folded value carries its sign, so a negative constant
            // (`-5`, `3 - 10`, `-7 / 2`) stays int64 and a value written
            // >= 2^63 (MaxUint64) takes uint64. Only an UNKNOWN sign (an
            // intermediate outside [-2^63, 2^64)) falls back to the
            // negative-rooted shape check.
            value_type = untyped_const_common_int(checker, &const_decl->values, 1);
        }
    }

    // M11-types-const-integrate: if the const is marked `comptime`,
    // evaluate the RHS through the comptime engine and attach the
    // result to the Variable so codegen can read it (M11-codegen-const).
    // Engine call uses the raw context directly per the spike's
    // recommendation (lesson-1778811668-591661). Engine failure is
    // non-fatal here: code generation can fold expressions that the engine
    // does not know. If it cannot, it prints the reason kept in the node.
    ComptimeValue* comptime_val = NULL;
    if (const_decl->is_comptime && checker->comptime_type_ctx
                                && checker->comptime_type_ctx->comptime_ctx) {
        ComptimeContext* raw_ctx = checker->comptime_type_ctx->comptime_ctx;
        comptime_context_reset_steps(raw_ctx);
        ComptimeResult* res = comptime_eval_expression(raw_ctx, const_decl->values);
        // Other evaluation errors stay non-fatal here (see above), but a
        // spent budget is a hard error.
        if (res && comptime_error_is_limit(res->error)) {
            type_error(checker, res->error->position, "%s", res->error->message);
            comptime_result_free(res);
            return 0;
        }
        if (res && res->value && !res->error) {
            comptime_val = comptime_value_copy(res->value);
        }
        if (res && res->error) {
            set_comptime_refusal(const_decl, res->error->message, res->error->position);
        } else if (comptime_val && comptime_val->type != COMPTIME_VALUE_INT) {
            // The comptime path of code generation emits integers only.
            set_comptime_refusal(const_decl, "a comptime call can give an integer constant only", const_decl->values->pos);
        } else {
            // A value, or no engine result: code generation needs no reason.
        }
        if (res) comptime_result_free(res);
    }

    // fix/const-array-length: fold the RHS through the checker-aware folder
    // (identifiers matter — `const M = N + 1` should fold if N is already a
    // cached const) and cache the result on every Variable this decl
    // introduces, so a later array-length reference (`[N]int`, `[M]int`) can
    // resolve the real length instead of the placeholder-10 fallback. This is
    // independent of (and does not replace) the goo_fold_const_int call
    // above, which only decides int64-vs-uint64 for an untyped const's Type.
    const ASTNode* read_variable = const_value_reads_variable(checker, const_decl->values);
    if (read_variable) {
        if (read_variable->type == AST_SELECTOR_EXPR) {
            const SelectorExprNode* sel = (const SelectorExprNode*)read_variable;
            // The walk returns a selector only when its base is an identifier
            // that names an imported package (goo_lookup_pkg_const).
            GOO_ASSERT(sel->expr != NULL && sel->expr->type == AST_IDENTIFIER);
            type_error(checker, const_decl->values->pos,
                       "Constant value is not constant: '%s.%s' is a variable",
                       ((const IdentifierNode*)sel->expr)->name, sel->selector);
        } else {
            type_error(checker, const_decl->values->pos,
                       "Constant value is not constant: '%s' is a variable",
                       ((const IdentifierNode*)read_variable)->name);
        }
        if (comptime_val) { comptime_value_free(comptime_val); }
        return 0;
    }

    GooConstInt const_int = { 0, GOO_CONST_SIGN_UNKNOWN };
    int has_const_int_value = goo_fold_const_int_signed(checker, const_decl->values, &const_int);
    double const_float_value = 0.0;
    int has_const_float_value = goo_fold_const_float_ctx(checker, const_decl->values, &const_float_value);
    double untyped_value = 0.0;
    GooUntypedKind untyped = GOO_UNTYPED_NONE;
    if (!declared_type) { untyped = goo_fold_untyped_const(checker, const_decl->values, &untyped_value); }
    const_decl->is_untyped_int = untyped_const_declares_int(checker, const_decl);
    // The fold above reads each integer as a float: it gives 3.5 for `7 / 2` and
    // nothing for `7 % 2`. The untyped fold gives the value that Go gives.
    if (untyped != GOO_UNTYPED_NONE) {
        has_const_float_value = 1;
        const_float_value = untyped_value;
    }
    // The string twin, so a later const can fold `Hello + World` and code
    // generation can emit `pkg.K`. Only a value the checker typed as a string:
    // the fold reads no types, and this keeps it off every other decl.
    char* const_string = NULL;
    size_t const_string_len = 0;
    int has_const_string_value = 0;
    if (value_type && value_type->kind == TYPE_STRING) {
        has_const_string_value = goo_fold_const_string_ctx(
            checker, const_decl->values, &const_string, &const_string_len);
    }

    // Add constants to scope (treated as immutable variables)
    for (size_t i = 0; i < const_decl->name_count; i++) {
        Variable* var = variable_new(const_decl->names[i], value_type, const_decl->base.pos);
        if (!var) {
            if (comptime_val) { comptime_value_free(comptime_val); }
            free(const_string);
            return 0;
        }

        var->mutability = MUTABILITY_IMMUTABLE;
        var->is_initialized = 1;
        var->decl_node = (struct ASTNode*)const_decl;
        cache_const_int(checker, var, has_const_int_value ? &const_int : NULL, const_decl->values);
        var->has_const_float_value = has_const_float_value;
        var->const_float_value = const_float_value;
        var->is_untyped_const = untyped != GOO_UNTYPED_NONE;
        var->is_untyped_int = const_decl->is_untyped_int;
        if (has_const_string_value &&
            !variable_set_const_string(var, const_string, const_string_len)) {
            type_error(checker, const_decl->base.pos, "out of memory recording a string constant");
            variable_free(var);
            free(const_string);
            if (comptime_val) { comptime_value_free(comptime_val); }
            return 0;
        }
        if (comptime_val) {
            // First variable takes ownership of the original copy;
            // subsequent variables get their own copies. The multi-name
            // case (`comptime const X, Y int = 42`) is rare but legal.
            var->comptime_value = (i == 0) ? comptime_val : comptime_value_copy(comptime_val);
        }

        if (!scope_add_variable(checker->current_scope, var)) {
            type_error(checker, const_decl->base.pos,
                      "Constant '%s' already declared in this scope", const_decl->names[i]);
            variable_free(var);
            free(const_string);
            return 0;
        }
    }

    free(const_string);
    return 1;
}

// P2.3/T1: the pre-pass hoisted out of this function's own former inline
// shell-creation code (both type_check_program and type_check_package run it
// over the full decl list before pass 1 touches any body — see their
// declare_type_shells(checker, prog->decls) calls). Registering every
// top-level struct/enum shell up front, before ANY body resolves, is what
// makes forward references (`type A struct { b *B }` before `type B`) and
// mutual pairs (A<->B pointer fields, either declaration order) resolve:
// type_from_ast finds every sibling name already in scope no matter which
// decl is being processed.
//
// Duplicate top-level struct/enum names are caught HERE, on the second
// registration attempt — the identical diagnostic and codepath
// type_check_type_decl used to produce on its own (now-removed) inline
// shell-creation duplicate check, so existing reject fixtures are unaffected
// by moving the check earlier.
int declare_type_shells(TypeChecker* checker, ASTNode* decls) {
    for (ASTNode* decl = decls; decl; decl = decl->next) {
        if (decl->type != AST_TYPE_DECL) continue;
        TypeDeclNode* td = (TypeDeclNode*)decl;
        if (!td->name || !td->type) continue;  // tolerate malformed, mirrors type_check_type_decl

        ASTNodeType body_kind = td->type->type;
        if (body_kind != AST_STRUCT_TYPE && body_kind != AST_ENUM_TYPE) continue;

        Type* shell = type_new(body_kind == AST_ENUM_TYPE ? TYPE_ENUM : TYPE_STRUCT);
        if (!shell) return 0;
        // Do NOT set shell->...name here; type_check_type_decl's tail stamping
        // runs after the tie-the-knot copy and sets the name on resolved(=shell).
        // Setting it now would cause a double-free: *shell=*resolved overwrites
        // the pointer with resolved's (possibly NULL) name, leaking our strdup.
        Variable* fwd = variable_new(td->name, shell, decl->pos);
        if (!fwd) { free(shell); return 0; }
        fwd->is_initialized = 1;
        fwd->is_builtin = 1;
        if (!scope_add_variable(checker->current_scope, fwd)) {
            type_error(checker, decl->pos, "Type '%s' already declared", td->name);
            variable_free(fwd);
            return 0;
        }
    }
    return 1;
}

static bool holds_by_value(const Type* type, const Type* target);

static bool is_or_holds(const Type* part, const Type* target) {
    return part && ((part == target) || holds_by_value(part, target));
}

// Does a value of `type` have a part that is a value of `target`? With the same type
// two times, the question is whether the type holds itself and so has no size. A
// pointer, a slice, a map, a channel and a function value have no such part: their size
// does not depend on the element. The recursion ends, because a cycle that does not go
// through `target` stopped the pass at the last declaration of that cycle.
static bool holds_by_value(const Type* type, const Type* target) {
    switch (type->kind) {
        case TYPE_ARRAY:
            return is_or_holds(type->data.array.element_type, target);
        case TYPE_NULLABLE:
            return is_or_holds(type->data.nullable.base_type, target);
        case TYPE_ERROR_UNION:
            return is_or_holds(type->data.error_union.value_type, target);
        case TYPE_STRUCT:
            for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
                if (is_or_holds(type->data.struct_type.fields[i].type, target)) {
                    return true;
                }
            }
            return false;
        case TYPE_ENUM:
            for (size_t i = 0; i < type->data.enum_type.variant_count; i++) {
                if (is_or_holds(type->data.enum_type.variants[i].payload, target)) {
                    return true;
                }
            }
            return false;
        default:
            return false;
    }
}

int type_check_type_decl(TypeChecker* checker, ASTNode* decl) {
    if (!checker || !decl || decl->type != AST_TYPE_DECL) return 0;

    TypeDeclNode* td = (TypeDeclNode*)decl;
    if (!td->name || !td->type) return 1;  // tolerate malformed

    // Forward-declare a shell for struct/enum bodies so that self-referential
    // pointer fields (e.g. `next *Node` inside `type Node struct{...}`) can
    // resolve the name during type_from_ast. Plain aliases keep the old flow.
    ASTNodeType body_kind = td->type->type;
    Type* shell = NULL;
    if (body_kind == AST_STRUCT_TYPE || body_kind == AST_ENUM_TYPE) {
        // P2.3/T1: declare_type_shells (the pre-pass every caller of this
        // function runs first — type_check_program / type_check_package,
        // the ONLY two callers of type_check_declaration, which is the ONLY
        // caller of type_check_type_decl) already registered this decl's
        // shell before pass 1 started. Reuse it — a direct walk of THIS
        // scope's own variable list only (never scope_lookup_variable's
        // parent-chasing walk, which could find an unrelated outer-scope
        // same-named type and corrupt it via the tie-the-knot copy below).
        // Every earlier decl in pass 1 must already have succeeded (pass 1
        // aborts the whole walk on its first failure) and no later decl has
        // run yet, so the only variable this lookup can find under this
        // exact name is our own pre-registered shell.
        for (Variable* v = checker->current_scope->variables; v; v = v->next) {
            if (strcmp(v->name, td->name) == 0) { shell = v->type; break; }
        }
        if (!shell) {
            // Defensive fallback (should be unreachable given the invariant
            // above): behaves exactly like the pre-T1 self-reference-only
            // primitive, in case some future caller reaches this function
            // without having run the pre-pass first.
            shell = type_new(body_kind == AST_ENUM_TYPE ? TYPE_ENUM : TYPE_STRUCT);
            if (!shell) return 0;
            Variable* fwd = variable_new(td->name, shell, decl->pos);
            if (!fwd) { free(shell); return 0; }
            fwd->is_initialized = 1;
            fwd->is_builtin = 1;
            if (!scope_add_variable(checker->current_scope, fwd)) {
                type_error(checker, decl->pos, "Type '%s' already declared", td->name);
                variable_free(fwd);
                return 0;
            }
        }
    }

    // Resolve the right-hand-side type expression to a concrete Type.
    // Self-referential pointers built inside type_from_ast will point to
    // shell (already in scope); after the tie-the-knot copy below, those
    // pointers will see the complete definition.
    Type* resolved = type_from_ast(checker, td->type);
    if (!resolved) {
        type_error(checker, decl->pos, "Cannot resolve type for '%s'", td->name);
        return 0;
    }

    if (shell) {
        // Tie the knot: copy the complete definition into the shell, preserving
        // the shell's address (already captured by self-referential pointers).
        // free() releases only the Type box wrapper; nested allocations now
        // belong to the shell. The name field is intentionally NOT set on shell
        // before this copy to avoid leaking a strdup'd pointer: *shell=*resolved
        // overwrites whatever was in shell, and the tail stamping below will
        // set the name on resolved(=shell) via the existing `if (!...name)`
        // guards, which handle the case where type_from_ast left name NULL.
        *shell = *resolved;
        free(resolved);
        resolved = shell;
        if (holds_by_value(resolved, resolved)) {
            type_error(checker, decl->pos, "invalid recursive type '%s'", td->name);
            return 0;
        }
    }

    // Stamp the declared name onto a struct type so methods and call sites
    // can recover it for name mangling (the resolved Type is shared via the
    // registered variable below, so this propagates to every use).
    if (resolved->kind == TYPE_STRUCT && !resolved->data.struct_type.name) {
        resolved->data.struct_type.name = xstrdup(td->name);
    }

    // Stamp the declared name onto an enum type, then register each variant
    // constructor name in scope so variant literals can resolve their parent enum.
    if (resolved->kind == TYPE_ENUM) {
        if (!resolved->data.enum_type.name)
            resolved->data.enum_type.name = xstrdup(td->name);
        for (size_t i = 0; i < resolved->data.enum_type.variant_count; i++) {
            const char* vname = resolved->data.enum_type.variants[i].name;
            Variable* ctor = variable_new(vname, resolved, decl->pos);
            if (!ctor) return 0;
            ctor->is_initialized = 1;
            ctor->is_builtin = 1;
            if (!scope_add_variable(checker->current_scope, ctor)) {
                // A duplicate variant name across enums is a conflict; report.
                type_error(checker, decl->pos,
                           "Enum variant '%s' already declared", vname);
                variable_free(ctor);
                return 0;
            }
        }
    }

    // Stamp the declared name onto an interface type so satisfaction
    // diagnostics read "Sq does not implement Shape" rather than "interface".
    if (resolved->kind == TYPE_INTERFACE && !resolved->data.interface.name) {
        resolved->data.interface.name = xstrdup(td->name);
    }

    // Stamp the declared name onto a named NON-struct/enum/interface type
    // (e.g. `type IntSlice []int`, `type MyInt int`). Those kinds carry no
    // kind-specific name field, so use the generic Type.name — which
    // type_receiver_name() already falls back to — enabling method mangling
    // (`IntSlice__M`), selector dispatch, and interface boxing on named types.
    //
    // type_slice/type_array/type_map pre-populate ->name with an internal
    // descriptor (e.g. "[]int") rather than NULL, so we cannot use !->name as
    // a guard. Shared scalar builtins (TYPE_INT32 etc.) are returned as
    // singletons by type_checker_get_builtin; mutating them would corrupt the
    // type table. We distinguish fresh allocations from shared singletons by
    // pointer identity:
    //   - resolved != builtin → fresh compound allocation (TYPE_SLICE/ARRAY/MAP
    //     are never registered in builtin_types; their slot is NULL from the
    //     memset in type_checker_init_builtins, so type_checker_get_builtin
    //     returns NULL and this branch always fires for them). Stamp in place.
    //   - resolved == builtin → shared scalar singleton. Clone it first so the
    //     singleton is not mutated, then stamp the clone's name and redirect
    //     resolved to the clone so downstream alias-registration uses the clone.
    if (resolved->kind != TYPE_STRUCT && resolved->kind != TYPE_ENUM &&
        resolved->kind != TYPE_INTERFACE) {
        Type* builtin = type_checker_get_builtin(checker, resolved->kind);
        if (resolved != builtin) {
            // Fresh compound allocation — stamp in place.
            free(resolved->name);
            resolved->name = xstrdup(td->name);
        } else {
            // Shared scalar singleton — clone to avoid corrupting the type table.
            Type* named_clone = type_copy(resolved);
            if (!named_clone) {
                type_error(checker, decl->pos, "Out of memory cloning type for '%s'", td->name);
                return 0;
            }
            free(named_clone->name);
            named_clone->name = xstrdup(td->name);
            resolved = named_clone;
        }
    }

    // P4.3 (packages-B): stamp the owning package onto the final Type object
    // (whichever path produced it above — the tied-knot shell, an in-place
    // compound stamp, or the cloned scalar singleton) so cross-package method
    // resolution can find it later (type_receiver_owner_package). NULL
    // (checker->current_package unset) for every type declared while
    // checking main — byte-identical to today's behavior for the no-import
    // path and for main's own types.
    resolved->owner_package = checker->current_package;

    // Register the named type alias only when we did NOT forward-declare a
    // shell (shell == NULL). When a shell was pre-registered above, td->name
    // is already bound in scope to resolved(=shell); re-registering would
    // conflict. For plain aliases (AST_BASIC_TYPE etc.), register as before.
    if (shell == NULL) {
        // a Variable whose `type` IS the named Type. AST_BASIC_TYPE lookup
        // in type_from_ast will recover it. This is a pragmatic shortcut
        // until a proper named-types table exists.
        Variable* alias = variable_new(td->name, resolved, decl->pos);
        if (!alias) return 0;
        alias->is_initialized = 1;
        alias->is_builtin = 1;  // not a real variable for use-tracking purposes
        if (!scope_add_variable(checker->current_scope, alias)) {
            type_error(checker, decl->pos, "Type '%s' already declared", td->name);
            variable_free(alias);
            return 0;
        }
    }
    return 1;
}

int type_check_concept_decl(TypeChecker* checker, ASTNode* decl) {
    if (!checker || !decl || decl->type != AST_CONCEPT_DECL) return 0;
    
    ConceptDeclNode* concept = (ConceptDeclNode*)decl;
    
    // For now, just register the concept in the global scope
    // TODO: Implement full concept validation and constraint checking
    
    // Create a concept type to represent this concept definition
    Type* concept_type = type_concept(concept->name);
    Variable* concept_var = variable_new(concept->name, concept_type, concept->base.pos);
    if (concept_var) {
        concept_var->is_initialized = 1;
        if (!scope_add_variable(checker->current_scope, concept_var)) {
            type_error(checker, concept->base.pos, "Concept '%s' already declared", concept->name);
            variable_free(concept_var);
            return 0;
        }
    }
    
    return 1;
}
Type* type_check_expression(TypeChecker* checker, ASTNode* expr);
