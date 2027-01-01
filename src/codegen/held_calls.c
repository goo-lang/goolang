// The order of the calls and the reads. Go runs the calls of an expression first, in
// the order of the source. Then it reads the variables: `x + f()` adds the x that f
// leaves (#686). The Go specification leaves this order open, and Goo follows the Go
// compiler.
//
// codegen_generate_expression does this for each expression, so a statement with one
// expression has nothing to do. It calls codegen_hold_operands, which runs the calls
// and holds their results. The code of the expression is then generated as if it had
// no calls: codegen_generate_expression gives back the held value of a node in place
// of a second call.
//
// A statement with more than one expression holds the calls of all of them itself,
// before it generates the first (codegen_hold_calls). An assignment also finds the
// addresses of its targets after that: `s[i].f = g()` stores into the slice that g
// leaves in s.
//
// evaluation_order.c has the rules: which parts run in the order of the source.
//
// Go also copies some values in the order of the source when it puts them in an
// interface: `f(x == 1, g())` with an `any` parameter compares the x before g. So each
// place with a known type goes through codegen_hold_for, and a map key, which has a
// similar rule, through codegen_hold_key.
//
// The arguments of a print are held in the same way (hold_printed_args), and the tag of
// a switch, which each case reads (codegen_hold_value).

#include "codegen.h"
#include "goo_assert.h"
#include "xalloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/evaluation_order.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <string.h>

#if LLVM_AVAILABLE

typedef struct HeldValue {
    const ASTNode* node;
    ValueInfo* value;
    struct HeldValue* outer;
} HeldValue;

bool codegen_hold_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    ValueInfo* value = codegen_generate_expression(codegen, checker, expr);
    if (!value) {
        return false;
    }
    if (value->is_lvalue) {
        // The address would be read later, after the other calls.
        LLVMTypeRef type = codegen_type_to_llvm(codegen, value->goo_type);
        GOO_ASSERT(type != NULL);
        value->llvm_value = LLVMBuildLoad2(codegen->builder, type, value->llvm_value, "held");
        value->is_lvalue = 0;
    }
    HeldValue* held = xmalloc(sizeof(HeldValue));
    held->node = expr;
    held->value = value;
    held->outer = codegen->held;
    codegen->held = held;
    return true;
}

static const HeldValue* find_held(const CodeGenerator* codegen, const ASTNode* expr) {
    const HeldValue* held = codegen->held;
    while (held && (held->node != expr)) {
        held = held->outer;
    }
    return held;
}

// Holds the value of `expr` when Go evaluates it in the order of the source: with
// `copied`, or as codegen_runs_in_order says. Else holds the calls in its operands.
static bool hold(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr, bool copied) {
    if (!expr || find_held(codegen, expr)) {
        return true;
    }
    if (codegen_runs_in_order(checker, expr)) {
        return codegen_hold_value(codegen, checker, expr);
    }
    // Go copies the value after the calls in its operands.
    return codegen_hold_operands(codegen, checker, expr) &&
           (!copied || codegen_hold_value(codegen, checker, expr));
}

bool codegen_hold_calls(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    return hold(codegen, checker, expr, false);
}

bool codegen_hold_for(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                      const Type* place) {
    if (expr && (expr->type == AST_KEYED_ELEMENT)) {
        expr = ((const KeyedElementNode*)expr)->value;
    }
    const bool boxed = expr && place && (place->kind == TYPE_INTERFACE);
    return hold(codegen, checker, expr, boxed && evaluation_order_copies_to_interface(codegen, expr));
}

bool codegen_hold_key(CodeGenerator* codegen, TypeChecker* checker, ASTNode* key,
                      const Type* map) {
    return hold(codegen, checker, key, evaluation_order_copies_key(codegen, key, map));
}

bool codegen_hold_calls_in_list(CodeGenerator* codegen, TypeChecker* checker, ASTNode* list) {
    for (ASTNode* expr = list; expr; expr = expr->next) {
        if (!codegen_hold_calls(codegen, checker, expr)) {
            return false;
        }
    }
    return true;
}

// The type of an element of a slice or an array, or NULL.
static const Type* element_type(const Type* type) {
    if (!type) {
        return NULL;
    }
    return (type->kind == TYPE_SLICE)   ? type->data.slice.element_type
           : (type->kind == TYPE_ARRAY) ? type->data.array.element_type
                                        : NULL;
}

static bool hold_elements(CodeGenerator* codegen, TypeChecker* checker, ASTNode* elements,
                          const Type* type) {
    for (ASTNode* element = elements; element; element = element->next) {
        if (!codegen_hold_for(codegen, checker, element, element_type(type))) {
            return false;
        }
    }
    return true;
}

// The type of the field that gets value `i` of a struct literal, or NULL.
static const Type* literal_field(const StructLiteralNode* literal, const Type* type, size_t i) {
    const StructField* fields = type->data.struct_type.fields;
    const size_t count = type->data.struct_type.field_count;
    if (!literal->is_keyed) {
        return (i < count) ? fields[i].type : NULL;
    }
    for (size_t f = 0; f < count; f++) {
        if (strcmp(fields[f].name, literal->field_names[i]) == 0) {
            return fields[f].type;
        }
    }
    return NULL;
}

static bool hold_literal(CodeGenerator* codegen, TypeChecker* checker,
                         const StructLiteralNode* literal) {
    const Type* type = codegen_resolve_type(codegen, literal->base.node_type);
    if (!type || (type->kind != TYPE_STRUCT)) {
        // `{a, b}` in a slice of slices has the type of a slice.
        return hold_elements(codegen, checker, literal->field_values, type);
    }
    size_t i = 0;
    for (ASTNode* value = literal->field_values; value; value = value->next) {
        if (!codegen_hold_for(codegen, checker, value, literal_field(literal, type, i))) {
            return false;
        }
        i++;
    }
    return true;
}

// The number of parameters before the first argument: 1 for a method, whose type starts
// with the receiver, and 0 for a function, a method of an interface and a field.
static size_t receiver_count(TypeChecker* checker, const CallExprNode* call) {
    if (call->function->type != AST_SELECTOR_EXPR) {
        return 0;
    }
    const SelectorExprNode* callee = (const SelectorExprNode*)call->function;
    const Type* base = callee->expr->node_type;
    if (base && (base->kind == TYPE_POINTER)) {
        base = base->data.pointer.pointee_type;
    }
    const char* name = base ? type_receiver_name(base) : NULL;
    char* mangled = name ? type_method_mangled_name(name, callee->selector) : NULL;
    const Variable* method =
        mangled ? type_checker_lookup_method(checker, base, callee->selector, mangled) : NULL;
    free(mangled);
    return (method && (method->type == callee->base.node_type)) ? 1U : 0U;
}

// The type of the place for argument `i` of a call, or NULL. `i` counts the receiver.
static const Type* argument_place(const CallExprNode* call, size_t i) {
    const Type* callee = call->function->node_type;
    if (!callee || (callee->kind != TYPE_FUNCTION) || !callee->data.function.param_types) {
        return NULL;
    }
    const size_t count = callee->data.function.param_count;
    Type* const* types = callee->data.function.param_types;
    if (callee->data.function.is_variadic && !call->has_spread && (count > 0U) &&
        (i + 1U >= count)) {
        return element_type(types[count - 1U]);
    }
    return (i < count) ? types[i] : NULL;
}

// The arguments of a print. The calls run first, in the order of the source, together
// with the values that Go copies. Then the other arguments are read, so a bad index stops
// the program before anything is printed.
static bool hold_printed_args(CodeGenerator* codegen, TypeChecker* checker, ASTNode* args) {
    for (ASTNode* arg = args; arg; arg = arg->next) {
        if (!hold(codegen, checker, arg, evaluation_order_copies_to_interface(codegen, arg))) {
            return false;
        }
    }
    for (ASTNode* arg = args; arg; arg = arg->next) {
        if ((arg->type != AST_LITERAL) && !codegen_hold_value(codegen, checker, arg)) {
            return false;
        }
    }
    return true;
}

bool codegen_hold_args(CodeGenerator* codegen, TypeChecker* checker, const CallExprNode* call) {
    if (!call->args) {
        return true;
    }
    if (codegen_call_boxes_args(call)) {
        return hold_printed_args(codegen, checker, call->args);
    }
    size_t i = receiver_count(checker, call);
    for (ASTNode* arg = call->args; arg; arg = arg->next) {
        if (!codegen_hold_for(codegen, checker, arg, argument_place(call, i))) {
            return false;
        }
        i++;
    }
    return true;
}

bool codegen_hold_operands(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    ASTNode** constant = ast_constant_slot(expr);
    if (constant && *constant) {
        // The literal of the value takes the place of the expression, so no operand runs.
        return true;
    }
    switch (expr->type) {
        case AST_IDENTIFIER:
        case AST_LITERAL:
        case AST_FUNC_LIT:
            return true;
        case AST_SELECTOR_EXPR:
            return codegen_hold_calls(codegen, checker, ((SelectorExprNode*)expr)->expr);
        case AST_INDEX_EXPR: {
            const IndexExprNode* index = (const IndexExprNode*)expr;
            const Type* base = index->expr->node_type;
            return codegen_hold_calls(codegen, checker, index->expr) &&
                   ((base && (base->kind == TYPE_MAP))
                        ? codegen_hold_key(codegen, checker, index->index, base)
                        : codegen_hold_calls(codegen, checker, index->index));
        }
        case AST_STRUCT_LITERAL:
            return hold_literal(codegen, checker, (const StructLiteralNode*)expr);
        case AST_SLICE_EXPR:
            return hold_elements(codegen, checker, ((const SliceLitNode*)expr)->elements,
                                 expr->node_type);
        case AST_ARRAY_LITERAL:
            return hold_elements(codegen, checker, ((const ArrayLitNode*)expr)->elements,
                                 expr->node_type);
        case AST_UNARY_EXPR:
            return codegen_hold_calls(codegen, checker, ((const UnaryExprNode*)expr)->operand);
        case AST_POSTFIX_EXPR:
            return codegen_hold_calls(codegen, checker, ((const PostfixExprNode*)expr)->operand);
        case AST_TYPE_ASSERT:
            return codegen_hold_calls(codegen, checker, ((const TypeAssertNode*)expr)->expr);
        case AST_SLICE_CONVERSION:
            return codegen_hold_calls(codegen, checker, ((const SliceConvNode*)expr)->operand);
        case AST_BINARY_EXPR: {
            const BinaryExprNode* binary = (const BinaryExprNode*)expr;
            if ((binary->operator == TOKEN_AND) || (binary->operator == TOKEN_OR)) {
                // The right side runs only after the test of the left side.
                codegen->calls_held = false;
                return true;
            }
            return codegen_hold_calls(codegen, checker, binary->left) &&
                   codegen_hold_calls(codegen, checker, binary->right);
        }
        case AST_SLICE_INDEX_EXPR: {
            const SliceIndexExprNode* slice = (const SliceIndexExprNode*)expr;
            return codegen_hold_calls(codegen, checker, slice->expr) &&
                   codegen_hold_calls(codegen, checker, slice->low) &&
                   codegen_hold_calls(codegen, checker, slice->high);
        }
        case AST_CALL_EXPR: {
            const CallExprNode* call = (const CallExprNode*)expr;
            return codegen_hold_calls(codegen, checker, call->function) &&
                   codegen_hold_args(codegen, checker, call);
        }
        default:
            // The parts of a catch, a match and a map literal do not all run, or one part
            // runs after another. So each part holds its own calls. A type, which can be
            // an argument of make, has none.
            codegen->calls_held = false;
            return true;
    }
}

ValueInfo* codegen_held_value(const CodeGenerator* codegen, const ASTNode* expr) {
    const HeldValue* held = find_held(codegen, expr);
    return held ? value_info_new(NULL, held->value->llvm_value, held->value->goo_type) : NULL;
}

void codegen_resolve_held_type(CodeGenerator* codegen, const ASTNode* expr) {
    for (HeldValue* held = codegen->held; held != NULL; held = held->outer) {
        if (held->node == expr) {
            held->value->goo_type = codegen_instance_type(codegen, held->value->goo_type);
            return;
        }
    }
}

void codegen_drop_held(CodeGenerator* codegen, const struct HeldValue* outer) {
    while (codegen->held != outer) {
        HeldValue* held = codegen->held;
        codegen->held = held->outer;
        value_info_free(held->value);
        free(held);
    }
}

#endif
