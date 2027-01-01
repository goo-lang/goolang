// Lowers the functions of fmt that take a format or make a string.
#include "codegen.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include "src/codegen/call_codegen_internal.h"

#if LLVM_AVAILABLE


// FormatSink: what one Printf, Sprintf or Errorf call gives its text to, with the
// runtime functions of that mode. Printf prints each piece. The other two add
// each piece to acc with goo_string_concat.
typedef struct {
    CodeGenerator* c;
    TypeChecker* tc;
    bool to_string;          // false for Printf, true for Sprintf and Errorf
    Position call_pos;       // for a message that no argument owns
    LLVMValueRef* wrap_out;  // non-NULL only for fmt.Errorf: enables %w, receives the cause
    // Printf mode only.
    LLVMValueRef print_fn;
    LLVMValueRef print_str_fn;
    LLVMValueRef print_int_fn;
    LLVMValueRef print_bool_fn;
    LLVMValueRef print_float_fn;
    // Sprintf mode only.
    LLVMValueRef concat_fn;
    LLVMValueRef int_to_str_fn;
    LLVMValueRef float_to_str_fn;
    LLVMValueRef bool_to_str_fn;
    LLVMTypeRef string_llvm;
    LLVMValueRef acc;        // the goo_string_t built so far
} FormatSink;

// Finds the runtime functions of the sink's mode, and makes the empty accumulator.
static bool format_sink_open(FormatSink* sink) {
    CodeGenerator* c = sink->c;
    if (!sink->to_string) {
        // Collect needed runtime functions for Printf once up front.
        sink->print_fn       = LLVMGetNamedFunction(c->module, "goo_print");
        sink->print_str_fn   = LLVMGetNamedFunction(c->module, "goo_print_string");
        sink->print_int_fn   = LLVMGetNamedFunction(c->module, "goo_print_int");
        sink->print_bool_fn  = LLVMGetNamedFunction(c->module, "goo_print_bool");
        sink->print_float_fn = LLVMGetNamedFunction(c->module, "goo_print_float");

        if (!sink->print_fn || !sink->print_str_fn || !sink->print_int_fn ||
            !sink->print_bool_fn || !sink->print_float_fn) {
            codegen_error(c, sink->call_pos,
                          "fmt.Printf: required runtime print functions not found in module");
            return false;
        }
        return true;
    }

    // Collect to_string helpers and concat for Sprintf.
    sink->concat_fn       = LLVMGetNamedFunction(c->module, "goo_string_concat");
    sink->int_to_str_fn   = LLVMGetNamedFunction(c->module, "goo_int_to_string");
    sink->float_to_str_fn = LLVMGetNamedFunction(c->module, "goo_float_to_string");
    sink->bool_to_str_fn  = LLVMGetNamedFunction(c->module, "goo_bool_to_string");

    if (!sink->concat_fn || !sink->int_to_str_fn || !sink->float_to_str_fn || !sink->bool_to_str_fn) {
        codegen_error(c, sink->call_pos,
                      "fmt.Sprintf: required runtime to_string functions not found in module");
        return false;
    }

    // Initialize accumulator to an empty goo_string_t { "", 0 }.
    sink->string_llvm = codegen_get_basic_type(c, TYPE_STRING);
    LLVMValueRef empty_ptr = LLVMBuildGlobalStringPtr(c->builder, "", "sp_empty");
    LLVMValueRef zero64 = LLVMConstInt(LLVMInt64TypeInContext(c->context), 0, 0);
    sink->acc = LLVMGetUndef(sink->string_llvm);
    sink->acc = LLVMBuildInsertValue(c->builder, sink->acc, empty_ptr, 0, "sp_acc_ptr");
    sink->acc = LLVMBuildInsertValue(c->builder, sink->acc, zero64, 1, "sp_acc_len");
    return true;
}

// Gives one goo_string to the sink.
static void format_sink_string(FormatSink* sink, LLVMValueRef text) {
    if (!sink->to_string) {
        LLVMValueRef pargs[] = { text };
        LLVMBuildCall2(sink->c->builder, LLVMGlobalGetValueType(sink->print_str_fn),
                       sink->print_str_fn, pargs, 1, "");
        return;
    }
    LLVMValueRef cargs[] = { sink->acc, text };
    sink->acc = LLVMBuildCall2(sink->c->builder, LLVMGlobalGetValueType(sink->concat_fn),
                            sink->concat_fn, cargs, 2, "sp_acc");
}

// FormatValue: the two runtime functions for one kind of value, and the name of
// the string that the second one returns.
typedef struct {
    LLVMValueRef print_fn;
    LLVMValueRef to_string_fn;
    const char* name;
} FormatValue;

// Gives one value that is not a string to the sink: Printf prints it, and the
// other modes make a string of it first.
static void format_sink_value(FormatSink* sink, const FormatValue* how,
                              LLVMValueRef* args, unsigned nargs) {
    if (!sink->to_string) {
        LLVMBuildCall2(sink->c->builder, LLVMGlobalGetValueType(how->print_fn),
                       how->print_fn, args, nargs, "");
        return;
    }
    LLVMValueRef str = LLVMBuildCall2(sink->c->builder,
                                      LLVMGlobalGetValueType(how->to_string_fn),
                                      how->to_string_fn, args, nargs, how->name);
    format_sink_string(sink, str);
}

// Gives the literal text before a verb to the sink. Escapes are already processed.
static void format_flush(FormatSink* sink, const char* chunk, size_t len) {
    if (len == 0) {
        return;
    }
    format_sink_string(sink, codegen_const_string_value(sink->c, chunk, len));
}

// %% gives a literal '%' to the sink.
static void format_percent(FormatSink* sink) {
    CodeGenerator* c = sink->c;
    if (!sink->to_string) {
        LLVMValueRef cstr = LLVMBuildGlobalStringPtr(c->builder, "%", "pf_pct");
        LLVMValueRef pargs[] = { cstr };
        LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(sink->print_fn),
                       sink->print_fn, pargs, 1, "");
        return;
    }
    LLVMValueRef cstr = LLVMBuildGlobalStringPtr(c->builder, "%", "sp_pct");
    LLVMValueRef one64 = LLVMConstInt(LLVMInt64TypeInContext(c->context), 1, 0);
    LLVMValueRef pct_str = LLVMGetUndef(sink->string_llvm);
    pct_str = LLVMBuildInsertValue(c->builder, pct_str, cstr, 0, "");
    pct_str = LLVMBuildInsertValue(c->builder, pct_str, one64, 1, "");
    format_sink_string(sink, pct_str);
}

// FormatArg: the evaluated argument of one verb, and where it is in the source.
typedef struct {
    ValueInfo* val;
    TypeKind kind;  // TYPE_VOID when the value has no type
    Position pos;
} FormatArg;

// Gives a bool value to the sink as "true" or "false".
static void format_bool_value(FormatSink* sink, const FormatArg* arg) {
    LLVMValueRef w = LLVMBuildZExt(sink->c->builder, arg->val->llvm_value,
                                   LLVMInt32TypeInContext(sink->c->context), "zext");
    LLVMValueRef args[] = { w };
    const FormatValue how = { sink->print_bool_fn, sink->bool_to_str_fn, "sp_bool" };
    format_sink_value(sink, &how, args, 1);
}

// Interface value: {vtable,data} -> goo_iface_format (runtime helper: nil vtable
// -> "<nil>", else vtable[0]=desc, desc.fmt_fn(data)) — same extraction as the
// Println arm for an interface.
static bool format_interface(FormatSink* sink, const FormatArg* arg) {
    CodeGenerator* c = sink->c;
    LLVMValueRef ival = arg->val->llvm_value;   // {ptr vtable, ptr data}
    LLVMValueRef vtab = LLVMBuildExtractValue(c->builder, ival, 0, "ifvt");
    LLVMValueRef data = LLVMBuildExtractValue(c->builder, ival, 1, "ifdata");

    LLVMValueRef fmtcall = LLVMGetNamedFunction(c->module, "goo_iface_format");
    if (!fmtcall) {
        codegen_error(c, arg->pos, "goo_iface_format not found");
        return false;
    }
    LLVMValueRef fargs[] = { vtab, data };
    LLVMValueRef str = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(fmtcall),
                                      fmtcall, fargs, 2, "ifstr");
    format_sink_string(sink, str);
    return true;
}

// %d — decimal integer, signed or unsigned as Go prints it. An unsigned value is
// zero-extended and printed unsigned: through the signed printer the uint64
// maximum would read as -1.
static bool format_verb_d(FormatSink* sink, const FormatArg* arg) {
    CodeGenerator* c = sink->c;
    const TypeKind kind = arg->kind;
    const bool is_unsigned = (kind == TYPE_UINT8) || (kind == TYPE_UINT16) ||
                             (kind == TYPE_UINT32) || (kind == TYPE_UINT64);
    const bool is_signed = (kind == TYPE_INT8) || (kind == TYPE_INT16) ||
                           (kind == TYPE_INT32) || (kind == TYPE_INT64);
    if (!is_signed && !is_unsigned) {
        codegen_error(c, arg->pos,
                      sink->to_string ? "fmt.Sprintf: %%d requires an integer argument"
                                      : "fmt.Printf: %%d requires an integer argument");
        return false;
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(c->context);
    LLVMValueRef w = is_unsigned
                         ? LLVMBuildZExt(c->builder, arg->val->llvm_value, i64, "zext")
                         : LLVMBuildSExt(c->builder, arg->val->llvm_value, i64, "sext");
    FormatValue how = { sink->print_int_fn, sink->int_to_str_fn, "sp_int" };
    if (is_unsigned) {
        how.print_fn = LLVMGetNamedFunction(c->module, "goo_print_uint");
        how.to_string_fn = LLVMGetNamedFunction(c->module, "goo_uint_to_string");
        if (!how.print_fn || !how.to_string_fn) {
            codegen_error(c, arg->pos,
                          "fmt: goo_print_uint or goo_uint_to_string not found in module");
            return false;
        }
    }
    LLVMValueRef args[] = { w };
    format_sink_value(sink, &how, args, 1);
    return true;
}

// %s — string (length-aware, safe for substrings). An interface argument is also
// accepted (v1: routed through goo_iface_format identically to %v — no
// Stringer/%!s(...) semantics yet).
static bool format_verb_s(FormatSink* sink, const FormatArg* arg) {
    if (arg->kind == TYPE_INTERFACE) {
        return format_interface(sink, arg);
    }
    if (arg->kind != TYPE_STRING) {
        codegen_error(sink->c, arg->pos,
                      sink->to_string ? "fmt.Sprintf: %%s requires a string argument"
                                      : "fmt.Printf: %%s requires a string argument");
        return false;
    }
    format_sink_string(sink, arg->val->llvm_value);
    return true;
}

// %f — floating-point
static bool format_verb_f(FormatSink* sink, const FormatArg* arg) {
    CodeGenerator* c = sink->c;
    const TypeKind kind = arg->kind;
    if (kind != TYPE_FLOAT32 && kind != TYPE_FLOAT64) {
        codegen_error(c, arg->pos,
                      sink->to_string ? "fmt.Sprintf: %%f requires a float argument"
                                      : "fmt.Printf: %%f requires a float argument");
        return false;
    }
    LLVMValueRef w = (kind == TYPE_FLOAT32)
        ? LLVMBuildFPExt(c->builder, arg->val->llvm_value,
                         LLVMDoubleTypeInContext(c->context), "fpext")
        : arg->val->llvm_value;
    // %f is six digits after the point, as in Go.
    LLVMValueRef format_fn = LLVMGetNamedFunction(c->module, "goo_format_float");
    if (!format_fn) {
        codegen_error(c, arg->pos, "goo_format_float not found in module");
        return false;
    }
    LLVMTypeRef i32t = LLVMInt32TypeInContext(c->context);
    LLVMValueRef f_args[] = { w, LLVMConstInt(i32t, 'f', 0), LLVMConstInt(i32t, 6, 0),
                              fmt_float_bits(c, kind) };
    LLVMValueRef f_str = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(format_fn),
                                        format_fn, f_args, 4, "pf_float");
    format_sink_string(sink, f_str);
    return true;
}

// %t — boolean ("true"/"false")
static bool format_verb_t(FormatSink* sink, const FormatArg* arg) {
    if (arg->kind != TYPE_BOOL) {
        codegen_error(sink->c, arg->pos,
                      sink->to_string ? "fmt.Sprintf: %%t requires a bool argument"
                                      : "fmt.Printf: %%t requires a bool argument");
        return false;
    }
    format_bool_value(sink, arg);
    return true;
}

// %v of a float, in the shortest form.
static void format_v_float(FormatSink* sink, const FormatArg* arg) {
    CodeGenerator* c = sink->c;
    LLVMValueRef w = (arg->kind == TYPE_FLOAT32)
        ? LLVMBuildFPExt(c->builder, arg->val->llvm_value,
                         LLVMDoubleTypeInContext(c->context), "fpext")
        : arg->val->llvm_value;
    LLVMValueRef args[] = { w, fmt_float_bits(c, arg->kind) };
    const FormatValue how = { sink->print_float_fn, sink->float_to_str_fn, "sp_float" };
    format_sink_value(sink, &how, args, 2);
}

// %v of a struct / pointer-to-struct / slice / array. Printf mode reuses the
// recursive print-based formatter shared with fmt.Println
// (codegen_emit_fmt_value -> {f0 f1} / &{...} / [e0 e1]). The other modes use
// the string-building counterpart (codegen_build_fmt_value_string), because the
// first helper PRINTS rather than accumulating a goo_string.
static bool format_v_composite(FormatSink* sink, const FormatArg* arg) {
    Type* type = arg->val->goo_type;
    if (!sink->to_string) {
        return codegen_emit_fmt_value(sink->c, sink->tc, arg->val->llvm_value,
                                      type, 0, arg->pos, 1) != 0;
    }
    sink->acc = codegen_build_fmt_value_string(sink->c, sink->tc, sink->acc,
                                               arg->val->llvm_value, type, 0, arg->pos, 1);
    return sink->acc != NULL;
}

// %v — default format: dispatch on arg kind, matching Println's dispatch.
static bool format_verb_v(FormatSink* sink, const FormatArg* arg) {
    CodeGenerator* c = sink->c;
    const TypeKind kind = arg->kind;
    const Type* type = arg->val->goo_type;
    if (type_is_error(type)) {
        // error: not one of the primitive kinds below, so it must be
        // special-cased first — same display shape as Println's error case,
        // shared via codegen_error_display_string.
        LLVMValueRef disp = codegen_error_display_string(c, arg->val->llvm_value, arg->pos);
        if (!disp) {
            return false;
        }
        format_sink_string(sink, disp);
        return true;
    }
    if (kind == TYPE_STRING) {
        format_sink_string(sink, arg->val->llvm_value);
        return true;
    }
    if (kind == TYPE_INT8 || kind == TYPE_INT16 || kind == TYPE_INT32 || kind == TYPE_INT64) {
        LLVMValueRef w = LLVMBuildSExt(c->builder, arg->val->llvm_value,
                                       LLVMInt64TypeInContext(c->context), "sext");
        LLVMValueRef args[] = { w };
        const FormatValue how = { sink->print_int_fn, sink->int_to_str_fn, "sp_int" };
        format_sink_value(sink, &how, args, 1);
        return true;
    }
    if (kind == TYPE_BOOL) {
        format_bool_value(sink, arg);
        return true;
    }
    if (kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64) {
        format_v_float(sink, arg);
        return true;
    }
    if (kind == TYPE_INTERFACE) {
        return format_interface(sink, arg);
    }
    const bool is_struct_pointer = (kind == TYPE_POINTER) && type &&
        type->data.pointer.pointee_type &&
        (type->data.pointer.pointee_type->kind == TYPE_STRUCT);
    if (kind == TYPE_STRUCT || is_struct_pointer || kind == TYPE_SLICE || kind == TYPE_ARRAY) {
        return format_v_composite(sink, arg);
    }
    codegen_error(c, arg->pos,
                  sink->to_string
                  ? "fmt.Sprintf: %%v: unsupported argument type "
                    "(only string, integer, bool, float, struct, "
                    "pointer-to-struct, slice, array supported in v1)"
                  : "fmt.Printf: %%v: unsupported argument type "
                    "(only string, integer, bool, float, struct, "
                    "pointer-to-struct, slice, array supported in v1)");
    return false;
}

// %w — wrap an error (fmt.Errorf only). Renders the wrapped error's message like
// %v AND records its handle as the cause via wrap_out.
static bool format_verb_w(FormatSink* sink, const FormatArg* arg) {
    CodeGenerator* c = sink->c;
    if (!sink->wrap_out) {
        codegen_error(c, arg->pos, "fmt: %%w is only valid in fmt.Errorf");
        return false;
    }
    if (!type_is_error(arg->val->goo_type)) {
        codegen_error(c, arg->pos, "fmt.Errorf: %%w requires an error argument");
        return false;
    }
    if (*sink->wrap_out) {
        codegen_error(c, arg->pos, "fmt.Errorf: multiple %%w not supported (v1)");
        return false;
    }
    LLVMValueRef disp = codegen_error_display_string(c, arg->val->llvm_value, arg->pos);
    if (!disp) {
        return false;
    }
    format_sink_string(sink, disp);
    // Record the wrapped error's handle (field 1 of the loaded nullable) as the cause.
    *sink->wrap_out = LLVMBuildExtractValue(c->builder, arg->val->llvm_value, 1, "w.cause");
    return true;
}

// One verb of the format string with its argument.
static bool format_verb(FormatSink* sink, char verb, const FormatArg* arg) {
    // %v and %s call String() on a Stringer (Go's handleMethods).
    if (verb == 'v' || verb == 's') {
        LLVMValueRef sdisp = codegen_stringer_string(sink->c, sink->tc, arg->val->llvm_value,
                                                     arg->val->goo_type, arg->pos);
        if (sdisp) {
            format_sink_string(sink, sdisp);
            return true;
        }
    }
    if (verb == 'd') {
        return format_verb_d(sink, arg);
    }
    if (verb == 's') {
        return format_verb_s(sink, arg);
    }
    if (verb == 'f') {
        return format_verb_f(sink, arg);
    }
    if (verb == 't') {
        return format_verb_t(sink, arg);
    }
    if (verb == 'v') {
        return format_verb_v(sink, arg);
    }
    if (verb == 'w') {
        return format_verb_w(sink, arg);
    }
    codegen_error(sink->c, sink->call_pos,
                  sink->to_string
                  ? "fmt.Sprintf: unknown format verb '%%%c'"
                  : "fmt.Printf: unknown format verb '%%%c'",
                  verb);
    return false;
}

// Evaluates the argument of one verb, and gives its text to the sink.
static bool format_argument(FormatSink* sink, char verb, ASTNode* node) {
    CodeGenerator* c = sink->c;
    ValueInfo* arg_val = codegen_generate_expression(c, sink->tc, node);
    if (!arg_val) {
        return false;
    }

    // Load through lvalue (field/index selectors arrive as address + is_lvalue).
    if (arg_val->is_lvalue && arg_val->goo_type) {
        LLVMTypeRef at = codegen_type_to_llvm(c, arg_val->goo_type);
        if (at) {
            arg_val->llvm_value = LLVMBuildLoad2(c->builder, at,
                                                 arg_val->llvm_value, "pf_load");
            arg_val->is_lvalue = 0;
        }
    }

    const FormatArg arg = {
        .val = arg_val,
        .kind = arg_val->goo_type ? arg_val->goo_type->kind : TYPE_VOID,
        .pos = node->pos,
    };
    const bool ok = format_verb(sink, verb, &arg);
    value_info_free(arg_val);
    return ok;
}

// Walks the format string and gives each piece to the sink. *cursor is the next
// argument for a verb. chunk has room for the whole format string.
static bool format_walk(FormatSink* sink, const LiteralNode* format,
                        ASTNode** cursor, char* chunk) {
    const char* fmt_str = format->value;
    const size_t fmt_len = format->length;  // not strlen: a zero byte is ordinary text
    size_t chunk_len = 0;  // literal (non-verb) characters not yet given to the sink

    for (size_t i = 0; i <= fmt_len; i++) {
        const bool at_end = i == fmt_len;

        // Accumulate non-verb characters into the current literal chunk.
        // Escapes are already processed by the lexer so this is pure byte-copy.
        if (!at_end && fmt_str[i] != '%') {
            chunk[chunk_len++] = fmt_str[i];
            continue;
        }

        format_flush(sink, chunk, chunk_len);
        chunk_len = 0;

        if (at_end) {
            break;
        }

        // A '%': consume the verb character.
        i++;
        if (i >= fmt_len) {
            codegen_error(sink->c, sink->call_pos,
                          sink->to_string
                          ? "fmt.Sprintf: trailing '%%' with no verb at end of format string"
                          : "fmt.Printf: trailing '%%' with no verb at end of format string");
            return false;
        }
        const char verb = fmt_str[i];

        if (verb == '%') {
            format_percent(sink);
            continue;
        }

        // Every other verb consumes one argument from the caller's list.
        if (!*cursor) {
            codegen_error(sink->c, sink->call_pos,
                          sink->to_string
                          ? "fmt.Sprintf: too few arguments for format string"
                          : "fmt.Printf: too few arguments for format string");
            return false;
        }
        if (!format_argument(sink, verb, *cursor)) {
            return false;
        }
        *cursor = (*cursor)->next;
    }
    return true;
}

// fmt_emit_segments: the format-string walker of fmt.Printf, fmt.Sprintf and
// fmt.Errorf. The text goes to the sink: Printf prints each piece, and the other
// two leave the built goo_string_t in sink->acc.
//
// Parameters:
//   sink   — the sink, with c, tc, to_string, call_pos and wrap_out set
//   format — the format string literal, with its escapes already processed
//   args   — the ASTNode list of verb arguments (format arg NOT included)
//
// Returns false after codegen_error on any mismatch.
static bool fmt_emit_segments(FormatSink* sink, const LiteralNode* format, ASTNode* args) {
    if (!format_sink_open(sink)) {
        return false;
    }

    char* chunk = malloc(format->length + 1);
    if (!chunk) {
        codegen_error(sink->c, sink->call_pos,
                      sink->to_string ? "fmt.Sprintf: out of memory"
                                      : "fmt.Printf: out of memory");
        return false;
    }
    ASTNode* arg_cursor = args;  // next verb argument to consume
    const bool ok = format_walk(sink, format, &arg_cursor, chunk);
    free(chunk);
    if (!ok) {
        return false;
    }

    // Reject excess arguments not consumed by any verb.
    if (arg_cursor) {
        codegen_error(sink->c, arg_cursor->pos,
                      sink->to_string
                      ? "fmt.Sprintf: too many arguments for format string"
                      : "fmt.Printf: too many arguments for format string");
        return false;
    }

    return true;
}
#endif

// codegen_generate_printf_call: entry point for fmt.Printf.  Validates that the
// first argument is a compile-time string literal, then delegates to the shared
// fmt_emit_segments walker (to_string false) to emit goo_print* calls for each
// literal chunk and format verb.
ValueInfo* codegen_generate_printf_call(CodeGenerator* codegen,
                                         TypeChecker* checker,
                                         ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // First argument must be a string literal — Printf is a compile-time
    // format walker, not a runtime sprintf.
    ASTNode* fmt_arg = call->args;
    if (!fmt_arg ||
        fmt_arg->type != AST_LITERAL ||
        ((LiteralNode*)fmt_arg)->literal_type != TOKEN_STRING) {
        codegen_error(codegen, expr->pos,
                      "fmt.Printf: format must be a string literal");
        return NULL;
    }

    const LiteralNode* format = (const LiteralNode*)fmt_arg;

    // Walk the format string, emitting print calls for each segment.
    // Pass fmt_arg->next so the walker sees only the verb arguments.
    FormatSink sink = { .c = codegen, .tc = checker, .to_string = false, .call_pos = expr->pos };
    if (!fmt_emit_segments(&sink, format, fmt_arg->next)) {
        return NULL;
    }

    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}

// codegen_generate_sprintf_call: entry point for fmt.Sprintf.  Validates that
// the first argument is a compile-time string literal, then delegates to the
// shared fmt_emit_segments walker (to_string true) to accumulate a goo_string_t
// result via goo_string_concat.  Returns a ValueInfo of TYPE_STRING.
ValueInfo* codegen_generate_sprintf_call(CodeGenerator* codegen,
                                          TypeChecker* checker,
                                          ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // First argument must be a string literal — Sprintf is a compile-time
    // format walker that builds the string at codegen time, not at runtime.
    ASTNode* fmt_arg = call->args;
    if (!fmt_arg ||
        fmt_arg->type != AST_LITERAL ||
        ((LiteralNode*)fmt_arg)->literal_type != TOKEN_STRING) {
        codegen_error(codegen, expr->pos,
                      "fmt.Sprintf: format must be a string literal");
        return NULL;
    }

    const LiteralNode* format = (const LiteralNode*)fmt_arg;

    // Walk the format string, accumulating a goo_string_t.
    FormatSink sink = { .c = codegen, .tc = checker, .to_string = true, .call_pos = expr->pos };
    if (!fmt_emit_segments(&sink, format, fmt_arg->next)) {
        return NULL;
    }

    return value_info_new(NULL, sink.acc, type_checker_get_builtin(checker, TYPE_STRING));
#endif
}

// fmt.Sprint(args...) -> string. The string-returning counterpart to fmt.Print:
// operands are formatted via the string-building helper
// codegen_build_fmt_value_string (scalars, structs, pointers-to-struct), with
// Go's Sprint spacing rule — a space is inserted between two adjacent operands
// only when NEITHER is a string — and no trailing newline.
ValueInfo* codegen_generate_fmt_sprint_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;

    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) { codegen_error(codegen, expr->pos, "goo_string_concat not found in module"); return NULL; }
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    LLVMValueRef acc = fmt_sprintf_lit(codegen, string_llvm, "");  // empty goo_string
    int first = 1, prev_is_string = 0;
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) { codegen_error(codegen, expr->pos, "Failed to generate argument for fmt.Sprint"); return NULL; }
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) { arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "sprint_arg"); arg_val->is_lvalue = 0; }
        }
        int is_string = arg_val->goo_type && arg_val->goo_type->kind == TYPE_STRING;
        if (!first && !prev_is_string && !is_string) {
            LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
            LLVMValueRef ca[] = { acc, sp };
            acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, ca, 2, "sprint_sep");
        }
        acc = codegen_build_fmt_value_string(codegen, checker, acc, arg_val->llvm_value, arg_val->goo_type, 0, a->pos, 1);
        if (!acc) { value_info_free(arg_val); return NULL; }
        prev_is_string = is_string; first = 0;
        value_info_free(arg_val);
    }
    return value_info_new(NULL, acc, type_checker_get_builtin(checker, TYPE_STRING));
#endif
}

// fmt.Sprintln(args...) -> string. The string-returning counterpart to
// fmt.Println: operands are ALWAYS space-separated with a trailing newline.
ValueInfo* codegen_generate_fmt_sprintln_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;

    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) { codegen_error(codegen, expr->pos, "goo_string_concat not found in module"); return NULL; }
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    LLVMValueRef acc = fmt_sprintf_lit(codegen, string_llvm, "");
    int first = 1;
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) { codegen_error(codegen, expr->pos, "Failed to generate argument for fmt.Sprintln"); return NULL; }
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) { arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "sprintln_arg"); arg_val->is_lvalue = 0; }
        }
        if (!first) {
            LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
            LLVMValueRef ca[] = { acc, sp };
            acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, ca, 2, "sprintln_sep");
        }
        acc = codegen_build_fmt_value_string(codegen, checker, acc, arg_val->llvm_value, arg_val->goo_type, 0, a->pos, 1);
        if (!acc) { value_info_free(arg_val); return NULL; }
        first = 0;
        value_info_free(arg_val);
    }
    LLVMValueRef nl = fmt_sprintf_lit(codegen, string_llvm, "\n");
    LLVMValueRef ca[] = { acc, nl };
    acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, ca, 2, "sprintln_nl");
    return value_info_new(NULL, acc, type_checker_get_builtin(checker, TYPE_STRING));
#endif
}

// codegen_generate_errorf_call: entry point for fmt.Errorf. Mirrors
// codegen_generate_sprintf_call (compile-time format walker via
// fmt_emit_segments, to_string true) to build a goo_string_t message, then
// boxes it into a heap goo_error via goo_error_from_string and wraps the
// resulting handle into the nullable error representation, matching the
// errors.New boxing path.
ValueInfo* codegen_generate_errorf_call(CodeGenerator* codegen,
                                        TypeChecker* checker,
                                        ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;
    ASTNode* fmt_arg = call->args;
    if (!fmt_arg || fmt_arg->type != AST_LITERAL ||
        ((LiteralNode*)fmt_arg)->literal_type != TOKEN_STRING) {
        codegen_error(codegen, expr->pos, "fmt.Errorf: format must be a string literal");
        return NULL;
    }
    const LiteralNode* format = (const LiteralNode*)fmt_arg;
    LLVMValueRef cause = NULL;
    FormatSink sink = { .c = codegen, .tc = checker, .to_string = true, .call_pos = expr->pos,
                        .wrap_out = &cause };
    if (!fmt_emit_segments(&sink, format, fmt_arg->next)) {
        return NULL;
    }
    LLVMValueRef msg_str = sink.acc;
    LLVMValueRef handle;
    if (cause) {
        LLVMValueRef wrap_fn = LLVMGetNamedFunction(codegen->module, "goo_error_wrap");
        if (!wrap_fn) { codegen_error(codegen, expr->pos, "goo_error_wrap not found in module"); return NULL; }
        LLVMValueRef wargs[] = { msg_str, cause };
        handle = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(wrap_fn), wrap_fn, wargs, 2, "errorf_wrap");
    } else {
        LLVMValueRef from_str = LLVMGetNamedFunction(codegen->module, "goo_error_from_string");
        if (!from_str) { codegen_error(codegen, expr->pos, "goo_error_from_string not found in module"); return NULL; }
        LLVMValueRef bargs[] = { msg_str };
        handle = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(from_str), from_str, bargs, 1, "errorf_box");
    }
    Type* err_type = type_checker_error_type(checker);
    LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
    LLVMValueRef err_val = LLVMGetUndef(err_llvm);
    err_val = LLVMBuildInsertValue(codegen->builder, err_val,
        codegen_nullable_flag_const(codegen, 0), 0, "ef.has_value");
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, handle, 1, "ef.ptr");
    return value_info_new(NULL, err_val, err_type);
#endif
}
