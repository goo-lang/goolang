#include "src/codegen/arc_locals.h"

#include "escape_core.h"
#include "release_decision.h"
#include "types.h"
#include <stdio.h>
#include <stdlib.h>

const char* codegen_plan_key(const CodeGenerator* codegen) {
    const FunctionInfo* info = codegen->current_function_info;
    return (info && info->is_planned) ? info->name : NULL;
}

#if LLVM_AVAILABLE
// The address that holds the heap object of this site's slot, or NULL.
// field == -1: the slot holds the object pointer. field >= 0: the slot holds a
// fat value and that field holds the object pointer.
LLVMValueRef codegen_arc_site_object_addr(CodeGenerator* codegen, const ArcReleaseSite* site) {
    if (site->field < 0) {
        return site->slot;
    }
    if (!site->slot_ty) {
        return NULL;
    }
    return LLVMBuildStructGEP2(codegen->builder, site->slot_ty, site->slot,
                               (unsigned)site->field, "arc.release.fld");
}

// Emit one release of `obj`, with the destructor `dtor` or none. Returns false
// when nothing was emitted: no destructor call means no release at all, rather
// than a release that leaves the contents unreachable.
//
// goo_release is a no-op on NULL, on goo_zerobase and on an immortal header
// (include/runtime.h), so no guard is emitted for those.
bool codegen_arc_release_object(CodeGenerator* codegen, LLVMValueRef obj, const char* dtor) {
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef one_ptr_ty = LLVMFunctionType(void_ty, &ptr_ty, 1, 0);
    if (!dtor) {
        LLVMValueRef rel = LLVMGetNamedFunction(codegen->module, "goo_release");
        if (!rel) rel = LLVMAddFunction(codegen->module, "goo_release", one_ptr_ty);
        if (!rel) return false;
        LLVMBuildCall2(codegen->builder, one_ptr_ty, rel, &obj, 1, "");
        return true;
    }

    // The object owns CONTENTS that one goo_free cannot reach. The runtime runs
    // the destructor only on the release that takes the count to zero, which is
    // why this is not a clear-then-release pair -- that shape is correct only
    // while every count is 1, and a goroutine's reference makes it 2.
    LLVMTypeRef relw_params[] = { ptr_ty, LLVMPointerType(one_ptr_ty, 0) };
    LLVMTypeRef relw_ty = LLVMFunctionType(void_ty, relw_params, 2, 0);
    LLVMValueRef dfn = LLVMGetNamedFunction(codegen->module, dtor);
    if (!dfn) dfn = LLVMAddFunction(codegen->module, dtor, one_ptr_ty);
    LLVMValueRef relw = LLVMGetNamedFunction(codegen->module, "goo_release_with");
    if (!relw) relw = LLVMAddFunction(codegen->module, "goo_release_with", relw_ty);
    if (!dfn || !relw) return false;
    LLVMValueRef args[] = { obj, dfn };
    LLVMBuildCall2(codegen->builder, relw_ty, relw, args, 2, "");
    return true;
}
#endif

// T4: emit `goo_release` for every local of the current function that the release
// plan approves.
//
// ORDERING IS A SOUNDNESS RULE, NOT A PREFERENCE. Releases run AFTER the deferred
// calls, because Go's deferred functions run before the function returns and can
// read a local through a closure. Release first and such a defer reads freed
// memory. That ordering is enforced STRUCTURALLY below rather than by convention:
// this is called from the one wrapper every exit path already goes through, so a
// ninth exit path cannot be added that releases too early.
//
// The return VALUE is computed before this runs (codegen_generate_return_stmt
// stores it, then calls the wrapper, then emits `ret`), so `return *p` loads
// through `p` before `p` is released. Anything returned BY POINTER escapes, and
// condition 1 refuses it.
//
// Locals come from the value table slice this function owns. A local declared in
// an inner block that already closed is gone from the table, so it simply gets no
// release -- a lost reclamation, never an unsafe one. Each exit path emits its
// own releases and exactly one path runs, so nothing is released twice.
//
// `min_loop_depth` selects WHICH sites, by the formula codegen_emit_arena_frees
// already uses: release every site whose declaration loop depth is >=
// min_loop_depth. Function exit passes 0 and takes them all. A `break` or
// `continue` passes the depth of the loop it leaves and takes only that loop's
// own, never an enclosing loop's local that the enclosing iteration still uses.
//
// EACH RELEASED SLOT IS THEN SET TO NULL, and that is what makes the two
// placements compose instead of collide. A loop-scoped site is released at
// iteration end and its slot cleared, so the function-exit sweep -- which still
// visits every site -- loads NULL and goo_release no-ops. Without the clear, a
// loop local would be released once per iteration AND once more at exit, on a
// pointer already freed.
#if LLVM_AVAILABLE
// Defined below, next to the store-path caller it is shared with.
static void emit_site_release(CodeGenerator* codegen, ArcReleaseSite* site,
                              bool clear_after);
#endif

void codegen_arc_release_scope(CodeGenerator* codegen, int min_loop_depth) {
#if LLVM_AVAILABLE
    if (!codegen || !codegen->release_plan) return;   // NULL plan == GOO_ARC_RELEASE=0
    FunctionInfo* fi = codegen->current_function_info;
    if (!fi || !codegen->builder || fi->arc_release_count == 0) return;
    // Nothing may follow a terminator. `break` and `continue` create a fresh
    // dead block after their branch, and the end-of-body call can land on a
    // block a `return` already closed.
    LLVMBasicBlockRef here = LLVMGetInsertBlock(codegen->builder);
    if (!here || LLVMGetBasicBlockTerminator(here)) return;

    for (size_t i = 0; i < fi->arc_release_count; i++) {
        ArcReleaseSite* site = &fi->arc_release_slots[i];
        if (!site->slot) continue;
        if (site->loop_depth < min_loop_depth) continue;
        // Clear the slot after a release ONLY for a loop-scoped site: a
        // function-scope slot is visited exactly once here, so the store would
        // be dead, and emitting it anyway would churn the IR of every golden
        // that releases anything.
        emit_site_release(codegen, site, site->loop_depth > 0);
    }
#else
    (void)codegen;
    (void)min_loop_depth;
#endif
}

#if LLVM_AVAILABLE
// The body that used to be codegen_arc_release_scope's loop, for ONE site, at the
// current insert point. Extracted so the release-before-store path emits
// BYTE-IDENTICAL code to the scope-exit path -- a second copy of this would be
// a second place for the elem-then-buffer ordering and the fail-closed rules to
// drift, and both of those are use-after-free rules rather than style.
static void emit_site_release(CodeGenerator* codegen, ArcReleaseSite* site,
                              bool clear_after) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    {
        // Fail closed, as the loop form did by skipping the site: emit NO
        // release rather than one built on an address we could not form.
        LLVMValueRef addr = codegen_arc_site_object_addr(codegen, site);
        if (!addr) return;
        LLVMValueRef obj = LLVMBuildLoad2(codegen->builder, ptr_ty, addr, "arc.release.obj");

        // ELEMENTS FIRST, then the buffer that holds them. Reversing this would
        // walk freed memory.
        //
        // The length is read HERE rather than baked in, because it is a runtime
        // value: field 1 of the slice slot, holding whatever the last append
        // left. Walking `cap` instead would touch uninitialised elements, which
        // is why a GooObjDtor cannot do this job -- it never sees the length.
        if (site->elem_stride > 0 && site->slot_ty) {
            LLVMValueRef len_addr = LLVMBuildStructGEP2(codegen->builder, site->slot_ty,
                                                        site->slot, 1, "arc.elems.len.addr");
            LLVMValueRef relems = LLVMGetNamedFunction(codegen->module, "goo_slice_release_elems");
            if (len_addr && relems) {
                LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
                LLVMValueRef len = LLVMBuildLoad2(codegen->builder, i64, len_addr, "arc.elems.len");
                LLVMTypeRef relems_ty = LLVMFunctionType(
                    LLVMVoidTypeInContext(ctx),
                    (LLVMTypeRef[]){ ptr_ty, i64, i64 }, 3, 0);
                LLVMValueRef args[] = { obj, len,
                                        LLVMConstInt(i64, (unsigned long long)site->elem_stride, 0) };
                LLVMBuildCall2(codegen->builder, relems_ty, relems, args, 3, "");
            }
            // A missing symbol leaves the elements alone and still releases the
            // buffer below: a leak, never a walk through a freed pointer.
        }

        // Clear the slot after a release, so a later sweep finds NULL where this
        // one already freed it. The caller decides: see codegen_arc_release_scope for
        // the loop-scoped rule, and the store path for why it does NOT clear.
        // A slot whose release could not be built is never cleared: that would
        // turn a missing free into an unreachable object.
        if (codegen_arc_release_object(codegen, obj, site->dtor) && clear_after) {
            LLVMBuildStore(codegen->builder, LLVMConstPointerNull(ptr_ty), addr);
        }
    }
}

// Release what a local's slot holds, immediately BEFORE a store overwrites it.
//
// THIS IS THE SITE CONDITION 4 USED TO SAY DID NOT EXIST. A rebound local was
// refused outright because the first value had nowhere to be freed; the
// assignment is that place, and scope exit still frees whatever the slot holds
// last, so every value is released exactly once.
//
// ONLY A SLOT THE PLAN ALREADY APPROVED. The lookup is by slot identity against
// arc_release_slots, which codegen_arc_note_local fills only for locals whose
// verdict is RELEASE_OK. So a local refused by conditions 2' or 7 -- a borrowed
// value, or one another local aliases -- has no entry here and this is a no-op.
// That makes the guard structural rather than a second copy of the decision.
//
// NO CLEAR AFTERWARDS, unlike the loop-scoped path: the store that follows
// writes the new value into this very slot on the next instruction, so a NULL
// store between them would be dead.
//
// THE RHS IS ALREADY EVALUATED when this runs, which is what makes it safe for
// `s = s + "x"`: goo_string_concat has copied both operands into fresh memory
// before the old buffer is freed. A right-hand side that ALIASES the old value
// instead of copying it -- `s = borrowView(s)` -- is refused by condition 2'
// and never reaches here.
// The release site the plan APPROVED for `slot`, or NULL. NULL also when there
// is no plan (GOO_ARC_RELEASE=0) or the builder sits in a terminated block, so
// a caller that gets NULL emits nothing. Shared by the two store-time release
// paths: they must agree on what "approved" means.
static ArcReleaseSite* arc_approved_site(CodeGenerator* codegen, LLVMValueRef slot) {
    if (!codegen || !codegen->release_plan || !codegen->builder || !slot) {
        return NULL;
    }
    FunctionInfo* fi = codegen->current_function_info;
    if (!fi || fi->arc_release_count == 0U) {
        return NULL;
    }
    LLVMBasicBlockRef here = LLVMGetInsertBlock(codegen->builder);
    if (!here || LLVMGetBasicBlockTerminator(here)) {
        return NULL;
    }
    for (size_t i = 0U; i < fi->arc_release_count; i++) {
        if (fi->arc_release_slots[i].slot == slot) {
            return &fi->arc_release_slots[i];
        }
    }
    return NULL;
}

void codegen_arc_release_before_store(CodeGenerator* codegen, LLVMValueRef slot) {
    ArcReleaseSite* site = arc_approved_site(codegen, slot);
    if (!site) {
        return;
    }

    emit_site_release(codegen, site, false);
}

// Release the array a SELF-APPEND replaced, `L = append(L, ...)`, immediately
// before the store of the result into L's slot.
//
// goo_slice_append never frees the old array (see goo_slice_grow_to in
// src/runtime/runtime.c): it cannot know who else holds it. THIS is the one
// place that can, and only for a slot the plan APPROVED. For a self-appended
// local, RELEASE_OK means:
//   condition 1  L does not escape: no field, index, pointer, element, return,
//                global, channel, closure, `go` or `defer` holds its value.
//   condition 2  L owns its array: every value bound to it is fresh, and each
//                array a self-append made is fresh too (goo_slice_grow_to).
//   condition 7  no other NAMED local's bound value mentions L, unless it is a
//                fresh copy, and no `range` over an expression naming L has
//                this append in its body (the one unnamed holder that outlives
//                a statement).
// So when the append moved L to a new array, nothing but the dead header in
// L's slot still names the old one. That is exactly the ownership realloc used
// to transfer, without the realloc.
//
// CONDITION 7 USED TO RUN ONLY FOR A REBOUND LOCAL, and a self-append is not a
// binding. The first version of this function trusted it anyway, and eight
// shapes freed a live array (PR #376 review, tests/arc_uaf/append_alias_*.goo,
// release-decision rows 81-88). release_decision.c's decide() now runs it for
// a self-appended local as well.
//
// AN UNAPPROVED SLOT GETS NOTHING, and the old array stays live. That is the
// fail-closed direction: a leak, never a free under `u := s` or `t := s[1:]`.
//
// THE BUFFER ONLY, never the elements. The elements were copied into the new
// array by value, so the new array owns them now; walking the old one with
// goo_slice_release_elems would free what L still holds.
//
// The compare is the whole test of "did the append grow": with room left, the
// data pointer is unchanged and nothing was replaced. goo_release is a no-op on
// NULL and on goo_zerobase, which is what an empty or zero-sized L holds.
static void emit_replaced_buffer_release(CodeGenerator* codegen, const ArcReleaseSite* site,
                                         LLVMValueRef new_value, const char* local) {
    // Fail closed on any shape that is not a slice header with its array in
    // field 0: no release is a leak, a release built on a guess is not.
    if (site->dtor || site->field != 0 || !site->slot_ty) {
        return;
    }
    if (LLVMGetTypeKind(LLVMTypeOf(new_value)) != LLVMStructTypeKind) {
        return;
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef rel_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_ty, 1, 0);
    LLVMValueRef rel_fn = LLVMGetNamedFunction(codegen->module, "goo_release");
    if (!rel_fn) {
        rel_fn = LLVMAddFunction(codegen->module, "goo_release", rel_ty);
    }
    if (!rel_fn) {
        return;
    }

    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    if (!fn) {
        return;
    }

    LLVMValueRef old_addr = LLVMBuildStructGEP2(codegen->builder, site->slot_ty, site->slot,
                                                0, "arc.append.old.addr");
    if (!old_addr) {
        return;
    }
    LLVMValueRef old_data = LLVMBuildLoad2(codegen->builder, ptr_ty, old_addr, "arc.append.old");
    LLVMValueRef new_data = LLVMBuildExtractValue(codegen->builder, new_value, 0, "arc.append.new");
    // Field 0 of a slice header is its array pointer. Anything else here means
    // the slot classification and the stored value disagree about the shape.
    GOO_ASSERT(LLVMGetTypeKind(LLVMTypeOf(new_data)) == LLVMPointerTypeKind);
    LLVMValueRef moved = LLVMBuildICmp(codegen->builder, LLVMIntNE, old_data, new_data,
                                       "arc.append.moved");

    LLVMBasicBlockRef rel_bb = LLVMAppendBasicBlockInContext(ctx, fn, "arc.append.release");
    LLVMBasicBlockRef cont_bb = LLVMAppendBasicBlockInContext(ctx, fn, "arc.append.cont");
    LLVMBuildCondBr(codegen->builder, moved, rel_bb, cont_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, rel_bb);
    LLVMBuildCall2(codegen->builder, rel_ty, rel_fn, &old_data, 1, "");
    LLVMBuildBr(codegen->builder, cont_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, cont_bb);

    // Printed only once the call is in the IR, so a fixture's committed
    // verdict file proves the release was EMITTED, not merely approved: a
    // RELEASE_OK verdict alone is also what a refused slot shape prints
    // (tests/arc_uaf/<name>.verdict.txt, scripts/arc_uaf_probe.sh).
    if (getenv("GOO_ARC_DEBUG")) {
        const FunctionInfo* fi = codegen->current_function_info;
        fprintf(stderr, "[arc] %s: releases the array a self-append of %s replaced\n",
                (fi && fi->name) ? fi->name : "?", local ? local : "?");
    }
}

void codegen_arc_release_replaced_buffer(CodeGenerator* codegen, LLVMValueRef slot,
                                         LLVMValueRef new_value, const char* local) {
    const ArcReleaseSite* site = arc_approved_site(codegen, slot);
    if (site && new_value) {
        emit_replaced_buffer_release(codegen, site, new_value, local);
    }
}

// The site of `slot` again, on a temporary that holds a copy of its value. The
// release then reads the same shape after `slot` has its new value.
ArcReplaced codegen_arc_take_replaced(CodeGenerator* codegen, LLVMValueRef slot) {
    ArcReplaced taken = {0};
    const ArcReleaseSite* site = arc_approved_site(codegen, slot);
    if (!site || !site->slot_ty) {
        return taken;   // no release is a leak, never a use after free
    }
    taken.site = *site;
    taken.site.slot = codegen_create_entry_alloca(codegen, site->slot_ty, "arc.replaced");
    LLVMValueRef value = LLVMBuildLoad2(codegen->builder, site->slot_ty, slot, "arc.replaced.val");
    LLVMBuildStore(codegen->builder, value, taken.site.slot);
    return taken;
}

ArcReplaced codegen_arc_take_replaced_buffer(CodeGenerator* codegen, LLVMValueRef slot,
                                             LLVMValueRef new_value, const char* local) {
    ArcReplaced taken = codegen_arc_take_replaced(codegen, slot);
    taken.appended = new_value;
    taken.local = local;
    return taken;
}

void codegen_arc_release_replaced(CodeGenerator* codegen, ArcReplaced* taken) {
    if (!taken->site.slot) {
        return;
    }
    if (taken->appended) {
        emit_replaced_buffer_release(codegen, &taken->site, taken->appended, taken->local);
    } else {
        emit_site_release(codegen, &taken->site, false);
    }
}
#else
void codegen_arc_release_before_store(CodeGenerator* codegen, LLVMValueRef slot) {
    (void)codegen; (void)slot;
}
#endif
// T4: zero a release candidate's slot immediately after its alloca.
//
// WHY THIS EXISTS. codegen_alloc_local_promoted hoists an ordinary local's alloca
// to the entry block but leaves the initialising store at the DECLARATION SITE.
// A local declared inside a branch therefore has a slot on every path and a value
// only on the taken one, and an LLVM alloca is undef. Before this, releasing such
// a slot read -- and through __atomic_fetch_sub WROTE -- through garbage, which
// condition 5 had to refuse outright. goo_release is a no-op on NULL, so zeroing
// the slot turns that refusal into reclamation. Same trick as
// defer_entry_store_zero above, which solved the identical problem for a defer
// placed in a branch that is never taken.
//
// POSITION IS A CORRECTNESS RULE, NOT A PREFERENCE, and it differs from
// defer_entry_store_zero on purpose. That helper stores before the entry block's
// TERMINATOR, which is safe for a defer flag because the flag's real store always
// happens later, in another block. A LOCAL IS NOT LIKE THAT: a function-scope
// local is declared IN the entry block, so its initialising store is in the entry
// block too -- and at the moment this runs the entry block has NO terminator yet,
// so "before the terminator" degrades to "at the end", i.e. AFTER that store.
//
// MEASURED, by building exactly that variant: `p := new(int)` was zeroed straight
// back to NULL, and examples/arc_release_probe.goo died on its FIRST call with
//     nil dereference at examples/arc_release_probe.goo:33
//     panic: runtime error: invalid memory address or nil pointer dereference
// exiting 2 after leaking the single object it had allocated. The 24-byte leak
// figure that variant reports is the panic, not a near miss.
//
// Storing immediately after the alloca puts the zero before every initialising
// store, wherever that store lives. The emitted entry block reads:
//     %p = alloca ptr
//     store ptr null, ptr %p        <- here
//     ...
//     store ptr %alloc, ptr %p      <- the declaration's own store
//
// The WHOLE slot is zeroed, not just field 0. One store either way, and it keeps
// a fat value's len/cap defined rather than leaving them undef for anything that
// reads them on the untaken path.
static bool codegen_arc_zero_slot(CodeGenerator* codegen, LLVMValueRef slot, LLVMTypeRef slot_ty) {
    if (!codegen || !codegen->builder || !slot || !slot_ty) return false;
    LLVMBasicBlockRef cur = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef next = LLVMGetNextInstruction(slot);
    if (next) {
        LLVMPositionBuilderBefore(codegen->builder, next);
    } else {
        LLVMBasicBlockRef home = LLVMGetInstructionParent(slot);
        if (!home) return false;
        LLVMPositionBuilderAtEnd(codegen->builder, home);
    }
    LLVMValueRef st = LLVMBuildStore(codegen->builder, LLVMConstNull(slot_ty), slot);
    if (cur) LLVMPositionBuilderAtEnd(codegen->builder, cur);
    return st != NULL;
}

// WHICH PART OF A VALUE OF THIS SHAPE IS THE HEAP OBJECT? Answered by shape,
// and for a fat value cross-checked against the Goo type. Anything not
// matched here is refused, because the safe answer is "nothing here is a
// releasable heap pointer" -- refusing costs a leak; guessing frees the wrong
// address.
//
// On a match, returns true and sets *field_out to -1 (the value itself is the
// pointer), 0, or 1 (that field of the struct is the pointer). Returns false,
// *field_out untouched, otherwise.
//
// THE ANSWER IS A SHAPE, NOT A PROOF THAT THE POINTER STARTS AN OBJECT. A slice
// or string can be a VIEW, and then the 16 bytes before its pointer are data of
// the program. Only a caller with an ownership proof (the release plan) may
// use the pointer to reach a header.
static bool codegen_arc_classify_heap_field(LLVMTypeRef value_ty, Type* goo_type, int* field_out) {
    if (!value_ty || !field_out) return false;

    if (LLVMGetTypeKind(value_ty) == LLVMPointerTypeKind) {
        // A bare pointer: new(T), &T{}, and a map (whose LLVM form is an opaque
        // pointer). This is PR #261's behaviour, unchanged, and it is what the
        // 493 goldens already cover.
        *field_out = -1;
        return true;
    }
    if (LLVMGetTypeKind(value_ty) == LLVMStructTypeKind &&
        goo_type && goo_type->kind == TYPE_SLICE &&
        LLVMCountStructElementTypes(value_ty) == 3 &&
        LLVMGetTypeKind(LLVMStructGetTypeAtIndex(value_ty, 0)) == LLVMPointerTypeKind) {
        // A slice: `{ T*, i64, i64 }`, and the data buffer is field 0. BOTH the
        // Goo kind and the LLVM shape must agree. If they disagree the type
        // system and codegen have diverged, and a GEP on the wrong shape is
        // precisely the defect this guard exists to stop.
        *field_out = 0;
        return true;
    }
    if (LLVMGetTypeKind(value_ty) == LLVMStructTypeKind &&
        goo_type && goo_type->kind == TYPE_STRING &&
        LLVMCountStructElementTypes(value_ty) == 2 &&
        LLVMGetTypeKind(LLVMStructGetTypeAtIndex(value_ty, 0)) == LLVMPointerTypeKind) {
        // A string: `{ i8*, i64 }` (src/codegen/type_mapping.c), and the data
        // buffer is field 0 -- the same position a slice's is, checked the same
        // two ways. The ELEMENT COUNT is what separates them: 2 for a string, 3
        // for a slice, so neither test can match the other's shape.
        //
        // Every runtime path that builds a string uses goo_alloc, so the buffer
        // carries a header: goo_string_new_with_length, goo_string_concat, the
        // scalar-to-string conversions, and every whitelisted `strings` shim
        // (src/runtime/runtime.c). An empty result is {NULL, 0}, and goo_release
        // is a no-op on NULL. A LITERAL carries a real header whose count is
        // GOO_RC_IMMORTAL, so a release on one is a no-op rather than free() on
        // .rodata -- that is what scripts/string_literal_header_probe.sh pins.
        //
        // A SUBSTRING IS THE DANGEROUS SHAPE, and nothing here can see it.
        // codegen_generate_slice_index_expr builds `s[1:3]` as `data + low` with
        // NO copy, so a release would hand an interior pointer to free() and no
        // runtime check would notice. The refusal is entirely static: condition 2
        // reads AST_SLICE_INDEX_EXPR as a view. Pinned by release_decision_test
        // row 7 and by examples/arc_release_substring_probe.goo.
        *field_out = 0;
        return true;
    }
    if (LLVMGetTypeKind(value_ty) == LLVMStructTypeKind &&
        goo_type && goo_type->kind == TYPE_NULLABLE &&
        goo_type->data.nullable.base_type &&
        goo_type->data.nullable.base_type->kind == TYPE_POINTER &&
        LLVMCountStructElementTypes(value_ty) == 2 &&
        LLVMGetTypeKind(LLVMStructGetTypeAtIndex(value_ty, 0)) == LLVMIntegerTypeKind &&
        LLVMGetIntTypeWidth(LLVMStructGetTypeAtIndex(value_ty, 0)) == 1 &&
        LLVMGetTypeKind(LLVMStructGetTypeAtIndex(value_ty, 1)) == LLVMPointerTypeKind) {
        // A NULLABLE POINTER: `{ i1, ptr }` — field 0 is the nil FLAG and the
        // object is FIELD 1. `error` is the shape that matters today
        // (type_checker_error_type builds ?*int8 and renames it "error"), but
        // the rule is stated over the TYPE, not over that name, so `?*T`
        // behaves the same and no string comparison decides a free().
        //
        // THE FLAG IS WHY THIS IS FIELD 1 AND NOT FIELD 0. A string and a
        // slice both LEAD with their buffer; this leads with an i1. Testing the
        // leading field's kind and width is what keeps the three arms mutually
        // exclusive — a 2-field string is `{ ptr, i64 }` and cannot match here.
        *field_out = 1;
        return true;
    }

    if (LLVMGetTypeKind(value_ty) == LLVMStructTypeKind &&
        goo_type && goo_type->kind == TYPE_FUNCTION &&
        LLVMCountStructElementTypes(value_ty) == 2U &&
        LLVMGetTypeKind(LLVMStructGetTypeAtIndex(value_ty, 0)) == LLVMPointerTypeKind &&
        LLVMGetTypeKind(LLVMStructGetTypeAtIndex(value_ty, 1)) == LLVMPointerTypeKind) {
        // A FUNCTION VALUE: `{ thunk, env }` (codegen_get_funcval_pair_type).
        // Field 0 is CODE and must never be freed; the environment is FIELD 1.
        // Every env is NULL (a named function, a closure that captures
        // nothing) or a codegen_emit_alloc block (a method value's receiver
        // cell, a closure's captures), so a release or an immortal mark on it
        // is well-defined. Which func values are OWNED is release_decision's
        // call: only a method value, whose env nothing else points at.
        *field_out = 1;
        return true;
    }

    // Refused on purpose, TYPE_INTERFACE included: an interface is
    // `{ vtable*, data* }`, so field 0 there is a VTABLE and must never be
    // freed. That is why this is a per-site decision and not a rule.
    //
    // A NAMED string or slice type (`type Name string`) has kind TYPE_NAMED
    // and lands here too. A lost reclamation, never an unsafe free.
    return false;
}

#if LLVM_AVAILABLE
// The GOO_ARC_DEBUG line of one binding, with the verdict that decides its slot.
static void arc_debug_verdict(const CodeGenerator* codegen, const char* fn,
                              const char* name, ReleaseVerdict verdict) {
    if (!getenv("GOO_ARC_DEBUG")) return;
    // THE REASON SET IS ON THIS LINE ON PURPOSE. `RELEASE_NO_ESCAPES` does
    // not distinguish "a map-key store marked it" from "it leaves the
    // function", and those two want OPPOSITE actions -- that conflation is
    // the whole of ADR 0005. Printing the verdict alone sends a reader back
    // to write a throwaway probe, which is how the 180,000-byte precision
    // fix was nearly missed.
    //
    // It also makes the CALLEE_VALUE ceiling readable for the first time on
    // a real program: every local with a method set is unreleasable, and
    // include/escape_core.h says naming the ceiling does not lift it but
    // does make it MEASURABLE, which is what a fix would need first.
    char why[ESCAPE_REASON_NAMES_MAX];
    fprintf(stderr, "[arc?] %s: %s -> %s (reasons=%s)\n", fn, name,
            release_verdict_name(verdict),
            escape_reason_names(
                release_plan_diagnostic_reasons(codegen->release_plan, fn, name),
                why, sizeof why));
}
#endif

void codegen_arc_note_param(const CodeGenerator* codegen, const ValueInfo* info) {
#if LLVM_AVAILABLE
    if (!codegen || !codegen->release_plan || !info || !info->name) return;
    const FunctionInfo* fi = codegen->current_function_info;
    if (!fi || !fi->name) return;
    // Not a question for the plan. It answers by name, so for a parameter that a
    // local shadows it gives the verdict of the local.
    arc_debug_verdict(codegen, fi->name, info->name, RELEASE_NO_NO_BINDING);
#else
    (void)codegen;
    (void)info;
#endif
}

void codegen_arc_note_local(CodeGenerator* codegen, ValueInfo* info) {
#if LLVM_AVAILABLE
    if (!codegen || !codegen->release_plan || !info || !info->name || !info->llvm_value) return;
    FunctionInfo* fi = codegen->current_function_info;
    if (!fi || !fi->name) return;

    // WHY THIS PRINTS BEFORE THE BAIL. Two different modules can refuse the
    // same local, and until this line they were indistinguishable from the
    // outside: release_decision answering "not owned" looked exactly like this
    // function answering "I do not recognise that slot shape". They are defects
    // in different files with different fixes.
    //
    // Measured worth: this line is what identified BOTH guards refusing `err`
    // in seconds, after .handoff.md had attributed the refusal to condition 4
    // (loop scope), which `err` never reaches. See
    // docs/superpowers/specs/2026-07-31-arc-loop-scoped-release-design.md.
    arc_debug_verdict(codegen, fi->name, info->name,
                      release_plan_verdict(codegen->release_plan, codegen_plan_key(codegen), info->name));

    if (!release_plan_should_release(codegen->release_plan, codegen_plan_key(codegen), info->name)) return;

    if (LLVMGetValueKind(info->llvm_value) != LLVMInstructionValueKind) return;
    if (LLVMGetInstructionOpcode(info->llvm_value) != LLVMAlloca) return;
    // Fail closed: with no answer there is no release, which is a leak.
    if (!codegen->object_address_lives_on ||
        codegen->object_address_lives_on(codegen, info->name)) return;
    LLVMTypeRef slot_ty = LLVMGetAllocatedType(info->llvm_value);
    if (!slot_ty) return;

    // WHICH PART OF THIS SLOT IS THE HEAP OBJECT? codegen_arc_classify_heap_field
    // answers by shape, and for a fat value cross-checks against the Goo type.
    // Anything not matched there is refused, because the safe answer is
    // "release nothing".
    //
    // THIS IS THE SECOND OF TWO INDEPENDENT GUARDS, and it carries weight on its
    // own. release_decision answers "does this local own its value"; this answers
    // "which part of this slot is the heap object". Measured while the string
    // increment was built: with the ownership arm added and this branch still
    // absent, `s := a + b` read RELEASE_OK and emitted NOTHING. Neither half is
    // decoration.
    //
    // NIL SAFETY on the nullable-pointer arm is already paid for here, even
    // though the classifier itself is stateless: the error-union construction
    // builds `{ i1 false, ptr undef }` and fills field 1 in, so an unwritten
    // slot would hold UNDEF — the exact use-of-undef class PR #265 fixed.
    // codegen_arc_zero_slot below stores LLVMConstNull(slot_ty), which for
    // this shape is zeroinitializer and therefore `{ false, null }`, and
    // goo_release is a no-op on NULL. The guarantee is FAIL-CLOSED: no
    // release site is recorded unless that store was emitted.
    int field;
    if (!codegen_arc_classify_heap_field(slot_ty, info->goo_type, &field)) return;

    // The same name can be bound twice in sibling blocks. The plan already
    // refuses such a name (RELEASE_NO_REBOUND, because it counts bindings), so a
    // duplicate here would mean the plan and this hook disagree. Skip it rather
    // than release one slot twice.
    for (size_t i = 0; i < fi->arc_release_count; i++) {
        if (fi->arc_release_slots[i].slot == info->llvm_value) return;
    }

    // FAIL CLOSED, and this is what lets condition 5 be retired. The release at
    // exit loads the slot unconditionally, so it is only safe when the slot is
    // guaranteed to hold either NULL or a real object. If the zero store cannot
    // be emitted, that guarantee is absent and the site is NOT recorded -- a lost
    // reclamation rather than a read through undef.
    if (!codegen_arc_zero_slot(codegen, info->llvm_value, slot_ty)) return;

    if (fi->arc_release_count >= fi->arc_release_capacity) {
        size_t ncap = fi->arc_release_capacity ? fi->arc_release_capacity * 2 : 4;
        ArcReleaseSite* grown = realloc(fi->arc_release_slots, ncap * sizeof(ArcReleaseSite));
        if (!grown) return;   // fail closed: no release rather than a bad one
        fi->arc_release_slots = grown;
        fi->arc_release_capacity = ncap;
    }
    // WHICH CONTENTS DOES THIS OBJECT OWN? A map owns its entry chain, and one
    // goo_free cannot reach it. Everything else here owns a single block: a
    // `new(T)`/`&T{}` payload, a slice's data buffer, a string's bytes.
    //
    // A slice's ELEMENTS are not a destructor case either, and cannot be one:
    // GooObjDtor receives only the object pointer, while the element count
    // lives in field 1 of the slice VALUE. The header is {rc, reserved} and has
    // no size, and a size would be the wrong number regardless because it
    // covers CAP -- the elements between len and cap are uninitialised. So
    // elements go through elem_stride below, which the exit turns into a
    // goo_slice_release_elems call with the length loaded at that point.
    // THE DTOR MUST BE NARROWER THAN THE RELEASE ARM ABOVE, and that is
    // deliberate, not an oversight to "simplify" into one test. The
    // `field = 1` arm fires for ANY nullable-of-pointer shape, and that is
    // safe: releasing a pointer never depends on what it points at. A
    // destructor is different -- it reads through the pointer at a
    // hardcoded C struct offset, so it must know the pointee's real layout.
    // A `?*int` is not an error and has no `message` field; running
    // goo_error_dtor on one would goo_release whatever bytes happen to sit
    // at that offset. type_is_error is the codebase's one central "is this
    // really an error" predicate (types.c), the same one .Error() dispatch
    // and fmt's error-printing use, so this stays in lockstep with them
    // rather than drifting on a second, private definition.
    //
    // `field == 1 &&` and type_is_error each say something the other does
    // not: the name test says WHAT the type is, and the field test says the
    // slot has the SHAPE that name implies (the nullable-of-pointer struct,
    // not a bare pointer, a slice, or a string). The field test alone is NOT
    // enough: the function-value arm sets field 1 for a `{ thunk, env }` pair,
    // and only type_is_error keeps goo_error_dtor off that environment. The
    // name test alone would survive a widening of type_is_error to a shape
    // with no pointer in field 1 only by luck.
    const char* dtor = (info->goo_type && info->goo_type->kind == TYPE_MAP)
                     ? "goo_map_dtor"
                     : ((field == 1 && type_is_error(info->goo_type)) ? "goo_error_dtor" : NULL);

    // DOES THIS SLICE OWN ITS ELEMENTS? Both halves must agree, as ever.
    //
    // release_decision proves every stored element was a fresh temporary. This
    // half confirms the local really is a slice AND that its element shape puts
    // a releasable pointer at offset 0 -- a bare pointer, or a string, whose
    // {i8*, i64} leads with its data pointer. Everything else is refused: an
    // interface element leads with a VTABLE, and a struct element has no
    // pointer to release at all.
    int64_t elem_stride = 0;
    if (info->goo_type && info->goo_type->kind == TYPE_SLICE && field == 0 &&
        release_plan_slice_owns_elems(codegen->release_plan, codegen_plan_key(codegen), info->name)) {
        Type* et = info->goo_type->data.slice.element_type;
        LLVMTypeRef ellvm = et ? codegen_type_to_llvm(codegen, et) : NULL;
        if (ellvm && et) {
            bool releasable =
                (et->kind == TYPE_STRING &&
                 LLVMGetTypeKind(ellvm) == LLVMStructTypeKind &&
                 LLVMCountStructElementTypes(ellvm) == 2 &&
                 LLVMGetTypeKind(LLVMStructGetTypeAtIndex(ellvm, 0)) == LLVMPointerTypeKind)
                || ((et->kind == TYPE_POINTER || et->kind == TYPE_MAP) &&
                    LLVMGetTypeKind(ellvm) == LLVMPointerTypeKind);
            if (releasable) {
                // The MODULE carries the layout (codegen.c sets it from the
                // target machine); CodeGenerator keeps no target_data of its
                // own. Asking the layout rather than hardcoding 8 and 16 keeps
                // this correct if the pointer width ever changes.
                LLVMTargetDataRef td = LLVMGetModuleDataLayout(codegen->module);
                if (td) elem_stride = (int64_t)LLVMABISizeOfType(td, ellvm);
            }
        }
        if (elem_stride && getenv("GOO_ARC_DEBUG")) {
            fprintf(stderr, "[arc] %s: %s owns its elements (stride=%lld)\n",
                    fi->name, info->name, (long long)elem_stride);
        }
    }

    fi->arc_release_slots[fi->arc_release_count].slot = info->llvm_value;
    fi->arc_release_slots[fi->arc_release_count].slot_ty = slot_ty;
    fi->arc_release_slots[fi->arc_release_count].field = field;
    fi->arc_release_slots[fi->arc_release_count].dtor = dtor;
    fi->arc_release_slots[fi->arc_release_count].elem_stride = elem_stride;
    // WHERE this release belongs. A local declared inside a loop is released at
    // ITERATION end; one at function scope at function exit. release_decision's
    // condition 6 is what proved the loop case safe, and its loop-header rule is
    // what keeps the loop's own `i` out of it.
    fi->arc_release_slots[fi->arc_release_count].loop_depth = codegen->cfctx.loop_depth;
    fi->arc_release_slots[fi->arc_release_count].name = xstrdup(info->name);
    fi->arc_release_count++;

    if (getenv("GOO_ARC_DEBUG")) {
        fprintf(stderr, "[arc] %s: will release %s at %s (field=%d, dtor=%s)\n",
                fi->name, info->name,
                codegen->cfctx.loop_depth > 0 ? "scope exit" : "function exit",
                field, dtor ? dtor : "none");
    }
#else
    (void)codegen; (void)info;
#endif
}

// Release the loop-scoped locals of the loop being LEFT, at an iteration
// boundary rather than a function exit.
//
// `min_loop_depth` names that loop exactly as codegen_emit_arena_frees's does,
// and the two are called from the same places for the same reason: a
// `break`/`continue` passes cfctx.loop_depth to take only the loop it exits, a
// labelled form passes target + 1, and end-of-body passes its own depth.
//
// NOT the function-exit path. `return` goes through codegen_emit_deferred_calls
// above, which passes 0 and also runs the defers first. Calling this on a
// return would release before the defers, which is the ordering that wrapper
// exists to prevent.
void codegen_emit_loop_scope_releases(CodeGenerator* codegen, int min_loop_depth) {
    // min_loop_depth 0 would take the function-scope sites too, which no loop
    // boundary may free -- their values outlive every iteration.
    if (min_loop_depth < 1) return;
    codegen_arc_release_scope(codegen, min_loop_depth);
}
