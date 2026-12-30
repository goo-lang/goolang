// The escape pre-pass: which locals of a function need a slot on the heap.
//
// It answers for ONE function at a time, the last one that escape_prepass_compute read.
#ifndef ESCAPE_PREPASS_H
#define ESCAPE_PREPASS_H

#include "codegen.h"
#include <stdbool.h>

typedef struct EscapePrepass EscapePrepass;

// Read `body` before its code. `decl` is NULL for a function literal: local_escape has no
// verdict for one, so each local with an address goes to the heap.
void escape_prepass_compute(CodeGenerator* codegen, TypeChecker* checker, ASTNode* body,
                            const FuncDeclNode* decl);

// A function literal comes in the middle of another function and has its own pre-pass. Save
// the answers of the outer function before it, and restore them after it. Restore frees `saved`.
EscapePrepass* escape_prepass_save(void);
void escape_prepass_restore(EscapePrepass* saved);

// Must the local `name` live on the heap, because its address may outlive the variable?
bool escape_prepass_promotes(const CodeGenerator* codegen, const char* name);
// Whether a loop variable with a heap slot needs a new one in each iteration.
bool codegen_loop_var_needs_new_slot(const CodeGenerator* codegen, const char* name);
// Whether an address in the object behind the pointer or slice `name` may be in use
// after the variable. codegen_arc_note_local refuses such a variable.
bool codegen_object_address_lives_on(const CodeGenerator* codegen, const char* name);

#endif
