// Gives the value of an object that exists before the program starts: an error or a standard file.
#include "codegen.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "object_layout.h"   // GOO_RC_IMMORTAL / GOO_OBJ_HEADER_SIZE, for the headered slice backing
#include "shim_signatures.h"
#include "src/codegen/alloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/element_access.h"
#include "src/codegen/function_values.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/codegen/fixed_values.h"

#if LLVM_AVAILABLE

// The address of the value in a goo_fixed_error or a goo_fixed_file of the runtime. The
// value begins after the header of the object, as it does in memory of goo_alloc.
LLVMValueRef fixed_value_address(CodeGenerator* codegen, const char* symbol) {
    LLVMTypeRef byte = LLVMInt8TypeInContext(codegen->context);
    LLVMValueRef object = LLVMGetNamedGlobal(codegen->module, symbol);
    if (!object) {
        object = LLVMAddGlobal(codegen->module, byte, symbol);
        LLVMSetLinkage(object, LLVMExternalLinkage);
    }
    LLVMValueRef offset = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), GOO_OBJ_HEADER_SIZE, 0);
    return LLVMConstInBoundsGEP2(byte, object, &offset, 1);
}

// An error of the runtime as a value of type `error`.
ValueInfo* codegen_fixed_error_value(CodeGenerator* codegen, const char* symbol, Type* error_type) {
    LLVMValueRef fields[2] = {codegen_nullable_flag_const(codegen, 0), fixed_value_address(codegen, symbol)};
    return value_info_new(NULL, LLVMConstStructInContext(codegen->context, fields, 2, 0), error_type);
}

// The layout is that of goo_fixed_error, but the text is an object of its own. The global
// has an address that counts: two errors with one text are two errors.
ValueInfo* codegen_constant_error_value(CodeGenerator* codegen, const char* text, size_t len,
                                        Type* error_type) {
    LLVMTypeRef word = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef pointer = LLVMPointerTypeInContext(codegen->context, 0);
    LLVMValueRef header[2] = {LLVMConstInt(word, GOO_RC_IMMORTAL, 0), LLVMConstNull(word)};
    LLVMValueRef string = codegen_const_string_value(codegen, text, len);
    LLVMValueRef error[3] = {
        LLVMGetAggregateElement(string, 0),
        LLVMConstInt(LLVMInt32TypeInContext(codegen->context), (unsigned long long)-1, 1),   // as goo_error_wrap
        LLVMConstNull(pointer),
    };
    LLVMValueRef parts[2] = {
        LLVMConstArray(word, header, 2),
        LLVMConstStructInContext(codegen->context, error, 3, 0),
    };
    LLVMValueRef object = LLVMConstStructInContext(codegen->context, parts, 2, 0);
    LLVMValueRef global = LLVMAddGlobal(codegen->module, LLVMTypeOf(object), "error");
    LLVMSetInitializer(global, object);
    LLVMSetGlobalConstant(global, 1);
    LLVMSetLinkage(global, LLVMPrivateLinkage);
    LLVMSetAlignment(global, (unsigned)GOO_OBJ_HEADER_SIZE);

    LLVMValueRef offset = LLVMConstInt(word, GOO_OBJ_HEADER_SIZE, 0);
    LLVMValueRef handle = LLVMConstInBoundsGEP2(LLVMInt8TypeInContext(codegen->context), global,
                                                &offset, 1);
    LLVMValueRef fields[2] = {codegen_nullable_flag_const(codegen, 0), handle};
    return value_info_new(NULL, LLVMConstStructInContext(codegen->context, fields, 2, 0), error_type);
}
#endif
