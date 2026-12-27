#include "codegen.h"
#include <string.h>
#include <stdlib.h>

#if LLVM_AVAILABLE

// Runtime function metadata
typedef struct {
    const char* name;
    LLVMTypeRef return_type;
    LLVMTypeRef* param_types;
    unsigned param_count;
    LLVMValueRef function;
} RuntimeFunction;

// Runtime function table
static RuntimeFunction* runtime_functions = NULL;
static size_t runtime_function_count = 0;
static size_t runtime_function_capacity = 0;

// Helper to add a runtime function to the table
static void add_runtime_function(CodeGenerator* codegen, const char* name, 
                                LLVMTypeRef return_type, LLVMTypeRef* param_types, 
                                unsigned param_count) {
    if (runtime_function_count >= runtime_function_capacity) {
        runtime_function_capacity = runtime_function_capacity ? runtime_function_capacity * 2 : 16;
        runtime_functions = xrealloc(runtime_functions, 
                                     sizeof(RuntimeFunction) * runtime_function_capacity);
    }
    
    RuntimeFunction* func = &runtime_functions[runtime_function_count++];
    func->name = name;
    func->return_type = return_type;
    func->param_count = param_count;
    
    if (param_count > 0) {
        func->param_types = xmalloc(sizeof(LLVMTypeRef) * param_count);
        memcpy(func->param_types, param_types, sizeof(LLVMTypeRef) * param_count);
    } else {
        func->param_types = NULL;
    }
    
    // Create the function type and declare it
    LLVMTypeRef func_type = LLVMFunctionType(return_type, param_types, param_count, 0);
    func->function = LLVMAddFunction(codegen->module, name, func_type);
}

// arc-17: apply a bare function-index enum attribute (no int/string value —
// noreturn/cold/nounwind are all this shape) to a declared runtime function.
// LLVM's C API has no convenience wrapper for "look up a well-known
// attribute kind by name and slap it on a function" — this is that missing
// helper, scoped to this file since it is the only caller (the runtime
// fail-path declarations below). LLVMAttributeFunctionIndex is the
// documented "apply to the function itself, not a param/return slot" index.
static void add_fn_attr(LLVMContextRef ctx, LLVMValueRef fn, const char* kind_name) {
    unsigned kind_id = LLVMGetEnumAttributeKindForName(kind_name, strlen(kind_name));
    LLVMAttributeRef attr = LLVMCreateEnumAttribute(ctx, kind_id, 0);
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex, attr);
}

LLVMValueRef codegen_declare_runtime_functions(CodeGenerator* codegen) {
    if (!codegen) return NULL;
    
    // Basic types
    LLVMTypeRef void_type = LLVMVoidTypeInContext(codegen->context);
    LLVMTypeRef i8_type = LLVMInt8TypeInContext(codegen->context);
    LLVMTypeRef i32_type = LLVMInt32TypeInContext(codegen->context);
    LLVMTypeRef i64_type __attribute__((unused)) = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef ptr_type = LLVMPointerType(i8_type, 0);
    LLVMTypeRef size_type = LLVMInt64TypeInContext(codegen->context);  // size_t
    
    // goo_string_t type (struct { char* data, size_t length })
    LLVMTypeRef string_types[] = { ptr_type, size_type };
    LLVMTypeRef string_type = LLVMStructTypeInContext(codegen->context, string_types, 2, 0);
    
    // goo_slice_t type (struct { void* data, size_t length, size_t capacity }).
    // This now matches codegen's TYPE_SLICE layout exactly (see
    // src/codegen/type_mapping.c), so slice values flow between Goo code and
    // the runtime — including []string from strings.Split/Join — with no
    // conversion.
    LLVMTypeRef slice_types[] = { ptr_type, size_type, size_type };
    LLVMTypeRef slice_type = LLVMStructTypeInContext(codegen->context, slice_types, 3, 0);

    // Program initialization
    // void goo_init(int argc, char** argv)
    {
        LLVMTypeRef params[] = { i32_type, LLVMPointerType(ptr_type, 0) };
        add_runtime_function(codegen, "goo_init", void_type, params, 2);
    }
    
    // void goo_exit(int code)
    {
        LLVMTypeRef params[] = { i32_type };
        add_runtime_function(codegen, "goo_exit", void_type, params, 1);
    }

    // `goo test` runtime (src/runtime/testing.c). Declared here rather than
    // lazily at each call site so codegen_generate_stdlib_call — which requires
    // the symbol to already exist in the module — can lower testing.Summary.
    {
        // Reuse this file's own goo_string_t layout so the declaration cannot
        // disagree with the one the call sites build.
        LLVMTypeRef str_ty = string_type;
        // void goo_testing_run(goo_string_t name, void (*fn)(void*,void*), void* env)
        LLVMTypeRef run_params[] = { str_ty, ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_testing_run", void_type, run_params, 3);
        // void goo_testing_fail(void* t)
        LLVMTypeRef fail_params[] = { ptr_type };
        add_runtime_function(codegen, "goo_testing_fail", void_type, fail_params, 1);
        // void goo_testing_failnow(void* t)  — marks failed and stops the test
        add_runtime_function(codegen, "goo_testing_failnow", void_type, fail_params, 1);
        // void goo_testing_log(void* t, goo_string_t file, int64_t line, goo_string_t msg)
        LLVMTypeRef log_params[] = { ptr_type, str_ty, i64_type, str_ty };
        add_runtime_function(codegen, "goo_testing_log", void_type, log_params, 4);
        // void goo_testing_summary(void)
        add_runtime_function(codegen, "goo_testing_summary", void_type, NULL, 0);
    }
    
    // Memory management
    // void* goo_alloc(size_t size)
    {
        LLVMTypeRef params[] = { size_type };
        add_runtime_function(codegen, "goo_alloc", ptr_type, params, 1);
    }
    
    // void* goo_realloc(void* ptr, size_t size)
    {
        LLVMTypeRef params[] = { ptr_type, size_type };
        add_runtime_function(codegen, "goo_realloc", ptr_type, params, 2);
    }

    // Arena allocator (bump allocator; src/runtime/arena.c). Registered up
    // front like every other runtime extern in this file, even though
    // codegen doesn't emit calls to goo_arena_new/goo_arena_free yet — the
    // arena-region routing task (codegen_emit_alloc, codegen.c) needs
    // goo_arena_alloc declared into the module now, and goo_arena_new/
    // goo_arena_free are declared alongside it for consistency ahead of the
    // `arena{}` block-lowering follow-up that will call them.
    // GooArena* goo_arena_new(size_t initial_size)  [opaque handle as i8*]
    {
        LLVMTypeRef params[] = { size_type };
        add_runtime_function(codegen, "goo_arena_new", ptr_type, params, 1);
    }
    // void* goo_arena_alloc(GooArena* a, size_t size)  [handle passed as i8*]
    {
        LLVMTypeRef params[] = { ptr_type, size_type };
        add_runtime_function(codegen, "goo_arena_alloc", ptr_type, params, 2);
    }
    // void goo_arena_free(GooArena* a)  [handle passed as i8*]
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_arena_free", void_type, params, 1);
    }

    // File I/O backing for os.ReadByte / os.FileSize.
    // Scalar signatures only (char*/int) so they cross the Goo<->C ABI cleanly.
    // The path is a (char*, length) pair: a substring has no NUL after it (#529).
    // int goo_sys_read_byte(const char* path, int64_t path_len, int64_t offset)
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context), LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_sys_read_byte", i32_type, params, 3);
    }
    // int64_t goo_sys_file_size(const char* path, int64_t path_len)
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_sys_file_size", LLVMInt64TypeInContext(codegen->context), params, 2);
    }
    
    // void goo_free(void* ptr)
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_free", void_type, params, 1);
    }
    
    // Error handling
    // void goo_panic(const char* message)
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_panic", void_type, params, 1);
    }
    
    // void goo_panic_n(const char* message, int64_t len) — panic(string): the
    // length keeps a substring from printing the rest of its parent (#529).
    {
        LLVMTypeRef params[] = { ptr_type, i64_type };
        add_runtime_function(codegen, "goo_panic_n", void_type, params, 2);
    }

    // goo_error_t* goo_new_error(const char* message)
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_new_error", ptr_type, params, 1);
    }
    
    // I/O functions
    // void goo_print(const char* message)
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_print", void_type, params, 1);
    }
    
    // void goo_println(const char* message)
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_println", void_type, params, 1);
    }
    
    // void goo_print_string(goo_string_t str)
    {
        LLVMTypeRef params[] = { string_type };
        add_runtime_function(codegen, "goo_print_string", void_type, params, 1);
    }
    
    // void goo_println_string(goo_string_t str)
    {
        LLVMTypeRef params[] = { string_type };
        add_runtime_function(codegen, "goo_println_string", void_type, params, 1);
    }

    // void goo_println_int(int64_t value) — Println dispatch target for any
    // signed integer; codegen sign-extends narrower int types to i64.
    {
        LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_println_int", void_type, params, 1);
    }

    // void goo_println_bool(int value) — i1 zero-extended to i32 at the call site.
    {
        LLVMTypeRef params[] = { LLVMInt32TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_println_bool", void_type, params, 1);
    }

    // void goo_println_float(double value) — f32 promoted to f64 at the call site.
    {
        LLVMTypeRef params[] = { LLVMDoubleTypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_println_float", void_type, params, 1);
    }

    // Print-without-newline variants. The variadic fmt.Println codegen
    // emits one print-no-newline per arg, then a single goo_println("")
    // for the trailing newline. Same width semantics as their println
    // siblings (sext to i64 for ints, zext to i32 for bools, fpext to
    // f64 for floats).
    {
        LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_print_int", void_type, params, 1);
    }
    {
        // Unsigned integer printers (uint/uint8/16/32/64, byte): value is
        // zero-extended to u64 before the call so magnitudes above INT64_MAX
        // print correctly (the signed printer would show them negative).
        LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_print_uint", void_type, params, 1);
        add_runtime_function(codegen, "goo_println_uint", void_type, params, 1);
    }
    {
        LLVMTypeRef params[] = { LLVMInt32TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_print_bool", void_type, params, 1);
    }
    {
        LLVMTypeRef params[] = { LLVMDoubleTypeInContext(codegen->context),
                                 LLVMInt32TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_print_float", void_type, params, 2);
    }
    
    // String operations
    // goo_string_t goo_string_new(const char* data)
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_string_new", string_type, params, 1);
    }
    
    // goo_string_t goo_string_concat(goo_string_t a, goo_string_t b)
    {
        LLVMTypeRef params[] = { string_type, string_type };
        add_runtime_function(codegen, "goo_string_concat", string_type, params, 2);
    }
    
    // void goo_string_free(goo_string_t str)
    {
        LLVMTypeRef params[] = { string_type };
        add_runtime_function(codegen, "goo_string_free", void_type, params, 1);
    }

    // P1-1: int goo_string_eq(goo_string_t a, goo_string_t b) — value equality.
    {
        LLVMTypeRef params[] = { string_type, string_type };
        add_runtime_function(codegen, "goo_string_eq", i32_type, params, 2);
    }

    // P1-2: int goo_string_cmp(goo_string_t a, goo_string_t b) — returns -1/0/1.
    {
        LLVMTypeRef params[] = { string_type, string_type };
        add_runtime_function(codegen, "goo_string_cmp", i32_type, params, 2);
    }

    // Scalar-to-string converters used by fmt.Sprintf / strconv.
    // goo_string_t goo_int_to_string(int64_t value)
    {
        LLVMTypeRef params[] = { i64_type };
        add_runtime_function(codegen, "goo_int_to_string", string_type, params, 1);
    }
    // goo_string_t goo_uint_to_string(uint64_t value)
    {
        LLVMTypeRef params[] = { i64_type };
        add_runtime_function(codegen, "goo_uint_to_string", string_type, params, 1);
    }
    // goo_string_t goo_float_to_string(double value, int32_t bits)
    {
        LLVMTypeRef params[] = { LLVMDoubleTypeInContext(codegen->context),
                                 LLVMInt32TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_float_to_string", string_type, params, 2);
    }
    // goo_string_t goo_format_float(double v, int32_t fmt, int32_t prec, int32_t bits)
    {
        LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
        LLVMTypeRef params[] = { LLVMDoubleTypeInContext(codegen->context), i32, i32, i32 };
        add_runtime_function(codegen, "goo_format_float", string_type, params, 4);
    }
    // goo_string_t goo_bool_to_string(int value)
    {
        LLVMTypeRef params[] = { i32_type };
        add_runtime_function(codegen, "goo_bool_to_string", string_type, params, 1);
    }
    // int goo_string_to_int(goo_string_t s, int64_t* out)
    {
        LLVMTypeRef params[] = { string_type, LLVMPointerType(i64_type, 0) };
        add_runtime_function(codegen, "goo_string_to_int", i32_type, params, 2);
    }

    // goo_error_t* goo_error_from_string(goo_string_t msg)  [handle returned as i8*]
    {
        LLVMTypeRef params[] = { string_type };
        add_runtime_function(codegen, "goo_error_from_string", ptr_type, params, 1);
    }
    // goo_string_t goo_error_message(goo_error_t* e)  [handle passed as i8*]
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_error_message", string_type, params, 1);
    }
    // goo_error_t* goo_error_wrap(goo_string_t msg, goo_error_t* cause)  [handle in/out as i8*]
    {
        LLVMTypeRef params[] = { string_type, ptr_type };
        add_runtime_function(codegen, "goo_error_wrap", ptr_type, params, 2);
    }
    // goo_error_t* goo_error_unwrap(goo_error_t* e)  [handle in/out as i8*]
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_error_unwrap", ptr_type, params, 1);
    }
    // int goo_error_is(goo_error_t* err, goo_error_t* target)  [handles as i8*]
    {
        LLVMTypeRef params[] = { ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_error_is",
                             LLVMInt32TypeInContext(codegen->context), params, 2);
    }

    // Stdlib package backings
    // Every string parameter below is a (const char*, int64_t) pair: a
    // substring has no NUL byte after it, so the runtime needs the length
    // (issue #529).
    // int goo_strings_contains(const char* haystack, int64_t haystack_len,
    //                          const char* needle, int64_t needle_len)
    {
        LLVMTypeRef params[] = { ptr_type, i64_type, ptr_type, i64_type };
        add_runtime_function(codegen, "goo_strings_contains",
                             LLVMInt32TypeInContext(codegen->context), params, 4);
    }

    // goo_string_t goo_strings_to_upper/to_lower/trim_space(const char* s, int64_t len)
    {
        LLVMTypeRef params[] = { ptr_type, i64_type };
        add_runtime_function(codegen, "goo_strings_to_upper", string_type, params, 2);
        add_runtime_function(codegen, "goo_strings_to_lower", string_type, params, 2);
        add_runtime_function(codegen, "goo_strings_trim_space", string_type, params, 2);
    }

    // void goo_strings_split(goo_slice_t* out, const char* s, int64_t s_len,
    //                        const char* sep, int64_t sep_len)
    // The []string result crosses by pointer (out-param); see the ABI note
    // on goo_strings_split in include/runtime.h.
    {
        LLVMTypeRef params[] = { LLVMPointerType(slice_type, 0), ptr_type, i64_type,
                                 ptr_type, i64_type };
        add_runtime_function(codegen, "goo_strings_split", void_type, params, 5);
    }

    // goo_error_t* goo_os_write_file(const char* path, int64_t path_len,
    //                                const goo_slice_t* data, int64_t perm)
    //                                [handle returned as i8*]
    {
        LLVMTypeRef params[] = { ptr_type, i64_type, LLVMPointerType(slice_type, 0), i64_type };
        add_runtime_function(codegen, "goo_os_write_file", ptr_type, params, 4);
    }

    // goo_string_t goo_strings_join(const goo_slice_t* parts, const char* sep,
    //                               int64_t sep_len)
    {
        LLVMTypeRef params[] = { LLVMPointerType(slice_type, 0), ptr_type, i64_type };
        add_runtime_function(codegen, "goo_strings_join", string_type, params, 3);
    }

    // goo_string_t goo_os_getenv(const char* name, int64_t name_len)
    {
        LLVMTypeRef params[] = { ptr_type, i64_type };
        add_runtime_function(codegen, "goo_os_getenv", string_type, params, 2);
    }

    // os.ReadFile(string) ![]byte / os.ReadLine() !string (P4.8): same
    // ok-flag + out-param shape as goo_string_to_int above.
    // int goo_os_read_file(const char* path, int64_t path_len, goo_string_t* out)
    {
        LLVMTypeRef params[] = { ptr_type, i64_type, LLVMPointerType(string_type, 0) };
        add_runtime_function(codegen, "goo_os_read_file", i32_type, params, 3);
    }
    // int goo_os_read_line(goo_string_t* out)
    {
        LLVMTypeRef params[] = { LLVMPointerType(string_type, 0) };
        add_runtime_function(codegen, "goo_os_read_line", i32_type, params, 1);
    }

    // M2-B1 far transport (far_transport.h): ok-flag + out-param shims.
    // int goo_far_listen(const char* url, int64_t url_len, int64_t* out, goo_string_t* err)
    // int goo_far_dial(const char* url, int64_t url_len, int64_t* out, goo_string_t* err)
    // void goo_far_send_f64(int64_t, double)
    // int goo_far_recv_f64(int64_t, double* out, goo_string_t* err)
    // void goo_far_close(int64_t)
    // void goo_far_close_after_peer(int64_t)
    {
        LLVMTypeRef dbl = LLVMDoubleTypeInContext(codegen->context);
        LLVMTypeRef listen_dial_params[] = { ptr_type, i64_type, LLVMPointerType(i64_type, 0),
                                              LLVMPointerType(string_type, 0) };
        add_runtime_function(codegen, "goo_far_listen", i32_type, listen_dial_params, 4);
        add_runtime_function(codegen, "goo_far_dial", i32_type, listen_dial_params, 4);

        LLVMTypeRef send_f64_params[] = { i64_type, dbl };
        add_runtime_function(codegen, "goo_far_send_f64", void_type, send_f64_params, 2);

        LLVMTypeRef recv_f64_params[] = { i64_type, LLVMPointerType(dbl, 0),
                                           LLVMPointerType(string_type, 0) };
        add_runtime_function(codegen, "goo_far_recv_f64", i32_type, recv_f64_params, 3);

        LLVMTypeRef close_params[] = { i64_type };
        add_runtime_function(codegen, "goo_far_close", void_type, close_params, 1);
        add_runtime_function(codegen, "goo_far_close_after_peer", void_type, close_params, 1);
    }

    // void goo_os_args_init(int argc, char** argv) — called once from the
    // generated executable's entry (is_entry_main prologue, function_codegen.c).
    {
        LLVMTypeRef params[] = { i32_type, LLVMPointerType(ptr_type, 0) };
        add_runtime_function(codegen, "goo_os_args_init", void_type, params, 2);
    }
    // void goo_os_args(goo_slice_t* out) — os.Args ([]string); by-pointer
    // result, same ABI note as goo_strings_split above.
    {
        LLVMTypeRef params[] = { LLVMPointerType(slice_type, 0) };
        add_runtime_function(codegen, "goo_os_args", void_type, params, 1);
    }

    // double goo_math_sqrt/abs/exp/log(double), goo_math_pow/min/max(double, double)
    {
        LLVMTypeRef dbl = LLVMDoubleTypeInContext(codegen->context);
        LLVMTypeRef unary[] = { dbl };
        LLVMTypeRef binary[] = { dbl, dbl };
        add_runtime_function(codegen, "goo_math_sqrt", dbl, unary, 1);
        add_runtime_function(codegen, "goo_math_abs", dbl, unary, 1);
        add_runtime_function(codegen, "goo_math_exp", dbl, unary, 1);
        add_runtime_function(codegen, "goo_math_log", dbl, unary, 1);
        add_runtime_function(codegen, "goo_math_sin", dbl, unary, 1);
        add_runtime_function(codegen, "goo_math_cos", dbl, unary, 1);
        add_runtime_function(codegen, "goo_math_pow", dbl, binary, 2);
        add_runtime_function(codegen, "goo_math_min", dbl, binary, 2);
        add_runtime_function(codegen, "goo_math_max", dbl, binary, 2);
    }

    // The qsim shim (include/qsim.h). Every Goo `int` is an i64 here, and
    // theta is a double. All scalars, so no argument is retained.
    {
        LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
        LLVMTypeRef dbl = LLVMDoubleTypeInContext(codegen->context);
        LLVMTypeRef void_t = LLVMVoidTypeInContext(codegen->context);
        LLVMTypeRef p1[] = { i64 };
        LLVMTypeRef p2[] = { i64, i64 };
        LLVMTypeRef p5[] = { i64, i64, i64, i64, dbl };
        add_runtime_function(codegen, "goo_qsim_new", i64, p1, 1);
        add_runtime_function(codegen, "goo_qsim_free", void_t, p1, 1);
        add_runtime_function(codegen, "goo_qsim_gate", void_t, p5, 5);
        add_runtime_function(codegen, "goo_qsim_sample", i64, p2, 2);
        add_runtime_function(codegen, "goo_qsim_outcome", i64, p2, 2);
        add_runtime_function(codegen, "goo_qsim_count", i64, p2, 2);
        add_runtime_function(codegen, "goo_qsim_prob", dbl, p2, 2);
    }

    // GooMapSV* goo_map_new_sv(int32_t key_kind, GooKeyEqFn key_eq, GooKeyHashFn key_hash)
    // codegen_emit_map_new (map_key.c) makes each call.
    {
        LLVMTypeRef params[] = { i32_type, ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_map_new_sv", ptr_type, params, 3);
    }
    // uint64_t goo_hash_word(uint64_t h, uint64_t word)
    // uint64_t goo_hash_bytes(uint64_t h, const char* bytes, int64_t len)
    // The hash function of a struct key calls them.
    {
        LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
        LLVMTypeRef word[] = { i64, i64 };
        add_runtime_function(codegen, "goo_hash_word", i64, word, 2);
        LLVMTypeRef bytes[] = { i64, ptr_type, i64 };
        add_runtime_function(codegen, "goo_hash_bytes", i64, bytes, 3);
    }
    // int32_t goo_iface_key_eq(int64_t a, int64_t b) — the runtime's
    // interface-key comparator (Task 2). Declared here (never called
    // directly by codegen — only its ADDRESS is taken, at every interface-
    // keyed map's goo_map_new_sv call site) so LLVMGetNamedFunction can find
    // it to build that function-pointer argument. Mirrors every other
    // runtime extern in this file.
    {
        LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context),
                                  LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_iface_key_eq", i32_type, params, 2);
    }
    // void* goo_iface_convert(void* vtable, int64_t column)
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_iface_convert", ptr_type, params, 2);
    }
    // goo_string_t goo_iface_format(void* vtable, void* data) — Task 2:
    // formats a boxed interface value as its %v string (nil vtable ->
    // "<nil>"; else hops vtable slot 0 -> descriptor -> fmt_fn(data)).
    // Registered up front (like every other runtime extern here) so
    // fmt.Println's TYPE_INTERFACE arm (call_codegen.c) can find it via
    // LLVMGetNamedFunction at the call site.
    {
        LLVMTypeRef params[] = { ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_iface_format", string_type, params, 2);
    }
    // void goo_panic_iface_conversion(const char* iface_name, void* vtable,
    // const char* target_name) — Task 4: failed type-assertion panic naming
    // the DYNAMIC type (vtable slot 0 -> descriptor field 1) instead of a
    // static-only message. Registered up front so expression_codegen.c's
    // AST_TYPE_ASSERT miss block can find it via LLVMGetNamedFunction.
    {
        LLVMTypeRef params[] = { ptr_type, ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_panic_iface_conversion", void_type, params, 3);
    }
    // void goo_panic_iface_notimpl(void* vtable, const char* target_name) —
    // interface-target RTTI, Task 1: failed `x.(I)` where I is an INTERFACE.
    // Registered up front so expression_codegen.c's AST_TYPE_ASSERT
    // interface-target miss block can find it via LLVMGetNamedFunction.
    {
        LLVMTypeRef params[] = { ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_panic_iface_notimpl", void_type, params, 2);
    }
    // void goo_panic_makeslice_len(void) / goo_panic_makeslice_cap(void) —
    // the make([]T, len, cap) range checks emitted in call_codegen.c.
    add_runtime_function(codegen, "goo_panic_makeslice_len", void_type, NULL, 0);
    add_runtime_function(codegen, "goo_panic_makeslice_cap", void_type, NULL, 0);
    // void goo_map_set_sv(GooMapSV*, int64_t k, int64_t v) — both key and
    // value are 8-byte slots now; codegen packs the declared K/V to i64 via
    // codegen_map_key_to_slot / codegen_map_value_to_slot before the call.
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context),
                                  LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_map_set_sv", void_type, params, 3);
    }
    // void goo_map_set_sv_owning(GooMapSV*, int64_t k, int64_t v) — same shape,
    // and the map takes the key. Emitted only where release_decision proves the
    // key expression is a fresh temporary AND the key slot is a pointer.
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context),
                                  LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_map_set_sv_owning", void_type, params, 3);
    }
    // void goo_slice_release_elems(void* buf, int64_t len, int64_t stride) —
    // releases a slice's owned elements before its buffer. Emitted only where
    // release_decision proves every element came from a fresh temporary.
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context),
                                  LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_slice_release_elems", void_type, params, 3);
    }
    // int64_t goo_map_get_sv(GooMapSV*, int64_t k) — returns the value slot;
    // codegen casts it back to the declared V.
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_map_get_sv",
                             LLVMInt64TypeInContext(codegen->context), params, 2);
    }
    // void goo_map_get_sv_ok(GooMapSV*, int64_t k, int64_t* out, int* found)
    // Writes the 8-byte value slot to *out; sets *found=1 if key present, 0
    // if absent. Used by comma-ok map reads: `v, ok := m[k]`.
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context),
                                  ptr_type, ptr_type };
        add_runtime_function(codegen, "goo_map_get_sv_ok", void_type, params, 4);
    }
    // int64_t goo_map_len_sv(GooMapSV*) — entry count. Backs len(m).
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_map_len_sv",
                             LLVMInt64TypeInContext(codegen->context), params, 1);
    }
    // void goo_map_delete_sv(GooMapSV*, int64_t k) — unlinks the entry for
    // the given key slot, if present. Backs delete(m, k).
    {
        LLVMTypeRef params[] = { ptr_type, LLVMInt64TypeInContext(codegen->context) };
        add_runtime_function(codegen, "goo_map_delete_sv", void_type, params, 2);
    }
    // void goo_map_clear_sv(GooMapSV*) — removes every entry. Backs
    // clear(m) (Go 1.21).
    {
        LLVMTypeRef params[] = { ptr_type };
        add_runtime_function(codegen, "goo_map_clear_sv", void_type, params, 1);
    }

    // Slice operations.
    // void* goo_slice_alloc(int64_t count, int64_t elem_size) — zeroed
    // backing store for make([]T, n[, cap]). Deliberately returns a bare
    // pointer so nothing struct-sized crosses the ABI boundary (see the
    // WARNING below); codegen assembles the {ptr,len,cap} header itself.
    {
        LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
        LLVMTypeRef params[] = { i64, i64 };
        add_runtime_function(codegen, "goo_slice_alloc", ptr_type, params, 2);
    }
    // WARNING: goo_slice_new/free/get below pass/return goo_slice_t BY VALUE.
    // That is sound only because they are currently DEAD — no codegen path
    // emits a call (slices are made via literals, freed by leak-it-all, and
    // indexed inline). A 3-field slice is 24 bytes (SysV class MEMORY), which
    // hand-emitted IR cannot pass by value the way the C ABI does. Before
    // wiring any of these into codegen, convert it to BY POINTER like
    // goo_slice_append, or it will silently corrupt.
    // goo_slice_t goo_slice_new(size_t element_size, size_t capacity)
    {
        LLVMTypeRef params[] = { size_type, size_type };
        add_runtime_function(codegen, "goo_slice_new", slice_type, params, 2);
    }
    
    // void goo_slice_free(goo_slice_t slice)
    {
        LLVMTypeRef params[] = { slice_type };
        add_runtime_function(codegen, "goo_slice_free", void_type, params, 1);
    }
    
    // void* goo_slice_get(goo_slice_t slice, size_t index, size_t element_size)
    {
        LLVMTypeRef params[] = { slice_type, size_type, size_type };
        add_runtime_function(codegen, "goo_slice_get", ptr_type, params, 3);
    }

    // int goo_slice_append(goo_slice_t* slice, void* element, size_t element_size)
    // Takes the slice BY POINTER so the in-place amortized 2x growth (new
    // data/len/cap) is visible to the caller. append() lowering spills the
    // slice value to a temp alloca and passes its address here.
    {
        LLVMTypeRef params[] = { LLVMPointerType(slice_type, 0), ptr_type, size_type };
        add_runtime_function(codegen, "goo_slice_append",
                             LLVMInt32TypeInContext(codegen->context), params, 3);
    }

    // int64_t goo_slice_copy_raw(void* dst, int64_t dst_len, const void* src,
    //                            int64_t src_len, int64_t elem_size)
    // Raw-pointer ABI (Task 4, copy builtin) — dst/src are already-extracted
    // {data,len} pairs, not goo_slice_t*, since copy() never resizes dst.
    {
        LLVMTypeRef params[] = { ptr_type, size_type, ptr_type, size_type, size_type };
        add_runtime_function(codegen, "goo_slice_copy_raw", size_type, params, 5);
    }

    // void goo_slice_append_bulk(goo_slice_t* dst, const void* src,
    //                            int64_t src_len, int64_t elem_size)
    // Task 4, append(dst, s...) bulk arm. Takes dst BY POINTER like
    // goo_slice_append above, for the same in-place-grow reason.
    {
        LLVMTypeRef params[] = { LLVMPointerType(slice_type, 0), ptr_type, size_type, size_type };
        add_runtime_function(codegen, "goo_slice_append_bulk", void_type, params, 4);
    }

    // Bounds checking
    // void goo_bounds_check(size_t index, size_t length, const char* file, int line)
    // Kept declared for source/ABI compatibility (see runtime.h/runtime.c) —
    // codegen no longer emits calls to it; see goo_bounds_fail below.
    {
        LLVMTypeRef params[] = { size_type, size_type, ptr_type, i32_type };
        add_runtime_function(codegen, "goo_bounds_check", void_type, params, 4);
    }

    // void goo_slice_bounds_check(int64_t low, int64_t high, int64_t max,
    //                              const char* file, int line)
    // Same compatibility-only status as goo_bounds_check above; see
    // goo_slice_bounds_fail below for what codegen actually calls now.
    {
        LLVMTypeRef params[] = { size_type, size_type, size_type, ptr_type, i32_type };
        add_runtime_function(codegen, "goo_slice_bounds_check", void_type, params, 5);
    }

    // arc-17: void goo_bounds_fail(size_t index, size_t length, const char*
    // file, int line) — UNCONDITIONAL fail, noreturn. codegen_emit_bounds_check
    // (composite_codegen.c) inlines the `index >= length` compare itself and
    // calls this only on the cold failure edge, so it needs noreturn/cold/
    // nounwind attributes here: the runtime is a prebuilt archive (no LTO),
    // so these attributes are the only signal LLVM's O2 pipeline gets about
    // this call's shape when compiling the Goo module.
    {
        LLVMTypeRef params[] = { size_type, size_type, ptr_type, i32_type };
        add_runtime_function(codegen, "goo_bounds_fail", void_type, params, 4);
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_bounds_fail");
        add_fn_attr(codegen->context, fn, "noreturn");
        add_fn_attr(codegen->context, fn, "cold");
        add_fn_attr(codegen->context, fn, "nounwind");
    }

    // arc-17: void goo_slice_bounds_fail(int64_t low, int64_t high, int64_t
    // max, const char* file, int line) — the slice-bounds sibling of
    // goo_bounds_fail above; same UNCONDITIONAL-fail/noreturn/cold/nounwind
    // shape, called from the inline OR-chain in
    // codegen_generate_slice_index_expr.
    {
        LLVMTypeRef params[] = { size_type, size_type, size_type, ptr_type, i32_type };
        add_runtime_function(codegen, "goo_slice_bounds_fail", void_type, params, 5);
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_slice_bounds_fail");
        add_fn_attr(codegen->context, fn, "noreturn");
        add_fn_attr(codegen->context, fn, "cold");
        add_fn_attr(codegen->context, fn, "nounwind");
    }

    // ADR 0001: void goo_nil_deref_fail(const char* file, int line) —
    // UNCONDITIONAL fail, noreturn. codegen_emit_nil_check calls this only
    // on the cold failure edge, so it needs noreturn/cold/nounwind, same
    // as goo_bounds_fail above.
    {
        LLVMTypeRef params[] = { ptr_type, i32_type };
        add_runtime_function(codegen, "goo_nil_deref_fail", void_type, params, 2);
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_nil_deref_fail");
        add_fn_attr(codegen->context, fn, "noreturn");
        add_fn_attr(codegen->context, fn, "cold");
        add_fn_attr(codegen->context, fn, "nounwind");
    }

    // int32_t goo_utf8_decode(const char* data, int64_t len, int64_t i, int32_t* rune_out)
    // -> rune byte width; used by rune-aware for-range-over-string.
    {
        LLVMTypeRef i64_type = LLVMInt64TypeInContext(codegen->context);
        LLVMTypeRef params[] = { ptr_type, i64_type, i64_type, ptr_type };
        add_runtime_function(codegen, "goo_utf8_decode", i32_type, params, 4);
    }

    // WebAssembly-specific runtime functions
    if (codegen->is_wasm_target) {
        // JavaScript interop functions
        // void js_console_log(const char* message)
        {
            LLVMTypeRef params[] = { ptr_type };
            add_runtime_function(codegen, "js_console_log", void_type, params, 1);
        }
        
        // void* js_create_object()
        {
            add_runtime_function(codegen, "js_create_object", ptr_type, NULL, 0);
        }
        
        // void js_set_property(void* obj, const char* key, void* value)
        {
            LLVMTypeRef params[] = { ptr_type, ptr_type, ptr_type };
            add_runtime_function(codegen, "js_set_property", void_type, params, 3);
        }
        
        // void* js_get_property(void* obj, const char* key)
        {
            LLVMTypeRef params[] = { ptr_type, ptr_type };
            add_runtime_function(codegen, "js_get_property", ptr_type, params, 2);
        }
        
        // DOM manipulation functions
        // void* dom_get_element_by_id(const char* id)
        {
            LLVMTypeRef params[] = { ptr_type };
            add_runtime_function(codegen, "dom_get_element_by_id", ptr_type, params, 1);
        }
        
        // void dom_add_event_listener(void* element, const char* event, void* callback)
        {
            LLVMTypeRef params[] = { ptr_type, ptr_type, ptr_type };
            add_runtime_function(codegen, "dom_add_event_listener", void_type, params, 3);
        }
        
        // WebAssembly memory management
        // i32 wasm_memory_grow(i32 delta)
        {
            LLVMTypeRef params[] = { i32_type };
            add_runtime_function(codegen, "wasm_memory_grow", i32_type, params, 1);
        }
        
        // i32 wasm_memory_size()
        {
            add_runtime_function(codegen, "wasm_memory_size", i32_type, NULL, 0);
        }
        
        // Async/await transformation helpers for single-threaded WASM
        // void* js_create_promise(void* executor)
        {
            LLVMTypeRef params[] = { ptr_type };
            add_runtime_function(codegen, "js_create_promise", ptr_type, params, 1);
        }
        
        // void js_resolve_promise(void* promise, void* value)
        {
            LLVMTypeRef params[] = { ptr_type, ptr_type };
            add_runtime_function(codegen, "js_resolve_promise", void_type, params, 2);
        }
        
        // void js_reject_promise(void* promise, void* error)
        {
            LLVMTypeRef params[] = { ptr_type, ptr_type };
            add_runtime_function(codegen, "js_reject_promise", void_type, params, 2);
        }
    }
    
    return NULL;
}

LLVMValueRef codegen_get_runtime_function(CodeGenerator* codegen, const char* name) {
    if (!codegen || !name) return NULL;
    
    for (size_t i = 0; i < runtime_function_count; i++) {
        if (strcmp(runtime_functions[i].name, name) == 0) {
            return runtime_functions[i].function;
        }
    }
    
    return NULL;
}

LLVMValueRef codegen_call_runtime_function(CodeGenerator* codegen, const char* name, 
                                          LLVMValueRef* args, unsigned arg_count) {
    if (!codegen || !name) return NULL;
    
    LLVMValueRef func = codegen_get_runtime_function(codegen, name);
    if (!func) {
        codegen_error(codegen, (Position){0}, "Runtime function '%s' not found", name);
        return NULL;
    }
    
    return LLVMBuildCall2(codegen->builder, LLVMGetElementType(LLVMTypeOf(func)), 
                         func, args, arg_count, "");
}

#else

// Stubs for when LLVM is not available
int codegen_declare_runtime_functions(CodeGenerator* codegen) {
    (void)codegen;
    return 0;
}

int codegen_get_runtime_function(CodeGenerator* codegen, const char* name) {
    (void)codegen;
    (void)name;
    return 0;
}

int codegen_call_runtime_function(CodeGenerator* codegen, const char* name, 
                                  void* args, unsigned arg_count) {
    (void)codegen;
    (void)name;
    (void)args;
    (void)arg_count;
    return 0;
}

#endif
