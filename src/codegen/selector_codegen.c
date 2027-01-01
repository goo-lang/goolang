// Lowers a selector: a field, a method value or a member of a package.
#include "codegen.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "object_layout.h"   // GOO_RC_IMMORTAL / GOO_OBJ_HEADER_SIZE, for the headered slice backing
#include "shim_signatures.h"
#include "src/codegen/alloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/element_access.h"
#include "src/codegen/function_values.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/codegen/fixed_values.h"

// P3.6 (method values): `f := c.get` in non-call position. The checker has
// already stamped `expr->node_type` with the receiver-STRIPPED signature
// (type_check_selector_expr's value-position arm, expression_checker.c) —
// this builds the runtime VALUE for it: `{ bound_thunk, env }`, the same
// universal fat-pointer shape every func value uses (type_mapping.c's
// codegen_get_funcval_pair_type). `env` is a fresh goo_alloc'd heap cell
// holding the bound receiver, typed EXACTLY as the method's own receiver
// parameter — a struct COPY for a value receiver (later mutation of the
// source invisible through the bound value, Go copy semantics) or the
// pointer itself for a pointer receiver (mutation visible, aliased state).
//
// The four receiver-binding cases below mirror call_codegen.c's method-CALL
// receiver branch (~codegen_generate_call_expr's method fast path) exactly,
// so a bound method value observes the identical auto-&/auto-deref rules a
// direct call would; embedding-promoted methods are covered for free since
// the checker already rewrites a promoted selector's AST to name the owning
// type directly (embed_wrap_base) before codegen ever sees it — no
// promotion-hop walking is needed here (unlike call_codegen.c's `promo`,
// which exists only for the function-generics Tier B bounded-T fallback,
// irrelevant to this ordinary struct-method path).
static ValueInfo* codegen_generate_method_value(CodeGenerator* codegen, TypeChecker* checker,
                                                 ASTNode* expr, SelectorExprNode* selector,
                                                 Type* recv_static_type, Variable* method_var,
                                                 const char* mangled_name) {
    LLVMValueRef named_fn = LLVMGetNamedFunction(codegen->module, mangled_name);
    if (!named_fn) {
        codegen_error(codegen, expr->pos,
                      "internal: method '%s' not found in module", selector->selector);
        return NULL;
    }

    Type* method_fn_type = method_var->type;   // receiver spliced as params[0]
    if (method_fn_type->kind != TYPE_FUNCTION || method_fn_type->data.function.param_count == 0) {
        codegen_error(codegen, expr->pos,
                      "internal: method value missing resolved signature for '%s'",
                      selector->selector);
        return NULL;
    }

    // Do NOT assume expr->node_type is receiver-stripped. The checker strips
    // only in VALUE position (expression_checker.c's method arm); in CALL
    // position it records the method type verbatim, receiver included. A
    // `go c.m()` puts the selector in call position and then asks THIS
    // function for a bound method value, so the two disagreed and the thunk
    // handed the method one argument too many:
    //
    //   Incorrect number of arguments passed to called function!
    //     call void @Counter__bumpAndSend(ptr %bound_recv, ptr %1)
    //
    // Detect it by parameter count rather than by trusting a checker flag: a
    // stripped signature always has exactly one fewer parameter than the
    // method it came from, so equality means the receiver is still there.
    // Cache the result on the node — that is precisely the ownership the
    // checker's value-position path uses, and node_type is never freed
    // (ast.c's ast_node_free says so), so this adds no new leak class. It
    // also keeps a repeated lowering of the same node from re-allocating.
    Type* stripped_fn_type = expr->node_type;
    if (!stripped_fn_type || stripped_fn_type->kind != TYPE_FUNCTION ||
        stripped_fn_type->data.function.param_count ==
            method_fn_type->data.function.param_count) {
        stripped_fn_type = type_strip_receiver(method_fn_type);
        if (!stripped_fn_type) {
            codegen_error(codegen, expr->pos,
                          "internal: cannot strip receiver for method '%s'",
                          selector->selector);
            return NULL;
        }
        expr->node_type = stripped_fn_type;
    }

    Type* recv_param_type = method_fn_type->data.function.param_types[0];
    int ptr_recv = recv_param_type->kind == TYPE_POINTER;
    int recv_is_ptr_value = recv_static_type && recv_static_type->kind == TYPE_POINTER;

    LLVMValueRef thunk = codegen_get_method_bound_thunk(codegen, stripped_fn_type, method_fn_type,
                                                         named_fn, mangled_name);
    if (!thunk) {
        codegen_error(codegen, expr->pos,
                      "internal: failed to build bound thunk for method '%s'", selector->selector);
        return NULL;
    }

    LLVMTypeRef recv_llvm = codegen_type_to_llvm(codegen, recv_param_type);
    if (!recv_llvm) {
        codegen_error(codegen, expr->pos,
                      "cannot lower receiver type for method '%s'", selector->selector);
        return NULL;
    }

    // recv_val: a value of LLVM type recv_llvm — the exact bytes snapshotted
    // into the env cell below. Which of the four cases applies is decided by
    // (declared receiver kind) x (this call site's static receiver type),
    // same 2x2 the method-CALL path decides on (call_codegen.c).
    LLVMValueRef recv_val;
    if (ptr_recv && !recv_is_ptr_value) {
        // Auto-address-of: `c.ptrMethod`, c an addressable value. Binding a
        // pointer-receiver method demands the same addressability a direct
        // call would (P2.1 method-set rules) — reject cleanly otherwise,
        // matching call_codegen.c's "non-addressable value" diagnostic.
        ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, selector->expr);
        if (!addr || !addr->is_lvalue) {
            codegen_error(codegen, expr->pos,
                "cannot bind pointer-receiver method '%s' on non-addressable value",
                selector->selector);
            return NULL;
        }
        recv_val = addr->llvm_value;
    } else if (!ptr_recv && recv_is_ptr_value) {
        // Auto-deref: `p.valMethod`, p is *T — snapshot *p AT BIND TIME (a
        // later mutation of *p must not be visible through the bound value).
        ValueInfo* pv = codegen_generate_expression(codegen, checker, selector->expr);
        if (!pv) return NULL;
        LLVMValueRef ptr = pv->llvm_value;
        if (pv->is_lvalue && pv->goo_type) {
            LLVMTypeRef pt = codegen_type_to_llvm(codegen, pv->goo_type);
            if (pt) ptr = LLVMBuildLoad2(codegen->builder, pt, ptr, "mval_ptr_load");
        }
        value_info_free(pv);
        recv_val = LLVMBuildLoad2(codegen->builder, recv_llvm, ptr, "mval_recv_deref");
    } else {
        // Pointer receiver on an already-pointer value (bind the pointer
        // itself), or value receiver on a value (snapshot it). Either way:
        // generate the receiver expression and load through any lvalue
        // ADDRESS a chained selector/index receiver returns (an identifier
        // receiver is already auto-loaded to a value by
        // codegen_generate_identifier and needs no extra load) — mirrors
        // call_codegen.c's matching branch and its is_lvalue-load comment.
        ValueInfo* rv = codegen_generate_expression(codegen, checker, selector->expr);
        if (!rv) return NULL;
        recv_val = rv->llvm_value;
        if (rv->is_lvalue && rv->goo_type) {
            LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
            if (rt) recv_val = LLVMBuildLoad2(codegen->builder, rt, recv_val, "mval_recv_load");
        }
        value_info_free(rv);
    }

    // Snapshot into a fresh heap cell (goo_alloc — same allocator closures'
    // env construction uses, function_codegen.c's codegen_generate_func_lit)
    // sized to the receiver's own LLVM type: sizeof(T) for a value receiver
    // (the whole struct is copied in), sizeof(ptr) for a pointer receiver
    // (just the pointer). ALLOC_KIND_DEFAULT + a NULL alloc_site is the same
    // unconditional-heap choice every other env/box allocation in this
    // codebase makes; arena-eligibility for closure/method-value envs is out
    // of this task's scope.
    LLVMValueRef cell_size = LLVMSizeOf(recv_llvm);
    LLVMValueRef env_cell = codegen_emit_alloc(codegen, cell_size, ALLOC_KIND_DEFAULT, NULL);
    if (!env_cell) {
        codegen_error(codegen, expr->pos,
                      "internal: failed to allocate receiver cell for method '%s'",
                      selector->selector);
        return NULL;
    }
    LLVMBuildStore(codegen->builder, recv_val, env_cell);

    LLVMTypeRef pair_ty = codegen_get_funcval_pair_type(codegen);
    LLVMValueRef pair = LLVMConstNull(pair_ty);
    pair = LLVMBuildInsertValue(codegen->builder, pair, thunk, 0, "mval_thunk");
    pair = LLVMBuildInsertValue(codegen->builder, pair, env_cell, 1, "mval_env");
    return value_info_new(NULL, pair, stripped_fn_type);
}
#if LLVM_AVAILABLE

// Reads the storage of `pkg.Name`, as codegen_generate_identifier reads a variable of the
// package in hand.
static ValueInfo* load_package_variable(CodeGenerator* codegen, const SelectorExprNode* selector,
                                        ValueInfo* storage) {
    if (codegen->in_package_constant) {
        codegen_error(codegen, selector->base.pos,
                      "Cannot read variable '%s' in a constant expression", selector->selector);
        value_info_free(storage);
        return NULL;
    }
    LLVMTypeRef type = codegen_type_to_llvm(codegen, storage->goo_type);
    storage->llvm_value = LLVMBuildLoad2(codegen->builder, type, storage->llvm_value, selector->selector);
    storage->is_lvalue = 0;
    return storage;
}
#endif

ValueInfo* codegen_generate_selector_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_SELECTOR_EXPR) return NULL;

    SelectorExprNode* selector = (SelectorExprNode*)expr;

    // Package value-members (math.Pi, later os.Args): the base is a bare
    // package identifier, which has no value to generate — intercept
    // before the general base-expression path.
    if (selector->package_path) {
        const char* dispatch_pkg = selector->package_path;
        // Arc 12 (p) rider: the GENERAL exports-backed leg runs FIRST. No code
        // is generated for a genuine shim package, so its exports have no emitted
        // value, and the intercepts behave as before.
        ValueInfo* variable = codegen_package_variable(checker, expr);
        if (variable) {
            return load_package_variable(codegen, selector, variable);
        }
        const Variable* exported = goo_lookup_pkg_const(checker, expr);
        if (exported && exported->emitted_value) {
            return value_info_new(NULL, exported->emitted_value, exported->type);
        }
        double math_value = 0.0;
        if (strcmp(dispatch_pkg, "math") == 0 &&
            goo_math_const(selector->selector, &math_value)) {
            LLVMValueRef pi = LLVMConstReal(LLVMDoubleTypeInContext(codegen->context),
                                            math_value);
            return value_info_new(NULL, pi,
                                  type_checker_get_builtin(checker, TYPE_FLOAT64));
        }
        if (strcmp(dispatch_pkg, "os") == 0 && strcmp(selector->selector, "Args") == 0) {
            // os.Args ([]string): the slice header is >16 bytes (SysV MEMORY
            // class, m12/ABI rule), so it can't cross the codegen<->C
            // boundary by value — mirrors strings.Split's goo_slice_t* out
            // pattern (call_codegen.c): spill an entry-block alloca, call
            // goo_os_args(&out), then load the populated header.
            Type* args_type = expr->node_type;
            if (!args_type || args_type->kind != TYPE_SLICE) {
                codegen_error(codegen, expr->pos, "os.Args: expected []string result");
                return NULL;
            }
            LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_os_args");
            if (!fn) {
                codegen_error(codegen, expr->pos, "goo_os_args not found in module");
                return NULL;
            }
            LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, args_type);
            LLVMValueRef out = codegen_create_entry_alloca(codegen, slice_llvm, "os_args_out");
            LLVMValueRef call_args[] = { out };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, call_args, 1, "");
            LLVMValueRef slice_val = LLVMBuildLoad2(codegen->builder, slice_llvm, out, "os_args_slice");
            return value_info_new(NULL, slice_val, args_type);
        }
        // os.Stdout / os.Stderr (*os.File): a reference to a RUNTIME-owned
        // global, not a fresh object.
        //
        // So `os.Stdout == os.Stdout` is true.
        if (strcmp(dispatch_pkg, "os") == 0 &&
            (strcmp(selector->selector, "Stdout") == 0 ||
             strcmp(selector->selector, "Stderr") == 0)) {
            const char* sym = (strcmp(selector->selector, "Stdout") == 0)
                                  ? "goo_os_stdout" : "goo_os_stderr";
            return value_info_new(NULL, fixed_value_address(codegen, sym), expr->node_type);
        }
        const char* fixed_error = shim_error_value_symbol(dispatch_pkg, selector->selector);
        if (fixed_error) {
            return codegen_fixed_error_value(codegen, fixed_error, expr->node_type);
        }
        // P4.6 (packages-C, C1): time.{Nanosecond,Microsecond,Millisecond,
        // Second} — Duration-typed constants, same math.Pi-style intercept
        // (a shim package has no Goo source, so its exports have no emitted
        // value). Unlike math.Pi,
        // reuse expr->node_type instead of re-deriving a builtin type: the
        // checker's generic package-export lookup (expression_checker.c)
        // already stamped the real Duration Type here (goo.c's
        // seed_time_package_exports); re-deriving a fresh builtin int64
        // instead would work too (same kind/width) but discards that Type's
        // name and owner_package for no benefit.
        if (strcmp(dispatch_pkg, "time") == 0) {
            int64_t nanos = 0;
            int matched = 1;
            if (strcmp(selector->selector, "Nanosecond") == 0) nanos = 1LL;
            else if (strcmp(selector->selector, "Microsecond") == 0) nanos = 1000LL;
            else if (strcmp(selector->selector, "Millisecond") == 0) nanos = 1000000LL;
            else if (strcmp(selector->selector, "Second") == 0) nanos = 1000000000LL;
            else matched = 0;
            if (matched) {
                Type* duration_type = expr->node_type;
                if (!duration_type) {
                    codegen_error(codegen, expr->pos,
                                  "internal: time.%s missing resolved Duration type",
                                  selector->selector);
                    return NULL;
                }
                LLVMValueRef v = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                              (unsigned long long)nanos, 1);
                return value_info_new(NULL, v, duration_type);
            }
        }
    }

    // P3.6 (method values): decide field-vs-method BEFORE generating any
    // code for the base expression — a method receiver's codegen shape
    // depends on the method's declared receiver kind (see
    // codegen_generate_method_value's four-way branch above), which is a
    // DIFFERENT shape than the base_val generated below for field access.
    // Deciding first (and diverting to the method path without ever
    // touching base_val) keeps the base expression evaluated EXACTLY ONCE
    // either way — generating it here first and re-deriving a receiver
    // address/value again inside the method arm would double-evaluate any
    // receiver expression with a side effect (e.g. a call in the chain).
    // type_check_expression on an already-checked node is a pure type-cache
    // read, not a re-emission — the same pattern the method-CALL fast path
    // uses to get the receiver's type (call_codegen.c's
    // codegen_generate_call_expr, ~"Type* recv_type =
    // type_check_expression(checker, msel->expr);").
    Type* recv_static_type = type_check_expression(checker, selector->expr);
    if (!recv_static_type) {
        codegen_error(codegen, expr->pos, "Failed to resolve selector base type");
        return NULL;
    }
    Type* lookup_type = recv_static_type;
    if (lookup_type->kind == TYPE_POINTER && lookup_type->data.pointer.pointee_type &&
        lookup_type->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        lookup_type = lookup_type->data.pointer.pointee_type;
    }
    int try_method = 0;
    if (lookup_type->kind == TYPE_STRUCT) {
        int is_field = 0;
        for (size_t i = 0; i < lookup_type->data.struct_type.field_count; i++) {
            if (strcmp(lookup_type->data.struct_type.fields[i].name, selector->selector) == 0) {
                is_field = 1;
                break;
            }
        }
        try_method = !is_field;
    } else if (lookup_type->name && lookup_type->kind != TYPE_PACKAGE &&
               lookup_type->kind != TYPE_INTERFACE && !type_is_error(lookup_type)) {
        // Named non-struct receiver (`type MyInt int` — named_int_method_
        // probe territory): no fields exist to shadow the name, so any
        // selector the checker accepted on it IS a method — mirror the
        // checker's named non-struct arm (type_check_selector_expr). The
        // three excludes are shapes whose ->name would false-positive a
        // mangled lookup while their selectors resolve through entirely
        // different mechanisms: package members via the math.Pi/os.Args
        // intercepts above and call_codegen.c's package arms, interface
        // methods via vtable dispatch (no bound-thunk mechanism in v1), and
        // the error handle's `.Error` via its checker special-case (typed
        // string, never a method value).
        try_method = 1;
    }
    if (try_method) {
        const char* tn = type_receiver_name(lookup_type);
        char* mangled = tn ? type_method_mangled_name(tn, selector->selector) : NULL;
        // P4.3: lookup_type may be a package-owned receiver type — its
        // method Variable only lives in that package's exports scope (see
        // type_checker_lookup_method's doc comment).
        Variable* mvar = mangled
            ? type_checker_lookup_method(checker, lookup_type, selector->selector, mangled)
            : NULL;
        if (mvar && mvar->type && mvar->type->kind == TYPE_FUNCTION) {
            // P4.3: package-owned receiver methods are DEFINED under a
            // goo_pkg__<path>__ prefixed symbol (function_codegen.c). Pass
            // that prefixed name — not the bare one — into
            // codegen_generate_method_value: it both looks up the
            // DEFINITION under this name (LLVMGetNamedFunction) and derives
            // the bound thunk's own cache key from it
            // (codegen_get_method_bound_thunk's "<mangled_name>.
            // __bound_thunk"). Using the bare name here would let a
            // same-named main-package method's thunk collide with this
            // one under an identical bare cache key.
            char* emit_name = mangled;
            char* pkg_emit_name = NULL;
            Package* owner_pkg = type_receiver_owner_package(lookup_type);
            if (owner_pkg) {
                pkg_emit_name = codegen_pkg_mangled_symbol(owner_pkg->import_path, mangled);
                if (!pkg_emit_name) {
                    // Review-fix (CRITICAL hardening): never degrade a
                    // package-owned bind to the bare name — a same-named
                    // main method would hijack it. Fail cleanly instead.
                    codegen_error(codegen, expr->pos,
                                  "internal: cannot mangle package method symbol for '%s'",
                                  selector->selector);
                    free(mangled);
                    return NULL;
                }
                emit_name = pkg_emit_name;
            }
            ValueInfo* mv = codegen_generate_method_value(codegen, checker, expr, selector,
                                                           recv_static_type, mvar, emit_name);
            free(pkg_emit_name);
            free(mangled);
            return mv;
        }
        free(mangled);
        // Not a resolvable method: fall through to the existing code below,
        // which re-derives the base type via base_val and reports its own
        // "Field not found"/"Selector can only be applied to struct types"
        // diagnostics unchanged (an embedded/promoted name was already
        // rewritten into a direct member access by the checker's
        // embed_wrap_base before codegen ever saw this AST, so it never
        // reaches here).
    }

    // Generate code for the base expression. A struct stays in place, because
    // a copy of it also copies each array that it contains.
    ValueInfo* base_val = codegen_generate_operand_in_place(codegen, checker, selector->expr);
    if (!base_val) {
        codegen_error(codegen, expr->pos, "Failed to generate base expression for selector");
        return NULL;
    }

    // Get the type of the base expression
    Type* base_type = base_val->goo_type;
    
    // Handle pointer to struct: resolve to the struct's address, then GEP.
    // Two shapes arrive here:
    //   - lvalue: llvm_value is the address of the POINTER SLOT (a chained
    //     selector like o.P, or any pointer field) — load the pointer out
    //     of the slot; the loaded value is the struct's address.
    //   - rvalue: llvm_value IS the pointer (an auto-loaded identifier like
    //     p) — it is already the struct's address; no load.
    // Either way the result is the struct's address, so mark it lvalue and
    // let the GEP fork below index the real struct storage directly. (The
    // old code had this inverted — it skipped the load for lvalues, GEPing
    // into the pointer slot itself and reading garbage, and for rvalues
    // loaded the whole struct and spilled it to a temp copy.)
    if (base_type->kind == TYPE_POINTER && base_type->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        if (base_val->is_lvalue) {
            base_val->llvm_value = LLVMBuildLoad2(codegen->builder,
                                                  LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                                                  base_val->llvm_value, "struct_ptr");
        }
        // ADR 0001: nil-check the struct pointer before it is used as a GEP
        // base. This is also the check for a nil RECEIVER whose method
        // touches a field — the method body's own field selector reaches
        // here, so the panic fires at the field access, matching Go (a
        // nil-receiver method that never touches a field never reaches this
        // arm at all, since it never selects a field — nil_receiver_method_
        // no_field probe case).
        codegen_emit_nil_check(codegen, base_val->llvm_value, expr);
        base_type = base_type->data.pointer.pointee_type;
        base_val->is_lvalue = 1;
    }
    
    if (base_type->kind != TYPE_STRUCT) {
        codegen_error(codegen, expr->pos, "Selector can only be applied to struct types");
        value_info_free(base_val);
        return NULL;
    }
    
    // Find the field in the struct
    int field_index = -1;
    StructField* field = NULL;
    for (size_t i = 0; i < base_type->data.struct_type.field_count; i++) {
        if (strcmp(base_type->data.struct_type.fields[i].name, selector->selector) == 0) {
            field_index = (int)i;
            field = &base_type->data.struct_type.fields[i];
            break;
        }
    }
    
    if (field_index == -1) {
        codegen_error(codegen, expr->pos, "Field '%s' not found in struct", selector->selector);
        value_info_free(base_val);
        return NULL;
    }
    
    // Generate GEP instruction to get pointer to field
    LLVMValueRef indices[] = {
        LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0),  // Deref struct pointer
        LLVMConstInt(LLVMInt32TypeInContext(codegen->context), field_index, 0)  // Field index
    };
    
    LLVMValueRef field_ptr;
    if (base_val->is_lvalue) {
        // Base is already a pointer to the struct
        field_ptr = LLVMBuildGEP2(codegen->builder, 
                                 codegen_type_to_llvm(codegen, base_type),
                                 base_val->llvm_value, indices, 2, selector->selector);
    } else {
        // Base is a struct value, need to create alloca first
        LLVMValueRef struct_alloca = codegen_create_entry_alloca(codegen, 
                                                          codegen_type_to_llvm(codegen, base_type), 
                                                          "struct_tmp");
        LLVMBuildStore(codegen->builder, base_val->llvm_value, struct_alloca);
        field_ptr = LLVMBuildGEP2(codegen->builder, 
                                 codegen_type_to_llvm(codegen, base_type),
                                 struct_alloca, indices, 2, selector->selector);
    }
    
    // Create value info for the field
    ValueInfo* field_val = value_info_new(selector->selector, field_ptr, field->type);
    field_val->is_lvalue = 1;  // Field access returns an lvalue
    
    value_info_free(base_val);
    return field_val;
#endif
}
