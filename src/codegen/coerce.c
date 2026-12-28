#include "src/codegen/coerce.h"

LLVMValueRef codegen_drop_zero_sign(LLVMValueRef value) {
    if (!value || !LLVMIsAConstantFP(value)) { return value; }
    LLVMBool loses_info = 0;
    const double number = LLVMConstRealGetDouble(value, &loses_info);
    return (number == 0.0) ? LLVMConstReal(LLVMTypeOf(value), 0.0) : value;
}

LLVMValueRef codegen_coerce_to_type(CodeGenerator* codegen, LLVMValueRef v,
                                    int src_signed, LLVMTypeRef to) {
    LLVMTypeRef from = LLVMTypeOf(v);
    if (from == to) return v;
    LLVMTypeKind fk = LLVMGetTypeKind(from), tk = LLVMGetTypeKind(to);
    const bool f_is_fp = (fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind);
    const bool t_is_fp = (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind);
    if (fk == LLVMIntegerTypeKind && tk == LLVMIntegerTypeKind) {
        unsigned fb = LLVMGetIntTypeWidth(from), tb = LLVMGetIntTypeWidth(to);
        if (fb < tb) return src_signed
            ? LLVMBuildSExt(codegen->builder, v, to, "coerce_sext")
            : LLVMBuildZExt(codegen->builder, v, to, "coerce_zext");
        if (fb > tb) return LLVMBuildTrunc(codegen->builder, v, to, "coerce_trunc");
        return v;
    }
    if (fk == LLVMIntegerTypeKind && t_is_fp) return src_signed
        ? LLVMBuildSIToFP(codegen->builder, v, to, "coerce_sitofp")
        : LLVMBuildUIToFP(codegen->builder, v, to, "coerce_uitofp");
    if (f_is_fp && t_is_fp) {
        // float32<->float64 only; kind order: Float < Double.
        if (fk == LLVMFloatTypeKind && tk == LLVMDoubleTypeKind)
            return LLVMBuildFPExt(codegen->builder, v, to, "coerce_fpext");
        if (fk == LLVMDoubleTypeKind && tk == LLVMFloatTypeKind)
            // Go narrows only a constant here, and `-1e-50` is 0 in a float32.
            return codegen_drop_zero_sign(LLVMBuildFPTrunc(codegen->builder, v, to, "coerce_fptrunc"));
    }
    return v;
}
