#include "codegen.h"
#include "embedding.h"
#include "xalloc.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Interface codegen (P4-5): vtable construction, boxing a concrete value into an
// interface value {vtable, data}, and dynamic method dispatch through it.
//
// Layout (see type_mapping.c TYPE_INTERFACE): an interface value is { ptr vtable,
// ptr data }. `data` points to a heap copy of the concrete value; `vtable` points
// to a per-(concrete,interface) global array of THUNK function pointers, one per
// interface method in declaration order.
//
// A thunk gives every method a uniform call signature so dispatch can call
// through it without knowing the concrete type: `goo.thunk.<T>.<I>.<m>` has
// signature (ptr data, <interface-method-params>) -> <interface-method-ret>; it
// loads the receiver from `data` (a value receiver is loaded; a pointer receiver
// is passed as the data pointer itself) and tail-calls the real method `T__m`.

#if LLVM_AVAILABLE

static LLVMTypeRef iface_ptr_type(CodeGenerator* codegen) {
    return LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
}

// The symbol of a function or a table that belongs to the type `concrete`, and
// if they are not NULL to the interface `iface` and to one `method` of it. The
// module is the cache: a symbol that exists is used again. Two types must not
// share a symbol, so the types go in by identity. The caller frees the result.
static char* type_symbol(const CodeGenerator* codegen, const char* prefix, const Type* concrete,
                         int pointer_form, const Type* iface, const char* method) {
    char* type_id = type_identity(concrete, codegen->active_subst, codegen->active_subst_n);
    char* iface_id = iface ? type_identity(iface, codegen->active_subst, codegen->active_subst_n)
                           : xstrdup("");
    const char* parts[] = {
        prefix, pointer_form ? "$ptr$" : "", type_id,
        iface ? "." : "", iface_id, method ? "." : "", method ? method : "",
    };
    const size_t count = sizeof(parts) / sizeof(parts[0]);
    size_t size = 1U;
    for (size_t i = 0; i < count; i++) {
        size += strlen(parts[i]);
    }
    char* symbol = xmalloc(size);
    char* end = symbol;
    for (size_t i = 0; i < count; i++) {
        const size_t n = strlen(parts[i]);
        memcpy(end, parts[i], n);
        end += n;
    }
    *end = '\0';
    free(type_id);
    free(iface_id);
    return symbol;
}

// Build the (ptr data, <method params>) -> <ret> LLVM function type shared by a
// thunk definition and a dispatch call site. Writes the resolved return type to
// *ret_out. Returns NULL on failure.
static LLVMTypeRef thunk_fn_type(CodeGenerator* codegen, Type* method_type,
                                 LLVMTypeRef* ret_out) {
    size_t np = method_type ? method_type->data.function.param_count : 0;
    LLVMTypeRef* pt = malloc((np + 1) * sizeof(LLVMTypeRef));
    if (!pt) return NULL;
    pt[0] = iface_ptr_type(codegen);  // data pointer (receiver)
    for (size_t i = 0; i < np; i++) {
        pt[i + 1] = codegen_type_to_llvm(codegen, method_type->data.function.param_types[i]);
        if (!pt[i + 1]) { free(pt); return NULL; }
    }
    Type* ret = method_type ? method_type->data.function.return_type : NULL;
    LLVMTypeRef ret_llvm = (ret && ret->kind != TYPE_VOID)
                               ? codegen_type_to_llvm(codegen, ret)
                               : LLVMVoidTypeInContext(codegen->context);
    if (!ret_llvm) { free(pt); return NULL; }
    LLVMTypeRef fnty = LLVMFunctionType(ret_llvm, pt, (unsigned)(np + 1), 0);
    free(pt);
    if (ret_out) *ret_out = ret_llvm;
    return fnty;
}

// Get-or-emit the implementation of a SEEDED SHIM METHOD — a method the
// checker exports for a bespoke shim type (os.File.Write today) that has no
// Goo source and therefore no compiled function anywhere in the module.
//
// The key choice is the NAME. It is the ordinary mangled package symbol
// (`goo_pkg__os__File__Write`), which is exactly what the direct method-call
// path and build_thunk below already look up. So neither caller needs a
// special case: whoever asks first emits it, and everyone else finds it.
// That is the "one owner" the seeded-shim spike asked for
// (docs/superpowers/specs/2026-07-28-seeded-shim-vtable-spike.md).
//
// The body exists because the RUNTIME is deliberately scalar — src/runtime/io.c
// states that convention, and Go's `Write(p []byte) (int, error)` returns a
// 24-byte tuple that would otherwise have to be ABI-matched by hand in C. The
// adapter carries the Goo method ABI, calls the scalar runtime function, and
// packs the result. Adding a second seeded method means one more arm here, not
// a new mechanism.
//
// Returns NULL when (pkg, type, method) is not a seeded shim method, which is
// the signal to fall through to the ordinary "missing implementation" error.
LLVMValueRef codegen_get_or_emit_shim_method_adapter(CodeGenerator* codegen,
                                                     const char* pkg_name,
                                                     const char* type_name,
                                                     const char* method_name,
                                                     Type* method_type) {
    if (!pkg_name || !type_name || !method_name || !method_type) return NULL;
    // The single table of seeded methods that need an adapter.
    int is_os_file_write = strcmp(pkg_name, "os") == 0 &&
                           strcmp(type_name, "File") == 0 &&
                           strcmp(method_name, "Write") == 0;
    if (!is_os_file_write) return NULL;

    char* mangled = type_method_mangled_name(type_name, method_name);
    if (!mangled) return NULL;
    char* sym = codegen_pkg_mangled_symbol(pkg_name, mangled);
    free(mangled);
    if (!sym) return NULL;

    LLVMValueRef existing = LLVMGetNamedFunction(codegen->module, sym);
    if (existing && LLVMCountBasicBlocks(existing) > 0) { free(sym); return existing; }

    // Signature: the method's own Goo type, receiver at params[0].
    size_t np = method_type->data.function.param_count;
    LLVMTypeRef* pt = malloc(np * sizeof(LLVMTypeRef));
    if (!pt) { free(sym); return NULL; }
    for (size_t i = 0; i < np; i++) {
        pt[i] = codegen_type_to_llvm(codegen, method_type->data.function.param_types[i]);
        if (!pt[i]) { free(pt); free(sym); return NULL; }
    }
    LLVMTypeRef ret_llvm = codegen_type_to_llvm(codegen, method_type->data.function.return_type);
    if (!ret_llvm) { free(pt); free(sym); return NULL; }
    LLVMTypeRef fnty = LLVMFunctionType(ret_llvm, pt, (unsigned)np, 0);
    free(pt);

    LLVMValueRef fn = existing ? existing : LLVMAddFunction(codegen->module, sym, fnty);
    free(sym);
    if (!fn) return NULL;

    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, fn, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    // int64 goo_os_file_write(void* file, const void* buf, int64 n)
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef ptrty = iface_ptr_type(codegen);
    LLVMTypeRef rt_params[] = { ptrty, ptrty, i64 };
    LLVMTypeRef rt_ty = LLVMFunctionType(i64, rt_params, 3, 0);
    LLVMValueRef rt = LLVMGetNamedFunction(codegen->module, "goo_os_file_write");
    if (!rt) rt = LLVMAddFunction(codegen->module, "goo_os_file_write", rt_ty);

    // params: (receiver *File, p []byte). A slice is {ptr, len, cap}.
    LLVMValueRef recv = LLVMGetParam(fn, 0);
    LLVMValueRef slice = LLVMGetParam(fn, 1);
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, slice, 0, "p.ptr");
    LLVMValueRef len  = LLVMBuildExtractValue(codegen->builder, slice, 1, "p.len");

    LLVMValueRef rt_args[] = { recv, data, len };
    LLVMValueRef n = LLVMBuildCall2(codegen->builder, rt_ty, rt, rt_args, 3, "wrote");

    // Pack (int, error). The runtime reports failure as a negative value, so a
    // short write and an errno are the same test. The error slot is `error`,
    // which is a NULLABLE pointer {i1 has_value, ptr} — a nil error is
    // {false, null}, all zero bits, and that is what a successful write
    // returns.
    //
    // A FAILED write still returns the (negative) count in field 0 here rather
    // than clamping to 0. Go's contract is that the count is meaningful only
    // alongside a nil error, and clamping would need an extra branch to
    // produce a value no correct program reads.
    LLVMValueRef result = LLVMGetUndef(ret_llvm);
    result = LLVMBuildInsertValue(codegen->builder, result, n, 0, "res.n");
    LLVMTypeRef err_llvm = LLVMStructGetTypeAtIndex(ret_llvm, 1);
    LLVMValueRef nil_err = LLVMGetUndef(err_llvm);
    nil_err = LLVMBuildInsertValue(codegen->builder, nil_err,
                                   codegen_nullable_flag_const(codegen, 1),
                                   0, "err.set");
    nil_err = LLVMBuildInsertValue(codegen->builder, nil_err,
                                   LLVMConstNull(LLVMStructGetTypeAtIndex(err_llvm, 1)),
                                   1, "err.null");
    result = LLVMBuildInsertValue(codegen->builder, result, nil_err, 1, "res.err");
    LLVMBuildRet(codegen->builder, result);

    if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return fn;
}

// Emit (or reuse) the thunk wrapping concrete method `T__m` for interface method
// `im`. Returns the thunk function value (a ptr constant), or NULL on failure.
static LLVMValueRef build_thunk(CodeGenerator* codegen, TypeChecker* checker,
                                Type* concrete, const char* concrete_name,
                                const Type* iface, InterfaceMethod* im,
                                Position pos) {
    // After the C-representation normalization in codegen_interface_box, a
    // pointer concrete must never reach the thunk builder — its thunks are
    // the pointee's. A future direct caller of codegen_interface_vtable with
    // a raw *T would otherwise re-create the #109 verifier failure.
    if (concrete && concrete->kind == TYPE_POINTER) {
        codegen_error(codegen, pos,
                      "internal: pointer concrete reached thunk builder un-normalized");
        return NULL;
    }

    LLVMTypeRef ret_llvm = NULL;
    LLVMTypeRef fnty = thunk_fn_type(codegen, im->type, &ret_llvm);
    if (!fnty) return NULL;

    char* symbol = type_symbol(codegen, "goo.thunk.", concrete, 0, iface, im->name);
    LLVMValueRef existing = LLVMGetNamedFunction(codegen->module, symbol);
    LLVMValueRef thunk = existing ? existing : LLVMAddFunction(codegen->module, symbol, fnty);
    free(symbol);
    if (existing) {
        return existing;
    }

    // Resolve the real method T__m and its registered receiver kind. If T
    // doesn't declare it directly, it is a PROMOTED method: resolve the
    // embedding path and re-mangle against the owning embedded type.
    EmbedResult epath;
    memset(&epath, 0, sizeof(epath));
    // P4.3 review-fix (MAJOR + CRITICAL routing): both the LLVM symbol and
    // the checker Variable are owner-routed — a package-owned concrete's
    // method is DEFINED under goo_pkg__<pkg>__T__m (function_codegen.c) and
    // its Variable lives in that package's exports, so the bare lookups
    // could either miss (breaking `kinds.Rect` boxed into `kinds.Shaper`)
    // or, worse, bind a same-named MAIN method into the vtable (the same
    // hijack shape pkg_method_hijack_probe pins for direct calls).
    char* mangled = type_method_mangled_name(concrete_name, im->name);
    LLVMValueRef real_fn = NULL;
    Variable* mvar = NULL;
    if (mangled) {
        Package* owner_pkg = type_receiver_owner_package(concrete);
        if (owner_pkg) {
            char* pkg_sym = codegen_pkg_mangled_symbol(owner_pkg->name, mangled);
            if (pkg_sym) {
                real_fn = LLVMGetNamedFunction(codegen->module, pkg_sym);
                free(pkg_sym);
            }
        } else {
            real_fn = LLVMGetNamedFunction(codegen->module, mangled);
        }
        mvar = type_checker_lookup_method(checker, concrete, im->name, mangled);
    }
    free(mangled);
    // Promoted from an EMBEDDED INTERFACE (`struct { io.Reader }`): there is
    // no function to name. The method reached here is an InterfaceMethod, and
    // the implementation is whatever concrete sits in the field at RUNTIME, so
    // the thunk body below dispatches through that field's own vtable instead
    // of calling a symbol. See EmbedResult.via_interface.
    int via_iface = 0;
    if (!real_fn && concrete->kind == TYPE_STRUCT) {
        EmbedResult er = embedding_resolve(checker, concrete, im->name);
        if (er.kind == EMBED_METHOD && er.via_interface) {
            epath = er;
            via_iface = 1;
            real_fn = NULL;
            mvar = NULL;
        } else if (er.kind == EMBED_METHOD) {
            epath = er;
            const char* otn = type_receiver_name(er.owner);
            char* om = otn ? type_method_mangled_name(otn, im->name) : NULL;
            // Same owner-routing for the promoted-method owner.
            real_fn = NULL;
            mvar = NULL;
            if (om) {
                Package* oowner_pkg = type_receiver_owner_package(er.owner);
                if (oowner_pkg) {
                    char* opkg_sym = codegen_pkg_mangled_symbol(oowner_pkg->name, om);
                    if (opkg_sym) {
                        real_fn = LLVMGetNamedFunction(codegen->module, opkg_sym);
                        free(opkg_sym);
                    }
                } else {
                    real_fn = LLVMGetNamedFunction(codegen->module, om);
                }
                mvar = type_checker_lookup_method(checker, er.owner, im->name, om);
            }
            free(om);
        }
    }
    // A SEEDED SHIM method (os.File.Write) has no compiled function anywhere:
    // the checker knows the method exists, and no Goo source implements it.
    // That pair of facts — mvar resolved, real_fn missing — IS the definition
    // of a seeded method and needs no extra flag. Emit its adapter, which
    // takes the ordinary mangled symbol name, and carry on as if the method
    // had always been there.
    if (!real_fn && !via_iface && mvar && mvar->type) {
        Package* sowner = type_receiver_owner_package(concrete);
        if (sowner && sowner->import_path) {
            real_fn = codegen_get_or_emit_shim_method_adapter(
                codegen, sowner->import_path, concrete_name, im->name, mvar->type);
        }
    }
    if (!real_fn && !via_iface) {
        codegen_error(codegen, pos,
                      "internal: missing method implementation for interface thunk");
        return NULL;
    }
    Type* recv_param = (mvar && mvar->type && mvar->type->kind == TYPE_FUNCTION &&
                        mvar->type->data.function.param_count > 0)
                           ? mvar->type->data.function.param_types[0] : NULL;
    int ptr_recv = recv_param && recv_param->kind == TYPE_POINTER;

    // Emit the thunk body, saving/restoring the outer insert point.
    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, thunk, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    LLVMValueRef data = LLVMGetParam(thunk, 0);
    size_t np = im->type ? im->type->data.function.param_count : 0;
    LLVMValueRef* call_args = malloc((np + 1) * sizeof(LLVMValueRef));
    if (!call_args) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }

    // Receiver: walk the embedding path (empty for direct methods) from the
    // boxed *concrete to a pointer to the method's owner, loading through
    // pointer-embedded hops. Then pointer receivers take that pointer, value
    // receivers load through it.
    LLVMValueRef recv_ptr = data;
    Type* cur = concrete;
    for (size_t h = 0; h < epath.len; h++) {
        unsigned fidx = 0;
        int found = 0;
        for (size_t fi = 0; fi < cur->data.struct_type.field_count; fi++) {
            if (strcmp(cur->data.struct_type.fields[fi].name, epath.path[h]) == 0) {
                fidx = (unsigned)fi;
                found = 1;
                break;
            }
        }
        if (!found) {
            codegen_error(codegen, pos,
                          "internal: embedding hop '%s' not found building thunk",
                          epath.path[h]);
            LLVMPositionBuilderAtEnd(codegen->builder, saved);
            return NULL;
        }
        LLVMTypeRef cur_llvm = codegen_get_struct_type(codegen, cur);
        recv_ptr = LLVMBuildStructGEP2(codegen->builder, cur_llvm, recv_ptr, fidx, "embed.hop");
        Type* ft = cur->data.struct_type.fields[fidx].type;
        if (ft->kind == TYPE_POINTER) {
            recv_ptr = LLVMBuildLoad2(codegen->builder, iface_ptr_type(codegen),
                                      recv_ptr, "embed.load");
            cur = ft->data.pointer.pointee_type;
        } else {
            cur = ft;
        }
    }
    // Embedded-interface dispatch. The hop walk above ended ON the interface
    // field, so `recv_ptr` is its ADDRESS and `cur` is its interface type.
    // Load the {vtable, data} pair and re-dispatch through it, forwarding this
    // thunk's own parameters unchanged. The inner thunk has the identical
    // (ptr data, params...) -> ret shape as this one, because interface
    // satisfaction already proved the two method signatures equal, so `fnty`
    // is reused rather than rebuilt.
    if (via_iface) {
        LLVMTypeRef iface_llvm = codegen_type_to_llvm(codegen, cur);
        if (!iface_llvm) {
            free(call_args);
            LLVMPositionBuilderAtEnd(codegen->builder, saved);
            return NULL;
        }
        LLVMValueRef iface_val =
            LLVMBuildLoad2(codegen->builder, iface_llvm, recv_ptr, "embed.iface");
        LLVMValueRef inner_vt = LLVMBuildExtractValue(codegen->builder, iface_val, 0, "embed.vt");

        // ADR 0001: an embedded interface left nil has nothing to dispatch to.
        // `Wrapper{}` with no value in the field, boxed and then called, is a
        // nil dereference in Go too. Checked on the VTABLE only, matching
        // codegen_interface_dispatch — a typed-nil concrete has a real vtable
        // and must still dispatch.
        codegen_emit_nil_check_cond_pos(
            codegen,
            LLVMBuildICmp(codegen->builder, LLVMIntEQ, inner_vt,
                          LLVMConstNull(LLVMTypeOf(inner_vt)), "embed.vt.nil"),
            pos);

        LLVMValueRef inner_data =
            LLVMBuildExtractValue(codegen->builder, iface_val, 1, "embed.data");

        // Slot index in the EMBEDDED interface's own declaration order. It need
        // not match this outer interface's order: `cur` and `iface` are
        // different interfaces that merely share this method's signature.
        size_t inner_idx = 0;
        int found_inner = 0;
        for (InterfaceMethod* m = cur->data.interface.methods; m; m = m->next, inner_idx++) {
            if (m->name && strcmp(m->name, im->name) == 0) { found_inner = 1; break; }
        }
        if (!found_inner) {
            codegen_error(codegen, pos,
                          "internal: method '%s' vanished from embedded interface building thunk",
                          im->name);
            free(call_args);
            LLVMPositionBuilderAtEnd(codegen->builder, saved);
            return NULL;
        }

        // Slot 0 is the per-concrete-type descriptor, so methods start at 1 —
        // same layout codegen_interface_vtable writes and
        // codegen_interface_dispatch reads.
        LLVMTypeRef ptrty = iface_ptr_type(codegen);
        LLVMValueRef gidx = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                         inner_idx + 1, 0);
        LLVMValueRef islot = LLVMBuildGEP2(codegen->builder, ptrty, inner_vt, &gidx, 1,
                                           "embed.vt.slot");
        LLVMValueRef ithunk = LLVMBuildLoad2(codegen->builder, ptrty, islot, "embed.thunk");

        call_args[0] = inner_data;
        for (size_t i = 0; i < np; i++) call_args[i + 1] = LLVMGetParam(thunk, (unsigned)(i + 1));

        int inner_void = (ret_llvm == LLVMVoidTypeInContext(codegen->context));
        LLVMValueRef icall = LLVMBuildCall2(codegen->builder, fnty, ithunk, call_args,
                                            (unsigned)(np + 1), inner_void ? "" : "embed.callr");
        free(call_args);
        if (inner_void) LLVMBuildRetVoid(codegen->builder);
        else            LLVMBuildRet(codegen->builder, icall);
        LLVMPositionBuilderAtEnd(codegen->builder, saved);
        return thunk;
    }

    if (ptr_recv) {
        call_args[0] = recv_ptr;
    } else {
        LLVMTypeRef llvm_owner = codegen_type_to_llvm(codegen, cur);
        call_args[0] = llvm_owner
                           ? LLVMBuildLoad2(codegen->builder, llvm_owner, recv_ptr, "recv")
                           : recv_ptr;
    }
    for (size_t i = 0; i < np; i++) call_args[i + 1] = LLVMGetParam(thunk, (unsigned)(i + 1));

    LLVMValueRef call = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(real_fn),
                                       real_fn, call_args, (unsigned)(np + 1),
                                       ret_llvm == LLVMVoidTypeInContext(codegen->context) ? "" : "callr");
    free(call_args);

    if (ret_llvm == LLVMVoidTypeInContext(codegen->context)) {
        LLVMBuildRetVoid(codegen->builder);
    } else {
        LLVMBuildRet(codegen->builder, call);
    }

    LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return thunk;
}

// Build (or reuse) the vtable global for boxing `concrete` into `iface`.
// `pointer_form` selects a distinctly-named global for the pointer-boxing
// shape (Task 5) so it never aliases the value-boxing shape's global, even
// though both build thunks against the same `concrete` and both globals hold
// identical slot contents. Returns the global (a ptr to the [N x ptr] thunk
// array), or NULL on failure.
// Shared pointer-identity comparator `i32 @goo.ptreq(i64 a, i64 b) { ret a==b }`
// used as the descriptor's eq_fn field for pointer-boxed interfaces (the data
// word is the pointer; equality is identity). Get-or-emit by name — no per-type
// cache needed, one instance suffices module-wide.
static LLVMValueRef iface_ptr_eq_fn(CodeGenerator* codegen) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo.ptreq");
    if (fn) return fn;
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef params[2] = { i64, i64 };
    fn = LLVMAddFunction(codegen->module, "goo.ptreq", LLVMFunctionType(i32, params, 2, 0));
    LLVMSetLinkage(fn, LLVMPrivateLinkage);
    LLVMBasicBlockRef save = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef bb = LLVMAppendBasicBlockInContext(ctx, fn, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, bb);
    LLVMValueRef eq = LLVMBuildICmp(codegen->builder, LLVMIntEQ,
                                    LLVMGetParam(fn, 0), LLVMGetParam(fn, 1), "ptreq");
    LLVMBuildRet(codegen->builder, LLVMBuildZExt(codegen->builder, eq, i32, "ptreq.i32"));
    if (save) LLVMPositionBuilderAtEnd(codegen->builder, save);
    return fn;
}

// The goo_string "<nil>", which fmt prints for a nil pointer operand.
static LLVMValueRef fmt_nil_string(CodeGenerator* codegen) {
    LLVMTypeRef string_ty = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef text = LLVMBuildGlobalStringPtr(codegen->builder, "<nil>", "stringer.nil.text");
    LLVMValueRef len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 5, 0);
    LLVMValueRef s = LLVMGetUndef(string_ty);
    s = LLVMBuildInsertValue(codegen->builder, s, text, 0, "stringer.nil.ptr");
    s = LLVMBuildInsertValue(codegen->builder, s, len, 1, "stringer.nil.len");
    return s;
}

// A one-method interface `<method>() string`, built once per method and kept
// for the life of the process: it holds no module state, so one instance
// serves every module and every compile.
static Type* text_method_iface_type(Type** cache, const char* method, const char* iface_name) {
    if (*cache) {
        return *cache;
    }
    Type* iface = type_new(TYPE_INTERFACE);
    InterfaceMethod* im = xmalloc(sizeof(InterfaceMethod));
    GOO_ASSERT(iface != NULL);
    im->name = xstrdup(method);
    im->type = type_function(NULL, 0, type_string_type());
    im->next = NULL;
    iface->data.interface.methods = im;
    iface->data.interface.method_count = 1;
    iface->data.interface.name = xstrdup(iface_name);
    *cache = iface;
    return iface;
}

// Go's fmt.Stringer, `String() string`.
static Type* stringer_iface_type(void) {
    static Type* cached = NULL;
    return text_method_iface_type(&cached, "String", "Stringer");
}

// The method set of the builtin `error`, `Error() string`. Go satisfies it by
// method set alone, so a type needs no declaration to count as an error.
static Type* error_iface_type(void) {
    static Type* cached = NULL;
    return text_method_iface_type(&cached, "Error", "Errorer");
}

// Go's handleMethods tests `error` before `Stringer`. Returns the interface
// whose method fmt calls on a value of type `probe`, or NULL when `probe` has
// neither method. The receiver rule is the method set of `probe`: a
// pointer-receiver method counts only when `probe` is a pointer.
static Type* fmt_text_iface(TypeChecker* checker, Type* probe) {
    GOO_ASSERT(checker != NULL && probe != NULL);
    const char* missing = NULL;
    const char* reason = NULL;
    Type* eiface = error_iface_type();
    if (eiface && type_interface_satisfied(checker, eiface, probe, &missing, &reason)) {
        return eiface;
    }
    Type* siface = stringer_iface_type();
    if (siface && type_interface_satisfied(checker, siface, probe, &missing, &reason)) {
        return siface;
    }
    return NULL;
}

// As fmt_text_iface, for a value that is not itself an interface or an `error`.
static Type* stringer_iface_of(TypeChecker* checker, Type* ty) {
    if ((ty->kind == TYPE_INTERFACE) || type_is_error(ty)) {
        return NULL;
    }
    return fmt_text_iface(checker, ty);
}

bool codegen_has_stringer(TypeChecker* checker, Type* ty) {
    GOO_ASSERT(checker != NULL && ty != NULL);
    return stringer_iface_of(checker, ty) != NULL;
}

// Go's fmt calls Error() on an operand whose method set has `Error() string`,
// else String() on one whose method set has `String() string` (a value of
// type T uses a value-receiver method only, a *T uses both).
// Returns that result for `val` of static type `ty`, or NULL when `ty` has
// neither method. A nil pointer prints "<nil>" instead of calling the
// method on a null receiver. The builtin `error` interface is not handled
// here: the callers print it through codegen_error_display_string.
LLVMValueRef codegen_stringer_string(CodeGenerator* codegen, TypeChecker* checker,
                                     LLVMValueRef val, Type* ty, Position pos) {
    if (!codegen || !checker || !val || !ty) {
        return NULL;
    }
    Type* iface = stringer_iface_of(checker, ty);
    if (!iface) {
        return NULL;
    }
    int is_ptr = 0;
    if (ty->kind == TYPE_POINTER) {
        is_ptr = 1;
    }
    Type* concrete = is_ptr ? ty->data.pointer.pointee_type : ty;
    const char* cname = concrete ? type_receiver_name(concrete) : NULL;
    if (!cname) {
        return NULL;
    }
    GOO_ASSERT(iface->data.interface.methods != NULL);
    LLVMValueRef thunk = build_thunk(codegen, checker, concrete, cname, iface,
                                     iface->data.interface.methods, pos);
    if (!thunk) {
        return NULL;
    }

    LLVMTypeRef ret_llvm = NULL;
    LLVMTypeRef fnty = thunk_fn_type(codegen, iface->data.interface.methods->type, &ret_llvm);
    if (!fnty) {
        return NULL;
    }

    LLVMValueRef data = val;
    if (!is_ptr) {
        // The thunk reads the receiver through a pointer, as for a boxed value.
        LLVMTypeRef llvm_t = codegen_type_to_llvm(codegen, concrete);
        if (!llvm_t) {
            return NULL;
        }
        data = codegen_create_entry_alloca(codegen, llvm_t, "stringer.recv");
        LLVMBuildStore(codegen->builder, val, data);
        LLVMValueRef args[1] = { data };
        return LLVMBuildCall2(codegen->builder, fnty, thunk, args, 1, "stringer.s");
    }

    // Go calls String on a nil *T and prints "<nil>" when the method panics,
    // which is the usual outcome because the method reads a field. Goo has no
    // recover, so a nil pointer always prints "<nil>". A pointer-receiver
    // String that handles a nil receiver itself therefore differs from Go.
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMBasicBlockRef call_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "stringer.call");
    LLVMBasicBlockRef nil_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "stringer.nil");
    LLVMBasicBlockRef end_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "stringer.end");
    LLVMValueRef is_nil = LLVMBuildIsNull(codegen->builder, data, "stringer.isnil");
    LLVMBuildCondBr(codegen->builder, is_nil, nil_bb, call_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, call_bb);
    LLVMValueRef cargs[1] = { data };
    LLVMValueRef called = LLVMBuildCall2(codegen->builder, fnty, thunk, cargs, 1, "stringer.s");
    LLVMBasicBlockRef call_end = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, end_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, nil_bb);
    LLVMValueRef nil_str = fmt_nil_string(codegen);
    LLVMBuildBr(codegen->builder, end_bb);

    LLVMPositionBuilderAtEnd(codegen->builder, end_bb);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, ret_llvm, "stringer.res");
    LLVMValueRef in_vals[2] = { called, nil_str };
    LLVMBasicBlockRef in_bbs[2] = { call_end, nil_bb };
    LLVMAddIncoming(phi, in_vals, in_bbs, 2);
    return phi;
}

// Per-type %v formatter reached via the descriptor's fmt_fn field (field
// index 2, codegen_get_or_emit_type_desc below). Emits (or reuses, by
// name) `goo.fmt.<T>` / `goo.fmt.$ptr$<T>` of LLVM type `goo_string(ptr)`:
// loads the concrete value from the `data` param and returns its %v
// string via the matching goo_*_to_string runtime helper.
//
// v1 scalar kinds (int/uint widths, bool, float32/64, string) plus
// value-boxed structs, slices and arrays — those reuse the exact same
// machinery fmt.Sprintf's %v verb uses (codegen_fmt_value_to_string,
// call_codegen.c), so a boxed value prints byte-identically to the direct
// print of the same value. A pointer_form concrete, and a kind that the
// machinery cannot print (a map, a func, a slice of either), falls back to a
// goo_string copy of the type name — the same "T" / "*T" string
// codegen_get_or_emit_type_desc computes for its type_name field. This is computed independently here (not fetched from the
// descriptor) rather than calling codegen_get_or_emit_type_desc: that
// function calls INTO this one to fill its fmt_fn field BEFORE the
// descriptor global exists (LLVMGetNamedGlobal wouldn't find it yet), so a
// fallback-path call back into codegen_get_or_emit_type_desc for the same
// (concrete, pointer_form) would recurse forever instead of hitting its
// dedup cache.
//
// Mirrors build_thunk's function-creation + save/restore-builder pattern
// (this file, above): a NEW function is created and its body emitted
// while codegen may be mid-emitting another function (descriptor
// synthesis happens during interface boxing), so the caller's insert
// point must survive the call.
LLVMValueRef codegen_get_or_emit_type_fmt(CodeGenerator* codegen, TypeChecker* checker,
                                          Type* concrete, int pointer_form, Position pos) {
    if (!codegen || !concrete) return NULL;

    const char* cname = type_receiver_name(concrete);
    if (!cname) cname = type_to_string(concrete);

    LLVMTypeRef ptrty = iface_ptr_type(codegen);
    LLVMTypeRef string_ty = codegen_get_basic_type(codegen, TYPE_STRING);
    if (!string_ty) return NULL;
    LLVMTypeRef param_types[1] = { ptrty };
    LLVMTypeRef fnty = LLVMFunctionType(string_ty, param_types, 1, 0);

    char* symbol = type_symbol(codegen, "goo.fmt.", concrete, pointer_form, NULL, NULL);
    LLVMValueRef existing = LLVMGetNamedFunction(codegen->module, symbol);
    LLVMValueRef fn = existing ? existing : LLVMAddFunction(codegen->module, symbol, fnty);
    free(symbol);
    if (existing) {
        return existing;
    }

    // Save/restore the outer insert point (see comment above).
    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, fn, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    LLVMValueRef data = LLVMGetParam(fn, 0);
    LLVMValueRef result = NULL;
    LLVMContextRef ctx = codegen->context;

    // A boxed value whose method set has String() prints through it (Go's
    // Stringer rule). `data` points at a T in both boxing shapes, so the same
    // thunk serves T and *T. The method set is judged on *T for a pointer box
    // and on T for a value box, so a pointer-receiver String is not used for
    // a boxed T value.
    {
        Type* probe = pointer_form ? type_pointer(concrete) : concrete;
        Type* siface = NULL;
        if (probe && !type_is_error(concrete)) {
            siface = fmt_text_iface(checker, probe);
        }
        if (pointer_form) {
            type_free(probe);
        }
        if (siface) {
            GOO_ASSERT(siface->data.interface.methods != NULL);
            LLVMValueRef sthunk = build_thunk(codegen, checker, concrete, cname, siface,
                                              siface->data.interface.methods, pos);
            LLVMTypeRef sret = NULL;
            LLVMTypeRef sfn = thunk_fn_type(codegen, siface->data.interface.methods->type, &sret);
            if (sthunk && sfn) {
                // A boxed nil *T has a null `data`. Go prints "<nil>" for it,
                // and the thunk would read the receiver through that null.
                if (pointer_form) {
                    LLVMBasicBlockRef call_bb = LLVMAppendBasicBlockInContext(ctx, fn, "fmt.call");
                    LLVMBasicBlockRef nil_bb = LLVMAppendBasicBlockInContext(ctx, fn, "fmt.nil");
                    LLVMValueRef is_nil = LLVMBuildIsNull(codegen->builder, data, "fmt.isnil");
                    LLVMBuildCondBr(codegen->builder, is_nil, nil_bb, call_bb);
                    LLVMPositionBuilderAtEnd(codegen->builder, nil_bb);
                    LLVMBuildRet(codegen->builder, fmt_nil_string(codegen));
                    LLVMPositionBuilderAtEnd(codegen->builder, call_bb);
                }
                LLVMValueRef sargs[1] = { data };
                LLVMValueRef sres = LLVMBuildCall2(codegen->builder, sfn, sthunk, sargs, 1, "fmt.str");
                LLVMBuildRet(codegen->builder, sres);
                if (saved) {
                    LLVMPositionBuilderAtEnd(codegen->builder, saved);
                }
                return fn;
            }
        }
    }

    int is_sint = !pointer_form && (concrete->kind == TYPE_INT8 || concrete->kind == TYPE_INT16 ||
                                    concrete->kind == TYPE_INT32 || concrete->kind == TYPE_INT64);
    int is_uint = !pointer_form && (concrete->kind == TYPE_UINT8 || concrete->kind == TYPE_UINT16 ||
                                    concrete->kind == TYPE_UINT32 || concrete->kind == TYPE_UINT64);
    int is_bool = !pointer_form && concrete->kind == TYPE_BOOL;
    int is_float = !pointer_form && (concrete->kind == TYPE_FLOAT32 || concrete->kind == TYPE_FLOAT64);
    int is_string = !pointer_form && concrete->kind == TYPE_STRING;
    // Task 3 / B5: value-boxed STRUCT concretes reuse the SAME struct %v
    // machinery fmt.Sprintf uses (codegen_fmt_value_to_string ->
    // codegen_build_fmt_value_string, call_codegen.c) instead of falling
    // into the bare-type-name branch below. Scoped to value-boxed structs
    // only: pointer_form is excluded here (a boxed *T reaching this
    // function is a rarer shape not covered by this task's shape matrix —
    // it stays on the type-name fallback, like every other not-yet-reused
    // kind). A struct field that is itself a slice/map is fine here: the
    // %v formatter below prints such fields correctly. Boxing such a struct
    // no longer crashes — codegen_get_or_emit_type_eq routes a non-comparable
    // struct's descriptor eq_fn to the uncomparable-panic stub instead of
    // synthesizing an illegal icmp (arc3 Task 2), so this arm IS reached for
    // that shape and formats it.
    int is_struct = !pointer_form && concrete->kind == TYPE_STRUCT;
    // A slice or an array of an element that has no format keeps the type name,
    // and it is not an error as for a struct: the program can box such a value
    // and never print it.
    const bool is_sequence = !pointer_form &&
                             ((concrete->kind == TYPE_SLICE) || (concrete->kind == TYPE_ARRAY)) &&
                             codegen_fmt_value_supported(codegen, checker, concrete);

    if (is_sint) {
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, concrete);
        LLVMValueRef v = LLVMBuildLoad2(codegen->builder, ty, data, "fmt.load");
        LLVMValueRef w = LLVMBuildSExt(codegen->builder, v, LLVMInt64TypeInContext(ctx), "fmt.sext");
        LLVMValueRef i2s = LLVMGetNamedFunction(codegen->module, "goo_int_to_string");
        if (!i2s) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMValueRef args[1] = { w };
        result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(i2s), i2s, args, 1, "fmt.s");
    } else if (is_uint) {
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, concrete);
        LLVMValueRef v = LLVMBuildLoad2(codegen->builder, ty, data, "fmt.load");
        LLVMValueRef w = LLVMBuildZExt(codegen->builder, v, LLVMInt64TypeInContext(ctx), "fmt.zext");
        LLVMValueRef u2s = LLVMGetNamedFunction(codegen->module, "goo_uint_to_string");
        if (!u2s) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMValueRef args[1] = { w };
        result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(u2s), u2s, args, 1, "fmt.s");
    } else if (is_bool) {
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, concrete);  // i1
        LLVMValueRef v = LLVMBuildLoad2(codegen->builder, ty, data, "fmt.load");
        LLVMValueRef w = LLVMBuildZExt(codegen->builder, v, LLVMInt32TypeInContext(ctx), "fmt.zext");
        LLVMValueRef b2s = LLVMGetNamedFunction(codegen->module, "goo_bool_to_string");
        if (!b2s) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMValueRef args[1] = { w };
        result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(b2s), b2s, args, 1, "fmt.s");
    } else if (is_float) {
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, concrete);
        LLVMValueRef v = LLVMBuildLoad2(codegen->builder, ty, data, "fmt.load");
        LLVMValueRef w = (concrete->kind == TYPE_FLOAT32)
            ? LLVMBuildFPExt(codegen->builder, v, LLVMDoubleTypeInContext(ctx), "fmt.fpext")
            : v;
        LLVMValueRef f2s = LLVMGetNamedFunction(codegen->module, "goo_float_to_string");
        if (!f2s) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMValueRef args[2] = { w, LLVMConstInt(LLVMInt32TypeInContext(ctx),
                                                 concrete->kind == TYPE_FLOAT32 ? 32 : 64, 0) };
        result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(f2s), f2s, args, 2, "fmt.s");
    } else if (is_string) {
        // `data` points at a heap goo_string_t (value-boxed) — load and
        // return it directly (a shallow {ptr,len} copy; the backing bytes
        // are shared, same as every other %v path returning a fresh
        // struct without deep-copying storage).
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, concrete);
        result = LLVMBuildLoad2(codegen->builder, ty, data, "fmt.str");
    } else if (is_struct || is_sequence) {
        // Load the concrete value out of the interface's heap-boxed `data`
        // (same load-then-format shape every scalar arm above already
        // uses), then hand the loaded VALUE + its Type straight to the
        // shared %v formatter — no struct-shape logic lives in this file;
        // "{" / field separators / "}" / recursion into nested struct,
        // string, and scalar fields are ALL codegen_build_fmt_value_string's
        // existing code, unchanged.
        //
        // An array goes in as a slice of its elements. The formatter prints an
        // array with one copy of the code for each element, which is too much
        // for a long one, and it has a loop for a slice.
        Type* printed = concrete;
        if (concrete->kind == TYPE_ARRAY) {
            printed = type_slice(concrete->data.array.element_type);
        }
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, printed);
        if (!ty) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMValueRef v = NULL;
        if (concrete->kind == TYPE_ARRAY) {
            LLVMValueRef n = LLVMConstInt(LLVMInt64TypeInContext(ctx), concrete->data.array.length, 0);
            v = LLVMGetUndef(ty);
            v = LLVMBuildInsertValue(codegen->builder, v, data, 0, "fmt.array.data");
            v = LLVMBuildInsertValue(codegen->builder, v, n, 1, "fmt.array.len");
            v = LLVMBuildInsertValue(codegen->builder, v, n, 2, "fmt.array.cap");
        } else {
            v = LLVMBuildLoad2(codegen->builder, ty, data, "fmt.load");
        }

        // A slice, and a struct FIELD of slice type or of pointer-to-struct
        // type, go through codegen_build_fmt_value_string arms that open
        // EXTRA basic blocks via codegen_create_block / codegen_create_
        // entry_alloca (function_codegen.c's loop/branch helpers) — both key
        // off codegen->current_function / current_function_info, NOT the
        // builder's current insert point. Every scalar arm above never hits
        // this (single basic block, no extra allocas), so this is the only
        // arm here that needs it: without pointing those two fields at THIS
        // synthesized `fn` for the call's duration, a nested slice/pointer
        // field would silently append its blocks to whichever function was
        // being generated when this synthesis was triggered — a real
        // "instruction/block referenced in another function" verifier
        // failure (caught during review on a `struct { P *Inner }` shape).
        // A minimal on-stack FunctionInfo stands in for the full one
        // function_codegen.c builds for a real Goo function: only
        // `.function`/`.entry_block` are ever read for this shape (no
        // locals, defers, or named results exist in a %v formatter body),
        // so zero-initializing the rest is safe. Mirrors function_codegen.c's
        // own save-current_function/generate-body/restore discipline (e.g.
        // its closure-body and go-statement-thunk generators).
        LLVMValueRef saved_function = codegen->current_function;
        FunctionInfo* saved_function_info = codegen->current_function_info;
        FunctionInfo tmp_info = {0};
        tmp_info.function = fn;
        tmp_info.entry_block = entry;
        codegen->current_function = fn;
        codegen->current_function_info = &tmp_info;

        // Arc 15 item l: was a hardcoded (Position){0} — the cached per-type
        // formatter has no source location of its own, so thread the boxing
        // call site's position through instead. That is the position an
        // unsupported-field diagnostic below (e.g. a map/func struct field)
        // now reports, instead of "<unknown>:0:0".
        result = codegen_fmt_value_to_string(codegen, checker, v, printed, pos);
        if (printed != concrete) {
            type_free(printed);
        }

        codegen->current_function = saved_function;
        codegen->current_function_info = saved_function_info;
    } else {
        // pointer_form, or a concrete kind that has no format in v1 (map,
        // func, a slice of either, ...): bounded fallback — a goo_string
        // copy of this type's own name ("T", or "*T" for pointer_form),
        // matching what codegen_get_or_emit_type_desc's type_name field
        // holds for the same (concrete, pointer_form).
        char tname[260];
        if (pointer_form) snprintf(tname, sizeof(tname), "*%s", cname);
        else              snprintf(tname, sizeof(tname), "%s", cname);
        LLVMValueRef name_ptr = LLVMBuildGlobalStringPtr(codegen->builder, tname, "fmt.tname");
        LLVMValueRef newfn = LLVMGetNamedFunction(codegen->module, "goo_string_new");
        if (!newfn) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
        LLVMValueRef args[1] = { name_ptr };
        result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(newfn), newfn, args, 1, "fmt.name");
    }

    if (!result) { LLVMPositionBuilderAtEnd(codegen->builder, saved); return NULL; }
    LLVMBuildRet(codegen->builder, result);
    LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return fn;
}

// Per-concrete-type descriptor reached behind interface vtable slot 0
// (Go's itab->_type shape). Layout: { ptr eq_fn, ptr type_name, ptr fmt_fn }.
// eq_fn is FIRST so goo_iface_key_eq's slot-0 hop is a single extra deref.
// fmt_fn is codegen_get_or_emit_type_fmt's per-type %v formatter (above).
// One for each type identity, like the vtable globals.
LLVMValueRef codegen_get_or_emit_type_desc(CodeGenerator* codegen, TypeChecker* checker,
                                           Type* concrete, int pointer_form, Position pos) {
    const char* cname = type_receiver_name(concrete);
    if (!cname) cname = type_to_string(concrete);

    char* symbol = type_symbol(codegen, "goo.typedesc.", concrete, pointer_form, NULL, NULL);
    LLVMValueRef existing = LLVMGetNamedGlobal(codegen->module, symbol);
    if (existing) {
        free(symbol);
        return existing;
    }

    LLVMTypeRef ptrty = iface_ptr_type(codegen);

    // eq_fn: pointer-boxed form uses pointer identity; value form uses the
    // per-type value comparator — same choice codegen_interface_vtable made.
    LLVMValueRef eq_fn = pointer_form
        ? iface_ptr_eq_fn(codegen)
        : codegen_get_or_emit_type_eq(codegen, checker, concrete);
    if (!eq_fn) {
        free(symbol);
        return NULL;
    }

    // type_name: a private constant C string. For the pointer form, prefix '*'.
    char tname[256];
    if (pointer_form) snprintf(tname, sizeof(tname), "*%s", cname);
    else              snprintf(tname, sizeof(tname), "%s", cname);
    LLVMValueRef name_str = LLVMBuildGlobalStringPtr(codegen->builder, tname, "typename");
    // NOTE: LLVMBuildGlobalStringPtr needs an insertion point. The descriptor
    // is always emitted while boxing (inside a function), so builder has one.
    // If a builder-free path ever calls this, switch to a module-level constant
    // string global (see codegen_const_string_value in composite_codegen.c).

    LLVMValueRef fmt_fn = codegen_get_or_emit_type_fmt(codegen, checker, concrete, pointer_form, pos);
    if (!fmt_fn) {
        free(symbol);
        return NULL;
    }

    LLVMValueRef fields[3] = { eq_fn, name_str, fmt_fn };
    LLVMTypeRef descty = LLVMStructTypeInContext(codegen->context,
                                                 (LLVMTypeRef[]){ptrty, ptrty, ptrty}, 3, 0);
    LLVMValueRef init = LLVMConstNamedStruct(descty, fields, 3);
    LLVMValueRef g = LLVMAddGlobal(codegen->module, descty, symbol);
    free(symbol);
    LLVMSetInitializer(g, init);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetGlobalConstant(g, 1);
    return g;
}

LLVMValueRef codegen_interface_vtable(CodeGenerator* codegen, TypeChecker* checker,
                                      Type* iface, Type* concrete, int pointer_form,
                                      Position pos) {
    if (!iface || iface->kind != TYPE_INTERFACE) return NULL;
    const char* cname = type_receiver_name(concrete);
    if (!cname) {
        codegen_error(codegen, pos,
                      "internal: cannot name concrete type for interface vtable");
        return NULL;
    }

    // A type assertion compares the address of this table
    // (codegen_interface_assert_match), so one table for two types makes the
    // assertion accept the wrong one.
    char* symbol = type_symbol(codegen, "goo.vtable.", concrete, pointer_form, iface, NULL);
    LLVMValueRef existing = LLVMGetNamedGlobal(codegen->module, symbol);
    if (existing) {
        free(symbol);
        return existing;
    }

    // Interface-typed map keys, Task 1 (vtable ABI shift): the vtable now
    // carries n+1 slots — slot 0 is the per-concrete-type descriptor
    // (codegen_get_or_emit_type_desc; its field 0 is the value-equality
    // comparator), slots 1..n are the method thunks in their original,
    // unchanged order. codegen_interface_dispatch
    // shifts its method GEP index by +1 to match (interface_codegen.c,
    // below); this is the ONLY other site that indexes a vtable by a raw
    // slot number (confirmed by grepping every `goo.vtable`/vtable-indexing
    // site in the codebase — codegen_interface_assert_match only ever
    // compares whole vtable-pointer identity, never indexes into one).
    size_t n = iface->data.interface.method_count;
    LLVMTypeRef ptrty = iface_ptr_type(codegen);
    LLVMValueRef* slots = malloc((n + 1) * sizeof(LLVMValueRef));
    if (!slots) {
        free(symbol);
        return NULL;
    }

    // slot-0 is now the type descriptor pointer (eq fn lives inside it). For
    // a POINTER-boxed interface (pointer_form) the data word IS the pointer,
    // so equality is POINTER IDENTITY — NOT the pointee's value comparator.
    // Without this, two distinct pointers to equal-content values would
    // compare equal as interface values / map keys (they'd run the pointee's
    // structeq), diverging from Go. `concrete` here is the pointee type (the
    // #114 normalization), so codegen_get_or_emit_type_desc(concrete) would
    // wrongly synthesize the pointee comparator if pointer_form weren't
    // threaded through — it is.
    LLVMValueRef desc = codegen_get_or_emit_type_desc(codegen, checker, concrete, pointer_form, pos);
    if (!desc) {
        free(slots);
        free(symbol);
        return NULL;
    }
    // Slot 0 is the per-concrete-type descriptor pointer (was the eq fn before
    // the Task-1 refactor). A global's LLVM type is already `ptr` (opaque
    // pointers), same as every thunk placed below — no bitcast needed to
    // satisfy LLVMConstArray(ptrty, ...).
    slots[0] = desc;

    size_t i = 0;
    for (InterfaceMethod* im = iface->data.interface.methods; im; im = im->next, i++) {
        LLVMValueRef thunk = build_thunk(codegen, checker, concrete, cname, iface, im, pos);
        if (!thunk) {
            free(slots);
            free(symbol);
            return NULL;
        }
        slots[i + 1] = thunk;  // a function value is a ptr constant
    }

    LLVMTypeRef arrty = LLVMArrayType(ptrty, (unsigned)(n + 1));
    LLVMValueRef init = LLVMConstArray(ptrty, slots, (unsigned)(n + 1));
    LLVMValueRef g = LLVMAddGlobal(codegen->module, arrty, symbol);
    free(symbol);
    LLVMSetInitializer(g, init);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetGlobalConstant(g, 1);
    free(slots);
    return g;
}

// Box a concrete value into an interface value { vtable, data }. `value` is the
// loaded concrete LLVM value. Returns the interface struct value, or NULL.
LLVMValueRef codegen_interface_box(CodeGenerator* codegen, TypeChecker* checker,
                                   Type* iface, Type* concrete, LLVMValueRef value,
                                   Position pos) {
    // A nil literal boxes to the ZERO interface value {NULL vtable, NULL data}
    // — the nil interface — NOT a heap box of a null. codegen_generate_null_
    // literal types a bare `nil` as *void (or TYPE_UNKNOWN); either would
    // otherwise fall through to the general path below and build a real
    // vtable + goo_alloc, so `f(nil)` produced a NON-nil interface (it compared
    // != nil and disagreed with `switch nil.(type){case nil:}`). `void` has no
    // first-class values, so a *void reaching boxing is always nil. Handling it
    // here covers every boxing site uniformly (call args, struct/slice
    // elements, return values, map values).
    if (!concrete || concrete->kind == TYPE_UNKNOWN ||
        (concrete->kind == TYPE_POINTER && concrete->data.pointer.pointee_type &&
         concrete->data.pointer.pointee_type->kind == TYPE_VOID)) {
        LLVMTypeRef ifacety = codegen_type_to_llvm(codegen, iface);
        if (!ifacety) return NULL;
        return LLVMConstNull(ifacety);  // { NULL, NULL }
    }

    // C-representation for pointer concretes (Go's own layout): the interface
    // data word IS the pointer. *T's thunks are built against the POINTEE
    // (same build_thunk as T's), because in both boxing shapes `data` ends up
    // pointing at a T (value-boxed: at the heap copy; pointer-boxed: at the
    // caller's object) — so the thunk bodies are identical. No heap box:
    // boxing a pointer must alias, and storing it in a box was the #109
    // miscompile (thunks treated the box as the pointee). See
    // docs/superpowers/specs/2026-07-04-ptr-iface-boxing-design.md.
    //
    // Task 5: despite identical thunks, the vtable GLOBAL must NOT be the
    // same one T's value-boxing uses — a value-boxed T and a pointer-boxed
    // *T both end up with `data` pointing at a T, but they are different
    // DYNAMIC TYPES in Go and an assertion/switch must be able to tell them
    // apart via the vtable-pointer identity check. pointer_form=1 requests
    // the distinctly-named `goo.vtable.$ptr$<T>.<I>` global (same slot
    // contents, different address) so it never aliases `goo.vtable.<T>.<I>`.
    if (concrete && concrete->kind == TYPE_POINTER &&
        concrete->data.pointer.pointee_type &&
        type_receiver_name(concrete->data.pointer.pointee_type)) {
        Type* pointee = concrete->data.pointer.pointee_type;
        LLVMValueRef pvt = codegen_interface_vtable(codegen, checker, iface, pointee, /*pointer_form=*/1, pos);
        if (!pvt) return NULL;
        LLVMTypeRef pifacety = codegen_type_to_llvm(codegen, iface);
        if (!pifacety) return NULL;
        LLVMValueRef piv = LLVMGetUndef(pifacety);
        piv = LLVMBuildInsertValue(codegen->builder, piv, pvt, 0, "iface.vt");
        piv = LLVMBuildInsertValue(codegen->builder, piv, value, 1, "iface.data");
        return piv;
    }

    LLVMValueRef vt = codegen_interface_vtable(codegen, checker, iface, concrete, /*pointer_form=*/0, pos);
    if (!vt) return NULL;

    LLVMTypeRef llvm_T = codegen_type_to_llvm(codegen, concrete);
    if (!llvm_T) return NULL;

    // Heap-box the concrete value so the interface can outlive the current frame.
    LLVMValueRef size = LLVMSizeOf(llvm_T);
    LLVMValueRef data = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
    LLVMBuildStore(codegen->builder, value, data);

    LLVMTypeRef ifacety = codegen_type_to_llvm(codegen, iface);  // { ptr, ptr }
    LLVMValueRef iv = LLVMGetUndef(ifacety);
    iv = LLVMBuildInsertValue(codegen->builder, iv, vt, 0, "iface.vt");
    iv = LLVMBuildInsertValue(codegen->builder, iv, data, 1, "iface.data");
    return iv;
}

// Dispatch `method_name(args)` through a loaded interface value. `iface_val` is
// the { vtable, data } struct value; `args`/`argc` are the already-generated
// argument values (NOT including the receiver), so this function is called
// AFTER the caller has already evaluated the call's arguments — the nil
// check below therefore runs after argument-evaluation side effects,
// matching Go's evaluation order (call arguments are evaluated before a
// nil-interface dispatch panics; T3 review Important finding #2). `expr` is
// the call AST node, used only for the nil check's file:line diagnostic.
// Returns the call result, or NULL.
//
// ADR 0001 (T3 review, Important finding #1): this function OWNS the
// nil-vtable check (below, right after the vtable extraction, before any
// load through it) — callers must NOT nil-check the vtable themselves
// first. There is exactly one call site today (call_codegen.c); a future
// second caller must NOT re-add its own duplicate check upstream of this
// one, and must not skip calling into a codepath that reaches this
// function's check. Without it, a null vtable causes a null-function-
// pointer call (SIGSEGV) at the GEP/load two lines below.
ValueInfo* codegen_interface_dispatch(CodeGenerator* codegen, TypeChecker* checker,
                                      LLVMValueRef iface_val, Type* iface_type,
                                      const char* method_name,
                                      LLVMValueRef* args, size_t argc,
                                      ASTNode* expr) {
    (void)checker;
    if (!iface_type || iface_type->kind != TYPE_INTERFACE) return NULL;

    // Find the method's slot index and signature in declaration order.
    size_t idx = 0;
    InterfaceMethod* im = NULL;
    for (InterfaceMethod* m = iface_type->data.interface.methods; m; m = m->next, idx++) {
        if (m->name && strcmp(m->name, method_name) == 0) { im = m; break; }
    }
    if (!im) {
        codegen_error(codegen, (Position){0},
                      "internal: interface method '%s' not found for dispatch", method_name);
        return NULL;
    }

    LLVMValueRef vt = LLVMBuildExtractValue(codegen->builder, iface_val, 0, "vt");

    // ADR 0001: a NIL INTERFACE (no boxed type -> null vtable) has nothing
    // to dispatch to — Go panics with the canonical nil-deref message.
    // Checked on the VTABLE only, deliberately NOT the data pointer: an
    // interface holding a typed-nil *T has a real vtable and MUST dispatch
    // (Go parity — the panic, if any, happens at the field access inside
    // the method). Placed here, after the caller's argument evaluation and
    // right at the vtable extraction, so it runs after any argument side
    // effects (Go order) and before the GEP/load that would otherwise
    // dereference a null vtable.
    codegen_emit_nil_check(codegen, vt, expr);

    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, iface_val, 1, "data");

    // Load the thunk pointer from vtable slot `idx + 1` (array of ptr): slot
    // 0 is the per-concrete-type descriptor pointer (its field 0 is the eq
    // comparator; codegen_interface_vtable above), so method thunks shifted
    // right by one.
    LLVMTypeRef ptrty = iface_ptr_type(codegen);
    LLVMValueRef gep_idx = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), idx + 1, 0);
    LLVMValueRef slot = LLVMBuildGEP2(codegen->builder, ptrty, vt, &gep_idx, 1, "vt.slot");
    LLVMValueRef thunk = LLVMBuildLoad2(codegen->builder, ptrty, slot, "thunk");

    LLVMTypeRef ret_llvm = NULL;
    LLVMTypeRef fnty = thunk_fn_type(codegen, im->type, &ret_llvm);
    if (!fnty) return NULL;

    LLVMValueRef* call_args = malloc((argc + 1) * sizeof(LLVMValueRef));
    if (!call_args) return NULL;
    call_args[0] = data;
    for (size_t i = 0; i < argc; i++) call_args[i + 1] = args[i];

    int is_void = (ret_llvm == LLVMVoidTypeInContext(codegen->context));
    LLVMValueRef result = LLVMBuildCall2(codegen->builder, fnty, thunk, call_args,
                                         (unsigned)(argc + 1), is_void ? "" : "ifc.call");
    free(call_args);

    Type* ret_type = im->type ? im->type->data.function.return_type : NULL;
    return value_info_new(NULL, result, ret_type);
}

// Task 2 (type assertions): the vtable-pointer identity compare shared by
// `x.(T)` (both comma-ok and single-return) and Task 3's type switch. Spec
// mechanism: the dynamic type held by an interface value is T iff
// `iface.vtable == &goo.vtable.T.I`, and is *T iff `iface.vtable ==
// &goo.vtable.$ptr$T.I` — a pointer compare, no RTTI. `iface_val` must
// already be the LOADED {vtable, data} struct value (mirror the
// is_lvalue-load idiom at codegen_interface_dispatch's call site,
// call_codegen.c ~1094 — a selector/index operand is an address and must be
// loaded before ExtractValue). `target`'s vtable is resolved via
// codegen_interface_vtable, requesting the SAME form (value vs. pointer) the
// boxing site would have used for that shape (see the form selection below)
// — it must already exist by the time any assertion against a live interface
// value runs, since boxing is what put the value there. Writes the raw
// (still-boxed) data pointer to *data_out unless NULL; pass it to
// codegen_interface_assert_unbox to recover the concrete value, but only
// inside a branch already gated on the returned match bit — the data
// pointer's pointee size/shape depends on the ACTUAL runtime type, so
// unboxing it as `target` before confirming the match would be unsound.
// Returns the i1 match value, or NULL if the vtable global couldn't be
// resolved (should not happen for a type-checked assertion — the checker's
// type_interface_satisfied gate already ruled out a non-implementing target).
// `pos`: the assertion/case expression's own source position — see this
// function's declaration in codegen.h for why it must be threaded through
// (review finding on Arc 15 item l: this function cascades into
// codegen_get_or_emit_type_desc/_fmt exactly like codegen_interface_box
// does, so `target`'s %v formatter may be synthesized HERE first if this is
// the first codegen site to ever request `target`'s vtable).
LLVMValueRef codegen_interface_assert_match(CodeGenerator* codegen, TypeChecker* checker,
                                            LLVMValueRef iface_val, Type* iface_type,
                                            Type* target, LLVMValueRef* data_out,
                                            Position pos) {
    if (!codegen || !iface_type || iface_type->kind != TYPE_INTERFACE || !target) return NULL;

    // Task 5 (replaces df41fb2's unwrap-to-pointee-and-use-value-form): a
    // value-boxed T and a pointer-boxed *T both end up with `data` pointing
    // at a T, but they are different Go dynamic types and must compare
    // unequal. Select the vtable FORM by the target's own shape, mirroring
    // codegen_interface_box's two branches exactly:
    //   - target is a pointer *T with a nameable pointee (box-site's
    //     C-representation branch) -> look up the POINTER-form vtable, built
    //     against the pointee, so `x.(*T)` only matches a pointer-boxed *T.
    //   - target is anything else (a value T, or a pointer without a
    //     nameable pointee) -> look up the VALUE-form vtable, so `x.(T)`
    //     only matches a value-boxed T.
    // Distinct globals -> distinct addresses -> the icmp below now
    // discriminates T from *T instead of aliasing them.
    Type* vt_target = target;
    int vt_pointer_form = 0;
    if (vt_target->kind == TYPE_POINTER && vt_target->data.pointer.pointee_type &&
        type_receiver_name(vt_target->data.pointer.pointee_type)) {
        vt_target = vt_target->data.pointer.pointee_type;
        vt_pointer_form = 1;
    }

    // `pos` (review fix, Arc 15 item l): this vtable lookup cascades into
    // codegen_get_or_emit_type_desc -> codegen_get_or_emit_type_fmt, which
    // unconditionally synthesizes `vt_target`'s %v formatter (interface_
    // codegen.c, codegen_get_or_emit_type_desc, above) as a side effect —
    // NOT just a "cannot name concrete type" internal assert. If this
    // assertion/case is the FIRST codegen site to ever request
    // `vt_target`'s vtable (e.g. a struct type that is type-switched/
    // asserted on but never directly boxed via codegen_interface_box), the
    // formatter's cache entry is created HERE, so a real position must
    // reach it. The vtable global itself is still expected to already
    // exist for the common case (boxing is what put the runtime value in
    // hand), but the cached descriptor/formatter is genuinely first-
    // synthesized on this leg for that shape — hence threading `pos`
    // rather than defaulting to zero.
    LLVMValueRef vt_want = codegen_interface_vtable(codegen, checker, iface_type, vt_target,
                                                    vt_pointer_form, pos);
    if (!vt_want) return NULL;

    LLVMValueRef vt_have = LLVMBuildExtractValue(codegen->builder, iface_val, 0, "ta.vt");
    if (data_out) {
        *data_out = LLVMBuildExtractValue(codegen->builder, iface_val, 1, "ta.data");
    }
    return LLVMBuildICmp(codegen->builder, LLVMIntEQ, vt_have, vt_want, "ta.match");
}

// Recover the concrete value of Go type `target` from an interface's `data`
// pointer (as extracted by codegen_interface_assert_match). Must mirror
// codegen_interface_box's two boxing shapes exactly:
//   - a pointer concrete whose pointee has a nameable receiver (e.g. *Box)
//     is boxed WITHOUT a heap copy — `data` IS the pointer value itself
//     (see codegen_interface_box's C-representation branch) — so recovering
//     it is a no-op (identity), not a load. In this LLVM version pointers
//     are opaque (`ptr`), so no bitcast is needed either.
//   - every other concrete (a struct value, or a pointer without a
//     nameable pointee) is boxed as a heap COPY — `data` is a pointer TO a
//     `target`, and must be LOADED through.
// Returns NULL if `target`'s LLVM type cannot be resolved.
LLVMValueRef codegen_interface_assert_unbox(CodeGenerator* codegen, Type* target,
                                            LLVMValueRef data) {
    if (!codegen || !target || !data) return NULL;
    if (target->kind == TYPE_POINTER && target->data.pointer.pointee_type &&
        type_receiver_name(target->data.pointer.pointee_type)) {
        return data;
    }
    LLVMTypeRef target_llvm = codegen_type_to_llvm(codegen, target);
    if (!target_llvm) return NULL;
    return LLVMBuildLoad2(codegen->builder, target_llvm, data, "ta.val");
}

// Interface-target RTTI, Task 1: enumerate every concrete STRUCT type
// declared at package (top) scope that implements `iface`, for the
// closed-world runtime chain `x.(I)` builds (codegen_interface_target_match,
// below). "Declared at top scope" is detected the same way the type checker
// itself distinguishes a type declaration from an ordinary variable binding:
// `type Point struct{}` registers a Variable named "Point" whose ->type is
// the very struct Type it names (v->type->data.struct_type.name ==
// v->name); an ordinary `var p Point` registers a DIFFERENT variable ("p")
// whose ->type is that same struct Type, so name != struct_type.name for
// it. Walking to the ROOT scope (top-level declarations only) means a
// struct type declared inside a function body is never a candidate — Goo
// (like Go) only allows `type` declarations at package scope in practice,
// so this is not a limitation in v1.
//
// Returns the count and writes a malloc'd array of the matching Type*
// pointers to *out (NULL/0 on failure or no matches) — the caller owns the
// array (a flat list of borrowed Type* — the Types themselves are owned by
// the type checker) and must free() it.
// One candidate: a named struct whose pointer form satisfies `iface`.
// Receiver-kind soundness (type_checker.c type_interface_satisfied) rejects a
// VALUE concrete for a pointer-receiver method. But this RTTI collector wants
// every struct that implements `iface` in EITHER boxing form -- the loop in
// codegen_interface_target_match (Task 4) emits both the value- and
// pointer-form descriptors so a pointer-boxed `&C{}` still matches at runtime.
// Test the POINTER form (`*T`), whose method set is the superset: if `*T`
// satisfies, `T` is a candidate in some form. Checking the value form here
// would drop pointer-receiver implementers (examples/iface_target_ptr).
static bool iface_candidate(TypeChecker* checker, Type* iface, Type* t) {
    if (!t || t->kind != TYPE_STRUCT || !t->data.struct_type.name) {
        return false;
    }
    Type* ptr_form = type_pointer(t);
    if (!ptr_form) {
        return false;
    }
    const char* method = NULL;
    const char* reason = NULL;
    return type_interface_satisfied(checker, iface, ptr_form, &method, &reason) != 0;
}

static bool push_candidate(Type*** arr, size_t* count, size_t* cap, Type* t) {
    for (size_t i = 0; i < *count; i++) {
        if ((*arr)[i] == t) {
            return true;  // already listed
        }
    }
    if (*count == *cap) {
        size_t ncap = (*cap != 0U) ? (*cap * 2U) : 4U;
        Type** narr = realloc(*arr, ncap * sizeof(Type*));
        if (!narr) {
            return false;
        }
        *arr = narr;
        *cap = ncap;
    }
    (*arr)[*count] = t;
    (*count)++;
    return true;
}

size_t codegen_collect_iface_implementers(TypeChecker* checker, Type* iface, Type*** out) {
    if (out) *out = NULL;
    if (!checker || !iface || iface->kind != TYPE_INTERFACE || !out) return 0;
    if (!checker->current_scope) return 0;

    Scope* s = checker->current_scope;
    while (s->parent) s = s->parent;

    size_t count = 0, cap = 0;
    Type** arr = NULL;
    for (Variable* v = s->variables; v; v = v->next) {
        if (!v->type || v->type->kind != TYPE_STRUCT) continue;
        if (!v->type->data.struct_type.name) continue;
        if (!v->name || strcmp(v->name, v->type->data.struct_type.name) != 0) continue;
        if (!iface_candidate(checker, iface, v->type)) {
            continue;
        }
        if (!push_candidate(&arr, &count, &cap, v->type)) {
            free(arr);
            *out = NULL;
            return 0;
        }
    }
    // The root scope holds main's types only. A package's own types live in
    // its package scope, which the walk above never reaches, so an assertion
    // compiled inside a package missed every implementer the package
    // declares (examples/iface_target_pkg.goo). The checker's program-wide
    // list adds every struct declared so far, in any package. Packages
    // compile before main, so an assertion inside a package still cannot see
    // a struct that main declares later: such a value misses there.
    for (size_t i = 0; i < checker->decl_struct_count; i++) {
        Type* t = checker->decl_struct_types[i];
        if (!iface_candidate(checker, iface, t)) {
            continue;
        }
        if (!push_candidate(&arr, &count, &cap, t)) {
            free(arr);
            *out = NULL;
            return 0;
        }
    }
    *out = arr;
    return count;
}

// Interface-target RTTI, Task 1: the shared match/build primitive for
// `x.(I)` where I is itself an INTERFACE (as opposed to
// codegen_interface_assert_match's concrete-target vtable-pointer compare).
// Closed-world: every concrete implementer of I is known at compile time
// (codegen_collect_iface_implementers above), so this builds a straight-
// line chain comparing `iface_val`'s dynamic-type descriptor (vtable slot 0)
// against each implementer's descriptor, `select`-ing the matching (T,I)
// vtable + reusing the SAME data word into a built I-value as it goes — no
// per-candidate branching, since building a candidate value is side-effect-
// free (mirrors codegen_interface_box's insertvalue boxing shape). Only the
// nil-vtable guard branches (mirrors the type switch's `case nil:` null-
// guard, statement_codegen.c). `iface_val` must already be the LOADED
// {vtable, data} struct value (same is_lvalue-load contract as
// codegen_interface_assert_match's caller). Writes the built target-
// interface value to *built_out (the zero interface value on a miss or a
// nil operand) and returns the i1 match bit. Self-contained: creates its
// own nil-guard branch + join and leaves the builder positioned at the join
// block on return. Returns NULL (and leaves *built_out unset) only on a
// hard internal failure (e.g. `target_iface`'s LLVM type can't be
// resolved) — should not happen for a type-checked interface-target
// assertion.
// `pos`: the assertion/case expression's own source position — see
// codegen_interface_assert_match's `pos` doc above (same rationale: the
// per-candidate loop below calls codegen_get_or_emit_type_desc /
// codegen_interface_vtable for each closed-world implementer, and either
// call may be that implementer's FIRST descriptor/formatter synthesis).
LLVMValueRef codegen_interface_target_match(CodeGenerator* codegen, TypeChecker* checker,
                                            LLVMValueRef iface_val, Type* target_iface,
                                            LLVMValueRef* built_out, Position pos) {
    if (!codegen || !checker || !target_iface || target_iface->kind != TYPE_INTERFACE ||
        !built_out) {
        return NULL;
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i1ty = LLVMInt1TypeInContext(ctx);
    LLVMTypeRef ptrty = iface_ptr_type(codegen);
    LLVMTypeRef target_llvm = codegen_type_to_llvm(codegen, target_iface);
    if (!target_llvm) return NULL;
    LLVMValueRef zero_built = LLVMConstNull(target_llvm);

    LLVMValueRef vtab = LLVMBuildExtractValue(codegen->builder, iface_val, 0, "itm.vt");
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, iface_val, 1, "itm.data");
    LLVMValueRef null_vt = LLVMConstNull(ptrty);
    LLVMValueRef is_null = LLVMBuildICmp(codegen->builder, LLVMIntEQ, vtab, null_vt, "itm.isnull");

    LLVMBasicBlockRef entry_bb   = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef nonnull_bb = codegen_create_block(codegen, "itm.nonnull");
    LLVMBasicBlockRef join_bb    = codegen_create_block(codegen, "itm.join");
    if (!nonnull_bb || !join_bb) return NULL;
    LLVMBuildCondBr(codegen->builder, is_null, join_bb, nonnull_bb);

    codegen_set_insert_point(codegen, nonnull_bb);
    // desc_have: GEP element 0 of the vtable array, then load the ptr stored
    // there — vtable slot 0 is the per-concrete-type descriptor pointer
    // (codegen_get_or_emit_type_desc), which IS the dynamic-type identity.
    LLVMValueRef zero_idx = LLVMConstInt(LLVMInt64TypeInContext(ctx), 0, 0);
    LLVMValueRef slot0 = LLVMBuildGEP2(codegen->builder, ptrty, vtab, &zero_idx, 1, "itm.slot0");
    LLVMValueRef desc_have = LLVMBuildLoad2(codegen->builder, ptrty, slot0, "itm.desc");

    LLVMValueRef match_acc = LLVMConstInt(i1ty, 0, 0);
    LLVMValueRef built_acc = zero_built;

    if (target_iface->data.interface.method_count == 0) {
        // Method-less-target short-circuit (empty-interface RTTI fix):
        // `interface{}`/`any` (or any named interface with zero methods) is
        // satisfied by EVERY non-nil interface value, including ones whose
        // dynamic type is NOT a declared struct (int, string, float,
        // pointer, slice, ...). The enumeration loop below only ever walks
        // declared TYPE_STRUCT types (codegen_collect_iface_implementers),
        // so for a method-less target it would enumerate nothing and every
        // non-struct dynamic value would wrongly miss — running it here
        // would be at best a no-op and at worst wrong, so skip it entirely.
        // Reuse the operand's OWN {vtab, data} as the built value rather
        // than looking up a (T, target) vtable: T is unknown for non-struct
        // dynamic types, so no such vtable could even be found. This is
        // still correct because a method-less target never dispatches
        // through its vtable — the only thing callers rely on is
        // built.vtable[0], the dynamic-type descriptor, which `vtab`
        // already carries unchanged.
        match_acc = LLVMConstInt(i1ty, 1, 0);
        LLVMValueRef iv_any = LLVMGetUndef(target_llvm);
        iv_any = LLVMBuildInsertValue(codegen->builder, iv_any, vtab, 0, "itm.anyvt");
        iv_any = LLVMBuildInsertValue(codegen->builder, iv_any, data, 1, "itm.anydata");
        built_acc = iv_any;
    } else {
        Type** impls = NULL;
        size_t n = codegen_collect_iface_implementers(checker, target_iface, &impls);
        for (size_t i = 0; i < n; i++) {
            Type* T = impls[i];
            // base_of(T) mirrors codegen_interface_assert_match's pointer-
            // candidate normalization (interface_codegen.c, above):
            // codegen_collect_iface_implementers only ever yields TYPE_STRUCT
            // candidates today, so this is a no-op in practice — kept so a
            // future pointer-receiver-aware collector needs no change here.
            Type* base = T;
            if (base->kind == TYPE_POINTER && base->data.pointer.pointee_type &&
                type_receiver_name(base->data.pointer.pointee_type)) {
                base = base->data.pointer.pointee_type;
            }

            // Task 4 fix: try BOTH the value-form and pointer-form descriptor/
            // vtable for every candidate, not just value-form. `T`'s presence
            // in `impls` only means `*T` (the method-set superset) satisfies
            // target_iface — codegen_collect_iface_implementers deliberately
            // tests the pointer form so a pointer-receiver implementer is
            // never dropped from the candidate list (examples/iface_target_
            // ptr.goo's `&C{n: 5}` shape). Whether `T` itself (the VALUE
            // form) also satisfies is exactly the receiver-kind question,
            // now re-checked per-form just below (arc 18) rather than
            // assumed — so a pointer-receiver implementer contributes only
            // its pointer-form descriptor/vtable, and a value-boxed `T{...}`
            // correctly fails to match `x.(I)` / `case I:`. A given runtime
            // descriptor matches at most one surviving form, so trying both
            // (once each is confirmed to actually hold) is safe: exactly one
            // `eq` (or neither, on a genuine miss) is true.
            for (int form = 0; form <= 1; form++) {
                // Receiver-kind soundness (arc 18): `impls` was built from the
                // PERMISSIVE pointer-form check (codegen_collect_iface_
                // implementers tests `*T`, the method-set superset, so a
                // pointer-receiver implementer is never dropped from the
                // list). That is correct for DECIDING T is a candidate in
                // SOME form, but this inner loop tries both forms
                // unconditionally — before this gate it built a value-form
                // (form=0) vtable/descriptor for T even when T's value
                // method set does NOT actually contain a pointer-receiver
                // interface method, so a value-boxed `T{}` wrongly matched
                // `x.(I)` / `case I:` (Go requires `&T{}`). Re-check THIS
                // form's own type against target_iface via the same
                // checker-level gate direct/embedded assignment already
                // uses (type_interface_satisfied, type_checker.c) and skip
                // building this form's descriptor/vtable when it doesn't
                // hold — the value form is skipped for a pointer-receiver
                // method, so its descriptor never appears as a candidate
                // and the runtime compare against a value-boxed T's
                // descriptor simply never matches.
                Type* form_type = base;
                if (form == 1) {
                    form_type = type_pointer(base);
                    if (!form_type) continue;
                }
                const char* fmethod = NULL;
                const char* freason = NULL;
                if (!type_interface_satisfied(checker, target_iface, form_type,
                                              &fmethod, &freason)) {
                    continue;
                }

                // `pos` (review fix, Arc 15 item l): RTTI enumeration over
                // already-declared implementer types, not a boxing call
                // site — but codegen_get_or_emit_type_desc unconditionally
                // synthesizes `base`'s %v formatter as a side effect
                // (interface_codegen.c, codegen_get_or_emit_type_desc,
                // above), so if `x.(target_iface)` / `case target_iface:`
                // is the FIRST codegen site to ever reach `base` as an
                // implementer candidate, that formatter (and its
                // unsupported-field diagnostic, if `base` has one) is
                // synthesized HERE, not at some later boxing site. Thread
                // the real position through instead of defaulting to zero.
                LLVMValueRef desc_T = codegen_get_or_emit_type_desc(codegen, checker, base, form, pos);
                LLVMValueRef vt_TI = codegen_interface_vtable(codegen, checker, target_iface, base, form, pos);
                if (!desc_T || !vt_TI) continue;

                LLVMValueRef eq = LLVMBuildICmp(codegen->builder, LLVMIntEQ, desc_have, desc_T, "itm.eq");

                // iv_T = {vt_TI, data} — side-effect-free (insertvalue only), so it's
                // safe to build for every candidate unconditionally and `select` the
                // winner, avoiding a basic block per implementer. `data` is reused
                // AS-IS — it's the same data word the concrete boxing site produced,
                // and I's thunks read it exactly that way (no re-box/copy).
                LLVMValueRef iv_T = LLVMGetUndef(target_llvm);
                iv_T = LLVMBuildInsertValue(codegen->builder, iv_T, vt_TI, 0, "itm.ivvt");
                iv_T = LLVMBuildInsertValue(codegen->builder, iv_T, data, 1, "itm.ivdata");

                built_acc = LLVMBuildSelect(codegen->builder, eq, iv_T, built_acc, "itm.built");
                match_acc = LLVMBuildOr(codegen->builder, match_acc, eq, "itm.match");
            }
        }
        free(impls);
    }

    LLVMBasicBlockRef nonnull_exit_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, join_bb);

    codegen_set_insert_point(codegen, join_bb);
    LLVMValueRef match_phi = LLVMBuildPhi(codegen->builder, i1ty, "itm.match.phi");
    LLVMValueRef match_vals[2]        = { LLVMConstInt(i1ty, 0, 0), match_acc };
    LLVMBasicBlockRef match_blocks[2] = { entry_bb, nonnull_exit_bb };
    LLVMAddIncoming(match_phi, match_vals, match_blocks, 2);

    LLVMValueRef built_phi = LLVMBuildPhi(codegen->builder, target_llvm, "itm.built.phi");
    LLVMValueRef built_vals[2]        = { zero_built, built_acc };
    LLVMBasicBlockRef built_blocks[2] = { entry_bb, nonnull_exit_bb };
    LLVMAddIncoming(built_phi, built_vals, built_blocks, 2);

    *built_out = built_phi;
    return match_phi;
}

#endif // LLVM_AVAILABLE
