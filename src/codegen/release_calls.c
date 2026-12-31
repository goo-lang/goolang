#include "src/codegen/release_calls.h"

#include "goo_assert.h"

#if LLVM_AVAILABLE
// The function `name` of the runtime, declared in the module if it is not there yet.
static LLVMValueRef runtime_function(CodeGenerator* codegen, const char* name, LLVMTypeRef type) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, name);
    return fn ? fn : LLVMAddFunction(codegen->module, name, type);
}

// goo_release is a no-op on NULL, on goo_zerobase and on an immortal header
// (include/runtime.h), so no guard is emitted for those.
bool codegen_call_release(CodeGenerator* codegen, LLVMValueRef obj, const char* dtor) {
    GOO_ASSERT(obj != NULL);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef one_ptr_ty = LLVMFunctionType(void_ty, &ptr_ty, 1, 0);
    if (!dtor) {
        LLVMValueRef rel = runtime_function(codegen, "goo_release", one_ptr_ty);
        if (!rel) {
            return false;
        }
        LLVMBuildCall2(codegen->builder, one_ptr_ty, rel, &obj, 1, "");
        return true;
    }

    // The object owns CONTENTS that one goo_free cannot reach. The runtime runs
    // the destructor only on the release that takes the count to zero, which is
    // why this is not a clear-then-release pair -- that shape is correct only
    // while every count is 1, and a goroutine's reference makes it 2.
    LLVMTypeRef relw_params[] = { ptr_ty, LLVMPointerType(one_ptr_ty, 0) };
    LLVMTypeRef relw_ty = LLVMFunctionType(void_ty, relw_params, 2, 0);
    LLVMValueRef dfn = runtime_function(codegen, dtor, one_ptr_ty);
    LLVMValueRef relw = runtime_function(codegen, "goo_release_with", relw_ty);
    // No destructor call means no release at all, rather than a release that
    // leaves the contents unreachable.
    if (!dfn || !relw) {
        return false;
    }
    LLVMValueRef args[] = { obj, dfn };
    LLVMBuildCall2(codegen->builder, relw_ty, relw, args, 2, "");
    return true;
}

bool codegen_call_release_elements(CodeGenerator* codegen, LLVMValueRef buffer, LLVMValueRef len,
                                   int64_t stride) {
    GOO_ASSERT(buffer != NULL && len != NULL && stride > 0);
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_slice_release_elems");
    if (!fn) {
        return false;
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef params[] = { LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0), i64, i64 };
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), params, 3, 0);
    LLVMValueRef args[] = { buffer, len, LLVMConstInt(i64, (unsigned long long)stride, 0) };
    LLVMBuildCall2(codegen->builder, fn_ty, fn, args, 3, "");
    return true;
}
#endif
