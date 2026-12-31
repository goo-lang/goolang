// A package variable with a constant initial value is data in the object. It costs no code at
// start, and a freestanding object can have it. The lookup tables of the library (bits, utf8,
// math) use this. An instruction needs a function, and there is none here, so each value must
// become a constant with no instruction.

#include "src/codegen/static_data.h"

#include "src/codegen/values.h"
#include "src/types/const_fold.h"

#include <string.h>

#if LLVM_AVAILABLE

// The field that value `index` of a struct literal fills, or NULL.
static const StructField* literal_field(const StructLiteralNode* literal, const Type* type, size_t index) {
    const StructField* fields = type->data.struct_type.fields;
    const size_t count = type->data.struct_type.field_count;
    if (!literal->field_names) {
        return (index < count) ? &fields[index] : NULL;
    }
    for (size_t i = 0; i < count; i++) {
        if (strcmp(fields[i].name, literal->field_names[index]) == 0) {
            return &fields[i];
        }
    }
    return NULL;
}

// The type of the place in `composite` that gets the element `index`, or NULL when it is not
// known here.
static Type* element_place(const ASTNode* composite, const Type* type, size_t index) {
    if (!type) {
        return NULL;
    }
    if (type->kind == TYPE_SLICE) {
        return type->data.slice.element_type;
    }
    if (type->kind == TYPE_ARRAY) {
        return type->data.array.element_type;
    }
    if (type->kind != TYPE_STRUCT || composite->type != AST_STRUCT_LITERAL) {
        return NULL;
    }
    const StructField* field = literal_field((const StructLiteralNode*)composite, type, index);
    return field ? field->type : NULL;
}

static bool is_nil(const ASTNode* value) {
    return value->type == AST_LITERAL && ((const LiteralNode*)value)->literal_type == TOKEN_NIL;
}

// True when `value` gets a method table and a box on its way into `place`. Only the start code
// can make these. A nil interface is all zero, and it is a constant.
static bool needs_interface_box(const ASTNode* value, const Type* place) {
    return place && place->kind == TYPE_INTERFACE && !is_nil(value);
}

// Does `value` name a constant that is a global with a value? The code of a name reads that
// value with no load. This is the case of a typed float and of a bool, which have no fold.
static bool names_constant_global(CodeGenerator* codegen, const ASTNode* value) {
    if (value->type != AST_IDENTIFIER) {
        return false;
    }
    const ValueInfo* named = codegen_lookup_value(codegen, ((const IdentifierNode*)value)->name);
    if (!named || named->is_lvalue || !named->llvm_value ||
        !LLVMIsAGlobalVariable(named->llvm_value) || !LLVMIsGlobalConstant(named->llvm_value)) {
        return false;
    }
    LLVMValueRef constant = LLVMGetInitializer(named->llvm_value);
    return constant && LLVMIsConstant(constant);
}

// Does `value` have a constant value for the place? The first question gives it the literal.
static bool has_constant_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value, Type* place) {
    ASTNode** literal = ast_constant_slot(value);
    if (literal && !*literal) {
        *literal = goo_constant_literal_of(checker, value, place ? place : value->node_type);
    }
    return (literal && *literal) || names_constant_global(codegen, value);
}

static bool is_static(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value, Type* place);

static bool all_are_static(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* composite,
                           ASTNode* elements, const Type* place) {
    const Type* type = composite->node_type ? composite->node_type : place;
    // The code of an enum value stores the tag and the payload in a stack slot, and only a
    // function has one.
    if (type && type->kind == TYPE_ENUM) {
        return false;
    }
    size_t index = 0;
    for (ASTNode* e = elements; e; e = e->next) {
        if (!is_static(codegen, checker, e, element_place(composite, type, index))) {
            return false;
        }
        index++;
    }
    return true;
}

static bool is_static(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value, Type* place) {
    if (needs_interface_box(value, place)) {
        return false;
    }
    switch (value->type) {
        case AST_LITERAL:
            return true;
        case AST_KEYED_ELEMENT: {
            const KeyedElementNode* keyed = (const KeyedElementNode*)value;
            uint64_t key = 0;
            return goo_fold_const_int(keyed->key, &key) && is_static(codegen, checker, keyed->value, place);
        }
        case AST_SLICE_EXPR:
            return all_are_static(codegen, checker, value, ((const SliceLitNode*)value)->elements, place);
        case AST_ARRAY_LITERAL:
            return all_are_static(codegen, checker, value, ((const ArrayLitNode*)value)->elements, place);
        case AST_STRUCT_LITERAL:
            return all_are_static(codegen, checker, value, ((const StructLiteralNode*)value)->field_values, place);
        default:
            return has_constant_value(codegen, checker, value, place);
    }
}

bool codegen_value_is_static_data(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value,
                                  Type* type) {
    if (!value || is_nil(value)) {
        return true;
    }
    // A value in a nullable needs a conversion to its type and a flag, and only the start code
    // makes them (codegen_create_nullable_with_value).
    if (type && type->kind == TYPE_NULLABLE) {
        return false;
    }
    return is_static(codegen, checker, value, type);
}

#endif // LLVM_AVAILABLE
