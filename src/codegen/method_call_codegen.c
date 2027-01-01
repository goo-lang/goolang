// Lowers the calls of methods: direct, through an interface, and of a type of the runtime.
#include "codegen.h"
#include "embedding.h"
#include "goo_assert.h"
#include "src/codegen/coerce.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <string.h>
#include "src/codegen/call_codegen_internal.h"

// Defined in expression_codegen.c: storage address of an addressable
// expression (no load). Used here for pointer-receiver auto-address-of (P2-3).
ValueInfo* codegen_emit_lvalue_address(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
#if LLVM_AVAILABLE

// P4.7 (packages-B, B3): lower a sync.Mutex / sync.WaitGroup method call
// directly to the goo_sync_* runtime wrappers (src/runtime/sync_shim.c) —
// see its definition below for the full rationale.
static ValueInfo* codegen_generate_sync_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type);

// P4.6 (packages-C, C1): lower a time.Time method call (UnixNano is the only
// one) directly to a field extract — see its definition (below
// codegen_generate_sync_method_call) for the full rationale.
static ValueInfo* codegen_generate_time_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type);
// `goo test`: lower a *testing.T method call (Error/Log/Fail) to the
// goo_testing_* runtime — see its definition below for the receiver contract.
static ValueInfo* codegen_generate_testing_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                       ASTNode* expr, CallExprNode* call,
                                                       SelectorExprNode* msel, Type* recv_type);

// P4.7 (packages-B, B3): compute the "slot" argument (void**, bitcast) a
// goo_sync_* wrapper expects — the ADDRESS of the receiver's single opaque-
// pointer field, which for a one-field struct at offset 0 is simply the
// struct's own address. Every sync method has a pointer receiver (Go
// convention: all sync primitives mutate shared state), so this always
// either auto-addresses a value receiver or passes a pointer value through,
// mirroring the general ptr_recv logic a few hundred lines below but
// specialized (no embedding/promotion possible — Mutex/WaitGroup have no
// fields a user program can see, let alone embed).
static LLVMValueRef codegen_sync_receiver_slot(CodeGenerator* codegen, TypeChecker* checker,
                                                ASTNode* recv_expr, Type* recv_type, Position pos) {
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    int recv_is_ptr_value = recv_type && recv_type->kind == TYPE_POINTER;

    if (!recv_is_ptr_value) {
        // Auto-address-of: `mu.Lock()` on an addressable `sync.Mutex` value
        // is `(&mu).Lock()`, same as any other pointer-receiver call.
        ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, recv_expr);
        if (!addr || !addr->is_lvalue) {
            codegen_error(codegen, pos,
                          "cannot call sync method on non-addressable value");
            return NULL;
        }
        return LLVMBuildBitCast(codegen->builder, addr->llvm_value, void_ptr_type, "sync.slot");
    }

    // Receiver expression is already *Mutex/*WaitGroup-typed: an identifier
    // auto-loads to the pointer value; a selector/index lvalue yields the
    // field's storage ADDRESS and needs one load to reach the pointer
    // itself (same rule codegen_generate_channel_send applies to a
    // struct-field channel operand — see lowlevel_codegen.c).
    ValueInfo* pv = codegen_generate_expression(codegen, checker, recv_expr);
    if (!pv) return NULL;
    LLVMValueRef ptr = pv->llvm_value;
    if (pv->is_lvalue && pv->goo_type) {
        LLVMTypeRef pt = codegen_type_to_llvm(codegen, pv->goo_type);
        if (pt) ptr = LLVMBuildLoad2(codegen->builder, pt, ptr, "sync.recv_load");
    }
    value_info_free(pv);
    return LLVMBuildBitCast(codegen->builder, ptr, void_ptr_type, "sync.slot");
}

static ValueInfo* codegen_generate_sync_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type) {
    const char* tn = type_receiver_name(recv_type);
    if (!tn) {
        codegen_error(codegen, expr->pos, "internal: cannot resolve sync receiver type name");
        return NULL;
    }

    const char* runtime_fn = NULL;
    int has_delta = 0;
    if (strcmp(tn, "Mutex") == 0) {
        if (strcmp(msel->selector, "Lock") == 0) runtime_fn = "goo_sync_mutex_lock";
        else if (strcmp(msel->selector, "Unlock") == 0) runtime_fn = "goo_sync_mutex_unlock";
    } else if (strcmp(tn, "WaitGroup") == 0) {
        if (strcmp(msel->selector, "Add") == 0) { runtime_fn = "goo_sync_wg_add"; has_delta = 1; }
        else if (strcmp(msel->selector, "Done") == 0) runtime_fn = "goo_sync_wg_done";
        else if (strcmp(msel->selector, "Wait") == 0) runtime_fn = "goo_sync_wg_wait";
    }
    if (!runtime_fn) {
        codegen_error(codegen, expr->pos, "internal: unknown sync method '%s' on %s",
                      msel->selector, tn);
        return NULL;
    }

    LLVMValueRef slot = codegen_sync_receiver_slot(codegen, checker, msel->expr, recv_type, expr->pos);
    if (!slot) return NULL;

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef void_type = LLVMVoidTypeInContext(ctx);

    LLVMTypeRef param_types[2];
    unsigned param_count = 1;
    param_types[0] = void_ptr_type;  // void** slot, passed as an opaque i8*
    if (has_delta) {
        param_types[1] = LLVMInt64TypeInContext(ctx);
        param_count = 2;
    }
    LLVMTypeRef fn_type = LLVMFunctionType(void_type, param_types, param_count, 0);

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, runtime_fn);
    if (!fn) fn = LLVMAddFunction(codegen->module, runtime_fn, fn_type);

    LLVMValueRef args[2];
    args[0] = slot;
    if (has_delta) {
        if (!call->args) {
            codegen_error(codegen, expr->pos, "internal: WaitGroup.Add missing delta argument");
            return NULL;
        }
        ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
        if (!dv) return NULL;
        LLVMValueRef delta = dv->llvm_value;
        if (dv->is_lvalue && dv->goo_type) {
            LLVMTypeRef dt = codegen_type_to_llvm(codegen, dv->goo_type);
            if (dt) delta = LLVMBuildLoad2(codegen->builder, dt, delta, "wg.delta_load");
        }
        int src_signed = dv->goo_type ? type_is_signed(dv->goo_type) : 1;
        delta = codegen_coerce_to_type(codegen, delta, src_signed, LLVMInt64TypeInContext(ctx));
        args[1] = delta;
        value_info_free(dv);
    }

    LLVMBuildCall2(codegen->builder, fn_type, fn, args, param_count, "");
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

// `goo test`: lower a *testing.T method call to the goo_testing_* runtime.
//
// RECEIVER CONTRACT, and it differs from sync's. sync.Mutex's runtime wrappers
// take the ADDRESS OF the struct's one opaque field, because the field is where
// the pthread handle lives. testing.T is the other way round: goo_testing_run
// hands the test function `&t` — a GooTest* — and the Goo side receives that as
// its `*testing.T` parameter, so the RECEIVER POINTER ITSELF is the handle.
// There is no field to address; passing a slot here would hand the runtime a
// pointer to the wrong thing.
//
// Arguments are formatted by codegen_generate_fmt_sprintln_call, reusing the
// exact machinery fmt.Sprintln uses. That function reads only call->args and
// never inspects call->function, so it works verbatim on a t.Error(...) node.
// Go's t.Error is defined as t.log(fmt.Sprintln(args...)), so this is the same
// space-joining rule, and the runtime trims the trailing newline Sprintln adds.
//
// The call site's file and line are passed down explicitly: the runtime has no
// other way to produce Go's "file:line: message" log prefix.
static ValueInfo* codegen_generate_testing_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                       ASTNode* expr, CallExprNode* call,
                                                       SelectorExprNode* msel, Type* recv_type) {
    const char* sel = msel->selector;
    int is_error  = strcmp(sel, "Error") == 0;
    int is_log    = strcmp(sel, "Log") == 0;
    int is_fail   = strcmp(sel, "Fail") == 0;
    int is_errorf = strcmp(sel, "Errorf") == 0;
    int is_logf   = strcmp(sel, "Logf") == 0;
    // Fatal* and FailNow are Error*/Fail plus a stop; the stop is a separate
    // runtime call emitted last, after any message has been logged, so the
    // message is not lost to the jump.
    int is_fatal   = strcmp(sel, "Fatal") == 0;
    int is_fatalf  = strcmp(sel, "Fatalf") == 0;
    int is_failnow = strcmp(sel, "FailNow") == 0;
    if (!is_error && !is_log && !is_fail && !is_errorf && !is_logf &&
        !is_fatal && !is_fatalf && !is_failnow) {
        codegen_error(codegen, expr->pos, "internal: unknown testing.T method '%s'", sel);
        return NULL;
    }

    // The receiver VALUE is the handle (see contract above).
    ValueInfo* rv = codegen_generate_expression(codegen, checker, msel->expr);
    if (!rv) return NULL;
    LLVMValueRef recv = rv->llvm_value;
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt) recv = LLVMBuildLoad2(codegen->builder, rt, recv, "t.recv");
    }
    value_info_free(rv);
    (void)recv_type;

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_type = LLVMVoidTypeInContext(ctx);
    LLVMTypeRef ptr_type  = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i64_type  = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    // Error marks the test failed BEFORE logging, so a Fatal-shaped extension
    // (Task 4) can reuse this ordering unchanged.
    if (is_error || is_errorf || is_fail || is_fatal || is_fatalf || is_failnow) {
        LLVMTypeRef fail_ty = LLVMFunctionType(void_type, &ptr_type, 1, 0);
        LLVMValueRef fail_fn = LLVMGetNamedFunction(codegen->module, "goo_testing_fail");
        if (!fail_fn) fail_fn = LLVMAddFunction(codegen->module, "goo_testing_fail", fail_ty);
        LLVMValueRef fargs[] = { recv };
        LLVMBuildCall2(codegen->builder, fail_ty, fail_fn, fargs, 1, "");
    }

    if (is_error || is_log || is_errorf || is_logf || is_fatal || is_fatalf) {
        // The -f variants hand the WHOLE call node to fmt.Sprintf's own
        // lowering. That function reads the format from call->args's first
        // element and requires it to be a literal — which holds here, because a
        // test file writes the format inline. Reusing it is the point: one
        // implementation of %-verb semantics, not two.
        //
        // The non-f variants use Sprintln's lowering, matching Go's definition
        // of t.Error as t.log(fmt.Sprintln(args...)); the runtime trims the
        // trailing newline that adds.
        ValueInfo* msg = (is_errorf || is_logf || is_fatalf)
            ? codegen_generate_sprintf_call(codegen, checker, expr)
            : codegen_generate_fmt_sprintln_call(codegen, checker, expr);
        if (!msg) return NULL;

        const char* file = expr->pos.filename ? expr->pos.filename : "?";
        LLVMValueRef file_str = fmt_sprintf_lit(codegen, string_llvm, file);
        LLVMValueRef line_val = LLVMConstInt(i64_type, (unsigned long long)expr->pos.line, 0);

        LLVMTypeRef log_params[] = { ptr_type, string_llvm, i64_type, string_llvm };
        LLVMTypeRef log_ty = LLVMFunctionType(void_type, log_params, 4, 0);
        LLVMValueRef log_fn = LLVMGetNamedFunction(codegen->module, "goo_testing_log");
        if (!log_fn) log_fn = LLVMAddFunction(codegen->module, "goo_testing_log", log_ty);

        LLVMValueRef largs[] = { recv, file_str, line_val, msg->llvm_value };
        LLVMBuildCall2(codegen->builder, log_ty, log_fn, largs, 4, "");
        value_info_free(msg);
    }

    // Emitted LAST: goo_testing_failnow does not return (it longjmps back into
    // goo_testing_run's frame), so anything after it would be unreachable — the
    // message above has to be logged first.
    if (is_fatal || is_fatalf || is_failnow) {
        LLVMTypeRef fn_ty = LLVMFunctionType(void_type, &ptr_type, 1, 0);
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_testing_failnow");
        if (!fn) fn = LLVMAddFunction(codegen->module, "goo_testing_failnow", fn_ty);
        LLVMValueRef a[] = { recv };
        LLVMBuildCall2(codegen->builder, fn_ty, fn, a, 1, "");
    }

    (void)call;
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

// P4.6 (packages-C, C1): time.Time's only method. UnixNano is a VALUE
// receiver (Go: `func (t Time) UnixNano() int64`) — unlike every sync
// method (always a pointer receiver mutating shared state), Time is an
// immutable value type, so this is a plain field EXTRACT: no runtime call,
// no addressability requirement (a call-result rvalue like
// `time.Now().UnixNano()` works with no address to take).
static ValueInfo* codegen_generate_time_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type) {
    (void)call;
    const char* tn = type_receiver_name(recv_type);
    if (!tn || strcmp(tn, "Time") != 0 || strcmp(msel->selector, "UnixNano") != 0) {
        codegen_error(codegen, expr->pos, "internal: unknown time method '%s' on %s",
                      msel->selector, tn ? tn : "?");
        return NULL;
    }

    ValueInfo* rv = codegen_generate_expression(codegen, checker, msel->expr);
    if (!rv) {
        return NULL;
    }
    LLVMValueRef recv_val = rv->llvm_value;
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt) recv_val = LLVMBuildLoad2(codegen->builder, rt, recv_val, "time.recv");
    }
    value_info_free(rv);

    LLVMValueRef nanos = LLVMBuildExtractValue(codegen->builder, recv_val, 0, "time.unixnano");
    return value_info_new(NULL, nanos, type_checker_get_builtin(checker, TYPE_INT64));
}

static bool emit_method_receiver(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                 const SelectorExprNode* msel, Type* recv_type, const Type* recv_param,
                                 int ptr_recv, int recv_is_ptr_value, const EmbedResult* promo,
                                 LLVMValueRef* recv_out) {
    LLVMValueRef recv_arg = NULL;
    if (promo->kind == EMBED_METHOD) {
        // Promoted-through-embedding receiver: address the outer
        // struct, then GEP through each hop field (mirrors
        // build_thunk's hop-walking loop in interface_codegen.c),
        // following pointer indirection when a hop field is itself
        // an embedded pointer, landing on the owner's address. Then
        // pointer receivers take that address directly; value
        // receivers load through it.
        ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, msel->expr);
        if (!addr || !addr->is_lvalue) {
            codegen_error(codegen, expr->pos,
                "cannot call promoted method '%s' on non-addressable value",
                msel->selector);
            return false;
        }
        // Identifier lvalues alias the value table; do not free addr
        // (mirrors the `&x` address-of path below and in
        // expression_codegen.c).
        LLVMValueRef recv_ptr = addr->llvm_value;
        Type* cur = recv_type;
        // embedding_resolve found the method in a struct, so there is one.
        GOO_ASSERT(cur != NULL);
        for (size_t h = 0; h < promo->len; h++) {
            unsigned fidx = 0;
            int found = 0;
            for (size_t fi = 0; fi < cur->data.struct_type.field_count; fi++) {
                if (strcmp(cur->data.struct_type.fields[fi].name, promo->path[h]) == 0) {
                    fidx = (unsigned)fi;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                codegen_error(codegen, expr->pos,
                    "internal: embedding hop '%s' not found resolving promoted method '%s'",
                    promo->path[h], msel->selector);
                return false;
            }
            LLVMTypeRef cur_llvm = codegen_get_struct_type(codegen, cur);
            recv_ptr = LLVMBuildStructGEP2(codegen->builder, cur_llvm, recv_ptr, fidx, "embed.hop");
            Type* ft = cur->data.struct_type.fields[fidx].type;
            if (ft->kind == TYPE_POINTER) {
                recv_ptr = LLVMBuildLoad2(codegen->builder,
                    LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                    recv_ptr, "embed.load");
                cur = ft->data.pointer.pointee_type;
            } else {
                cur = ft;
            }
        }
        if (ptr_recv) {
            recv_arg = recv_ptr;
        } else {
            LLVMTypeRef owner_llvm = codegen_type_to_llvm(codegen, cur);
            recv_arg = owner_llvm
                ? LLVMBuildLoad2(codegen->builder, owner_llvm, recv_ptr, "recv_load")
                : recv_ptr;
        }
    } else if (ptr_recv && !recv_is_ptr_value) {
        // Auto-address-of: the receiver must be an addressable lvalue.
        ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, msel->expr);
        if (!addr || !addr->is_lvalue) {
            codegen_error(codegen, expr->pos,
                "cannot call pointer-receiver method '%s' on non-addressable value",
                msel->selector);
            return false;
        }
        // Identifier lvalues alias the value table; do not free addr
        // (mirrors the `&x` address-of path in expression_codegen.c).
        recv_arg = addr->llvm_value;
    } else if (!ptr_recv && recv_is_ptr_value) {
        // Auto-deref: a value-receiver method called on a pointer
        // value `p.m()` is `(*p).m()` in Go (and Goo). Load the
        // pointed-to struct and pass it by value to match the
        // value-receiver signature. Without this, the raw pointer
        // would be handed to a value param and fail LLVM verification.
        ValueInfo* pv = codegen_generate_expression(codegen, checker, msel->expr);
        if (!pv) {
            return false;
        }
        LLVMValueRef ptr = pv->llvm_value;
        // A selector-expression receiver (e.g. `o.P.m()`) arrives as
        // an lvalue: llvm_value is the ADDRESS of the pointer-typed
        // field slot, not the pointer value itself. Load the pointer
        // out of the slot first, then dereference it below. An
        // identifier receiver (`p.m()`) is already the loaded
        // pointer value (is_lvalue=0) and needs no extra load here.
        if (pv->is_lvalue && pv->goo_type) {
            LLVMTypeRef pt = codegen_type_to_llvm(codegen, pv->goo_type);
            if (pt) ptr = LLVMBuildLoad2(codegen->builder, pt, ptr, "recv_load");
        }
        value_info_free(pv);
        LLVMTypeRef val_llvm = codegen_type_to_llvm(codegen, recv_param);
        if (!val_llvm) {
            codegen_error(codegen, expr->pos,
                "cannot lower receiver type for method '%s'",
                msel->selector);
            return false;
        }
        // Go panics on `(*p).m()` with a nil p. Without this check the
        // copy below reads from address 0 (SIGSEGV, rc 139), and from
        // a large offset for a big struct.
        codegen_emit_nil_check(codegen, ptr, expr);
        recv_arg = LLVMBuildLoad2(codegen->builder, val_llvm, ptr, "recv_deref");
    } else {
        // Value receiver on a value, or pointer receiver on a
        // pointer. codegen_generate_expression auto-loads
        // IDENTIFIER lvalues to a value, but a selector-expression
        // receiver (e.g. `oo.P.Bump()`) arrives as an lvalue whose
        // llvm_value is the field's storage ADDRESS (is_lvalue=1) —
        // consumers own that load. Without it, the field's address
        // itself gets passed as the receiver: a pointer-receiver
        // call would then read/write through the field slot as if
        // it held a struct, corrupting the field (e.g. incrementing
        // the pointer's bit pattern in place); a value-receiver call
        // would load garbage starting at that address.
        ValueInfo* recv = codegen_generate_expression(codegen, checker, msel->expr);
        if (!recv) {
            return false;
        }
        LLVMValueRef rv = recv->llvm_value;
        if (recv->is_lvalue && recv->goo_type) {
            LLVMTypeRef rt = codegen_type_to_llvm(codegen, recv->goo_type);
            if (rt) rv = LLVMBuildLoad2(codegen->builder, rt, rv, "recv_load");
        }
        recv_arg = rv;
        value_info_free(recv);
    }
    *recv_out = recv_arg;
    return true;
}

static ValueInfo* lower_direct_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                           ASTNode* expr, CallExprNode* call,
                                           SelectorExprNode* msel, Type* recv_type,
                                           const Type* method_owner_type, LLVMValueRef fn, char* mangled,
                                           EmbedResult promo) {
    // Receiver kind comes from the method's registered type: a pointer
    // receiver (`func (c *T) m()`) takes params[0] as a pointer. For an
    // addressable value call `c.m()`, Go (and Goo as a Go superset)
    // auto-takes the address `(&c).m()` — pass the lvalue's storage
    // address, not a loaded struct value (which would mismatch the
    // signature and fail LLVM verification). When the receiver
    // expression is already a pointer, pass it through unchanged.
    // P4.3: mangled is bare; fall back to method_owner_type's
    // package exports if it isn't visible in main's own scope.
    Variable* mvar = type_checker_lookup_method(checker, method_owner_type,
                                                 msel->selector, mangled);
    Type* recv_param = (mvar && mvar->type && mvar->type->kind == TYPE_FUNCTION
                        && mvar->type->data.function.param_count > 0)
        ? mvar->type->data.function.param_types[0] : NULL;
    int ptr_recv = recv_param && recv_param->kind == TYPE_POINTER;
    int recv_is_ptr_value = recv_type && recv_type->kind == TYPE_POINTER;

    // Invariant: a registered method always carries its receiver as
    // params[0] (the parser splices it in; type_check_function_decl
    // records it). If we can't see it, the receiver kind is unknown
    // and any guess (value vs pointer) risks passing a mismatched
    // argument into the call — which the LLVM verifier rejects with a
    // crash and no diagnostic. Fail cleanly on the broken invariant
    // instead of degrading to a verifier abort.
    if (!recv_param) {
        codegen_error(codegen, expr->pos,
            "internal: cannot resolve receiver type for method '%s'",
            msel->selector);
        free(mangled);
        return NULL;
    }

    LLVMValueRef recv_arg = NULL;
    if (!emit_method_receiver(codegen, checker, expr, msel, recv_type, recv_param, ptr_recv,
                              recv_is_ptr_value, &promo, &recv_arg)) {
        free(mangled);
        return NULL;
    }
    // Variadic methods (`func (a *Acc) AddAll(ns ...int)`) take one
    // arg per FIXED param plus exactly ONE packed slice, never a 1:1
    // mapping with the actual argument count. Driving margc off the
    // SIGNATURE rather than off the AST arg count is the whole fix:
    // counting actuals passed `a.AddAll(1, 2, 3)` as three separate
    // i64 arguments and failed module verification.
    //
    // Indices line up with no offset arithmetic because the receiver
    // occupies slot 0 on both sides — it is param_types[0] and
    // margs[0] — so the packed slice lands at param_count - 1 in both.
    // msig is also what the nullable/interface coercion arms below
    // read (PR #220): the LLVM parameter types alone cannot
    // reconstruct a `?T` or interface shape from a lowered
    // `{i1, T}`/`{ptr, ptr}`.
    Type* msig = (mvar && mvar->type && mvar->type->kind == TYPE_FUNCTION)
                 ? mvar->type : NULL;
    size_t msig_params = msig ? msig->data.function.param_count : 0;
    int method_is_variadic = msig
                             && msig->data.function.is_variadic
                             && msig->data.function.param_types
                             && msig_params > 1;
    // Fixed args occupy margs[1 .. fixed_end-1]; the packed slice
    // lands at margs[msig_params - 1].
    size_t mfixed_end = method_is_variadic ? msig_params - 1 : (size_t)-1;
    size_t margc;
    if (method_is_variadic) {
        margc = msig_params;
    } else {
        margc = 1;
        for (ASTNode* a = call->args; a; a = a->next) margc++;
    }
    LLVMValueRef* margs = malloc(sizeof(LLVMValueRef) * margc);
    if (!margs) { free(mangled); return NULL; }
    margs[0] = recv_arg;
    // Arc 10 (o): coerce each numeric argument to the callee's
    // declared LLVM parameter width, mirroring the plain user-call
    // arg loop (T4) — this path had NO coercion, so a checker-
    // admitted representable constant (`b.Set(K)`, K = 5, int8
    // param) arrived as a raw i64 and failed LLVM verification.
    // Param types come from the method's own signature; the shared
    // helper no-ops on matching/non-numeric kinds.
    LLVMTypeRef mfn_ty = LLVMGlobalGetValueType(fn);
    unsigned mfn_params = LLVMCountParamTypes(mfn_ty);
    LLVMTypeRef* mparam_tys = NULL;
    if (mfn_params > 0) {
        mparam_tys = malloc(sizeof(LLVMTypeRef) * mfn_params);
        if (mparam_tys) LLVMGetParamTypes(mfn_ty, mparam_tys);
    }
    // msig / msig_params are computed above, alongside margc.
    int ok = 1;
    size_t i = 1;
    ASTNode* a = call->args;
    for (; a; a = a->next, i++) {
        // Stop at the first trailing actual once the fixed params are
        // filled — everything from here is packed into one slice
        // below, not passed positionally. `a` is left pointing at
        // that first trailing node (or NULL if none were given),
        // exactly as the plain-call loop leaves its own `arg`.
        if (method_is_variadic && i >= mfixed_end) break;
        // margc counts the same list, so this is a bound on margs only.
        if (i >= margc) {
            break;
        }
        Type* param_type = (msig && i < msig_params)
                           ? msig->data.function.param_types[i] : NULL;

        // All five per-argument steps live in
        // codegen_emit_fixed_call_arg, shared with the plain-call and
        // interface-dispatch loops. This loop's width coercion targets
        // the REAL LLVM function type (mparam_tys) rather than the
        // lowered declared param type — see that helper's doc comment.
        if (!codegen_emit_fixed_call_arg(codegen, checker, a, param_type,
                (mparam_tys && i < mfn_params) ? mparam_tys[i] : NULL,
                &margs[i])) {
            ok = 0;
            break;
        }
    }
    free(mparam_tys);
    if (ok && method_is_variadic) {
        // `a` points at the first trailing actual, or NULL if none
        // were given (`a.AddAll()` — the empty-slice case the pack
        // helper already handles). Shared with the plain-call loop.
        ValueInfo* packed = codegen_emit_variadic_pack(
            codegen, checker, a, call->has_spread,
            msig->data.function.param_types[msig_params - 1], expr->pos);
        if (!packed) {
            ok = 0;
        } else {
            margs[msig_params - 1] = packed->llvm_value;
            value_info_free(packed);
        }
    }
    if (!ok) { free(margs); free(mangled); return NULL; }
    LLVMValueRef result = LLVMBuildCall2(codegen->builder,
        LLVMGlobalGetValueType(fn), fn, margs, (unsigned)margc, "");
    free(margs);
    free(mangled);
    return value_info_new(NULL, result, type_check_call_expr(checker, expr));
}

static ValueInfo* lower_error_method(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                     SelectorExprNode* msel, const Type* recv_type) {
    ValueInfo* rv = codegen_generate_expression(codegen, checker, msel->expr);
    if (!rv) return NULL;
    LLVMValueRef recv_val = rv->llvm_value;
    if (rv->is_lvalue) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, recv_type);
        if (rt) {
            recv_val = LLVMBuildLoad2(codegen->builder, rt, recv_val, "err.recv");
        }
    }
    value_info_free(rv);

    // recv_val is the loaded nullable {i1 has_value, i8* handle}.
    LLVMValueRef is_null = codegen_check_nullable_null(codegen, recv_val);
    LLVMValueRef handle  = LLVMBuildExtractValue(codegen->builder, recv_val, 1, "err.handle");
    // ADR 0001: error(nil).Error() PANICS (Go parity: method call
    // on a nil interface value). Replaces the former select()'d
    // empty-string guard — the probe matrix's one silent-wrong-value
    // cell. goo_error_message is now only ever called on the
    // non-null arm.
    codegen_emit_nil_check_cond(codegen, is_null, expr);
    LLVMValueRef msgfn = LLVMGetNamedFunction(codegen->module, "goo_error_message");
    if (!msgfn) {
        codegen_error(codegen, expr->pos, "goo_error_message not found in module");
        return NULL;
    }
    LLVMTypeRef msgfn_ty = LLVMGlobalGetValueType(msgfn);
    LLVMValueRef cargs[] = { handle };
    LLVMValueRef msg = LLVMBuildCall2(codegen->builder, msgfn_ty, msgfn, cargs, 1, "err.msg");
    return value_info_new(NULL, msg, type_checker_get_builtin(checker, TYPE_STRING));
}

static ValueInfo* lower_interface_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                              ASTNode* expr, CallExprNode* call,
                                              SelectorExprNode* msel, Type* recv_type) {
    ValueInfo* iv = codegen_generate_expression(codegen, checker, msel->expr);
    if (!iv) return NULL;
    LLVMValueRef iface_val = iv->llvm_value;
    // A selector/index receiver (h.sh, shapes[0]) is returned as an
    // lvalue — the field/element address. Load the {vtable, data}
    // value before dispatch (which ExtractValues it); an identifier
    // receiver is already a loaded rvalue.
    if (iv->is_lvalue) {
        LLVMTypeRef ity = codegen_type_to_llvm(codegen, recv_type);
        if (ity) {
            iface_val = LLVMBuildLoad2(codegen->builder, ity, iface_val,
                                       "ifc.recv");
        }
    }
    value_info_free(iv);

    // The interface method's own signature. Resolved here by name —
    // codegen_interface_dispatch repeats this lookup for the vtable
    // SLOT INDEX, but the argument shape has to be known before the
    // arguments are evaluated, and evaluation must stay on this side of
    // the call (see the ADR 0001 note below). A NULL isig means the
    // method does not exist on the interface: leave the arguments
    // uncoerced and let dispatch emit its own diagnostic rather than
    // duplicating the error here.
    Type* isig = NULL;
    for (InterfaceMethod* im = recv_type->data.interface.methods; im; im = im->next) {
        if (im->name && strcmp(im->name, msel->selector) == 0) {
            isig = im->type;
            break;
        }
    }
    // Interface method types carry NO receiver (the boxed data pointer
    // is prepended inside codegen_interface_dispatch), so params index
    // from 0 with no offset — unlike the concrete method loop, whose
    // receiver occupies param_types[0].
    size_t isig_params = (isig && isig->kind == TYPE_FUNCTION)
                         ? isig->data.function.param_count : 0;
    int iface_is_variadic = isig && isig->kind == TYPE_FUNCTION
                            && isig->data.function.is_variadic
                            && isig->data.function.param_types
                            && isig_params > 0;
    // Variadic: one arg per FIXED param plus exactly ONE packed slice,
    // never a 1:1 mapping with the actual argument count. Driving argc
    // off the SIGNATURE is what makes `ad.AddAll(1, 2, 3)` pass a single
    // []int rather than three i64s.
    size_t argc = 0;
    if (iface_is_variadic) {
        argc = isig_params;
    } else {
        for (ASTNode* a = call->args; a; a = a->next) argc++;
    }
    size_t ifixed_end = iface_is_variadic ? isig_params - 1 : (size_t)-1;
    LLVMValueRef* dargs = argc ? malloc(argc * sizeof(LLVMValueRef)) : NULL;
    if (argc && !dargs) return NULL;
    int iok = 1;
    size_t i = 0;
    ASTNode* a = call->args;
    for (; a; a = a->next, i++) {
        // Stop at the first trailing actual once the fixed params are
        // filled — everything from here packs into one slice below.
        // Leaves `a` pointing at that first trailing node (or NULL if
        // none were given), exactly as the other two loops do.
        if (iface_is_variadic && i >= ifixed_end) break;
        if (i >= argc) break;
        Type* param_type = (isig && i < isig_params)
                           ? isig->data.function.param_types[i] : NULL;
        // Shared with the plain-call and method-call loops. This loop
        // previously had NONE of these five steps — it was a bare 1:1
        // positional walk, so an lvalue argument arrived as a raw
        // element address, a concrete into an `...any`/interface
        // parameter arrived unboxed, and a `?T` parameter arrived
        // unwrapped, each failing module verification.
        if (!codegen_emit_fixed_call_arg(codegen, checker, a, param_type,
                param_type ? codegen_type_to_llvm(codegen, param_type) : NULL,
                &dargs[i])) {
            iok = 0;
            break;
        }
    }
    if (iok && iface_is_variadic) {
        // `a` points at the first trailing actual, or NULL if none were
        // given (`ad.AddAll()` — the empty-slice case the pack helper
        // already handles). Shared with the other two loops.
        ValueInfo* packed = codegen_emit_variadic_pack(
            codegen, checker, a, call->has_spread,
            isig->data.function.param_types[isig_params - 1], expr->pos);
        if (!packed) {
            iok = 0;
        } else {
            dargs[isig_params - 1] = packed->llvm_value;
            value_info_free(packed);
        }
    }
    if (!iok) { free(dargs); return NULL; }
    // ADR 0001 (T3 review): the nil-vtable check lives INSIDE
    // codegen_interface_dispatch, at its own vtable extraction —
    // not here — so it runs after the argument evaluation above,
    // matching Go's evaluate-args-then-panic order (see that
    // function's doc comment, interface_codegen.c).
    ValueInfo* r = codegen_interface_dispatch(codegen, checker, iface_val,
                                              recv_type, msel->selector, dargs, argc,
                                              expr);
    free(dargs);
    return r;
}

static bool lower_shim_type_method_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                        CallExprNode* call, SelectorExprNode* msel, Type* recv_type,
                                        ValueInfo** result) {
    // P4.7 (packages-B, B3): sync.Mutex / sync.WaitGroup methods have no
    // goo_pkg__sync__ symbol to resolve — sync has no Goo source body
    // (type_checker_is_shim_import), so the generic mangled-symbol lookup and
    // its P4.3 package-prefix retry below would both miss and this call
    // would misdiagnose through the embedding-promotion fallback as "no
    // such method". Intercept before any of that.
    {
        Package* sync_owner = type_receiver_owner_package(recv_type);
        // import_path, not ->name: a user package can have the name `sync` too
        // (mirrors the checker-side guard in expression_checker.c's
        // method-value rejection).
        if (sync_owner && sync_owner->import_path && strcmp(sync_owner->import_path, "sync") == 0) {
            *result = codegen_generate_sync_method_call(codegen, checker, expr, call, msel, recv_type);
            return true;
        }
        if (sync_owner && sync_owner->import_path &&
            strcmp(sync_owner->import_path, "testing") == 0) {
            *result = codegen_generate_testing_method_call(codegen, checker, expr, call, msel, recv_type);
            return true;
        }
    }

    // P4.6 (packages-C, C1): time.Time methods (UnixNano) have no
    // goo_pkg__time__ symbol either, for the same reason sync's don't —
    // "time" is a bespoke shim package (type_checker_is_shim_import), never
    // source-compiled. Intercept before the generic owner-routed path
    // for the same reason as the sync block just above.
    {
        Package* time_owner = type_receiver_owner_package(recv_type);
        if (time_owner && time_owner->import_path && strcmp(time_owner->import_path, "time") == 0) {
            *result = codegen_generate_time_method_call(codegen, checker, expr, call, msel, recv_type);
            return true;
        }
    }
    return false;
}

// Method call: `recv.method(args)` where recv is a (pointer-to-)struct
// value. Lowered to a direct call to the mangled function "T__method"
// with the receiver prepended as the first argument. Non-method
// selectors (unmatched packages) leave fn NULL and fall through to the
// generic path in lower_function_call.
bool codegen_lower_method_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                               CallExprNode* call, ValueInfo** result) {
    SelectorExprNode* msel = (SelectorExprNode*)call->function;
    Type* recv_type = type_check_expression(checker, msel->expr);

    // error.Error(): nil-guarded read of the boxed message (Phase 6 Task 3).
    // The error type is a tagged nullable handle, not a struct — it has no
    // method set, so it must be special-cased before the struct/interface
    // dispatch below (which would resolve "error__Error", find nothing, and
    // fall through to the generic call path's "Undefined identifier").
    if (type_is_error(recv_type) &&
        strcmp(msel->selector, "Error") == 0) {
        *result = lower_error_method(codegen, checker, expr, msel, recv_type);
        return true;
    }

    // Interface dispatch (P4-5): when the receiver is an interface value,
    // lower the call to a vtable dispatch instead of a direct mangled call.
    if (recv_type && recv_type->kind == TYPE_INTERFACE) {
        *result = lower_interface_method_call(codegen, checker, expr, call, msel, recv_type);
        return true;
    }

    // Function generics Tier B: if the receiver's static type is a type
    // parameter, resolve it through the active monomorphization subst env
    // so `T.M()` dispatches to the concrete `C__M` (not the never-emitted
    // `T__M`). Identity on the non-generic path (active_subst is NULL).
    recv_type = (Type*)codegen_resolve_type(codegen, recv_type);

    if (lower_shim_type_method_call(codegen, checker, expr, call, msel, recv_type, result)) {
        return true;
    }

    const char* tn = type_receiver_name(recv_type);
    char* mangled = tn ? type_method_mangled_name(tn, msel->selector) : NULL;

    // P4.3 (packages-B, review-fix CRITICAL): the emitted symbol is
    // decided by the receiver type's OWNER, never by whichever module
    // symbol happens to exist under the bare name. A package-owned
    // receiver (e.g. shapes.Point) resolves the goo_pkg__<path>__
    // prefixed symbol ONLY — the DEFINITION side always emits package
    // methods under that prefix (function_codegen.c), for intra- and
    // cross-package callers alike — while a main-owned receiver
    // (owner NULL) resolves the bare symbol ONLY. The pre-fix
    // bare-first-with-prefix-retry order let a same-named MAIN method
    // (`func (p *Point) Scale` on main's own Point) silently hijack
    // cross-package dispatch: pointer receivers ran the wrong body,
    // value receivers died in the LLVM verifier — see
    // pkg_method_hijack_probe. `mangled` itself stays the BARE "T__m"
    // string throughout — it doubles as the checker-Variable lookup
    // key further down (never prefixed; type_checker_lookup_method
    // applies the same owner-routing there). `method_owner_type`
    // tracks which type's owner applies to that lookup — recv_type
    // here, or the embedded owner below.
    Type* method_owner_type = recv_type;
    LLVMValueRef fn = NULL;
    if (mangled) {
        Package* owner_pkg = type_receiver_owner_package(recv_type);
        if (owner_pkg) {
            char* pkg_sym = codegen_pkg_mangled_symbol(owner_pkg->import_path, mangled);
            if (pkg_sym) {
                fn = LLVMGetNamedFunction(codegen->module, pkg_sym);
                free(pkg_sym);
            }
        } else {
            fn = LLVMGetNamedFunction(codegen->module, mangled);
        }
    }

    // Function generics Tier B: a bound method PROMOTED through an
    // embedded field (e.g. `Wrap` embeds `Base`, which declares
    // `Label`) has no direct `Wrap__Label` symbol — methods are only
    // ever emitted under their DECLARING type's mangled name. The
    // ordinary (non-generic) call path never hits this: the type
    // checker rewrites a promoted call's receiver expression to the
    // owning embedded field at type-check time (embed_wrap_base,
    // expression_checker.c's struct-selector path), so by codegen
    // recv_type is already the owner. A bounded T's method call is
    // checked differently — type_check_selector_expr's TYPE_PARAM
    // branch resolves directly against the interface bound with no AST
    // rewrite (expression_checker.c ~3628) — so after substitution the
    // receiver here is still the OUTER struct. Fall back to the same
    // embedding-resolve BFS the interface-thunk codegen already uses
    // (interface_codegen.c's build_thunk) to find the owning type, and
    // remember the hop path in `promo` so the receiver-address
    // construction in emit_method_receiver can walk it with GEPs (mirroring build_thunk's
    // own hop-walking loop) instead of the ordinary single-level
    // receiver logic.
    EmbedResult promo;
    memset(&promo, 0, sizeof(promo));
    if (!fn && recv_type && recv_type->kind == TYPE_STRUCT) {
        EmbedResult er = embedding_resolve(checker, recv_type, msel->selector);
        if (er.kind == EMBED_METHOD) {
            const char* otn = type_receiver_name(er.owner);
            char* omangled = otn ? type_method_mangled_name(otn, msel->selector) : NULL;
            // P4.3 (review-fix CRITICAL): same owner-routed symbol
            // choice as the direct (non-embedded) lookup above — a
            // method promoted from a package-owned embedded field
            // (e.g. `Wrap` embeds shapes.Point) resolves the prefixed
            // symbol ONLY, a main-owned one the bare symbol ONLY.
            LLVMValueRef ofn = NULL;
            if (omangled) {
                Package* oowner_pkg = type_receiver_owner_package(er.owner);
                if (oowner_pkg) {
                    char* opkg_sym = codegen_pkg_mangled_symbol(oowner_pkg->import_path, omangled);
                    if (opkg_sym) {
                        ofn = LLVMGetNamedFunction(codegen->module, opkg_sym);
                        free(opkg_sym);
                    }
                } else {
                    ofn = LLVMGetNamedFunction(codegen->module, omangled);
                }
            }
            if (ofn) {
                free(mangled);
                mangled = omangled;
                fn = ofn;
                promo = er;
                method_owner_type = er.owner;
            } else {
                free(omangled);
            }
        }
    }

    if (fn) {
        *result = lower_direct_method_call(codegen, checker, expr, call, msel, recv_type,
                                           method_owner_type, fn, mangled, promo);
        return true;
    }
    free(mangled);
    return false;
}
#endif
