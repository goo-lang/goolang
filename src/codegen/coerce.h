// The conversion of a value to an LLVM type, and the rule for the sign of a constant zero.
#ifndef COERCE_H
#define COERCE_H

#include "codegen.h"

// Coerce a VALUE to the target LLVM type using the source type's
// signedness — the single home for the width-coercion rule that was
// previously inlined (and repeatedly re-broken) at the var-decl,
// literal-element, append, and channel-send sites:
//   int -> int      : SExt/ZExt by src_signed when widening, Trunc when narrowing
//   int -> float    : SIToFP/UIToFP by src_signed
//   float -> float  : FPExt widening, FPTrunc narrowing
// Anything else (matching types, aggregates, pointers) returns v unchanged.
// REQUIRES a positioned builder — only valid on local/function codegen paths.
// Constant/global paths (e.g. folded literals) must keep their
// LLVMConstInt/LLVMConstReal rebuilds instead of calling this.
LLVMValueRef codegen_coerce_to_type(CodeGenerator* codegen, LLVMValueRef v,
                                    int src_signed, LLVMTypeRef to);

// `value`, or 0.0 if it is the LLVM constant -0.0, which no Go constant can be.
LLVMValueRef codegen_drop_zero_sign(LLVMValueRef value);

#endif
