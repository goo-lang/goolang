// The %v format of one value as a goo_string, and the pieces that the print calls
// of call_codegen.c share with it.
#include "src/codegen/interfaces.h"
#include "src/codegen/interfaces_internal.h"
#include <stdbool.h>
#include <string.h>

#if LLVM_AVAILABLE

// Go's fmt can call a method on a struct field only when the field is exported,
// because it reaches the value through reflection. An embedded field takes the
// exported-ness of its type name.
int fmt_field_exported(const char* name) {
    return name != NULL && name[0] >= 'A' && name[0] <= 'Z';
}

// The precision a float is printed at: 32 for float32 (widened to double at the
// call), else 64. goo_format_float uses it to pick the shortest text that reads
// back as the same value at that precision.
LLVMValueRef fmt_float_bits(CodeGenerator* codegen, TypeKind kind) {
    return LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                        kind == TYPE_FLOAT32 ? 32 : 64, 0);
}

// Given a loaded `error` value {i1 has_value, i8* handle}, produce the goo_string
// to display: "<nil>" when nil, else goo_error_message(handle). Shared by
// fmt.Println's error case and the %v verb. Returns NULL (after emitting a
// codegen_error) if a required runtime symbol is missing.
LLVMValueRef codegen_error_display_string(CodeGenerator* codegen, LLVMValueRef err_loaded, Position pos) {
    LLVMValueRef has_value = codegen_nullable_has_value(codegen, err_loaded);
    LLVMValueRef handle  = LLVMBuildExtractValue(codegen->builder, err_loaded, 1, "edisp.handle");
    LLVMValueRef msgfn = LLVMGetNamedFunction(codegen->module, "goo_error_message");
    if (!msgfn) { codegen_error(codegen, pos, "goo_error_message not found in module"); return NULL; }
    LLVMValueRef cargs[] = { handle };
    LLVMValueRef msg = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(msgfn), msgfn, cargs, 1, "edisp.msg");
    LLVMTypeRef str_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef nil_ptr = LLVMBuildGlobalStringPtr(codegen->builder, "<nil>", "edisp.nilstr");
    LLVMValueRef nil_str = LLVMGetUndef(str_llvm);
    nil_str = LLVMBuildInsertValue(codegen->builder, nil_str, nil_ptr, 0, "edisp.nil.data");
    nil_str = LLVMBuildInsertValue(codegen->builder, nil_str,
        LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 5, 0), 1, "edisp.nil.len");
    return LLVMBuildSelect(codegen->builder, has_value, msg, nil_str, "edisp.result");
}

// fmt_sprintf_lit: build a literal goo_string_t {data, len} from a C string
// constant. Used by codegen_build_fmt_value_string for the punctuation it
// concatenates around struct/pointer values ("{", "}", "&", " ", "<nil>",
// "..."). Mirrors the literal-chunk construction fmt_emit_segments does for
// each literal format-string chunk in call_codegen.c.
LLVMValueRef fmt_sprintf_lit(CodeGenerator* codegen, LLVMTypeRef string_llvm, const char* s) {
    LLVMValueRef ptr = LLVMBuildGlobalStringPtr(codegen->builder, s, "sp_lit");
    LLVMValueRef len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), strlen(s), 0);
    LLVMValueRef str = LLVMGetUndef(string_llvm);
    str = LLVMBuildInsertValue(codegen->builder, str, ptr, 0, "sp_lit_ptr");
    str = LLVMBuildInsertValue(codegen->builder, str, len, 1, "sp_lit_len");
    return str;
}

// codegen_build_fmt_value_string: fmt.Sprintf %v value formatter (struct /
// pointer-to-struct formatting task). String-building counterpart to
// codegen_emit_fmt_value (call_codegen.c): identical recursive per-kind
// dispatch (error/string/int/uint/bool/float/interface/struct/pointer-to-
// struct) and the same depth>6 termination cap (required for the same
// reason — a self-referential struct type recurses over TYPES at codegen
// time, not a bounded runtime value, so without the cap the compiler itself
// would never terminate on `type Node struct { next *Node }`). The
// difference: instead of calling goo_print for side effects, each case
// concatenates its piece onto a goo_string accumulator via
// goo_string_concat and returns the new accumulator.
//
// This is also why pointer-to-struct needs a phi where codegen_emit_fmt_value
// didn't: printing has no data dependency between the nil/non-nil arms (both
// just emit side-effecting print calls and fall through to a shared
// continuation block), but building a STRING value does — the result differs
// per arm, so the cont block must phi the two arms' produced accumulators.
//
// Returns the new accumulator goo_string, or NULL after emitting a
// source-located codegen_error.
LLVMValueRef codegen_build_fmt_value_string(CodeGenerator* codegen, TypeChecker* checker,
                                                    LLVMValueRef acc, LLVMValueRef val,
                                                    Type* declared, int depth, Position pos,
                                                    int stringer_ok) {
    Type* ty = codegen_instance_type(codegen, declared);
    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) {
        codegen_error(codegen, pos, "goo_string_concat function not found in module");
        return NULL;
    }
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    // Recursion cap (REQUIRED, see codegen_emit_fmt_value's doc comment
    // in call_codegen.c for why): mirrors that cap exactly so Sprintf agrees with
    // Println/Printf on where a deeply-nested/self-referential type gets
    // truncated.
    if (depth > FMT_MAX_DEPTH) {
        LLVMValueRef dots = fmt_sprintf_lit(codegen, string_llvm, "...");
        LLVMValueRef cargs[] = { acc, dots };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    }

    TypeKind kind = (ty ? ty->kind : TYPE_VOID);

    // Stringer rule (see codegen_emit_fmt_value for stringer_ok).
    if (stringer_ok) {
        LLVMValueRef sdisp = codegen_stringer_string(codegen, checker, val, ty, pos);
        if (sdisp) {
            LLVMValueRef sargs[] = { acc, sdisp };
            return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                  concat_fn, sargs, 2, "sp_acc");
        }
    }

    if (type_is_error(ty)) {
        LLVMValueRef disp = codegen_error_display_string(codegen, val, pos);
        if (!disp) return NULL;
        LLVMValueRef cargs[] = { acc, disp };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_STRING) {
        LLVMValueRef cargs[] = { acc, val };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_INT8 || kind == TYPE_INT16 || kind == TYPE_INT32 || kind == TYPE_INT64) {
        LLVMValueRef int_fn = LLVMGetNamedFunction(codegen->module, "goo_int_to_string");
        if (!int_fn) { codegen_error(codegen, pos, "goo_int_to_string not found in module"); return NULL; }
        LLVMValueRef widened = LLVMBuildSExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "sext");
        LLVMValueRef sargs[] = { widened };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(int_fn),
                                        int_fn, sargs, 1, "sp_int");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_UINT8 || kind == TYPE_UINT16 || kind == TYPE_UINT32 || kind == TYPE_UINT64) {
        LLVMValueRef uint_fn = LLVMGetNamedFunction(codegen->module, "goo_uint_to_string");
        if (!uint_fn) { codegen_error(codegen, pos, "goo_uint_to_string not found in module"); return NULL; }
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "zext");
        LLVMValueRef sargs[] = { widened };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(uint_fn),
                                        uint_fn, sargs, 1, "sp_uint");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_BOOL) {
        LLVMValueRef bool_fn = LLVMGetNamedFunction(codegen->module, "goo_bool_to_string");
        if (!bool_fn) { codegen_error(codegen, pos, "goo_bool_to_string not found in module"); return NULL; }
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt32TypeInContext(codegen->context), "zext");
        LLVMValueRef sargs[] = { widened };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(bool_fn),
                                        bool_fn, sargs, 1, "sp_bool");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64) {
        LLVMValueRef float_fn = LLVMGetNamedFunction(codegen->module, "goo_float_to_string");
        if (!float_fn) { codegen_error(codegen, pos, "goo_float_to_string not found in module"); return NULL; }
        LLVMValueRef widened = (kind == TYPE_FLOAT32)
            ? LLVMBuildFPExt(codegen->builder, val,
                             LLVMDoubleTypeInContext(codegen->context), "fpext")
            : val;
        LLVMValueRef sargs[] = { widened, fmt_float_bits(codegen, kind) };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(float_fn),
                                        float_fn, sargs, 2, "sp_float");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_INTERFACE) {
        LLVMValueRef vtab = LLVMBuildExtractValue(codegen->builder, val, 0, "ifvt");
        LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, val, 1, "ifdata");
        LLVMValueRef fmtcall = LLVMGetNamedFunction(codegen->module, "goo_iface_format");
        if (!fmtcall) { codegen_error(codegen, pos, "goo_iface_format not found"); return NULL; }
        LLVMValueRef fargs[] = { vtab, data };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fmtcall),
                                        fmtcall, fargs, 2, "ifstr");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_STRUCT) {
        // "{" field0 " " field1 ... "}" — Go-style struct formatting,
        // threaded through the accumulator (same shape as
        // codegen_emit_fmt_value's TYPE_STRUCT case, but concatenating
        // instead of printing).
        LLVMValueRef brace_open = fmt_sprintf_lit(codegen, string_llvm, "{");
        LLVMValueRef oargs[] = { acc, brace_open };
        acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                             concat_fn, oargs, 2, "sp_acc");

        size_t fcount = ty->data.struct_type.field_count;
        StructField* fields = ty->data.struct_type.fields;
        for (size_t i = 0; i < fcount; i++) {
            if (i > 0) {
                LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
                LLVMValueRef spargs[] = { acc, sp };
                acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, spargs, 2, "sp_acc");
            }
            LLVMValueRef fv = LLVMBuildExtractValue(codegen->builder, val, (unsigned)i, "fmt_struct_field");
            acc = codegen_build_fmt_value_string(codegen, checker, acc, fv, fields[i].type, depth + 1, pos,
                                              fmt_field_exported(fields[i].name));
            if (!acc) return NULL;
        }

        LLVMValueRef brace_close = fmt_sprintf_lit(codegen, string_llvm, "}");
        LLVMValueRef cargs2[] = { acc, brace_close };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs2, 2, "sp_acc");
    } else if (kind == TYPE_POINTER && ty->data.pointer.pointee_type &&
               ty->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        // Pointer-to-struct: nil check -> "<nil>", else "&" + the pointee
        // struct's own formatting. Unlike codegen_emit_fmt_value's twin
        // case, the two arms here produce DIFFERENT VALUES (not just side
        // effects), so the cont block needs a phi over the two arms'
        // accumulators.
        LLVMValueRef null_ptr = LLVMConstNull(LLVMTypeOf(val));
        LLVMValueRef is_null = LLVMBuildICmp(codegen->builder, LLVMIntEQ, val, null_ptr, "fmt_ptr_isnull");
        LLVMBasicBlockRef nil_bb    = codegen_create_block(codegen, "spfmt.nil");
        LLVMBasicBlockRef nonnil_bb = codegen_create_block(codegen, "spfmt.nonnil");
        LLVMBasicBlockRef cont_bb   = codegen_create_block(codegen, "spfmt.cont");
        LLVMBuildCondBr(codegen->builder, is_null, nil_bb, nonnil_bb);

        codegen_set_insert_point(codegen, nil_bb);
        LLVMValueRef nil_lit = fmt_sprintf_lit(codegen, string_llvm, "<nil>");
        LLVMValueRef nargs[] = { acc, nil_lit };
        LLVMValueRef acc_nil = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                              concat_fn, nargs, 2, "sp_acc_nil");
        // Capture the block we're actually leaving from — flushing the
        // chunk above can't branch, so this is still nil_bb here, but we
        // capture it the same way as the non-nil arm below for symmetry
        // and so a future edit that adds control flow to this arm can't
        // silently invalidate the phi's incoming block.
        LLVMBasicBlockRef nil_end = LLVMGetInsertBlock(codegen->builder);
        LLVMBuildBr(codegen->builder, cont_bb);

        codegen_set_insert_point(codegen, nonnil_bb);
        LLVMValueRef amp_lit = fmt_sprintf_lit(codegen, string_llvm, "&");
        LLVMValueRef aargs[] = { acc, amp_lit };
        LLVMValueRef acc1 = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                           concat_fn, aargs, 2, "sp_acc_amp");

        Type* pointee = ty->data.pointer.pointee_type;
        LLVMTypeRef struct_llvm = codegen_type_to_llvm(codegen, pointee);
        if (!struct_llvm) {
            codegen_error(codegen, pos, "fmt.Sprintf: cannot lower pointee struct type");
            return NULL;
        }
        LLVMValueRef loaded = LLVMBuildLoad2(codegen->builder, struct_llvm, val, "fmt_ptr_load");
        LLVMValueRef acc_nn = codegen_build_fmt_value_string(codegen, checker, acc1, loaded,
                                                              pointee, depth + 1, pos, 0);
        if (!acc_nn) return NULL;
        // Captured AFTER the recursive call, NOT nonnil_bb: recursing into
        // a nested struct/pointer field can itself append basic blocks
        // (e.g. a nested pointer field runs this same nil-check), so the
        // block the builder is actually in now is the true predecessor for
        // the phi below — using nonnil_bb here would build a phi with a
        // stale/wrong incoming block and fail the LLVM verifier.
        LLVMBasicBlockRef nn_end = LLVMGetInsertBlock(codegen->builder);
        LLVMBuildBr(codegen->builder, cont_bb);

        codegen_set_insert_point(codegen, cont_bb);
        LLVMValueRef phi = LLVMBuildPhi(codegen->builder, string_llvm, "sp_ptr_phi");
        LLVMValueRef incoming_vals[]   = { acc_nil, acc_nn };
        LLVMBasicBlockRef incoming_blocks[] = { nil_end, nn_end };
        LLVMAddIncoming(phi, incoming_vals, incoming_blocks, 2);
        return phi;
    } else if (kind == TYPE_SLICE) {
        // Same shape as codegen_emit_fmt_value's TYPE_SLICE arm (dynamic
        // runtime length -> a real IR loop, not the struct arm's unrolled
        // C loop), but threading a STRING ACCUMULATOR instead of printing.
        // The accumulator is carried through the loop via an alloca +
        // load/store (matching this file's index-variable convention,
        // e.g. the range loop's idx_alloca) rather than a loop-carried
        // phi: the recursive call below can itself open new basic blocks
        // (a nested slice/struct/pointer element), which would leave a
        // phi's incoming-block bookkeeping stale — exactly the failure
        // mode the pointer-to-struct arm's nn_end comment above warns
        // about. A store-then-branch from "wherever the recursive call
        // left the builder" sidesteps that class of bug entirely.
        LLVMValueRef bracket_open = fmt_sprintf_lit(codegen, string_llvm, "[");
        LLVMValueRef boargs[] = { acc, bracket_open };
        acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                             concat_fn, boargs, 2, "sp_acc");

        Type* elem_type = ty->data.slice.element_type;
        LLVMTypeRef llvm_elem = elem_type ? codegen_type_to_llvm(codegen, elem_type) : NULL;
        if (!llvm_elem) {
            codegen_error(codegen, pos, "fmt.Sprintf: cannot lower slice element type");
            return NULL;
        }
        LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, val, 0, "sp_slice_data");
        LLVMValueRef len64 = LLVMBuildExtractValue(codegen->builder, val, 1, "sp_slice_len");

        LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
        LLVMValueRef idx_alloca = codegen_create_entry_alloca(codegen, i32, "sp_slice_i");
        LLVMBuildStore(codegen->builder, LLVMConstInt(i32, 0, 0), idx_alloca);
        LLVMValueRef acc_alloca = codegen_create_entry_alloca(codegen, string_llvm, "sp_slice_acc");
        LLVMBuildStore(codegen->builder, acc, acc_alloca);

        LLVMBasicBlockRef cond_bb = codegen_create_block(codegen, "spfmt.slice.cond");
        LLVMBasicBlockRef body_bb = codegen_create_block(codegen, "spfmt.slice.body");
        LLVMBasicBlockRef post_bb = codegen_create_block(codegen, "spfmt.slice.post");
        LLVMBasicBlockRef exit_bb = codegen_create_block(codegen, "spfmt.slice.exit");
        LLVMBuildBr(codegen->builder, cond_bb);

        codegen_set_insert_point(codegen, cond_bb);
        LLVMValueRef i_loaded = LLVMBuildLoad2(codegen->builder, i32, idx_alloca, "sp_slice_i_ld");
        LLVMValueRef i64w = LLVMBuildSExt(codegen->builder, i_loaded,
                                          LLVMInt64TypeInContext(codegen->context), "sp_slice_i64");
        LLVMValueRef loop_cond = LLVMBuildICmp(codegen->builder, LLVMIntSLT, i64w, len64, "sp_slice_cond");
        LLVMBuildCondBr(codegen->builder, loop_cond, body_bb, exit_bb);

        codegen_set_insert_point(codegen, body_bb);
        LLVMValueRef is_first = LLVMBuildICmp(codegen->builder, LLVMIntEQ, i_loaded,
                                              LLVMConstInt(i32, 0, 0), "sp_slice_first");
        LLVMValueRef sep_space = fmt_sprintf_lit(codegen, string_llvm, " ");
        LLVMValueRef sep_empty = fmt_sprintf_lit(codegen, string_llvm, "");
        LLVMValueRef sep = LLVMBuildSelect(codegen->builder, is_first, sep_empty, sep_space, "sp_slice_sep");
        LLVMValueRef cur = LLVMBuildLoad2(codegen->builder, string_llvm, acc_alloca, "sp_slice_acc_ld");
        LLVMValueRef separgs[] = { cur, sep };
        LLVMValueRef with_sep = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                               concat_fn, separgs, 2, "sp_slice_acc_sep");

        LLVMValueRef indices[] = { i_loaded };
        LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder, llvm_elem, data_ptr, indices, 1, "sp_slice_elem_ptr");
        LLVMValueRef elem_val = LLVMBuildLoad2(codegen->builder, llvm_elem, elem_ptr, "sp_slice_elem");
        LLVMValueRef with_elem = codegen_build_fmt_value_string(codegen, checker, with_sep, elem_val,
                                                                 elem_type, depth + 1, pos, 1);
        if (!with_elem) return NULL;
        LLVMBuildStore(codegen->builder, with_elem, acc_alloca);
        LLVMBuildBr(codegen->builder, post_bb);

        codegen_set_insert_point(codegen, post_bb);
        LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_loaded, LLVMConstInt(i32, 1, 0), "sp_slice_inc");
        LLVMBuildStore(codegen->builder, i_next, idx_alloca);
        LLVMBuildBr(codegen->builder, cond_bb);

        codegen_set_insert_point(codegen, exit_bb);
        LLVMValueRef acc_final = LLVMBuildLoad2(codegen->builder, string_llvm, acc_alloca, "sp_slice_acc_final");
        LLVMValueRef bracket_close = fmt_sprintf_lit(codegen, string_llvm, "]");
        LLVMValueRef bcargs[] = { acc_final, bracket_close };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, bcargs, 2, "sp_acc");
    } else if (kind == TYPE_ARRAY) {
        // Static length: unrolled exactly like the struct arm above (same
        // reasoning as codegen_emit_fmt_value's TYPE_ARRAY arm — `val` is
        // already a loaded [N x T] aggregate, not an address).
        LLVMValueRef bracket_open = fmt_sprintf_lit(codegen, string_llvm, "[");
        LLVMValueRef boargs[] = { acc, bracket_open };
        acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                             concat_fn, boargs, 2, "sp_acc");

        size_t n = ty->data.array.length;
        Type* elem_type = ty->data.array.element_type;
        for (size_t i = 0; i < n; i++) {
            if (i > 0) {
                LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
                LLVMValueRef spargs[] = { acc, sp };
                acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, spargs, 2, "sp_acc");
            }
            LLVMValueRef ev = LLVMBuildExtractValue(codegen->builder, val, (unsigned)i, "sp_array_elem");
            acc = codegen_build_fmt_value_string(codegen, checker, acc, ev, elem_type, depth + 1, pos, 1);
            if (!acc) return NULL;
        }

        LLVMValueRef bracket_close = fmt_sprintf_lit(codegen, string_llvm, "]");
        LLVMValueRef cargs2[] = { acc, bracket_close };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs2, 2, "sp_acc");
    } else {
        codegen_error(codegen, pos,
                      "fmt.Sprintf: %%v: unsupported argument type (only string, integer, "
                      "bool, float, struct, pointer-to-struct, slice, and array "
                      "are supported in v1)");
        return NULL;
    }
}

// Must accept what codegen_build_fmt_value_string (above) formats, in the same
// order of cases, and refuse what it gives an error for.
static bool fmt_supported(CodeGenerator* codegen, TypeChecker* checker, Type* ty, int depth,
                          bool stringer_ok) {
    Type* t = codegen_instance_type(codegen, ty);
    if (!t) {
        return false;
    }
    if ((depth > FMT_MAX_DEPTH) || type_is_error(t)) {
        return true;
    }
    if (stringer_ok && codegen_has_stringer(checker, t)) {
        return true;
    }
    switch (t->kind) {
        case TYPE_STRING:
        case TYPE_BOOL:
        case TYPE_INTERFACE:
            return true;
        case TYPE_SLICE:
            return fmt_supported(codegen, checker, t->data.slice.element_type, depth + 1, true);
        case TYPE_ARRAY:
            return fmt_supported(codegen, checker, t->data.array.element_type, depth + 1, true);
        case TYPE_POINTER: {
            Type* pointee = t->data.pointer.pointee_type;
            return pointee && (pointee->kind == TYPE_STRUCT) &&
                   fmt_supported(codegen, checker, pointee, depth + 1, false);
        }
        case TYPE_STRUCT: {
            bool supported = true;
            for (size_t i = 0; supported && (i < t->data.struct_type.field_count); i++) {
                const StructField* field = &t->data.struct_type.fields[i];
                supported = fmt_supported(codegen, checker, field->type, depth + 1,
                                          fmt_field_exported(field->name));
            }
            return supported;
        }
        default:
            return type_is_numeric(t);
    }
}

bool codegen_fmt_value_supported(CodeGenerator* codegen, TypeChecker* checker, Type* ty) {
    return fmt_supported(codegen, checker, ty, 0, true);
}

// codegen_fmt_value_to_string: public one-shot entry point onto
// codegen_build_fmt_value_string (above) for callers outside this file.
// Declared in interfaces_internal.h. Currently the only cross-file caller is the
// boxed-`any` %v formatter (codegen_get_or_emit_type_fmt, interface_codegen.c):
// rather than re-implementing the format of a struct, slice or array a second
// time for the boxed path, it loads the concrete value
// out of the interface's heap-boxed `data` and routes it through the EXACT
// SAME recursive struct/pointer-to-struct/slice/array %v machinery
// fmt.Sprintf's own %v verb uses in call_codegen.c — byte-identical
// output to the unboxed concrete print of the same value follows for free,
// since it is the same code emitting it.
//
// Seeds an empty accumulator (mirrors every top-level call site's own
// `fmt_sprintf_lit(..., "")`-then-concat start, e.g. codegen_generate_
// sprintf_call in call_codegen.c) and threads `val`/`ty` through unchanged. Returns the
// resulting goo_string, or NULL after codegen_build_fmt_value_string (or the
// TYPE_STRING lookup here) has already emitted a source-located codegen_error.
LLVMValueRef codegen_fmt_value_to_string(CodeGenerator* codegen, TypeChecker* checker,
                                         LLVMValueRef val, Type* ty, Position pos) {
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    if (!string_llvm) return NULL;
    LLVMValueRef acc0 = fmt_sprintf_lit(codegen, string_llvm, "");
    return codegen_build_fmt_value_string(codegen, checker, acc0, val, ty, 0, pos, 1);
}

#endif // LLVM_AVAILABLE
