#include "src/codegen/function_frame.h"
#include "src/codegen/values.h"
#include "value_scope.h"
#include "xalloc.h"
#include <llvm-c/Core.h>
#include <stdlib.h>

#if LLVM_AVAILABLE

FunctionInfo* function_info_new(const char* name, LLVMValueRef function, Type* goo_type) {
    // calloc, not malloc: function_info_free() frees arc_release_slots, which
    // was otherwise defined only once codegen_enter_function() ran.
    FunctionInfo* info = xcalloc(1, sizeof(FunctionInfo));
    if (!info) return NULL;
    
    info->name = name ? xstrdup(name) : NULL;
    info->function = function;
    info->function_type = LLVMGetElementType(LLVMTypeOf(function));
    info->goo_type = goo_type;
    
    info->entry_block = NULL;
    info->exit_block = NULL;
    info->return_value = NULL;
    
    info->locals = NULL;
    info->local_count = 0;
    info->local_capacity = 0;

    info->named_results = NULL;
    info->named_result_count = 0;

    info->deferred_count = 0;

    info->has_defer = 0;
    info->defer_inline_env = 0;
    info->defer_inline_push = 0;
    info->defer_frame = NULL;

    return info;
}

void function_info_free(FunctionInfo* info) {
    if (info) {
        // T4: the slots are LLVM values; the names are ours.
        for (size_t i = 0; i < info->arc_release_count; i++) {
            free(info->arc_release_slots[i].name);
        }
        free(info->arc_release_slots);
        info->arc_release_slots = NULL;
        info->arc_release_count = 0;
        info->arc_release_capacity = 0;
    }
    if (!info) return;
    
    free(info->name);

    for (size_t i = 0; i < info->named_result_count; i++) {
        free(info->named_results[i].name);
    }
    free(info->named_results);

    if (info->locals) {
        for (size_t i = 0; i < info->local_count; i++) {
            if (info->locals[i]) {
                value_info_free(info->locals[i]);
            }
        }
        free(info->locals);
    }
    
    free(info);
}

int codegen_enter_function(CodeGenerator* codegen, FunctionInfo* func_info) {
    if (!codegen || !func_info) return 0;

    codegen->current_function = func_info->function;
    codegen->current_function_info = func_info;
    // Capture the current value table position — anything added past
    // this point belongs to this function and gets cleared on exit.
    // Codegen hardening R2a: the mark is read via vscope_enter, but kept in
    // this field (not a local) because codegen_generate_func_lit's nested-
    // emission save/restore needs to snapshot/restore it across a nested
    // codegen_enter_function/codegen_exit_function pair — see
    // include/value_scope.h.
    codegen->value_table_function_start = vscope_enter(codegen);
    // T4: each function collects its own release slots. FunctionInfo is per
    // function, so a nested function literal cannot inherit its parent's list.
    func_info->arc_release_slots = NULL;
    func_info->arc_release_count = 0;
    func_info->arc_release_capacity = 0;

    // gofmt-syntax-b Task 2: this function's goto-label table starts empty
    // — the previous function's labels/blocks must not leak in (blocks are
    // created once and never popped, unlike the loop stack, so this reset
    // has to be explicit; see ControlFlowContext's doc comment,
    // codegen_cfctx.h). Codegen hardening R1: cfctx_reset is exactly
    // `cfctx->goto_label_count = 0` — same effect as before, named so a
    // future per-function-reset addition to ControlFlowContext has one
    // call site to extend instead of a field write to remember to add here.
    cfctx_reset(&codegen->cfctx);

    return 1;
}

void codegen_exit_function(CodeGenerator* codegen) {
    if (!codegen) return;

    // Truncate the value table back to its pre-function size so this
    // function's locals don't leak into the next function's lookups.
    // Per-info free isn't done here because value_info_free's call
    // pattern in this codebase is inconsistent — the entries stay
    // logically dead and will be overwritten by future adds.
    vscope_exit(codegen, codegen->value_table_function_start);

    codegen->current_function = NULL;
    codegen->current_function_info = NULL;
}

#endif // LLVM_AVAILABLE
