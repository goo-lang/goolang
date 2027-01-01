// map_key.c: how a map treats its key type.
//
// A map with a struct key needs two functions of that type: one compares two keys
// (codegen_get_or_emit_struct_key_eq) and one hashes a key. THE TWO MUST AGREE:
// keys that are equal must have equal hashes, or a lookup misses a key that is in
// the map. So a field that the comparison skips is not in the hash, and +0 and -0,
// which are equal, have one hash.

#include "codegen.h"
#include "goo_assert.h"
#include "object_layout.h"
#include "src/codegen/equality.h"
#include "src/codegen/map_key.h"
#include <stdio.h>
#include <string.h>

#if LLVM_AVAILABLE

// Call the runtime function `name` with the hash so far as its first argument.
static LLVMValueRef call_hash(CodeGenerator* codegen, const char* name, LLVMValueRef* args, unsigned count) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, name);
    GOO_ASSERT(fn != NULL);   // runtime_functions_declare declares it
    return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, count, "hash");
}

// The 64 bits that stand for a number or a pointer. NULL for another value.
static LLVMValueRef scalar_bits(CodeGenerator* codegen, LLVMValueRef value) {
    LLVMBuilderRef b = codegen->builder;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeKind kind = LLVMGetTypeKind(LLVMTypeOf(value));
    if (kind == LLVMPointerTypeKind) {
        return LLVMBuildPtrToInt(b, value, i64, "hash.ptr");
    }
    if (kind == LLVMFloatTypeKind || kind == LLVMDoubleTypeKind) {
        LLVMValueRef zero = LLVMConstReal(LLVMTypeOf(value), 0.0);
        LLVMValueRef is_zero = LLVMBuildFCmp(b, LLVMRealOEQ, value, zero, "hash.iszero");
        value = LLVMBuildSelect(b, is_zero, zero, value, "hash.zero");
        LLVMTypeRef bits = (kind == LLVMFloatTypeKind) ? LLVMInt32TypeInContext(codegen->context) : i64;
        value = LLVMBuildBitCast(b, value, bits, "hash.bits");
        kind = LLVMIntegerTypeKind;
    }
    return (kind == LLVMIntegerTypeKind) ? LLVMBuildZExtOrBitCast(b, value, i64, "hash.word") : NULL;
}

static LLVMValueRef hash_value_at(CodeGenerator* codegen, Type* t, LLVMValueRef at, LLVMValueRef h);

// Put each element of the array at `at` into the hash: a loop over 0..length-1.
static LLVMValueRef hash_array_at(CodeGenerator* codegen, Type* t, LLVMTypeRef llvm_type, LLVMValueRef at, LLVMValueRef h) {
    LLVMBuilderRef b = codegen->builder;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMBasicBlockRef before = LLVMGetInsertBlock(b);
    LLVMValueRef fn = LLVMGetBasicBlockParent(before);
    LLVMBasicBlockRef head = LLVMAppendBasicBlockInContext(codegen->context, fn, "hash.head");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(codegen->context, fn, "hash.body");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(codegen->context, fn, "hash.done");
    LLVMBuildBr(b, head);

    LLVMPositionBuilderAtEnd(b, head);
    LLVMValueRef i = LLVMBuildPhi(b, i64, "hash.i");
    LLVMValueRef sum = LLVMBuildPhi(b, i64, "hash.sum");
    LLVMValueRef length = LLVMConstInt(i64, (unsigned long long)t->data.array.length, 0);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, i, length, "hash.more"), body, done);

    LLVMPositionBuilderAtEnd(b, body);
    LLVMValueRef index[] = { LLVMConstInt(i64, 0, 0), i };
    LLVMValueRef element = LLVMBuildGEP2(b, llvm_type, at, index, 2, "hash.element");
    LLVMValueRef next_sum = hash_value_at(codegen, t->data.array.element_type, element, sum);
    LLVMValueRef next_i = LLVMBuildAdd(b, i, LLVMConstInt(i64, 1, 0), "hash.next");
    LLVMBasicBlockRef body_end = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, head);

    LLVMBasicBlockRef from[] = { before, body_end };
    LLVMValueRef i_in[] = { LLVMConstInt(i64, 0, 0), next_i };
    LLVMValueRef sum_in[] = { h, next_sum };
    LLVMAddIncoming(i, i_in, from, 2);
    LLVMAddIncoming(sum, sum_in, from, 2);
    LLVMPositionBuilderAtEnd(b, done);
    return sum;
}

// Put the value of type `t` at the address `at` into the hash `h`.
//
// A value that has no hash here (an interface) stays out of it. The hash is then
// still correct, because equal keys have equal hashes. Keys that differ only in
// that value share a bucket, and the comparison tells them apart.
static LLVMValueRef hash_value_at(CodeGenerator* codegen, Type* t, LLVMValueRef at, LLVMValueRef h) {
    LLVMBuilderRef b = codegen->builder;
    LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, t);
    if (!llvm_type) {
        return h;
    }
    if (t->kind == TYPE_STRUCT) {
        for (size_t i = 0; i < t->data.struct_type.field_count; i++) {
            const StructField* field = &t->data.struct_type.fields[i];
            // The comparison skips a blank field too.
            if (!field->type || (field->name && strcmp(field->name, "_") == 0)) {
                continue;
            }
            LLVMValueRef field_at = LLVMBuildStructGEP2(b, llvm_type, at, (unsigned)i, "hash.at");
            h = hash_value_at(codegen, field->type, field_at, h);
        }
        return h;
    }
    if (t->kind == TYPE_ARRAY) {
        return hash_array_at(codegen, t, llvm_type, at, h);
    }
    LLVMValueRef value = LLVMBuildLoad2(b, llvm_type, at, "hash.value");
    if (t->kind == TYPE_STRING) {
        LLVMValueRef args[] = { h, LLVMBuildExtractValue(b, value, 0, "hash.data"),
                                LLVMBuildExtractValue(b, value, 1, "hash.len") };
        return call_hash(codegen, "goo_hash_bytes", args, 3);
    }
    LLVMValueRef bits = scalar_bits(codegen, value);
    if (!bits) {
        return h;
    }
    LLVMValueRef args[] = { h, bits };
    return call_hash(codegen, "goo_hash_word", args, 2);
}

// `i64 @goo.structhash.<comparator>(i64 key)`: the hash of the struct that `key`
// points at. One for each comparator, because the two belong together.
static LLVMValueRef struct_key_hash(CodeGenerator* codegen, Type* type, LLVMValueRef key_eq) {
    size_t eq_len = 0;
    char name[96];
    int written = snprintf(name, sizeof(name), "goo.structhash.%s", LLVMGetValueName2(key_eq, &eq_len));
    GOO_ASSERT(written > 0 && (size_t)written < sizeof(name));
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, name);
    if (fn) {
        return fn;
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(codegen->context, 0);
    fn = LLVMAddFunction(codegen->module, name, LLVMFunctionType(i64, &i64, 1, 0));

    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMPositionBuilderAtEnd(codegen->builder, LLVMAppendBasicBlockInContext(codegen->context, fn, "entry"));
    LLVMValueRef address = LLVMBuildIntToPtr(codegen->builder, LLVMGetParam(fn, 0), ptr, "hash.key");
    LLVMBuildRet(codegen->builder, hash_value_at(codegen, type, address, LLVMConstInt(i64, GOO_HASH_SEED, 0)));
    if (saved) {
        LLVMPositionBuilderAtEnd(codegen->builder, saved);
    }
    return fn;
}

// Map key kind for goo_map_new_sv: STRING(0) for string keys, INLINE(1) for
// integer/uint/bool/rune/byte/pointer, STRUCT(2) for a struct key compared
// via the map's synthesized per-field comparator (goo.structeq.<id>, see
// codegen_get_or_emit_struct_key_eq in equality.c), IFACE(3) for an interface-typed
// key compared via the runtime's goo_iface_key_eq (Task 2). Matches
// runtime.h's GOO_MAPKEY_* enum.
int codegen_map_key_kind(Type* key_type) {
    if (key_type && key_type->kind == TYPE_INTERFACE) return 3 /*GOO_MAPKEY_IFACE*/;
    if (key_type && key_type->kind == TYPE_STRUCT) return 2 /*GOO_MAPKEY_STRUCT*/;
    return (key_type && key_type->kind == TYPE_STRING) ? 0 /*GOO_MAPKEY_STRING*/ : 1 /*INLINE*/;
}

LLVMValueRef codegen_emit_map_new(CodeGenerator* codegen, TypeChecker* checker, Type* key_type, Position pos) {
    LLVMValueRef new_fn = LLVMGetNamedFunction(codegen->module, "goo_map_new_sv");
    if (!new_fn) {
        codegen_error(codegen, pos, "internal: goo_map_new_sv is not declared");
        return NULL;
    }
    LLVMValueRef none = LLVMConstPointerNull(LLVMPointerTypeInContext(codegen->context, 0));
    LLVMValueRef key_eq = none;
    LLVMValueRef key_hash = none;
    if (key_type && key_type->kind == TYPE_STRUCT) {
        key_eq = codegen_get_or_emit_struct_key_eq(codegen, checker, key_type);
        key_hash = key_eq ? struct_key_hash(codegen, key_type, key_eq) : none;
    }
    if (key_type && key_type->kind == TYPE_INTERFACE) {
        // No hash: the dynamic type of the key has none in its descriptor. The
        // runtime keeps such a map on its list.
        key_eq = LLVMGetNamedFunction(codegen->module, "goo_iface_key_eq");
    }
    if (!key_eq) {
        codegen_error(codegen, pos, "internal: no comparison function for the map key type");
        return NULL;
    }
    LLVMValueRef kind = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), codegen_map_key_kind(key_type), 0);
    LLVMValueRef args[] = { kind, key_eq, key_hash };
    return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(new_fn), new_fn, args, 3, "map_new");
}

#endif // LLVM_AVAILABLE
