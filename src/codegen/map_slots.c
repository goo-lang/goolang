// map_slots.c: how a key and a value of a map go into the i64 slot of the runtime, and back.

#include "codegen.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/coerce.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nullable.h"

#if LLVM_AVAILABLE

// Map slot classification (spec 2026-07-04-func-map-values): inline types
// ride the i64 slot as a cast; everything else (funcvals, strings, floats,
// structs, slices, interfaces, ...) is heap-boxed and the slot holds the
// box pointer. TYPE_MAP/TYPE_CHAN are opaque runtime pointers — inline.
int codegen_map_value_is_inline(Type* v) {
    if (!v) return 0;
    return type_is_integer(v) || v->kind == TYPE_BOOL || v->kind == TYPE_CHAR ||
           v->kind == TYPE_POINTER || v->kind == TYPE_MAP || v->kind == TYPE_CHANNEL;
}

LLVMValueRef codegen_map_value_to_slot(CodeGenerator* codegen, LLVMValueRef value, Type* value_type) {
    if (!codegen || !value || !value_type) return NULL;
    // The form of the slot follows the type of the instance: code outside the
    // generic function reads the same map as a `map[string]int`.
    value_type = codegen_instance_type(codegen, value_type);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    if (value_type->kind == TYPE_POINTER || value_type->kind == TYPE_MAP ||
        value_type->kind == TYPE_CHANNEL) {
        return LLVMBuildPtrToInt(codegen->builder, value, i64, "map_slot");
    }
    if (!codegen_map_value_is_inline(value_type)) {
        // Boxed value: goo_alloc(sizeof V), store, slot = box pointer.
        // ABI size via LLVMSizeOf — padding-correct (chan-padded lesson).
        // Boxes leak on overwrite/delete by decision (no GC yet; same as
        // closure envs and interface boxes).
        LLVMTypeRef vt = codegen_type_to_llvm(codegen, value_type);
        if (!vt) return NULL;
        LLVMValueRef size = LLVMSizeOf(vt);
        LLVMValueRef box = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
        // `nil` arrives as a null POINTER constant, one word. A boxed type
        // (slice, interface, funcval) is wider, so a plain store would leave
        // the rest of the box unwritten: `m[k] = nil; append(m[k], v)` then
        // read a length and capacity that nothing set (#530). The zero value
        // of every boxed type that accepts nil is all zero bits.
        LLVMValueRef stored = value;
        if (LLVMIsAConstantPointerNull(value) && LLVMGetTypeKind(vt) != LLVMPointerTypeKind) {
            stored = LLVMConstNull(vt);
        }
        // A plain value for a nullable value type (`m[k] = 1` on a
        // map[K]?int) must be WRAPPED as { has_value, value }. Stored raw,
        // it filled part of the box only, and the read took its low bit as
        // the flag (#535). The literal 1 is an i32, so it is widened to the
        // base type first.
        if (value_type->kind == TYPE_NULLABLE && LLVMTypeOf(stored) != vt) {
            Type* base = value_type->data.nullable.base_type;
            // A nullable type always names the type it wraps.
            GOO_ASSERT(base != NULL);
            LLVMTypeRef base_llvm = codegen_type_to_llvm(codegen, base);
            if (!base_llvm) {
                return NULL;
            }
            LLVMValueRef inner = codegen_coerce_to_type(codegen, stored, 1, base_llvm);
            stored = codegen_create_nullable_with_value(codegen, value_type, inner, base);
            if (!stored) {
                return NULL;
            }
        }
        // The box has the size of vt. A value of another type would leave
        // part of it unwritten, or write past its end.
        GOO_ASSERT(LLVMTypeOf(stored) == vt);
        LLVMBuildStore(codegen->builder, stored, box);
        return LLVMBuildPtrToInt(codegen->builder, box, i64, "map_slot");
    }
    // Sign-extend a SIGNED integer when widening into the slot, so a negative
    // value narrower than the slot keeps its sign (e.g. the i32 literal -1
    // into a map[string]int64 must read back as -1, not 4294967295). Integer
    // literals are always emitted i32, so this widening is real. Unsigned,
    // bool, and char zero-extend. The read truncates back to V's width.
    LLVMBool is_signed = (value_type->kind >= TYPE_INT8 && value_type->kind <= TYPE_INT64);
    return LLVMBuildIntCast2(codegen->builder, value, i64, is_signed, "map_slot");
}

LLVMValueRef codegen_map_slot_to_value(CodeGenerator* codegen, LLVMValueRef slot, Type* value_type) {
    if (!codegen || !slot || !value_type) return NULL;
    value_type = codegen_instance_type(codegen, value_type);
    LLVMTypeRef vt = codegen_type_to_llvm(codegen, value_type);
    if (!vt) return NULL;
    if (value_type->kind == TYPE_POINTER || value_type->kind == TYPE_MAP ||
        value_type->kind == TYPE_CHANNEL) {
        return LLVMBuildIntToPtr(codegen->builder, slot, vt, "map_val");
    }
    if (!codegen_map_value_is_inline(value_type)) {
        // Boxed value with the ZERO GUARD: goo_map_get_sv returns 0 on a
        // missing key, and loading through slot 0 would be a null deref.
        // slot == 0  →  V's zero value (nil funcval / "" string / zero struct);
        // otherwise  →  load the value out of the box (copy semantics).
        LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
        LLVMValueRef is_miss = LLVMBuildICmp(codegen->builder, LLVMIntEQ, slot,
                                             LLVMConstInt(i64, 0, 0), "map_miss");
        LLVMBasicBlockRef cur = LLVMGetInsertBlock(codegen->builder);
        LLVMValueRef fn = LLVMGetBasicBlockParent(cur);
        LLVMBasicBlockRef load_bb =
            LLVMAppendBasicBlockInContext(codegen->context, fn, "map_unbox");
        LLVMBasicBlockRef done_bb =
            LLVMAppendBasicBlockInContext(codegen->context, fn, "map_unbox_done");
        LLVMBuildCondBr(codegen->builder, is_miss, done_bb, load_bb);
        LLVMPositionBuilderAtEnd(codegen->builder, load_bb);
        LLVMValueRef box = LLVMBuildIntToPtr(
            codegen->builder, slot,
            LLVMPointerTypeInContext(codegen->context, 0), "map_box");
        LLVMValueRef loaded = LLVMBuildLoad2(codegen->builder, vt, box, "map_boxed_val");
        LLVMBuildBr(codegen->builder, done_bb);
        LLVMPositionBuilderAtEnd(codegen->builder, done_bb);
        LLVMValueRef phi = LLVMBuildPhi(codegen->builder, vt, "map_val");
        LLVMValueRef zero = LLVMConstNull(vt);
        LLVMValueRef inc_vals[2] = { zero, loaded };
        LLVMBasicBlockRef inc_bbs[2] = { cur, load_bb };
        LLVMAddIncoming(phi, inc_vals, inc_bbs, 2);
        return phi;
    }
    return LLVMBuildIntCast2(codegen->builder, slot, vt, /*isSigned=*/0, "map_val");
}

// Copy `len` bytes at `ptr` into a fresh goo string via
// goo_string_new_with_length (length-exact, so embedded NULs survive, which
// goo_string_new's strlen would cut).
static LLVMValueRef codegen_string_from_bytes(CodeGenerator* codegen, LLVMValueRef ptr, LLVMValueRef len) {
    if (!codegen || !ptr || !len) { return NULL; }
    LLVMContextRef ctx = codegen->context;
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_string_new_with_length");
    if (!fn) {
        LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
        LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef string_type = LLVMStructTypeInContext(ctx, (LLVMTypeRef[]){ ptr_type, i64 }, 2, 0);
        LLVMTypeRef params[] = { ptr_type, i64 };
        fn = LLVMAddFunction(codegen->module, "goo_string_new_with_length",
                             LLVMFunctionType(string_type, params, 2, 0));
    }
    LLVMValueRef args[2] = { ptr, len };
    return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 2, "kstr_copy");
}

LLVMValueRef codegen_map_handle(CodeGenerator* codegen, ValueInfo* map_val) {
    if (!map_val || !map_val->is_lvalue || !map_val->goo_type) {
        return map_val ? map_val->llvm_value : NULL;
    }
    LLVMTypeRef mt = codegen_type_to_llvm(codegen, map_val->goo_type);
    if (!mt) { return map_val->llvm_value; }
    return LLVMBuildLoad2(codegen->builder, mt, map_val->llvm_value, "map_load");
}

// Interface-typed map keys (Task 2): box a concrete key value into the map's
// declared TYPE_INTERFACE key type before codegen_map_key_to_slot packs it —
// mirrors the box-before-slot pattern every interface-typed map VALUE site
// already applies via codegen_interface_box (expression_codegen.c's map
// literal and `m[k] = v` arms). Every call site that packs a user-supplied
// key (assignment, plain/comma-ok read, delete, compound-assign RMW, map
// literal entries) calls this FIRST, then passes the (possibly rewritten)
// key_val on to codegen_map_key_to_slot.
//
// A no-op (returns 1 immediately) unless key_type is TYPE_INTERFACE and the
// key expression's OWN static type is another type (a concrete one, or another
// interface) —
// covering both existing behaviors unchanged: (a) every non-interface-keyed
// map (the overwhelming majority of call sites) skips this entirely; (b) a
// key whose static type is ALREADY that interface (`var s any = 5; m[s] = v`)
// falls straight through to codegen_map_key_to_slot's own is_lvalue reload,
// which is correct there since the map's declared key type and the key
// expression's type are the same interface struct type.
//
// Why this can't be folded into codegen_map_key_to_slot itself: that
// function's is_lvalue reload loads `key_val->llvm_value` using the
// DECLARED key type `kt`'s LLVM type, assuming the storage it points at
// already has that type. For a concrete key into an interface-keyed map
// (e.g. `m[1] = 10` where m is map[any]int), that assumption is false — `1`
// is an i64 rvalue (or an i64* alloca if it came from a variable), not a
// `{vtable,data}` pair. Boxing must happen — and any is_lvalue reload of the
// CONCRETE value must happen using the CONCRETE type — strictly before
// codegen_map_key_to_slot ever sees kt=TYPE_INTERFACE, hence a separate
// pre-step rather than an arm inside that function.
//
// Mutates `key_val` in place (llvm_value/goo_type/is_lvalue) on success.
// Returns 1 on success (including the no-op cases above), 0 on failure
// (already reported via codegen_error).
int codegen_box_map_key_if_needed(CodeGenerator* codegen, TypeChecker* checker,
                                  ValueInfo* key_val, Type* key_type, Position pos) {
    if (!key_val || !key_type || key_type->kind != TYPE_INTERFACE) return 1;
    if (!codegen_needs_interface_box(codegen, key_type, key_val->goo_type)) {
        return 1;
    }

    LLVMValueRef raw = key_val->llvm_value;
    if (key_val->is_lvalue) {
        LLVMTypeRef llvm_t = codegen_type_to_llvm(codegen, key_val->goo_type);
        if (!llvm_t) return 0;
        raw = LLVMBuildLoad2(codegen->builder, llvm_t, raw, "mapkey_concrete_load");
    }
    LLVMValueRef boxed = codegen_interface_box(codegen, checker, key_type, key_val->goo_type, raw, pos);
    if (!boxed) {
        codegen_error(codegen, pos, "failed to box map key into interface key type");
        return 0;
    }
    key_val->llvm_value = boxed;
    key_val->goo_type = key_type;
    key_val->is_lvalue = 0;
    return 1;
}

// Pack a key value into the i64 slot. STRING: store the {ptr, len} aggregate
// in a stack GooStrKey and PtrToInt its address (NOT codegen_map_value_to_slot
// — that heap-boxes strings; the runtime compares by length and bytes, so the
// address carries no identity). INLINE: reuse the value-slot packer (its
// inline arm is exactly PtrToInt/ZExt/SExt/bitcast — safe to share because
// map keys are restricted to inline-eligible types; Task 3's typecheck gate
// enforces that).
//
// `key_val` carries is_lvalue: a key expression that is itself an lvalue
// (slice/array element `a[i]`, struct field `p.X`, string byte-index `s[i]`
// — codegen_generate_index_expr/codegen_generate_selector_expr always return
// those as is_lvalue=1 with llvm_value the element/field ADDRESS, not the
// value) must be loaded to its rvalue here before packing — mirrored from
// the value/RHS load every value-slot call site already does. Without this
// load, INLINE keys would sext/zext a `ptr` (LLVM verifier failure) and
// STRING keys would ExtractValue a raw address instead of the string
// aggregate (compiler SIGSEGV).
LLVMValueRef codegen_map_key_to_slot(CodeGenerator* codegen, TypeChecker* checker,
                                     ValueInfo* key_val, Type* key_type) {
    (void)checker;
    if (!codegen || !key_val || !key_val->llvm_value) return NULL;
    Type* kt = key_type ? key_type : key_val->goo_type;
    LLVMValueRef raw = key_val->llvm_value;
    if (key_val->is_lvalue && kt) {
        LLVMTypeRef llvm_kt = codegen_type_to_llvm(codegen, kt);
        if (llvm_kt) {
            raw = LLVMBuildLoad2(codegen->builder, llvm_kt, raw, "mapkey_load");
        }
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    if (kt && kt->kind == TYPE_STRING) {
        // The slot is a pointer to a GooStrKey {ptr, len} (include/runtime.h),
        // which has the string aggregate's own layout, so the whole aggregate
        // is stored. Passing only the char* lost the length. The header lives
        // in an entry-block alloca, so a map write in a loop does not grow the
        // stack; the runtime copies it on insert and never keeps this pointer.
        LLVMTypeRef str_ty = codegen_type_to_llvm(codegen, kt);
        if (!str_ty) { return NULL; }
        LLVMValueRef hdr = codegen_create_entry_alloca(codegen, str_ty, "kstr_hdr");
        if (!hdr) { return NULL; }
        LLVMBuildStore(codegen->builder, raw, hdr);
        return LLVMBuildPtrToInt(codegen->builder, hdr, i64, "kstr_slot");
    }
    if (kt && kt->kind == TYPE_STRUCT) {
        // Heap-copy the struct key (mirrors codegen_map_value_to_slot's
        // boxed-value arm): two DISTINCT copies with equal fields must
        // still hit the same map entry, which the synthesized
        // goo.structeq.<id> comparator (not pointer identity) provides —
        // the slot only needs to carry an address the comparator can
        // dereference. `raw` is already the loaded struct VALUE (composite
        // literals and identifiers both yield rvalues here; the is_lvalue
        // load above already ran for lvalue key expressions).
        LLVMTypeRef sty = codegen_type_to_llvm(codegen, kt);
        if (!sty) return NULL;
        LLVMValueRef size = LLVMSizeOf(sty);
        LLVMValueRef mem = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
        LLVMBuildStore(codegen->builder, raw, mem);
        return LLVMBuildPtrToInt(codegen->builder, mem, i64, "skey_slot");
    }
    if (kt && kt->kind == TYPE_INTERFACE) {
        // Interface-typed map keys (Task 2): heap-copy the boxed `{vtable,
        // data}` value — mirrors the struct arm immediately above exactly
        // (an interface key is, ABI-wise, just another two-pointer
        // aggregate). `raw` is already the loaded interface VALUE: either
        // the key expression's own static type was already TYPE_INTERFACE
        // (is_lvalue load above used kt == the interface struct type, which
        // is correct), or the caller pre-boxed a concrete key into this
        // interface via codegen_box_map_key_if_needed before reaching here
        // (every call site that packs a user-supplied key does this — see
        // that helper's doc comment). Two DISTINCT boxes of the SAME dynamic
        // type+value must still hit the same map entry, which
        // goo_iface_key_eq (not pointer identity) provides — the slot only
        // needs to carry an address the comparator can dereference.
        LLVMTypeRef ifty = codegen_type_to_llvm(codegen, kt);
        if (!ifty) return NULL;
        LLVMValueRef size = LLVMSizeOf(ifty);
        LLVMValueRef mem = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
        LLVMBuildStore(codegen->builder, raw, mem);
        return LLVMBuildPtrToInt(codegen->builder, mem, i64, "ikey_slot");
    }
    // Arc 9 (i) rider: truncate an integer key into the DECLARED key
    // domain before packing. The checker deliberately admits a wider
    // plain variable as a key (the v1 narrowing-laxness wall), and lax
    // narrowing means truncation everywhere else — so `m[k]` with k
    // int64 = 261 on a map[int8]int must hit key 5, not store a raw 261
    // that coexists with 5 (a silent map[int64]). Trunc-then-widen: the
    // coerce narrows raw to kt's width (no-op when already exact), and
    // the slot packer below re-widens to i64 by kt's signedness. This is
    // the single key funnel, so set/get/comma-ok/literal-init/delete all
    // agree.
    if (kt && type_is_integer(kt)) {
        LLVMTypeRef llvm_kt = codegen_type_to_llvm(codegen, kt);
        if (llvm_kt) {
            int src_signed = key_val->goo_type
                             ? type_is_signed(key_val->goo_type) : 1;
            raw = codegen_coerce_to_type(codegen, raw, src_signed, llvm_kt);
        }
    }
    return codegen_map_value_to_slot(codegen, raw, kt);
}

// Inverse for range key binding. STRING: the slot is the entry's stored
// GooStrKey*; load its {ptr, len} and copy the bytes into a fresh string, so
// the loop variable stays valid if the entry is deleted during the walk.
// INLINE: reuse the value unpacker.
LLVMValueRef codegen_map_slot_to_key(CodeGenerator* codegen, LLVMValueRef slot, Type* key_type) {
    if (!codegen || !slot) return NULL;
    if (key_type && key_type->kind == TYPE_STRING) {
        LLVMTypeRef str_ty = codegen_type_to_llvm(codegen, key_type);
        if (!str_ty) { return NULL; }
        LLVMValueRef hp = LLVMBuildIntToPtr(codegen->builder, slot,
                                            LLVMPointerType(str_ty, 0), "kstr_hdr");
        LLVMValueRef stored = LLVMBuildLoad2(codegen->builder, str_ty, hp, "kstr_stored");
        // Two named locals, not two call arguments: C leaves the order of
        // argument evaluation unspecified, so gcc and clang emitted these two
        // extractvalue instructions in opposite orders and the IR differed
        // between compilers.
        LLVMValueRef kstr_ptr = LLVMBuildExtractValue(codegen->builder, stored, 0, "kstr_ptr");
        LLVMValueRef kstr_len = LLVMBuildExtractValue(codegen->builder, stored, 1, "kstr_len");
        return codegen_string_from_bytes(codegen, kstr_ptr, kstr_len);
    }
    if (key_type && key_type->kind == TYPE_STRUCT) {
        LLVMTypeRef sty = codegen_type_to_llvm(codegen, key_type);
        if (!sty) return NULL;
        LLVMValueRef sp = LLVMBuildIntToPtr(codegen->builder, slot,
                                           LLVMPointerType(sty, 0), "skey_ptr");
        return LLVMBuildLoad2(codegen->builder, sty, sp, "skey_val");
    }
    if (key_type && key_type->kind == TYPE_INTERFACE) {
        // Interface-typed map keys (Task 2): inverse of codegen_map_key_to_
        // slot's TYPE_INTERFACE arm — IntToPtr the slot back to a pointer to
        // the boxed `{vtable, data}` value and load it. Used by range-over-
        // map's key binding (statement_codegen.c).
        LLVMTypeRef ifty = codegen_type_to_llvm(codegen, key_type);
        if (!ifty) return NULL;
        LLVMValueRef ip = LLVMBuildIntToPtr(codegen->builder, slot,
                                           LLVMPointerType(ifty, 0), "ikey_ptr");
        return LLVMBuildLoad2(codegen->builder, ifty, ip, "ikey_val");
    }
    return codegen_map_slot_to_value(codegen, slot, key_type);
}

#endif
