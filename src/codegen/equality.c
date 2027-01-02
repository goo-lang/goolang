#include "src/codegen/equality.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// i1: do two goo string aggregates {ptr, len} hold the same bytes? Length
// first, then memcmp. strcmp stopped at the first NUL and read to the end of a
// substring's parent buffer, so the struct- and interface-key comparators
// merged distinct keys (H2). The memcmp length is forced to 0 when the lengths
// differ, so it never reads past a shorter operand.
static LLVMValueRef codegen_emit_string_eq(CodeGenerator* codegen, LLVMValueRef va, LLVMValueRef vb) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i8p = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
    // The call has its own type: an extern "C" declaration of the program can give the
    // symbol another one.
    LLVMTypeRef params[3] = { i8p, i8p, i64 };
    LLVMTypeRef memcmp_type = LLVMFunctionType(i32, params, 3, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "memcmp");
    if (!fn) {
        fn = LLVMAddFunction(codegen->module, "memcmp", memcmp_type);
    }
    LLVMBuilderRef b = codegen->builder;
    LLVMValueRef pa = LLVMBuildExtractValue(b, va, 0, "seq.pa");
    LLVMValueRef pb = LLVMBuildExtractValue(b, vb, 0, "seq.pb");
    LLVMValueRef la = LLVMBuildExtractValue(b, va, 1, "seq.la");
    LLVMValueRef lb = LLVMBuildExtractValue(b, vb, 1, "seq.lb");
    LLVMValueRef len_eq = LLVMBuildICmp(b, LLVMIntEQ, la, lb, "seq.leneq");
    LLVMValueRef n = LLVMBuildSelect(b, len_eq, la, LLVMConstInt(i64, 0, 0), "seq.n");
    LLVMValueRef args[3] = { pa, pb, n };
    LLVMValueRef r = LLVMBuildCall2(b, memcmp_type, fn, args, 3, "seq.memcmp");
    LLVMValueRef bytes_eq = LLVMBuildICmp(b, LLVMIntEQ, r, LLVMConstInt(i32, 0, 0), "seq.bytes");
    return LLVMBuildAnd(b, len_eq, bytes_eq, "seq.eq");
}

// i1: two `error` values are equal when both are nil, or when both have the same
// handle. `err == err` has the same rule (codegen_nullable_pair_eq).
static LLVMValueRef emit_error_eq(CodeGenerator* codegen, LLVMValueRef va, LLVMValueRef vb) {
    LLVMBuilderRef b = codegen->builder;
    LLVMValueRef set_a = codegen_nullable_has_value(codegen, va);
    LLVMValueRef set_b = codegen_nullable_has_value(codegen, vb);
    LLVMValueRef both_or_none = LLVMBuildICmp(b, LLVMIntEQ, set_a, set_b, "erreq.state");
    LLVMValueRef handle_a = LLVMBuildExtractValue(b, va, 1, "erreq.a");
    LLVMValueRef handle_b = LLVMBuildExtractValue(b, vb, 1, "erreq.b");
    LLVMValueRef same_handle = LLVMBuildICmp(b, LLVMIntEQ, handle_a, handle_b, "erreq.handle");
    LLVMValueRef is_nil = LLVMBuildNot(b, set_a, "erreq.nil");
    return LLVMBuildAnd(b, both_or_none, LLVMBuildOr(b, is_nil, same_handle, "erreq.value"), "erreq");
}

LLVMValueRef codegen_emit_interface_eq(CodeGenerator* codegen, LLVMValueRef a, LLVMValueRef b) {
    LLVMValueRef equal_fn = LLVMGetNamedFunction(codegen->module, "goo_iface_equal");
    if (!equal_fn) {
        return NULL;
    }
    LLVMBuilderRef builder = codegen->builder;
    LLVMTypeRef word = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef a_data = LLVMBuildExtractValue(builder, a, 1, "ifeq.adata");
    LLVMValueRef b_data = LLVMBuildExtractValue(builder, b, 1, "ifeq.bdata");
    LLVMValueRef args[4] = {
        LLVMBuildExtractValue(builder, a, 0, "ifeq.avt"),
        LLVMBuildPtrToInt(builder, a_data, word, "ifeq.aword"),
        LLVMBuildExtractValue(builder, b, 0, "ifeq.bvt"),
        LLVMBuildPtrToInt(builder, b_data, word, "ifeq.bword"),
    };
    LLVMValueRef equal = LLVMBuildCall2(builder, LLVMGlobalGetValueType(equal_fn), equal_fn,
                                        args, 4, "ifeq");
    return LLVMBuildICmp(builder, LLVMIntNE, equal, LLVMConstInt(LLVMTypeOf(equal), 0, 0),
                         "ifeq.bit");
}

// Emit `i1 (*pa == *pb)` for one value of Goo type `t`, where `pa`/`pb` are
// pointers to two values of that type, inside comparator `fn`. The builder
// may end in a DIFFERENT block than it started in (an array loop appends
// blocks), so the caller must continue from the builder's current block.
// Recurses for an array element; a nested struct calls that struct's own
// comparator. Returns NULL when a type has no LLVM mapping or no lowering.
static LLVMValueRef codegen_emit_value_eq_at(CodeGenerator* codegen, TypeChecker* checker,
                                             LLVMValueRef fn, Type* t,
                                             LLVMValueRef pa, LLVMValueRef pb) {
    GOO_ASSERT(codegen && t && pa && pb);
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);

    if (t->kind == TYPE_STRUCT) {
        LLVMValueRef nested_eq = codegen_get_or_emit_struct_key_eq(codegen, checker, t);
        if (!nested_eq) {
            return NULL;
        }
        LLVMValueRef na = LLVMBuildPtrToInt(codegen->builder, pa, i64, "nfa.i64");
        LLVMValueRef nb = LLVMBuildPtrToInt(codegen->builder, pb, i64, "nfb.i64");
        LLVMValueRef nargs[2] = { na, nb };
        LLVMValueRef r = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(nested_eq),
                                        nested_eq, nargs, 2, "nested.eq");
        // r is the nested comparator's own i32 (1 == equal), not a raw 3-way
        // compare: != 0 means "equal".
        return LLVMBuildICmp(codegen->builder, LLVMIntNE, r, LLVMConstInt(i32, 0, 0), "nested.eqbit");
    }

    if (t->kind == TYPE_ARRAY) {
        // Element loop: i = 0..N-1, stop at the first unequal pair. The result
        // phi is 1 when the loop runs out and 0 from the unequal exit.
        LLVMTypeRef aty = codegen_type_to_llvm(codegen, t);
        if (!aty) {
            return NULL;
        }
        LLVMBasicBlockRef pre = LLVMGetInsertBlock(codegen->builder);
        LLVMBasicBlockRef head = LLVMAppendBasicBlockInContext(ctx, fn, "arreq.head");
        LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(ctx, fn, "arreq.body");
        LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, fn, "arreq.done");
        LLVMBuildBr(codegen->builder, head);

        LLVMPositionBuilderAtEnd(codegen->builder, head);
        LLVMValueRef idx = LLVMBuildPhi(codegen->builder, i64, "arreq.i");
        LLVMValueRef more = LLVMBuildICmp(codegen->builder, LLVMIntULT, idx,
                                          LLVMConstInt(i64, (unsigned long long)t->data.array.length, 0),
                                          "arreq.more");
        LLVMBuildCondBr(codegen->builder, more, body, done);

        LLVMPositionBuilderAtEnd(codegen->builder, body);
        LLVMValueRef gep_idx[2] = { LLVMConstInt(i64, 0, 0), idx };
        LLVMValueRef ea = LLVMBuildGEP2(codegen->builder, aty, pa, gep_idx, 2, "arreq.ea");
        LLVMValueRef eb = LLVMBuildGEP2(codegen->builder, aty, pb, gep_idx, 2, "arreq.eb");
        LLVMValueRef el_eq = codegen_emit_value_eq_at(codegen, checker, fn,
                                                      t->data.array.element_type, ea, eb);
        if (!el_eq) {
            return NULL;
        }
        LLVMBasicBlockRef body_end = LLVMGetInsertBlock(codegen->builder);
        LLVMValueRef next = LLVMBuildAdd(codegen->builder, idx, LLVMConstInt(i64, 1, 0), "arreq.next");
        LLVMBuildCondBr(codegen->builder, el_eq, head, done);

        LLVMValueRef zero_i64 = LLVMConstInt(i64, 0, 0);
        LLVMAddIncoming(idx, &zero_i64, &pre, 1);
        LLVMAddIncoming(idx, &next, &body_end, 1);

        LLVMPositionBuilderAtEnd(codegen->builder, done);
        LLVMTypeRef i1 = LLVMInt1TypeInContext(ctx);
        LLVMValueRef res = LLVMBuildPhi(codegen->builder, i1, "arreq.res");
        LLVMValueRef one_v = LLVMConstInt(i1, 1, 0);
        LLVMValueRef zero_v = LLVMConstInt(i1, 0, 0);
        LLVMAddIncoming(res, &one_v, &head, 1);
        LLVMAddIncoming(res, &zero_v, &body_end, 1);
        return res;
    }

    LLVMTypeRef llty = codegen_type_to_llvm(codegen, t);
    if (!llty) {
        return NULL;
    }
    LLVMValueRef va = LLVMBuildLoad2(codegen->builder, llty, pa, "fa");
    LLVMValueRef vb = LLVMBuildLoad2(codegen->builder, llty, pb, "fb");
    if (t->kind == TYPE_STRING) {
        return codegen_emit_string_eq(codegen, va, vb);
    }
    if (t->kind == TYPE_INTERFACE) {
        return codegen_emit_interface_eq(codegen, va, vb);
    }
    if (type_is_error(t)) {
        return emit_error_eq(codegen, va, vb);
    }
    if (t->kind == TYPE_FLOAT32 || t->kind == TYPE_FLOAT64) {
        // oeq: NaN is never equal to itself and +0 equals -0, as in Go.
        return LLVMBuildFCmp(codegen->builder, LLVMRealOEQ, va, vb, "feq");
    }
    // int/uint/bool/char/pointer/channel.
    return LLVMBuildICmp(codegen->builder, LLVMIntEQ, va, vb, "eq");
}

// Struct-typed map keys (Task 2): synthesize (or return the cached) per-field
// equality comparator for `struct_type` — `i32 @goo.structeq.<id>(i64 a, i64
// b)`. Cast both slots to `struct_type*`, then for every DECLARED field (in
// order, so LLVM struct-field index == Goo field index — codegen_get_struct_
// type builds them 1:1):
//   - string             : extract field 0 (char*) from both loaded string
//                           aggregates, length then memcmp.
//   - nested struct       : GEP the field's ADDRESS in both operands,
//                           PtrToInt, and call THAT type's comparator
//                           (recursive codegen_get_or_emit_struct_key_eq,
//                           emitting the nested one first if not cached yet).
//   - float32/float64     : `fcmp oeq` (Go `==`; a NaN field is therefore
//                           never retrievable, matching Go — not a bug).
//   - everything else     : `icmp eq` (int/uint/bool/char/pointer — the only
//                           other kinds struct_is_comparable_key admits,
//                           type_checker.c).
// Short-circuits on the first mismatch (branches to a single shared "ret 0"
// block); falling through every field's compare reaches "ret 1". Cached by
// struct Type* IDENTITY (not name) so this is emitted exactly once per
// distinct type — including two independent anonymous struct types, which
// would otherwise collide if the cache were keyed by name (both have none).
// Returns NULL (no partial function left registered beyond an empty body —
// callers must treat any NULL as synthesis failure) if `struct_type` isn't a
// struct or a field's LLVM type can't be resolved.
LLVMValueRef codegen_get_or_emit_struct_key_eq(CodeGenerator* codegen, TypeChecker* checker,
                                               Type* struct_type) {
    if (!codegen || !struct_type || struct_type->kind != TYPE_STRUCT) return NULL;

    for (size_t i = 0; i < codegen->structeq_cache_size; i++) {
        if (codegen->structeq_cache_keys[i] == struct_type) {
            return codegen->structeq_cache_vals[i];
        }
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);

    LLVMTypeRef sty = codegen_type_to_llvm(codegen, struct_type);
    if (!sty) return NULL;
    LLVMTypeRef sptr = LLVMPointerType(sty, 0);

    char fname[64];
    snprintf(fname, sizeof(fname), "goo.structeq.%lu", codegen->structeq_counter++);
    LLVMTypeRef param_types[2] = { i64, i64 };
    LLVMTypeRef fnty = LLVMFunctionType(i32, param_types, 2, 0);
    LLVMValueRef fn = LLVMAddFunction(codegen->module, fname, fnty);
    if (!fn) return NULL;

    // Insert into the cache BEFORE emitting the body: a nested struct field
    // referring back to an ancestor type (mutual struct-in-struct nesting)
    // would otherwise recurse forever instead of reusing this in-progress
    // function — mirrors codegen_get_struct_type's opaque-struct-first
    // insertion for the identical reason (type_mapping.c).
    if (codegen->structeq_cache_size == codegen->structeq_cache_cap) {
        size_t new_cap = codegen->structeq_cache_cap ? codegen->structeq_cache_cap * 2 : 8;
        const Type** new_keys = realloc(codegen->structeq_cache_keys, new_cap * sizeof(const Type*));
        if (!new_keys) return NULL;
        codegen->structeq_cache_keys = new_keys;
        LLVMValueRef* new_vals = realloc(codegen->structeq_cache_vals, new_cap * sizeof(LLVMValueRef));
        if (!new_vals) return NULL;
        codegen->structeq_cache_vals = new_vals;
        codegen->structeq_cache_cap = new_cap;
    }
    codegen->structeq_cache_keys[codegen->structeq_cache_size] = struct_type;
    codegen->structeq_cache_vals[codegen->structeq_cache_size] = fn;
    codegen->structeq_cache_size++;

    // Emit the body, saving/restoring the caller's insert point (mirrors
    // build_thunk, interface_codegen.c) — this function may be synthesized
    // mid-expression (a map creation site inside some other function's body).
    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, fn, "entry");
    LLVMBasicBlockRef ret1_bb = LLVMAppendBasicBlockInContext(ctx, fn, "structeq.ret1");
    LLVMBasicBlockRef ret0_bb = LLVMAppendBasicBlockInContext(ctx, fn, "structeq.ret0");

    LLVMPositionBuilderAtEnd(codegen->builder, entry);
    LLVMValueRef a = LLVMGetParam(fn, 0);
    LLVMValueRef b = LLVMGetParam(fn, 1);
    LLVMValueRef pa = LLVMBuildIntToPtr(codegen->builder, a, sptr, "structeq.pa");
    LLVMValueRef pb = LLVMBuildIntToPtr(codegen->builder, b, sptr, "structeq.pb");

    size_t fc = struct_type->data.struct_type.field_count;
    for (size_t i = 0; i < fc; i++) {
        StructField* fld = &struct_type->data.struct_type.fields[i];
        // Go: "non-blank fields" decide equality. A blank `_` field is padding.
        if (!fld->type || (fld->name && strcmp(fld->name, "_") == 0)) {
            continue;
        }
        LLVMValueRef fpa = LLVMBuildStructGEP2(codegen->builder, sty, pa, (unsigned)i, "fa.ptr");
        LLVMValueRef fpb = LLVMBuildStructGEP2(codegen->builder, sty, pb, (unsigned)i, "fb.ptr");
        LLVMValueRef eq_bit = codegen_emit_value_eq_at(codegen, checker, fn, fld->type, fpa, fpb);
        if (!eq_bit) {
            LLVMPositionBuilderAtEnd(codegen->builder, saved);
            return NULL;
        }
        // Short-circuit on the first field that differs, in source order.
        LLVMBasicBlockRef next_bb = LLVMAppendBasicBlockInContext(ctx, fn, "structeq.next");
        LLVMBuildCondBr(codegen->builder, eq_bit, next_bb, ret0_bb);
        LLVMPositionBuilderAtEnd(codegen->builder, next_bb);
    }
    // Every compared field matched (or there were none: an empty struct).
    LLVMBuildBr(codegen->builder, ret1_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, ret1_bb);
    LLVMBuildRet(codegen->builder, LLVMConstInt(i32, 1, 0));
    LLVMPositionBuilderAtEnd(codegen->builder, ret0_bb);
    LLVMBuildRet(codegen->builder, LLVMConstInt(i32, 0, 0));

    if (saved) {
        LLVMPositionBuilderAtEnd(codegen->builder, saved);
    }
    return fn;
}

LLVMValueRef codegen_emit_type_eq(CodeGenerator* codegen, TypeChecker* checker, Type* concrete) {
    GOO_ASSERT(codegen && concrete && !type_uncomparable_part(concrete));
    // Its signature is the same, and it takes pointers to two values too.
    if (concrete->kind == TYPE_STRUCT) {
        return codegen_get_or_emit_struct_key_eq(codegen, checker, concrete);
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(ctx, 0);

    char fname[64];
    (void)snprintf(fname, sizeof(fname), "goo.typeeq.%lu", codegen->typeeq_counter++);
    LLVMTypeRef param_types[2] = { i64, i64 };
    LLVMValueRef fn = LLVMAddFunction(codegen->module, fname,
                                      LLVMFunctionType(i32, param_types, 2, 0));

    // The caller can be in the middle of another function.
    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMPositionBuilderAtEnd(codegen->builder, LLVMAppendBasicBlockInContext(ctx, fn, "entry"));
    LLVMValueRef pa = LLVMBuildIntToPtr(codegen->builder, LLVMGetParam(fn, 0), ptr, "typeeq.pa");
    LLVMValueRef pb = LLVMBuildIntToPtr(codegen->builder, LLVMGetParam(fn, 1), ptr, "typeeq.pb");
    LLVMValueRef equal = codegen_emit_value_eq_at(codegen, checker, fn, concrete, pa, pb);
    if (equal) {
        LLVMBuildRet(codegen->builder, LLVMBuildZExt(codegen->builder, equal, i32, "typeeq.r"));
    }
    if (saved) {
        LLVMPositionBuilderAtEnd(codegen->builder, saved);
    }
    return equal ? fn : NULL;
}
