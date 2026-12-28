#include "src/codegen/alloc.h"

#include "block_escape.h"

// Single funnel point for every heap allocation the compiler emits: new(T),
// &StructLiteral{}, slice-literal backing, closure environments,
// escape/capture-promoted locals, map value/key boxing, interface boxing, and
// go-statement argument boxing all used to inline their own copy of "get or
// declare goo_alloc, LLVMBuildCall2, use the raw pointer" — nine near-identical
// copies of the same idiom (see git history pre-dating this helper for the
// scattered originals). Consolidated here so a later arena-region task has
// exactly ONE place to branch `kind` on instead of nine.
//
// Arena-regions Task 3: push `arena` onto codegen->arena_stack. Silently
// drops the push past the fixed depth (matches the loop-context stack's
// depth-32 cap style above) rather than growing — arena nesting this deep
// is not an expected real-world shape. Nothing calls this yet; Task 6's
// `arena{}` block lowering is the first caller.
void codegen_arena_push(CodeGenerator* codegen, LLVMValueRef arena) {
    if (!codegen) return;
    size_t cap = sizeof(codegen->arena_stack) / sizeof(codegen->arena_stack[0]);
    if ((size_t)codegen->arena_depth >= cap) return;
    // Record the loop nesting at push time so a break/continue can free only
    // the arenas pushed inside the loop it exits (see arena_loop_depth's doc).
    codegen->arena_loop_depth[codegen->arena_depth] = codegen->cfctx.loop_depth;
    codegen->arena_stack[codegen->arena_depth++] = arena;
}

// Arena-regions Task 3: pop the innermost active arena. No-op when already
// empty.
void codegen_arena_pop(CodeGenerator* codegen) {
    if (!codegen || codegen->arena_depth <= 0) return;
    codegen->arena_depth--;
}

// Arena-regions Task 3: the innermost active arena's SSA pointer, or NULL
// when no `arena{}` block is currently active. codegen_emit_alloc uses this
// to decide whether to route to goo_arena_alloc or goo_alloc.
LLVMValueRef codegen_arena_current(const CodeGenerator* codegen) {
    if (!codegen || codegen->arena_depth <= 0) return NULL;
    return codegen->arena_stack[codegen->arena_depth - 1];
}

// Arena-regions Task 7c: the testable seam. True iff an allocation for
// `alloc_site` should be routed to the active arena — an arena must be on
// the stack, `kind` must be the (only, today) arena-eligible kind, AND the
// site must not be classified as escaping its enclosing arena block.
// block_escape_site_escapes returns true on a NULL/unknown site, so a NULL
// alloc_site (every call site 7c does not yet classify) or a site outside
// any arena block falls through to false here -> codegen_emit_alloc's heap
// path, unchanged. Touches only arena_stack/arena_depth/block_escape, never
// the builder/module, so it is safe to call on a lightweight CodeGenerator
// built without codegen_new (see arena_routing_test.c).
bool codegen_arena_eligible(const CodeGenerator* codegen, const ASTNode* alloc_site, AllocKind kind) {
    return codegen_arena_current(codegen) != NULL
        && kind == ALLOC_KIND_DEFAULT
        && !block_escape_site_escapes(codegen ? codegen->block_escape : NULL, alloc_site);
}

// `alloc_site` (7c) is the AST node this allocation originates from; NULL
// for any call site block_escape.c does not yet classify — always falls
// through to heap via codegen_arena_eligible's NULL-site miss contract.
// With an empty arena stack (true for every program until Task 6 ships
// `arena{}` syntax) this is byte-identical to the pre-arena goo_alloc-only
// path (verified by the unchanged golden suite).
LLVMValueRef codegen_emit_alloc(CodeGenerator* codegen, LLVMValueRef size, AllocKind kind, const ASTNode* alloc_site) {
    if (!codegen || !size) return NULL;
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef size_type = LLVMInt64TypeInContext(ctx);

    LLVMValueRef current_arena = codegen_arena_current(codegen);
    if (codegen_arena_eligible(codegen, alloc_site, kind)) {
        LLVMTypeRef arena_params[] = { ptr_type, size_type };
        LLVMTypeRef arena_alloc_ty = LLVMFunctionType(ptr_type, arena_params, 2, 0);
        LLVMValueRef arena_alloc_fn = LLVMGetNamedFunction(codegen->module, "goo_arena_alloc");
        if (!arena_alloc_fn) {
            arena_alloc_fn = LLVMAddFunction(codegen->module, "goo_arena_alloc", arena_alloc_ty);
        }
        LLVMValueRef args[] = { current_arena, size };
        return LLVMBuildCall2(codegen->builder, arena_alloc_ty, arena_alloc_fn, args, 2, "arena_alloc");
    }

    LLVMTypeRef alloc_ty = LLVMFunctionType(ptr_type, &size_type, 1, 0);
    LLVMValueRef alloc_fn = LLVMGetNamedFunction(codegen->module, "goo_alloc");
    if (!alloc_fn) alloc_fn = LLVMAddFunction(codegen->module, "goo_alloc", alloc_ty);
    return LLVMBuildCall2(codegen->builder, alloc_ty, alloc_fn, &size, 1, "alloc");
}
