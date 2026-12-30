#include "src/codegen/element_access.h"

// arc-17: emit an INLINE `index >= length` compare + conditional branch to a
// cold fail block that calls the noreturn goo_bounds_fail(index, length,
// file, line), instead of an opaque unconditional call into
// goo_bounds_check. Negative indices SExt to a huge unsigned value and so
// also fail the UNSIGNED comparison below — identical semantics to the old
// runtime-side `size_t index >= length` check (see goo_bounds_fail's
// comment in runtime.c). The old shape put the compare inside a prebuilt
// (non-LTO'd) archive, so no attribute set on the always-executed call
// could tell LLVM's O2 pipeline the common case was branch-free; this
// shape makes the branch visible to the Goo module's own optimizer, and
// the callee attributes (noreturn/cold/nounwind, runtime_functions.def)
// mark the rare edge as unlikely and side-effect-terminal.
//
// Splits the current block: the builder is left positioned in the new
// "continue" block on return, so every call site below this point in the
// caller's original block keeps working unchanged.
void codegen_emit_bounds_check(CodeGenerator* codegen, LLVMValueRef index,
                               LLVMValueRef length, ASTNode* expr) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_bounds_fail");
    // Known footgun (arc-17 review): if goo_bounds_fail was never declared,
    // indexing is silently UNGUARDED. runtime_functions_declare
    // always declares it today; anyone changing that wiring must not rely
    // on this best-effort return.
    if (!fn) return;  // no symbol: index unguarded (best-effort)
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef idx64 = index;
    unsigned iw = LLVMGetIntTypeWidth(LLVMTypeOf(index));
    // Callers must pre-widen via codegen_widen_index (which picks ZExt vs
    // SExt by the index's SIGNEDNESS); this fallback is defensive-only and
    // sign-extends blindly — a raw unsigned narrow index passed here would
    // be mis-extended. All current callers arrive already at i64.
    if (iw < 64U) {
        idx64 = LLVMBuildSExt(codegen->builder, index, i64, "bc_idx");
    } else if (iw > 64U) {
        idx64 = LLVMBuildTrunc(codegen->builder, index, i64, "bc_idx");
    } else {
        // The index has 64 bits already.
    }

    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntUGE, idx64, length, "bc_cond");

    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMBasicBlockRef fail_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "bounds_fail");
    LLVMBasicBlockRef cont_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "bounds_ok");
    LLVMBuildCondBr(codegen->builder, cond, fail_bb, cont_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, fail_bb);
    LLVMValueRef file = LLVMBuildGlobalStringPtr(codegen->builder,
        expr->pos.filename ? expr->pos.filename : "<input>", "bc_file");
    LLVMValueRef line = LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                                     (unsigned long long)expr->pos.line, 0);
    LLVMValueRef args[4] = { idx64, length, file, line };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 4, "");
    LLVMBuildUnreachable(codegen->builder);

    LLVMPositionBuilderAtEnd(codegen->builder, cont_bb);
}

// Widen an integer index to a 64-bit offset with the correct signedness. Go
// array/string/slice indices are non-negative offsets, so an UNSIGNED narrow
// index (e.g. a uint8 of 255, as in the math/bits table lookup len8tab[x]) must
// be ZERO-extended. LLVM's GEP default sign-extends, turning 255 into -1 and
// reading before the buffer — the silent bug the table probe exposed. Signed
// indices sign-extend (a genuinely negative index is a bounds panic, not a
// wrap). The result feeds every element GEP and the bounds check, so they agree.
LLVMValueRef codegen_widen_index(CodeGenerator* codegen, const ValueInfo* idx) {
    LLVMValueRef v = idx->llvm_value;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef vt = LLVMTypeOf(v);
    if (vt == i64) return v;
    unsigned w = LLVMGetIntTypeWidth(vt);
    if (w > 64U) { return LLVMBuildTrunc(codegen->builder, v, i64, "idx.trunc"); }
    const bool is_unsigned = idx->goo_type && !type_is_signed(idx->goo_type);
    return is_unsigned ? LLVMBuildZExt(codegen->builder, v, i64, "idx.zext")
                       : LLVMBuildSExt(codegen->builder, v, i64, "idx.sext");
}

// LLVM splits the store of a whole array into one node for each element, and
// its backend crashes on a large one. A memset has no such limit.
#define MEMSET_MIN_BYTES 1024U

void codegen_build_store(CodeGenerator* codegen, LLVMValueRef value, LLVMValueRef ptr) {
    LLVMTypeRef type = LLVMTypeOf(value);
    LLVMTypeKind kind = LLVMGetTypeKind(type);
    const bool is_aggregate = (kind == LLVMArrayTypeKind) || (kind == LLVMStructTypeKind);
    if (is_aggregate && LLVMIsConstant(value) && LLVMIsNull(value)) {
        unsigned long long bytes =
            LLVMABISizeOfType(LLVMGetModuleDataLayout(codegen->module), type);
        if (bytes >= MEMSET_MIN_BYTES) {
            LLVMBuildMemSet(codegen->builder, ptr,
                            LLVMConstInt(LLVMInt8TypeInContext(codegen->context), 0, 0),
                            LLVMConstInt(LLVMInt64TypeInContext(codegen->context), bytes, 0), 1);
            return;
        }
    }
    LLVMBuildStore(codegen->builder, value, ptr);
}
