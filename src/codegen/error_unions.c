#include "src/codegen/error_unions.h"
#include "src/codegen/interfaces.h"

// Generate code for creating an error union value from a success value
LLVMValueRef codegen_create_error_union_success(CodeGenerator* codegen, LLVMTypeRef union_type,
                                                LLVMValueRef value) {
    if (!codegen || !union_type || !value) return NULL;
    
    // Error union structure: { i1 is_error, union { value, error } }
    LLVMValueRef error_union = LLVMGetUndef(union_type);
    
    // Set is_error flag to false (0)
    LLVMValueRef is_error_false = LLVMConstInt(LLVMInt1TypeInContext(codegen->context), 0, 0);
    error_union = LLVMBuildInsertValue(codegen->builder, error_union, is_error_false, 0, "error_union.is_error");
    
    // Get the data union type (index 1 in the error union struct)
    LLVMTypeRef data_union_type = LLVMStructGetTypeAtIndex(union_type, 1);
    LLVMValueRef data_union = LLVMGetUndef(data_union_type);

    // Widen or narrow the value to match the slot-0 element type before
    // inserting.  Without this, a narrow integer (e.g. i32 literal `5`)
    // wrapped into a !int64 function (whose value slot is i64) yields an
    // "insertvalue operand type mismatch" that fails `opt --passes=verify`.
    // Mirrors M4's fix in codegen_create_nullable_with_value.  Gate to
    // integer-kind mismatches only; structs and matching widths are untouched.
    {
        LLVMTypeRef value_slot_type = LLVMStructGetTypeAtIndex(data_union_type, 0);
        LLVMTypeRef val_ty          = LLVMTypeOf(value);
        const bool both_integers = (LLVMGetTypeKind(val_ty) == LLVMIntegerTypeKind) &&
                                   (LLVMGetTypeKind(value_slot_type) == LLVMIntegerTypeKind);
        if (both_integers) {
            unsigned from_bits = LLVMGetIntTypeWidth(val_ty);
            unsigned to_bits   = LLVMGetIntTypeWidth(value_slot_type);
            if (from_bits < to_bits) {
                value = LLVMBuildSExt(codegen->builder, value, value_slot_type, "erru_sext");
            } else if (from_bits > to_bits) {
                value = LLVMBuildTrunc(codegen->builder, value, value_slot_type, "erru_trunc");
            } else {
                // The value has the width of the slot already.
            }
        }
    }

    // Insert the value into slot 0 of the data union (success value)
    data_union = LLVMBuildInsertValue(codegen->builder, data_union, value, 0, "data_union.value");
    
    // Insert the data union into the error union
    error_union = LLVMBuildInsertValue(codegen->builder, error_union, data_union, 1, "error_union.data");
    
    return error_union;
}

// Generate code for creating an error union value from an error
LLVMValueRef codegen_create_error_union_error(CodeGenerator* codegen, LLVMTypeRef union_type, 
                                             LLVMValueRef error_value) {
    if (!codegen || !union_type || !error_value) return NULL;
    
    // Error union structure: { i1 is_error, union { value, error } }
    LLVMValueRef error_union = LLVMGetUndef(union_type);
    
    // Set is_error flag to true (1)
    LLVMValueRef is_error_true = LLVMConstInt(LLVMInt1TypeInContext(codegen->context), 1, 0);
    error_union = LLVMBuildInsertValue(codegen->builder, error_union, is_error_true, 0, "error_union.is_error");
    
    // Get the data union type (index 1 in the error union struct)
    LLVMTypeRef data_union_type = LLVMStructGetTypeAtIndex(union_type, 1);
    LLVMValueRef data_union = LLVMGetUndef(data_union_type);
    
    // Insert the error into slot 1 of the data union (error value)
    data_union = LLVMBuildInsertValue(codegen->builder, data_union, error_value, 1, "data_union.error");
    
    // Insert the data union into the error union
    error_union = LLVMBuildInsertValue(codegen->builder, error_union, data_union, 1, "error_union.data");
    
    return error_union;
}

// Generate code to check if an error union contains an error
LLVMValueRef codegen_error_union_is_error(CodeGenerator* codegen, LLVMValueRef error_union) {
    if (!codegen || !error_union) return NULL;
    
    // Extract the is_error flag (index 0)
    return LLVMBuildExtractValue(codegen->builder, error_union, 0, "is_error_check");
}

// Generate code to extract the success value from an error union (assumes no error)
LLVMValueRef codegen_error_union_get_value(CodeGenerator* codegen, LLVMValueRef error_union) {
    if (!codegen || !error_union) return NULL;
    
    // Extract the data union (index 1)
    LLVMValueRef data_union = LLVMBuildExtractValue(codegen->builder, error_union, 1, "data_union");
    
    // Extract the value (index 0 in data union)
    return LLVMBuildExtractValue(codegen->builder, data_union, 0, "success_value");
}

// Generate code to extract the error value from an error union (assumes error)
LLVMValueRef codegen_error_union_get_error(CodeGenerator* codegen, LLVMValueRef error_union) {
    if (!codegen || !error_union) return NULL;
    
    // Extract the data union (index 1)
    LLVMValueRef data_union = LLVMBuildExtractValue(codegen->builder, error_union, 1, "data_union");
    
    // Extract the error (index 1 in data union)
    return LLVMBuildExtractValue(codegen->builder, data_union, 1, "error_value");
}

// Generate code for error propagation in return statements
LLVMValueRef codegen_generate_error_return(CodeGenerator* codegen, LLVMValueRef return_value, 
                                         Type* return_type, Type* function_return_type) {
    if (!codegen || !return_value || !return_type || !function_return_type) return NULL;
    
    // If function returns error union but value is not error union, wrap it
    if (type_is_error_union(function_return_type) && !type_is_error_union(return_type)) {
        LLVMTypeRef error_union_type = codegen_type_to_llvm(codegen, function_return_type);
        LLVMValueRef value = codegen_interface_payload(
            codegen, function_return_type->data.error_union.value_type, return_type, return_value);
        return codegen_create_error_union_success(codegen, error_union_type, value);
    }
    
    // If both are error unions, just return as-is
    return return_value;
}
