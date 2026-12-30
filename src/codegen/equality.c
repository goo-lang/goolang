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

// Interface-typed map keys, Task 1 (vtable ABI shift): synthesize (or return
// the cached) per-concrete-type VALUE-equality comparator. It is stored as the
// eq_fn field of the per-type descriptor that interface vtable slot 0 points at
// (codegen_get_or_emit_type_desc, interface_codegen.c) —
// `i32 @goo.typeeq.<id>(i64 a, i64 b)`. `a`/`b` are the two interface `data`
// words for the SAME concrete type: the runtime only ever calls vtable
// slot 0 after a vtable-pointer match (goo_iface_key_eq, a later task), so
// both data words are guaranteed to be that one concrete's boxed
// representation, exactly mirroring codegen_interface_box's two shapes:
//   - TYPE_POINTER: boxed by aliasing (data IS the pointer, no heap copy) ->
//     icmp eq the two i64 words directly.
//   - integer/bool/char: boxed as a heap copy -> inttoptr each word to T*,
//     load, icmp eq.
//   - float32/float64: same shape, fcmp oeq (a NaN field is therefore never
//     equal to itself, matching Go/IEEE-754 — not a bug).
//   - string: inttoptr each word to the `{i8*,i64}` string aggregate, load,
//     compare length, then memcmp (codegen_emit_string_eq).
//   - struct (all fields comparator-safe): delegates STRAIGHT to
//     codegen_get_or_emit_struct_key_eq (#129) — its i32(i64,i64)-over-ptr-
//     to-heap-copy signature already matches a struct concrete's boxing
//     exactly; not re-synthesized, and NOT cached in typeeq_cache_keys/vals
//     (structeq_cache_keys/vals already memoizes it, so a second lookup here
//     would just be a wasted linear scan ahead of the one structeq_cache
//     already does).
//   - struct with a slice/map/func/interface/array field (NON-comparable in
//     Go): falls through to the uncomparable-panic stub below (arc3 Task 2).
//     struct_key_eq cannot lower `==` over an aggregate field, and the eq_fn
//     is baked into the descriptor eagerly at BOXING time — so delegating
//     unconditionally crashed the verifier the moment such a struct was boxed
//     into `any`, even without any comparison. Routing to the stub keeps
//     boxing legal and defers the error to a runtime panic on an actual
//     interface `==` (Go-faithful for a dynamic `any` operand).
//   - slice/map/func (uncomparable dynamic types, reachable through
//     `map[any]V` once a later task admits interface map keys): the single
//     shared `i32 @goo.uncmpeq(i64,i64)` stub — calls
//     `goo_panic("comparing uncomparable map key type")` and is
//     `unreachable` (Go-faithful: Go panics comparing/hashing an
//     uncomparable dynamic value, not a compile error). Any other concrete
//     kind not yet reachable as an interface concrete (TYPE_ARRAY,
//     TYPE_ENUM, TYPE_CHANNEL, ...) falls back to the same stub rather than
//     miscompiling or crashing the compiler.
// Cached by concrete Type* IDENTITY (typeeq_cache_keys/vals), mirroring
// codegen_get_or_emit_struct_key_eq's cache. Saves/restores the caller's
// builder insert position around emitting a new fn's body — codegen_
// interface_vtable may synthesize this mid-expression (a vtable built while
// generating some other function's body). Returns NULL on failure (the
// concrete's LLVM type can't be resolved, or `goo_panic` isn't declared in
// the module yet for the uncomparable-stub path).
LLVMValueRef codegen_get_or_emit_type_eq(CodeGenerator* codegen, TypeChecker* checker,
                                         Type* concrete) {
    if (!codegen || !concrete) return NULL;

    // Struct concretes: a struct whose fields are ALL comparator-safe gets
    // its real per-field value comparator (no synthesis here, no typeeq_cache
    // entry — see comment above). A struct with a slice/map/func/interface/
    // array field is NON-comparable in Go: boxing it into `any` is legal, but
    // codegen_get_or_emit_struct_key_eq would emit an illegal `icmp eq` over
    // that aggregate field (a verifier crash at BOXING time — the eq_fn is
    // baked eagerly into the type descriptor whether or not the value is ever
    // compared). Route those to the shared uncomparable-panic stub instead
    // (fall through to the !scalar_kind branch below): boxing then succeeds,
    // and only an actual interface `==` on the boxed value panics at runtime
    // ("comparing uncomparable ..."), which is Go-faithful — Go likewise
    // defers the error to a runtime panic when the static type is `any`. The
    // static-type case (both operands the concrete struct type) is walled
    // earlier with a positioned diagnostic in type_check_comparison_op.
    if (concrete->kind == TYPE_STRUCT && type_struct_fields_comparable(concrete)) {
        return codegen_get_or_emit_struct_key_eq(codegen, checker, concrete);
    }

    for (size_t i = 0; i < codegen->typeeq_cache_size; i++) {
        if (codegen->typeeq_cache_keys[i] == concrete) {
            return codegen->typeeq_cache_vals[i];
        }
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);

    const bool scalar_kind = (concrete->kind == TYPE_POINTER || type_is_integer(concrete) ||
                              concrete->kind == TYPE_BOOL || concrete->kind == TYPE_CHAR ||
                              concrete->kind == TYPE_FLOAT32 || concrete->kind == TYPE_FLOAT64 ||
                              concrete->kind == TYPE_STRING);

    if (!scalar_kind) {
        // Uncomparable (slice/map/func) or any not-yet-reachable concrete
        // kind: the single shared panic-stub, emitted at most once.
        if (codegen->uncmpeq_fn) return codegen->uncmpeq_fn;

        LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, "goo_panic");
        if (!panic_fn) return NULL;

        LLVMTypeRef param_types[2] = { i64, i64 };
        LLVMTypeRef fnty = LLVMFunctionType(i32, param_types, 2, 0);
        LLVMValueRef fn = LLVMAddFunction(codegen->module, "goo.uncmpeq", fnty);
        if (!fn) return NULL;
        // Register before emitting the body: this stub is shared by every
        // uncomparable concrete, so a second caller (still inside this same
        // synthesis) must see it already exists rather than trying to
        // LLVMAddFunction the same symbol name twice.
        codegen->uncmpeq_fn = fn;

        LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, fn, "entry");
        LLVMPositionBuilderAtEnd(codegen->builder, entry);
        LLVMValueRef msg = LLVMBuildGlobalStringPtr(
            codegen->builder, "comparing uncomparable map key type", "uncmpeq_msg");
        LLVMValueRef args[1] = { msg };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn), panic_fn, args, 1, "");
        LLVMBuildUnreachable(codegen->builder);
        if (saved) {
            LLVMPositionBuilderAtEnd(codegen->builder, saved);
        }
        return fn;
    }

    char fname[64];
    snprintf(fname, sizeof(fname), "goo.typeeq.%lu", codegen->typeeq_counter++);
    LLVMTypeRef param_types[2] = { i64, i64 };
    LLVMTypeRef fnty = LLVMFunctionType(i32, param_types, 2, 0);
    LLVMValueRef fn = LLVMAddFunction(codegen->module, fname, fnty);
    if (!fn) return NULL;

    // Register in the cache before emitting the body, mirroring structeq's
    // insert-before-body ordering (harmless here — a scalar/string/pointer
    // eq body never recurses back into this same concrete — kept only for
    // consistency with the sibling cache).
    if (codegen->typeeq_cache_size == codegen->typeeq_cache_cap) {
        size_t new_cap = codegen->typeeq_cache_cap ? codegen->typeeq_cache_cap * 2 : 8;
        const Type** new_keys = realloc(codegen->typeeq_cache_keys, new_cap * sizeof(const Type*));
        if (!new_keys) return NULL;
        codegen->typeeq_cache_keys = new_keys;
        LLVMValueRef* new_vals = realloc(codegen->typeeq_cache_vals, new_cap * sizeof(LLVMValueRef));
        if (!new_vals) return NULL;
        codegen->typeeq_cache_vals = new_vals;
        codegen->typeeq_cache_cap = new_cap;
    }
    codegen->typeeq_cache_keys[codegen->typeeq_cache_size] = concrete;
    codegen->typeeq_cache_vals[codegen->typeeq_cache_size] = fn;
    codegen->typeeq_cache_size++;

    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, fn, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);
    LLVMValueRef a = LLVMGetParam(fn, 0);
    LLVMValueRef b = LLVMGetParam(fn, 1);

    LLVMValueRef eq_bit;
    if (concrete->kind == TYPE_POINTER) {
        eq_bit = LLVMBuildICmp(codegen->builder, LLVMIntEQ, a, b, "typeeq.ptreq");
    } else if (concrete->kind == TYPE_STRING) {
        LLVMTypeRef strty = codegen_type_to_llvm(codegen, concrete);
        if (!strty) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMTypeRef strptr = LLVMPointerType(strty, 0);
        LLVMValueRef pa = LLVMBuildIntToPtr(codegen->builder, a, strptr, "typeeq.pa");
        LLVMValueRef pb = LLVMBuildIntToPtr(codegen->builder, b, strptr, "typeeq.pb");
        LLVMValueRef va = LLVMBuildLoad2(codegen->builder, strty, pa, "typeeq.va");
        LLVMValueRef vb = LLVMBuildLoad2(codegen->builder, strty, pb, "typeeq.vb");
        eq_bit = codegen_emit_string_eq(codegen, va, vb);
    } else {
        // integer/bool/char/float32/float64: deref both words as T*.
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, concrete);
        if (!ty) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMTypeRef typtr = LLVMPointerType(ty, 0);
        LLVMValueRef pa = LLVMBuildIntToPtr(codegen->builder, a, typtr, "typeeq.pa");
        LLVMValueRef pb = LLVMBuildIntToPtr(codegen->builder, b, typtr, "typeeq.pb");
        LLVMValueRef va = LLVMBuildLoad2(codegen->builder, ty, pa, "typeeq.va");
        LLVMValueRef vb = LLVMBuildLoad2(codegen->builder, ty, pb, "typeeq.vb");
        if (concrete->kind == TYPE_FLOAT32 || concrete->kind == TYPE_FLOAT64) {
            eq_bit = LLVMBuildFCmp(codegen->builder, LLVMRealOEQ, va, vb, "typeeq.feq");
        } else {
            eq_bit = LLVMBuildICmp(codegen->builder, LLVMIntEQ, va, vb, "typeeq.ieq");
        }
    }

    LLVMValueRef result32 = LLVMBuildZExt(codegen->builder, eq_bit, i32, "typeeq.r");
    LLVMBuildRet(codegen->builder, result32);

    if (saved) {
        LLVMPositionBuilderAtEnd(codegen->builder, saved);
    }
    return fn;
}
