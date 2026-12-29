// The release of the heap objects that the locals of a function own (ARC, on by default).
//
// The release plan (release_decision.h) decides WHICH locals own their object. This module
// records the slot of each one, and emits the release when a store replaces the value and
// when the scope ends. A slot that the plan or this module does not know has no release: a
// leak, and never a use after free.
#ifndef ARC_LOCALS_H
#define ARC_LOCALS_H

#include "codegen.h"

// The key of the current function in the release plan, or NULL if the plan does not have it.
const char* codegen_plan_key(const CodeGenerator* codegen);

// T4: record `info`'s slot for release, if the release plan approves it. The
// release is at the end of the iteration for a local that a loop declares, and at
// function exit for each other local. Called from vscope_add, the single point
// every local binding passes through. A no-op when there is no plan
// (GOO_ARC_RELEASE=0), when the plan refuses the name, when an address in the
// object can live longer than the variable, or when the slot is not an alloca
// whose shape has a known heap pointer (codegen_arc_classify_heap_field).
void codegen_arc_note_local(CodeGenerator* codegen, ValueInfo* info);

// The same point for a parameter or a named result, called from
// vscope_add_param. It records nothing: the value belongs to the caller. It only
// prints the refusal under GOO_ARC_DEBUG.
void codegen_arc_note_param(const CodeGenerator* codegen, const ValueInfo* info);

// Emit the release of each approved local that was declared at `min_loop_depth` or
// deeper. 0 takes every one. Function exit calls it AFTER the deferred calls.
void codegen_arc_release_scope(CodeGenerator* codegen, int min_loop_depth);
// The same at the end of a loop iteration. `min_loop_depth` is the depth of the loop that
// the code leaves, and it must be 1 or more. Not for a function exit.
void codegen_emit_loop_scope_releases(CodeGenerator* codegen, int min_loop_depth);

#if LLVM_AVAILABLE
// T4, the rebound half: release what `slot` holds immediately BEFORE a store
// overwrites it. This is the release site condition 4 used to say did not exist.
//
// A NO-OP unless the plan approved that exact slot -- the lookup is by identity
// against arc_release_slots, which is filled only for locals whose verdict is
// RELEASE_OK. Call it AFTER the right-hand side is evaluated and immediately
// before the store; see the definition for why that order is the safe one.
void codegen_arc_release_before_store(CodeGenerator* codegen, LLVMValueRef slot);

// T4, the self-append half: at `L = append(L, ...)`, release the array the
// append replaced, if it replaced one. goo_slice_append never frees the old
// array, because other slices may share it; only an APPROVED slot proves that
// none do (condition 7, release_decision.c). A NO-OP for any other slot, which
// leaves the old array live. `new_value` is the append's result header and
// `local` is L's name, for the GOO_ARC_DEBUG line only. Call it immediately
// before the store, while the slot still holds the old header.
void codegen_arc_release_replaced_buffer(CodeGenerator* codegen, LLVMValueRef slot,
                                         LLVMValueRef new_value, const char* local);

// T4 in two steps, for a statement with more than one store. `take` goes in the
// place of the two functions above, immediately before the store, and copies the
// old value; codegen_arc_release_replaced releases it after the last store.
typedef struct {
    ArcReleaseSite site;    // site.slot is NULL when there is nothing to release
    LLVMValueRef appended;  // the result of a self-append, else NULL
    const char* local;      // borrowed, for the GOO_ARC_DEBUG line only
} ArcReplaced;
ArcReplaced codegen_arc_take_replaced(CodeGenerator* codegen, LLVMValueRef slot);
ArcReplaced codegen_arc_take_replaced_buffer(CodeGenerator* codegen, LLVMValueRef slot,
                                             LLVMValueRef new_value, const char* local);
void codegen_arc_release_replaced(CodeGenerator* codegen, ArcReplaced* taken);

// The address that holds the heap object of `site`, or NULL if it has no address.
LLVMValueRef codegen_arc_site_object_addr(CodeGenerator* codegen, const ArcReleaseSite* site);
// Emit one release of `obj`, with the runtime destructor `dtor` or NULL. False: nothing
// was emitted, so the object leaks.
bool codegen_arc_release_object(CodeGenerator* codegen, LLVMValueRef obj, const char* dtor);
#endif

#endif
