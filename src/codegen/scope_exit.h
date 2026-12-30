// What the code must emit when control leaves a scope: a `return`, a `break`, a `continue`
// or a `goto`. Each of them jumps past the normal end of the blocks around it, so the
// cleanup of these blocks must come before the jump.
//
// A `return` goes through codegen_emit_return, or through codegen_emit_deferred_calls when
// it has no value. A jump inside the function calls the two parts that it needs: the arenas
// and the map iterators. The release of the locals of a loop is in arc_locals.h.
#ifndef SCOPE_EXIT_H
#define SCOPE_EXIT_H

#include "codegen.h"

// Everything that a function does before a `ret`: it ends the map iterators, frees the
// arenas, runs the deferred calls, and releases the objects of its locals, in this order.
void codegen_emit_deferred_calls(CodeGenerator* codegen);
// Leave the function with a result: store it in the named results, run the
// deferred calls, and return what the named results then hold. `value` has the
// function's LLVM return type, or is NULL for a bare `return` of named results.
void codegen_emit_return(CodeGenerator* codegen, LLVMValueRef value);

// Free each active arena that a loop of depth `min_loop_depth` or deeper contains, the
// innermost first. 0 takes every arena of the function.
void scope_exit_free_arenas(CodeGenerator* codegen, int min_loop_depth);
// The same for a `goto`: free each arena that is open here and not at the label, which has
// `target_arena_depth` arenas around it.
void scope_exit_free_arenas_to_depth(CodeGenerator* codegen, int target_arena_depth);

// Ends the map iterators of the range-over-map frames [from_frame, loop_depth),
// innermost first. A non-NULL goto_label skips the frames whose body declares
// that label, because a goto inside the loop does not leave it.
void codegen_emit_map_iter_ends(CodeGenerator* codegen, int from_frame, const char* goto_label);

#endif
