#include "src/codegen/local_slots.h"
#include "src/codegen/alloc.h"
#include "src/codegen/escape_prepass.h"
#include "src/codegen/no_heap.h"

// Allocate storage for a named local: heap (goo_alloc, leaked) if the local
// is EITHER address-escape-promoted (escape_prepass_promotes, name-based,
// `force_promote=0` callers) OR forced by the caller (Closures Task 2: a
// var-decl/param whose VarDeclNode->is_captured is set — a nested func
// literal reads or writes it, so its slot must outlive this frame; see
// codegen_alloc_local's callers in codegen_generate_var_decl/
// store_parameter/bind_named_result/codegen_generate_func_lit). Else a stack
// entry alloca. Under opaque pointers both return `ptr`, so all downstream
// loads/stores (which carry explicit types via ValueInfo->goo_type, never
// LLVMGetAllocatedType) are unchanged — this is the design's core
// "uniformity trick": a promoted slot's value-table entry is IDENTICAL in
// shape (a `ptr`, is_lvalue=1) to an alloca'd one.
//
// A promoted slot is never freed. ARC's release path acts only on an alloca
// slot (codegen_arc_note_local), so a promoted slot also gets no release.
LLVMValueRef codegen_alloc_local_promoted(CodeGenerator* codegen, LLVMTypeRef type,
                                          const char* name, int force_promote) {
    if (!force_promote && !escape_prepass_promotes(codegen, name)) {
        return codegen_create_entry_alloca(codegen, type, name);
    }

    // DECL-SITE allocation, for BOTH kinds of promotion. The slot is minted
    // at the declaration (the current insert position), NOT hoisted to the
    // entry block. This is what gives a local declared inside a loop body
    // Go's per-iteration variable semantics: the declaration executes once
    // per iteration, so each iteration's goo_alloc mints a FRESH slot, and
    // each iteration's closure env or `&x` takes that iteration's address
    // (the ONE call instruction yields a different pointer on each dynamic
    // execution, and every in-body use consumes that same dominating SSA
    // value). Entry-hoisting shares ONE slot across all iterations: it gave
    // 6 instead of Go's 3 on the three-closure copy-capture probe, and the
    // C1 fixtures tests/arc_uaf/addr_loop_*.goo and loop_addr_closure.goo
    // pin the same failure for `&x`. Dominance is safe: a declaration
    // lexically precedes every use of its name, so the call instruction
    // dominates all uses the same way the decl's zero-init/initializer store
    // (emitted at this same position by every caller) always has.
    LLVMValueRef slot = codegen_emit_alloc(codegen, LLVMSizeOf(type), ALLOC_KIND_DEFAULT, NULL);
    no_heap_note_local(codegen, slot, name);
    return slot;
}

LLVMValueRef codegen_alloc_local(CodeGenerator* codegen, LLVMTypeRef type, const char* name) {
    return codegen_alloc_local_promoted(codegen, type, name, 0);
}
