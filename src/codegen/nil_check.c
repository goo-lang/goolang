#include "src/codegen/nil_check.h"

#if LLVM_AVAILABLE

// ADR 0001: emit an INLINE `ptr == null` compare + conditional branch to a
// cold fail block calling the noreturn goo_nil_deref_fail(file, line) —
// the shape of codegen_emit_bounds_check (composite_codegen.c), applied to
// nil. Sites: unary *p read/write, struct-field access through a pointer (read + lvalue paths —
// which also covers a nil RECEIVER whose method touches fields, since that
// panic happens at the field selector inside the method body, Go-parity),
// interface dispatch (vtable null), and error(nil).Error(). The cond
// variant exists because two sites (interface vtable, error handle) start
// from an extracted value or an existing i1 rather than a raw pointer.
//
// Splits the current block; the builder is left in the continue block.
// Position-taking core. Split out for the interface-embedding thunk
// (interface_codegen.c's build_thunk), which must nil-check the embedded
// interface field but synthesizes a function body and so has no ASTNode to
// carry a position — only the Position it was handed. Copying the check
// there instead would have made a fourth emission site of a
// deliberately-single-owner helper.
void codegen_emit_nil_check_cond_pos(CodeGenerator* codegen, LLVMValueRef is_nil,
                                     Position pos) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_nil_deref_fail");
    // Same known footgun as bounds: no symbol -> unguarded (best-effort).
    // codegen_declare_runtime_functions always declares it.
    if (!fn) return;

    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMBasicBlockRef fail_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "nil_fail");
    LLVMBasicBlockRef cont_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "nil_ok");
    LLVMBuildCondBr(codegen->builder, is_nil, fail_bb, cont_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, fail_bb);
    LLVMValueRef file = LLVMBuildGlobalStringPtr(codegen->builder,
        pos.filename ? pos.filename : "<input>", "nil_file");
    LLVMValueRef line = LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                                     (unsigned long long)pos.line, 0);
    LLVMValueRef args[2] = { file, line };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 2, "");
    LLVMBuildUnreachable(codegen->builder);

    LLVMPositionBuilderAtEnd(codegen->builder, cont_bb);
}

void codegen_emit_nil_check_cond(CodeGenerator* codegen, LLVMValueRef is_nil,
                                 ASTNode* expr) {
    codegen_emit_nil_check_cond_pos(codegen, is_nil, expr->pos);
}

void codegen_emit_nil_check(CodeGenerator* codegen, LLVMValueRef ptr,
                            ASTNode* expr) {
    if (!ptr) return;
    LLVMValueRef is_nil = LLVMBuildICmp(codegen->builder, LLVMIntEQ, ptr,
                                        LLVMConstNull(LLVMTypeOf(ptr)), "nil_cond");
    codegen_emit_nil_check_cond(codegen, is_nil, expr);
}

#endif // LLVM_AVAILABLE
