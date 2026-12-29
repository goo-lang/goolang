// The memory of a lowered allocation: the stack of the open arenas, and the choice between an
// arena and the heap.
#ifndef ALLOC_H
#define ALLOC_H

#include "codegen.h"

// Arena-regions Task 3: push/pop/current for codegen->arena_stack. Stack
// discipline only (push on `arena{}` entry, pop on exit — Task 6); current
// returns NULL when the stack is empty (arena_depth == 0), which is what
// keeps codegen_emit_alloc on the goo_alloc path when no arena is active.
void codegen_arena_push(CodeGenerator* codegen, LLVMValueRef arena);
void codegen_arena_pop(CodeGenerator* codegen);
LLVMValueRef codegen_arena_current(const CodeGenerator* codegen);

// Arena-regions Task 7c: true iff an allocation for `alloc_site` should be
// routed to the active arena rather than the heap. Touches only
// arena_stack/arena_depth/block_escape — never the builder/module — so it
// is safe to call against a lightweight (non-LLVM-initialized)
// CodeGenerator, which is exactly what arena_routing_test.c does. `kind`
// must be ALLOC_KIND_DEFAULT (the only arena-eligible kind today) and
// `alloc_site` must not be classified as escaping its enclosing arena block
// (block_escape_site_escapes — conservatively true on a NULL/unknown site,
// so an unclassified site or a NULL alloc_site falls through to heap).
bool codegen_arena_eligible(const CodeGenerator* codegen, const ASTNode* alloc_site, AllocKind kind);

// Single funnel for every direct goo_alloc call site (new(T), &StructLiteral,
// slice-literal backing, closure env, escape-promoted locals, map value/key
// boxing, interface boxing, go-arg boxing). When `alloc_site` is arena-
// eligible (codegen_arena_eligible), routes to goo_arena_alloc instead of
// goo_alloc. `alloc_site` is the AST node the allocation originates from (NULL
// for any call site not yet classified by block_escape.c — always falls
// through to heap).
LLVMValueRef codegen_emit_alloc(CodeGenerator* codegen, LLVMValueRef size, AllocKind kind, const ASTNode* alloc_site);

#endif
