// `//goo:noheap`: the proof that a function never allocates or releases memory.
//
// Codegen decides what goes to the heap, so the proof reads the calls that it emitted. While it
// emits a marked function, two notes on these calls keep what only the source says: the position
// of the statement, and the name of a local on the heap.
#ifndef NO_HEAP_H
#define NO_HEAP_H

#include "codegen.h"
#include <stdbool.h>

// The current function is the function of `decl`, which has the directive.
void no_heap_mark_function(CodeGenerator* codegen, const FuncDeclNode* decl);

// In a marked function, gives `pos` to each call that has no position yet.
void no_heap_note_position(CodeGenerator* codegen, Position pos);

// In a marked function, says that `allocation` is the memory of the local `name`.
void no_heap_note_local(CodeGenerator* codegen, LLVMValueRef allocation, const char* name);

// True when no marked function can use the heap. Else an error for each call that can. Call it
// after the last function body and before the optimiser.
bool no_heap_check(CodeGenerator* codegen);

void no_heap_free(CodeGenerator* codegen);

#endif
