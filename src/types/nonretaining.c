// Arena leg — Task 7a': non-retaining external-call whitelist. See
// include/nonretaining.h for the contract and the soundness/status notes.

#include "nonretaining.h"
#include "shim_signatures.h"
#include "types.h"
#include <string.h>

// Plain-identifier builtins that provably do not retain a pointer argument:
//   len(x), cap(x)  — read the length/capacity of x; never store x.
//   print(x), println(x) — write x synchronously to stderr and return; the
//                          argument is not referenced after the call returns.
// A user function of the same name is never routed here (callers check the
// user-function registry first), so shadowing is analysed by its real body.
bool goo_name_is_nonretaining_builtin(const char* name) {
    if (!name) return false;
    return strcmp(name, "len") == 0
        || strcmp(name, "cap") == 0
        || strcmp(name, "print") == 0
        || strcmp(name, "println") == 0
        || strcmp(name, "int") == 0
        || strcmp(name, "int8") == 0
        || strcmp(name, "int16") == 0
        || strcmp(name, "int32") == 0
        || strcmp(name, "int64") == 0
        || strcmp(name, "uint") == 0
        || strcmp(name, "uint8") == 0
        || strcmp(name, "uint16") == 0
        || strcmp(name, "uint32") == 0
        || strcmp(name, "uint64") == 0
        || strcmp(name, "float32") == 0
        || strcmp(name, "float64") == 0
        || strcmp(name, "byte") == 0
        || strcmp(name, "rune") == 0
        || strcmp(name, "bool") == 0;
}

bool goo_callee_is_non_retaining(const ASTNode* call_function) {
    if (!call_function) return false;

    if (call_function->type == AST_IDENTIFIER) {
        return goo_name_is_nonretaining_builtin(((const IdentifierNode*)call_function)->name);
    }

    if (call_function->type == AST_SELECTOR_EXPR) {
        const SelectorExprNode* sel = (const SelectorExprNode*)call_function;
        // A package selector call. The answer comes from the shim table's
        // `non_retaining` column, which is the single declarative home for
        // every shim fact and carries the per-symbol proof beside the row.
        //
        // This used to be a hardcoded list of six `fmt` selectors here. Those
        // six moved into the table unchanged, so the fact and its signature
        // can no longer drift apart. The change also widened the answer past
        // `fmt`: measured on bench/daemon, EVERY local passed to any stdlib
        // call was marked escaping purely because a C shim has no Goo body,
        // which made the whole ARC leg unable to reclaim anything.
        //
        // Matching is on BOTH the package and the selector, so `other.Println`
        // is not whitelisted. The package is the one that the type checker
        // found, not the name before the dot: with `import fmt "p/mine"`,
        // fmt.Println is a function of p/mine and can keep its argument.
        return shim_signature_is_non_retaining(sel->package_path, sel->selector) != 0;
    }

    return false;
}

bool goo_callee_formats(const ASTNode* call_function) {
    if (!call_function || call_function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const char* path = ((const SelectorExprNode*)call_function)->package_path;
    return path && strcmp(path, "fmt") == 0;
}

// `type L []string` has the name "L", and `[]string` has the name "[]string".
static bool has_literal_name(const Type* t, const char* start) {
    return t->name && strncmp(t->name, start, strlen(start)) == 0;
}

bool goo_type_can_have_text_method(const Type* t) {
    if (!t) {
        return true;
    }
    switch (t->kind) {
        case TYPE_STRING:
            return !t->name || strcmp(t->name, "string") != 0;
        case TYPE_SLICE:
            return !has_literal_name(t, "[") || goo_type_can_have_text_method(t->data.slice.element_type);
        case TYPE_ARRAY:
            return !has_literal_name(t, "[") || goo_type_can_have_text_method(t->data.array.element_type);
        case TYPE_MAP:
            return !has_literal_name(t, "map[") || goo_type_can_have_text_method(t->data.map.key_type)
                   || goo_type_can_have_text_method(t->data.map.value_type);
        default:
            // A number or a bool holds no memory, so its method has nothing to keep.
            return !(type_is_numeric(t) || t->kind == TYPE_BOOL || t->kind == TYPE_CHAR);
    }
}

bool goo_call_makes_string(const CallExprNode* call) {
    if (!call || !call->function || call->function->type != AST_IDENTIFIER || call->callee_is_declared) {
        return false;
    }
    const char* name = ((const IdentifierNode*)call->function)->name;
    const ASTNode* operand = call->args;
    if (!name || strcmp(name, "string") != 0 || !operand || operand->next) {
        return false;
    }
    const Type* from = operand->node_type;
    return from && (from->kind == TYPE_SLICE || from->kind == TYPE_CHAR || type_is_integer(from));
}
