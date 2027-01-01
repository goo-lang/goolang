// Chooses the lowering of each fmt call (codegen_lower_fmt_call). Lowers the functions
// that print without a format: fmt.Print, fmt.Println and the builtins print and println.
// Also lowers fmt.Fprint, fmt.Fprintln and fmt.Fprintf.
#include "codegen.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "xalloc.h"
#include <stdlib.h>
#include <string.h>
#include "src/codegen/call_codegen_internal.h"

#if LLVM_AVAILABLE

static ValueInfo* lower_fmt_fprint(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                   const SelectorExprNode* sel) {
    CallExprNode* fcall = (CallExprNode*)expr;
    ASTNode* writer = fcall->args;
    if (!writer) {
        codegen_error(codegen, expr->pos,
                      "fmt.%s: missing writer argument", sel->selector);
        return NULL;
    }

    // A shallow copy whose arg list SKIPS the writer, handed to the
    // existing lowering. Those functions read call->args and
    // expr->pos and never inspect call->function, which is the same
    // property that lets t.Errorf reuse Sprintf. Fprintf's format
    // is args[1] here, so it becomes args[0] of the copy — exactly
    // what Sprintf's literal-format check expects.
    CallExprNode tail = *fcall;
    tail.args = writer->next;
    ASTNode* tail_expr = (ASTNode*)&tail;

    ValueInfo* msg =
        (strcmp(sel->selector, "Fprintf") == 0)
            ? codegen_generate_sprintf_call(codegen, checker, tail_expr)
        : (strcmp(sel->selector, "Fprintln") == 0)
            ? codegen_generate_fmt_sprintln_call(codegen, checker, tail_expr)
            : codegen_generate_fmt_sprint_call(codegen, checker, tail_expr);
    if (!msg) return NULL;

    // Lower to `w.Write([]byte(<formatted>))`.
    //
    // This is the whole reason the C shim never learns to dispatch
    // a Goo method: the formatting stays in the existing Sprint
    // lowering above, and the WRITE becomes an ordinary interface
    // dispatch on the Goo side, where codegen_interface_dispatch
    // already works. The writer used to be a compile-time constant
    // file descriptor; now any io.Writer is accepted and the
    // implementation is whatever the value holds.
    ValueInfo* wv = codegen_generate_expression(codegen, checker, writer);
    if (!wv) { value_info_free(msg); return NULL; }
    LLVMValueRef wval = wv->llvm_value;
    Type* wtype = wv->goo_type;
    if (wv->is_lvalue && wtype) {
        LLVMTypeRef wl = codegen_type_to_llvm(codegen, wtype);
        if (wl) wval = LLVMBuildLoad2(codegen->builder, wl, wval, "fp.w");
    }

    // The formatted message is a Goo string {ptr, len}; Write wants
    // a []byte {ptr, len, cap}. Same bytes, one field wider — build
    // the slice header directly instead of routing through a
    // string-to-[]byte conversion that would copy.
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef sptr = LLVMBuildExtractValue(codegen->builder, msg->llvm_value, 0, "fp.ptr");
    LLVMValueRef slen = LLVMBuildExtractValue(codegen->builder, msg->llvm_value, 1, "fp.len");
    Type* byte_t = type_checker_get_builtin(checker, TYPE_UINT8);
    Type* bytes_t = type_slice(byte_t);
    LLVMTypeRef bytes_llvm = codegen_type_to_llvm(codegen, bytes_t);
    LLVMValueRef buf = LLVMGetUndef(bytes_llvm);
    buf = LLVMBuildInsertValue(codegen->builder, buf, sptr, 0, "fp.b.ptr");
    buf = LLVMBuildInsertValue(codegen->builder, buf,
                               LLVMBuildZExtOrBitCast(codegen->builder, slen, i64t, "fp.b.len"),
                               1, "fp.b.len2");
    buf = LLVMBuildInsertValue(codegen->builder, buf,
                               LLVMBuildZExtOrBitCast(codegen->builder, slen, i64t, "fp.b.cap"),
                               2, "fp.b.cap2");

    ValueInfo* wres = NULL;
    if (wtype && wtype->kind == TYPE_INTERFACE) {
        LLVMValueRef dargs[] = { buf };
        wres = codegen_interface_dispatch(codegen, checker, wval, wtype,
                                          "Write", dargs, 1, expr);
    } else {
        // A CONCRETE writer — os.Stdout is *os.File, and a program
        // may pass its own type directly. Call its Write, resolved
        // exactly like any other method symbol.
        //
        // Boxing into io.Writer first would be tidier in principle,
        // but it would make `fmt.Fprintln(os.Stdout, ...)` require
        // an `import "io"` to have happened somewhere — Go asks for
        // no such thing, and the checker's writer test is
        // structural for the same reason.
        const Type* wbase = (wtype && wtype->kind == TYPE_POINTER)
                          ? wtype->data.pointer.pointee_type : wtype;
        const char* wtn = wbase ? type_receiver_name(wbase) : NULL;
        char* wmangled = wtn ? type_method_mangled_name(wtn, "Write") : NULL;
        LLVMValueRef wfn = NULL;
        if (wmangled) {
            Package* wowner = type_receiver_owner_package(wbase);
            if (wowner) {
                char* wsym = codegen_pkg_mangled_symbol(wowner->import_path, wmangled);
                if (wsym) { wfn = LLVMGetNamedFunction(codegen->module, wsym); free(wsym); }
            } else {
                wfn = LLVMGetNamedFunction(codegen->module, wmangled);
            }
            free(wmangled);
        }
        if (!wfn) {
            codegen_error(codegen, expr->pos,
                          "fmt.%s: cannot resolve the writer's Write method",
                          sel->selector);
            value_info_free(wv); value_info_free(msg); return NULL;
        }
        // Value receiver declared but a pointer in hand (or the
        // reverse) is already settled by the checker; pass what we
        // have, which for *os.File is the runtime global's address.
        LLVMValueRef cargs[] = { wval, buf };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(wfn), wfn,
                       cargs, 2, "");
        wres = value_info_new(NULL, NULL,
                              type_checker_get_builtin(checker, TYPE_VOID));
    }
    value_info_free(wv);
    value_info_free(msg);
    if (!wres) return NULL;
    value_info_free(wres);   // Go's Fprint* result is discarded here
    return value_info_new(NULL, NULL,
                          type_checker_get_builtin(checker, TYPE_VOID));
}

bool codegen_lower_fmt_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                            const SelectorExprNode* sel, const char* dispatch_pkg,
                            ValueInfo** result) {
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Println") == 0) {
        // fmt.Println(arg) ≡ println(arg) for now (single-arg subset).
        *result = codegen_generate_println_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Print") == 0) {
        *result = codegen_generate_fmt_print_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Printf") == 0) {
        *result = codegen_generate_printf_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Sprintf") == 0) {
        *result = codegen_generate_sprintf_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Sprint") == 0) {
        *result = codegen_generate_fmt_sprint_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Sprintln") == 0) {
        *result = codegen_generate_fmt_sprintln_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Errorf") == 0) {
        *result = codegen_generate_errorf_call(codegen, checker, expr);
        return true;
    }
    // The Fprint family. Each one is its unprefixed sibling plus a
    // destination, so the formatting is REUSED rather than reimplemented
    // — the same move t.Errorf makes with Sprintf's lowering.
    if (strcmp(dispatch_pkg, "fmt") == 0 &&
        (strcmp(sel->selector, "Fprint") == 0 ||
         strcmp(sel->selector, "Fprintln") == 0 ||
         strcmp(sel->selector, "Fprintf") == 0)) {
        *result = lower_fmt_fprint(codegen, checker, expr, sel);
        return true;
    }
    return false;
}

// What the steps of codegen_emit_fmt_value read and do not change: the code
// generator, the checker, the position of the call, the depth of the value that
// is printed now and goo_print.
typedef struct {
    CodeGenerator* codegen;
    TypeChecker* checker;
    Position pos;
    int depth;
    LLVMValueRef print_func;
} FmtPrint;

// Calls the print function `fn` of the runtime with its one argument.
static void fmt_print_call(CodeGenerator* codegen, LLVMValueRef fn, LLVMValueRef arg) {
    LLVMValueRef args[] = { arg };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 1, "");
}

static void fmt_print_lit(const FmtPrint* p, const char* text, const char* name) {
    LLVMValueRef lit = LLVMBuildGlobalStringPtr(p->codegen->builder, text, name);
    fmt_print_call(p->codegen, p->print_func, lit);
}

// error (Phase 6 Task 4): tagged nullable, not one of fmt's primitive kinds, so
// it must be special-cased before the tests of the kind (it would otherwise fall
// into the "unsupported argument type" error). Print "<nil>" when null, else the
// boxed message — same nil-guard/extract/goo_error_message shape as .Error().
static int fmt_print_error(const FmtPrint* p, LLVMValueRef val) {
    CodeGenerator* codegen = p->codegen;
    LLVMValueRef to_print = codegen_error_display_string(codegen, val, p->pos);
    if (!to_print) {
        return 0;
    }

    LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
    if (!str_fn) {
        codegen_error(codegen, p->pos, "goo_print_string not found in module");
        return 0;
    }
    fmt_print_call(codegen, str_fn, to_print);
    return 1;
}

// Pass the whole goo_string struct to the length-aware printer. Extracting just
// the data ptr and calling goo_print (strlen) is wrong for a substring (F5): a
// shared-buffer slice like "hello"[1:3] has no '\0' after "el", so strlen would
// read past the logical length. goo_print_string honours the length field.
static int fmt_print_text(const FmtPrint* p, LLVMValueRef val) {
    CodeGenerator* codegen = p->codegen;
    LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
    if (!str_fn) {
        codegen_error(codegen, p->pos, "goo_print_string not found in module");
        return 0;
    }
    fmt_print_call(codegen, str_fn, val);
    return 1;
}

static void fmt_print_float(CodeGenerator* codegen, LLVMValueRef val, TypeKind kind) {
    LLVMValueRef float_fn = LLVMGetNamedFunction(codegen->module, "goo_print_float");
    LLVMValueRef widened = (kind == TYPE_FLOAT32)
        ? LLVMBuildFPExt(codegen->builder, val,
                         LLVMDoubleTypeInContext(codegen->context), "fpext")
        : val;
    LLVMValueRef args[] = { widened, fmt_float_bits(codegen, kind) };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(float_fn),
                  float_fn, args, 2, "");
}

// True when `kind` is a number or a bool. Then the value is printed.
static bool check_fmt_print_scalar(CodeGenerator* codegen, LLVMValueRef val, TypeKind kind) {
    if (kind == TYPE_INT8 || kind == TYPE_INT16 || kind == TYPE_INT32 || kind == TYPE_INT64) {
        LLVMValueRef int_fn = LLVMGetNamedFunction(codegen->module, "goo_print_int");
        LLVMValueRef widened = LLVMBuildSExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "sext");
        fmt_print_call(codegen, int_fn, widened);
        return true;
    }
    if (kind == TYPE_UINT8 || kind == TYPE_UINT16 || kind == TYPE_UINT32 || kind == TYPE_UINT64) {
        // Unsigned: zero-extend (not sign-extend) to u64 and use the unsigned
        // printer so large values print correctly (uint64 above INT64_MAX
        // would show negative through goo_print_int).
        LLVMValueRef uint_fn = LLVMGetNamedFunction(codegen->module, "goo_print_uint");
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "zext");
        fmt_print_call(codegen, uint_fn, widened);
        return true;
    }
    if (kind == TYPE_BOOL) {
        LLVMValueRef bool_fn = LLVMGetNamedFunction(codegen->module, "goo_print_bool");
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt32TypeInContext(codegen->context), "zext");
        fmt_print_call(codegen, bool_fn, widened);
        return true;
    }
    if (kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64) {
        fmt_print_float(codegen, val, kind);
        return true;
    }
    return false;
}

// Print an interface value by its dynamic type: {vtable,data} ->
// goo_iface_format (runtime helper: nil vtable -> "<nil>", else
// vtable[0]=desc, desc.fmt_fn(data)) -> goo_print_string.
static int fmt_print_interface(const FmtPrint* p, LLVMValueRef val) {
    CodeGenerator* codegen = p->codegen;
    // `val` is {ptr vtable, ptr data}.
    LLVMValueRef vtab = LLVMBuildExtractValue(codegen->builder, val, 0, "ifvt");
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, val, 1, "ifdata");

    LLVMValueRef fmtcall = LLVMGetNamedFunction(codegen->module, "goo_iface_format");
    if (!fmtcall) {
        codegen_error(codegen, p->pos, "goo_iface_format not found");
        return 0;
    }
    LLVMValueRef fargs[] = { vtab, data };
    LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fmtcall),
                                    fmtcall, fargs, 2, "ifstr");

    LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
    if (!str_fn) {
        codegen_error(codegen, p->pos, "goo_print_string not found in module");
        return 0;
    }
    fmt_print_call(codegen, str_fn, s);
    return 1;
}

// "{" field0 " " field1 ... "}" — Go-style struct formatting.
static int fmt_print_struct(const FmtPrint* p, LLVMValueRef val, const Type* ty) {
    fmt_print_lit(p, "{", "fmt_struct_open");

    size_t fcount = ty->data.struct_type.field_count;
    const StructField* fields = ty->data.struct_type.fields;
    for (size_t i = 0; i < fcount; i++) {
        if (i > 0) {
            fmt_print_lit(p, " ", "fmt_struct_sp");
        }
        LLVMValueRef fv = LLVMBuildExtractValue(p->codegen->builder, val, (unsigned)i, "fmt_struct_field");
        if (!codegen_emit_fmt_value(p->codegen, p->checker, fv, fields[i].type, p->depth + 1, p->pos,
                                    fmt_field_exported(fields[i].name))) {
            return 0;
        }
    }

    fmt_print_lit(p, "}", "fmt_struct_close");
    return 1;
}

// Pointer-to-struct: nil check -> "<nil>", else "&" + the pointee struct's own
// formatting (no phi — both arms just emit print side effects and fall through
// to a shared continuation block).
static int fmt_print_pointer(const FmtPrint* p, LLVMValueRef val, const Type* ty) {
    CodeGenerator* codegen = p->codegen;
    LLVMValueRef null_ptr = LLVMConstNull(LLVMTypeOf(val));
    LLVMValueRef is_null = LLVMBuildICmp(codegen->builder, LLVMIntEQ, val, null_ptr, "fmt_ptr_isnull");
    LLVMBasicBlockRef nil_bb    = codegen_create_block(codegen, "fmt.nil");
    LLVMBasicBlockRef nonnil_bb = codegen_create_block(codegen, "fmt.nonnil");
    LLVMBasicBlockRef cont_bb   = codegen_create_block(codegen, "fmt.cont");
    LLVMBuildCondBr(codegen->builder, is_null, nil_bb, nonnil_bb);

    codegen_set_insert_point(codegen, nil_bb);
    fmt_print_lit(p, "<nil>", "fmt_ptr_nilstr");
    LLVMBuildBr(codegen->builder, cont_bb);

    codegen_set_insert_point(codegen, nonnil_bb);
    fmt_print_lit(p, "&", "fmt_ptr_amp");

    Type* pointee = ty->data.pointer.pointee_type;
    LLVMTypeRef struct_llvm = codegen_type_to_llvm(codegen, pointee);
    if (!struct_llvm) {
        codegen_error(codegen, p->pos, "fmt.Println: cannot lower pointee struct type");
        return 0;
    }
    LLVMValueRef loaded = LLVMBuildLoad2(codegen->builder, struct_llvm, val, "fmt_ptr_load");
    if (!codegen_emit_fmt_value(codegen, p->checker, loaded, pointee, p->depth + 1, p->pos, 0)) {
        return 0;
    }
    LLVMBuildBr(codegen->builder, cont_bb);

    codegen_set_insert_point(codegen, cont_bb);
    return 1;
}

// "[" e0 " " e1 ... "]" — Go's %v slice shape. Length is a RUNTIME value
// (extracted from the {ptr,len,cap} aggregate), unlike a struct's compile-time
// field count, so — unlike fmt_print_struct and fmt_print_array — this needs a
// real IR loop (cond/body/post blocks) rather than an unrolled C loop. []byte
// recurses into the unsigned case of check_fmt_print_scalar and so prints as
// NUMBERS ("[104 105]"), matching Go's %v (only %s strings a []byte) — no
// special-casing needed here.
static int fmt_print_slice(const FmtPrint* p, LLVMValueRef val, const Type* ty) {
    CodeGenerator* codegen = p->codegen;
    fmt_print_lit(p, "[", "fmt_slice_open");

    Type* elem_type = ty->data.slice.element_type;
    LLVMTypeRef llvm_elem = elem_type ? codegen_type_to_llvm(codegen, elem_type) : NULL;
    if (!llvm_elem) {
        codegen_error(codegen, p->pos, "fmt.Println: cannot lower slice element type");
        return 0;
    }
    LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, val, 0, "fmt_slice_data");
    LLVMValueRef len64 = LLVMBuildExtractValue(codegen->builder, val, 1, "fmt_slice_len");

    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef idx_alloca = codegen_create_entry_alloca(codegen, i32, "fmt_slice_i");
    LLVMBuildStore(codegen->builder, LLVMConstInt(i32, 0, 0), idx_alloca);

    LLVMBasicBlockRef cond_bb = codegen_create_block(codegen, "fmt.slice.cond");
    LLVMBasicBlockRef body_bb = codegen_create_block(codegen, "fmt.slice.body");
    LLVMBasicBlockRef post_bb = codegen_create_block(codegen, "fmt.slice.post");
    LLVMBasicBlockRef exit_bb = codegen_create_block(codegen, "fmt.slice.exit");
    LLVMBuildBr(codegen->builder, cond_bb);

    codegen_set_insert_point(codegen, cond_bb);
    LLVMValueRef i_loaded = LLVMBuildLoad2(codegen->builder, i32, idx_alloca, "fmt_slice_i_ld");
    LLVMValueRef i64w = LLVMBuildSExt(codegen->builder, i_loaded,
                                      LLVMInt64TypeInContext(codegen->context), "fmt_slice_i64");
    LLVMValueRef loop_cond = LLVMBuildICmp(codegen->builder, LLVMIntSLT, i64w, len64, "fmt_slice_cond");
    LLVMBuildCondBr(codegen->builder, loop_cond, body_bb, exit_bb);

    codegen_set_insert_point(codegen, body_bb);
    // Separator: a runtime SELECT between "" (first element) and " "
    // (all others) rather than a branch on i==0 — just a choice of
    // which literal to print, so it doesn't need its own block.
    LLVMValueRef is_first = LLVMBuildICmp(codegen->builder, LLVMIntEQ, i_loaded,
                                          LLVMConstInt(i32, 0, 0), "fmt_slice_first");
    LLVMValueRef sep_space = LLVMBuildGlobalStringPtr(codegen->builder, " ", "fmt_slice_sp");
    LLVMValueRef sep_empty = LLVMBuildGlobalStringPtr(codegen->builder, "", "fmt_slice_nosp");
    LLVMValueRef sep = LLVMBuildSelect(codegen->builder, is_first, sep_empty, sep_space, "fmt_slice_sep");
    fmt_print_call(codegen, p->print_func, sep);

    LLVMValueRef indices[] = { i_loaded };
    LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder, llvm_elem, data_ptr, indices, 1, "fmt_slice_elem_ptr");
    LLVMValueRef elem_val = LLVMBuildLoad2(codegen->builder, llvm_elem, elem_ptr, "fmt_slice_elem");
    if (!codegen_emit_fmt_value(codegen, p->checker, elem_val, elem_type, p->depth + 1, p->pos, 1)) {
        return 0;
    }
    LLVMBuildBr(codegen->builder, post_bb);

    codegen_set_insert_point(codegen, post_bb);
    LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_loaded, LLVMConstInt(i32, 1, 0), "fmt_slice_inc");
    LLVMBuildStore(codegen->builder, i_next, idx_alloca);
    LLVMBuildBr(codegen->builder, cond_bb);

    codegen_set_insert_point(codegen, exit_bb);
    fmt_print_lit(p, "]", "fmt_slice_close");
    return 1;
}

// Static length (known at compile time): unrolled exactly like fmt_print_struct
// rather than an IR loop. `val` here is already a loaded raw [N x T] LLVM
// aggregate value — every call site auto-loads an lvalue before reaching
// codegen_emit_fmt_value (see e.g. Println's arg-load block) — not an address,
// so extractvalue at each constant index is both simpler and correct (LLVM
// arrays support extractvalue the same as structs).
static int fmt_print_array(const FmtPrint* p, LLVMValueRef val, const Type* ty) {
    fmt_print_lit(p, "[", "fmt_array_open");

    size_t n = ty->data.array.length;
    Type* elem_type = ty->data.array.element_type;
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            fmt_print_lit(p, " ", "fmt_array_sp");
        }
        LLVMValueRef ev = LLVMBuildExtractValue(p->codegen->builder, val, (unsigned)i, "fmt_array_elem");
        if (!codegen_emit_fmt_value(p->codegen, p->checker, ev, elem_type, p->depth + 1, p->pos, 1)) {
            return 0;
        }
    }

    fmt_print_lit(p, "]", "fmt_array_close");
    return 1;
}

// codegen_emit_fmt_value: recursive fmt.Println value formatter (struct /
// pointer-to-struct formatting task). Emits the no-newline print call(s) for
// ONE already-loaded value `val` of goo type `ty`. Moved verbatim from the
// Println arg loop's inline per-kind dispatch (string/int/uint/bool/float/
// error/interface — byte-identical behavior), plus two new recursive cases:
//
//   - TYPE_STRUCT: "{" field0 " " field1 ... "}" (Go-style struct format),
//     each field value extracted with LLVMBuildExtractValue and recursed on.
//   - TYPE_POINTER to TYPE_STRUCT: a nil check (icmp eq null, branch to a
//     nil/nonnil block, both joining a cont block — no phi needed, this is
//     print side effects only) — nil prints "<nil>", non-nil prints "&" then
//     loads the struct and recurses on the pointee at depth+1.
//   - TYPE_SLICE (P3.8): "[" e0 " " e1 ... "]", an IR loop over the
//     RUNTIME-dynamic length extracted from the {ptr,len,cap} aggregate,
//     each element GEP'd and recursed on at depth+1.
//   - TYPE_ARRAY (P3.8): same "[...]" shape as TYPE_SLICE, but unrolled
//     like the struct arm (compile-time-known length, no address needed).
//
// `depth` starts at 0 for a top-level Println argument. A depth past FMT_MAX_DEPTH prints
// "..." and stops WITHOUT recursing further: this formatter recurses over
// TYPES at codegen time (there is no runtime value to bottom out on, only
// the static type shape), so a self-referential struct
// (`type Node struct { v int; next *Node }`) would otherwise send the
// compiler into unbounded recursion emitting IR forever — this cap is
// required for the compiler to terminate on such a type, not merely a
// nicety for deeply-nested output.
//
// Pointer-to-non-struct (e.g. *int), maps, and functions stay out of scope
// (existing clean codegen_error) — Go prints raw addresses for those, which
// is non-deterministic and not needed here.
//
// Returns 1 on success, 0 after emitting a source-located codegen_error.
int codegen_emit_fmt_value(CodeGenerator* codegen, TypeChecker* checker,
                            LLVMValueRef val, Type* declared, int depth, Position pos,
                            int stringer_ok) {
    // An element of a `[]T` in a generic function has the type of the instance.
    Type* ty = codegen_instance_type(codegen, declared);
    LLVMValueRef print_func = LLVMGetNamedFunction(codegen->module, "goo_print");
    if (!print_func) {
        codegen_error(codegen, pos, "goo_print function not found in module");
        return 0;
    }
    FmtPrint p;
    p.codegen = codegen;
    p.checker = checker;
    p.pos = pos;
    p.depth = depth;
    p.print_func = print_func;

    // A value with `String() string` prints through that method (Go's
    // Stringer rule). A caller passes stringer_ok = 0 for an unexported struct
    // field, where Go cannot call the method, and for a pointer's pointee.
    if (stringer_ok) {
        LLVMValueRef disp = codegen_stringer_string(codegen, checker, val, ty, pos);
        if (disp) {
            return fmt_print_text(&p, disp);
        }
    }

    // Recursion cap (REQUIRED, see doc comment above): a self-referential
    // struct type recurses over TYPES at codegen time, not over a bounded
    // runtime value, so without this the compiler itself would never
    // terminate on `type Node struct { next *Node }`.
    if (depth > FMT_MAX_DEPTH) {
        fmt_print_lit(&p, "...", "fmt_depth_cap");
        return 1;
    }

    TypeKind kind = (ty ? ty->kind : TYPE_VOID);

    if (type_is_error(ty)) {
        return fmt_print_error(&p, val);
    }
    if (kind == TYPE_STRING) {
        return fmt_print_text(&p, val);
    }
    if (check_fmt_print_scalar(codegen, val, kind)) {
        return 1;
    }
    if (kind == TYPE_INTERFACE) {
        return fmt_print_interface(&p, val);
    }
    if (kind == TYPE_STRUCT) {
        return fmt_print_struct(&p, val, ty);
    }
    if (kind == TYPE_POINTER && ty->data.pointer.pointee_type &&
        ty->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        return fmt_print_pointer(&p, val, ty);
    }
    if (kind == TYPE_SLICE) {
        return fmt_print_slice(&p, val, ty);
    }
    if (kind == TYPE_ARRAY) {
        return fmt_print_array(&p, val, ty);
    }
    // P0-3: an unsupported argument type is a clean source-located
    // codegen error, not a type-mismatched goo_print call that only
    // surfaces (as invalid IR) at the LLVM verifier.
    codegen_error(codegen, pos,
                  "fmt.Println: unsupported argument type (only string, integer, "
                  "bool, float, struct, pointer-to-struct, slice, and array "
                  "are supported in v1)");
    return 0;
}
#endif


ValueInfo* codegen_generate_println_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // Get the goo_println function from the module
    LLVMValueRef println_func = LLVMGetNamedFunction(codegen->module, "goo_println");
    if (!println_func) {
        codegen_error(codegen, expr->pos, "goo_println function not found in module");
        return NULL;
    }
    
    // Variadic Println (M10-variadic-println): walk the args list,
    // emit one print-no-newline call per arg, a single-space separator
    // between adjacent args, and a single trailing newline. Empty arg
    // list still emits one newline so `fmt.Println()` prints a blank
    // line — matches Go's behavior. Each arg is type-dispatched the
    // same way M9-fmt-println-int did the single-arg case; the
    // *_println_* runtime fns are replaced here with their no-newline
    // siblings (goo_print_int/bool/float/string).
    size_t arg_count = 0;
    for (ASTNode* a = call->args; a; a = a->next) arg_count++;

    LLVMValueRef print_func = LLVMGetNamedFunction(codegen->module, "goo_print");
    if (!print_func) {
        codegen_error(codegen, expr->pos, "goo_print function not found in module");
        return NULL;
    }

    size_t idx = 0;
    for (ASTNode* a = call->args; a; a = a->next, idx++) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) {
            codegen_error(codegen, expr->pos, "Failed to generate argument for Println");
            return NULL;
        }

        // Selector/index args arrive as lvalues (field address) — load
        // the value before width-dispatching, same as binary_expr does.
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "argval");
                arg_val->is_lvalue = 0;
            }
        }

        // Type-dispatched value formatting (scalar/string/bool/float/error/
        // interface, plus struct and pointer-to-struct) lives in the
        // recursive codegen_emit_fmt_value helper — depth 0 for a top-level
        // Println argument.
        if (!codegen_emit_fmt_value(codegen, checker, arg_val->llvm_value,
                                     arg_val->goo_type, 0, a->pos, 1)) {
            value_info_free(arg_val);
            return NULL;
        }
        value_info_free(arg_val);

        // Space separator between adjacent args (matches Go's fmt.Println).
        if (idx + 1 < arg_count) {
            LLVMValueRef space = LLVMBuildGlobalStringPtr(codegen->builder, " ", "ps");
            LLVMValueRef args[] = { space };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                          print_func, args, 1, "");
        }
    }

    // Trailing newline. Single goo_println("") call covers both the
    // 0-arg case (just a blank line) and the post-args newline.
    {
        LLVMValueRef empty_str = LLVMBuildGlobalStringPtr(codegen->builder, "", "empty");
        LLVMValueRef args[] = { empty_str };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(println_func),
                      println_func, args, 1, "");
    }
    
    // Return void value
    ValueInfo* result = xmalloc(sizeof(ValueInfo));
    result->name = NULL;
    result->llvm_value = NULL;
    result->goo_type = type_checker_get_builtin(checker, TYPE_VOID);
    result->is_lvalue = 0;
    result->is_moved = 0;
    result->is_initialized = 1;
    
    return result;
#endif
}

// fmt.Print: variadic, no trailing newline. Go's rule: a space is written
// between two adjacent operands iff NEITHER is a string. Each operand is
// formatted by the shared recursive helper codegen_emit_fmt_value (same as
// Println/Printf %v), so structs, pointers-to-struct, and every scalar kind
// format identically here.
ValueInfo* codegen_generate_fmt_print_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;

    LLVMValueRef print_func = LLVMGetNamedFunction(codegen->module, "goo_print");
    if (!print_func) {
        codegen_error(codegen, expr->pos, "goo_print function not found in module");
        return NULL;
    }

    int first = 1;
    int prev_is_string = 0;
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) {
            codegen_error(codegen, expr->pos, "Failed to generate argument for fmt.Print");
            return NULL;
        }
        // Load through an lvalue (field/index selectors arrive as an address).
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at,
                                                     arg_val->llvm_value, "fmt_print_arg");
                arg_val->is_lvalue = 0;
            }
        }
        int is_string = arg_val->goo_type && arg_val->goo_type->kind == TYPE_STRING;
        // Separator: a space between two adjacent operands only when NEITHER is
        // a string (Go's fmt.Print rule — distinct from Println's always-space).
        if (!first && !prev_is_string && !is_string) {
            LLVMValueRef sp = LLVMBuildGlobalStringPtr(codegen->builder, " ", "fmt_print_sep");
            LLVMValueRef spargs[] = { sp };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                          print_func, spargs, 1, "");
        }
        if (!codegen_emit_fmt_value(codegen, checker, arg_val->llvm_value,
                                    arg_val->goo_type, 0, a->pos, 1)) {
            value_info_free(arg_val);
            return NULL;
        }
        prev_is_string = is_string;
        first = 0;
        value_info_free(arg_val);
    }
    // fmt.Print writes no trailing newline.
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}

ValueInfo* codegen_generate_print_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // Go's builtin `print`: variadic, NO separators between operands and NO
    // trailing newline (the builtin `println` — codegen_generate_println_call —
    // is the spaces+newline variant). Each operand is formatted by the shared
    // recursive helper codegen_emit_fmt_value, so scalars, structs, and
    // pointers-to-struct all work. The previous stub took only the first
    // argument and passed its raw value straight to goo_print (which takes a
    // char*), producing invalid IR for every non-char* argument — including a
    // plain string, whose value is a goo_string struct, not a char*.
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) {
            codegen_error(codegen, expr->pos, "Failed to generate argument for print");
            return NULL;
        }
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at,
                                                     arg_val->llvm_value, "print_arg");
                arg_val->is_lvalue = 0;
            }
        }
        if (!codegen_emit_fmt_value(codegen, checker, arg_val->llvm_value,
                                    arg_val->goo_type, 0, a->pos, 1)) {
            value_info_free(arg_val);
            return NULL;
        }
        value_info_free(arg_val);
    }

    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}
