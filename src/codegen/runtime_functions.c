#include "src/codegen/runtime_functions.h"
#include "far_transport.h"
#include "float_format.h"
#include "qsim.h"
#include "runtime.h"
#include <stdbool.h>
#include <string.h>

#if LLVM_AVAILABLE

// The type of the second parameter of goo_testing_run, which has no name in runtime.h.
typedef void (*TestBody)(void*, void*);

// The C compiler compares each row with the prototype in the header of the runtime. LLVM
// cannot do this check: a wrong row gives a program that passes garbage to the runtime, with
// no message.
#define PTR(type) typeof(type)*
#define RUNTIME_FUNCTION(name, result, ...) \
    static_assert(__builtin_types_compatible_p(typeof(name), result(__VA_ARGS__)), \
                  "the row of " #name " is not its prototype");
#define RUNTIME_FAILURE RUNTIME_FUNCTION
#include "runtime_functions.def"
#undef RUNTIME_FAILURE
#undef RUNTIME_FUNCTION
#undef PTR

// One for each C type in the table. A row with another type does not compile.
typedef enum {
    ABI_void,
    ABI_int,
    ABI_int32_t,
    ABI_int64_t,
    ABI_uint64_t,
    ABI_size_t,
    ABI_double,
    ABI_goo_string_t,
    ABI_goo_slice_t,
    ABI_GooKeyEqFn,
    ABI_GooKeyHashFn,
    ABI_TestBody,
    ABI_POINTER,
    ABI_TYPE_COUNT
} AbiType;
#define ABI_PTR(type) ABI_POINTER

// ABI_TYPES(types...) is the enumerator of each type. PTR is not a macro here, so PTR(char)
// reaches ABI_1 as it is and becomes ABI_PTR(char). A row with more than MAX_PARAMETERS
// parameters does not compile.
#define ABI_1(a) ABI_##a
#define ABI_2(a, b) ABI_1(a), ABI_1(b)
#define ABI_3(a, b, c) ABI_2(a, b), ABI_1(c)
#define ABI_4(a, b, c, d) ABI_3(a, b, c), ABI_1(d)
#define ABI_5(a, b, c, d, e) ABI_4(a, b, c, d), ABI_1(e)
#define ABI_6(a, b, c, d, e, f) ABI_5(a, b, c, d, e), ABI_1(f)
#define ABI_SELECT(a, b, c, d, e, f, selected, ...) selected
#define ABI_TYPES(...) \
    ABI_SELECT(__VA_ARGS__, ABI_6, ABI_5, ABI_4, ABI_3, ABI_2, ABI_1, )(__VA_ARGS__)
enum { MAX_PARAMETERS = 6 };

typedef struct {
    const char* name;
    bool is_failure;
    AbiType result;
    const AbiType* parameters;  // ABI_void ends the list
} RuntimeFunction;

static const RuntimeFunction runtime_functions[] = {
#define RUNTIME_FUNCTION(name, result, ...) \
    { #name, false, ABI_1(result), (const AbiType[]){ ABI_TYPES(__VA_ARGS__), ABI_void } },
#define RUNTIME_FAILURE(name, result, ...) \
    { #name, true, ABI_1(result), (const AbiType[]){ ABI_TYPES(__VA_ARGS__), ABI_void } },
#include "runtime_functions.def"
#undef RUNTIME_FAILURE
#undef RUNTIME_FUNCTION
#undef ABI_PTR
};

static void add_function_attribute(LLVMContextRef context, LLVMValueRef function, const char* name) {
    unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
    LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex,
                            LLVMCreateEnumAttribute(context, kind, 0));
}

void runtime_functions_declare(CodeGenerator* codegen) {
    LLVMContextRef context = codegen->context;
    LLVMTypeRef i32 = LLVMInt32TypeInContext(context);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(context);
    LLVMTypeRef pointer = LLVMPointerTypeInContext(context, 0);
    // The fields of goo_string_t and goo_slice_t. type_mapping.c gives a Goo string and a Goo
    // slice the same ones, so a value needs no conversion at a call.
    LLVMTypeRef string_fields[] = { pointer, i64 };
    LLVMTypeRef slice_fields[] = { pointer, i64, i64 };
    LLVMTypeRef types[ABI_TYPE_COUNT] = {
        [ABI_void] = LLVMVoidTypeInContext(context),
        [ABI_int] = i32,
        [ABI_int32_t] = i32,
        [ABI_int64_t] = i64,
        [ABI_uint64_t] = i64,
        [ABI_size_t] = i64,
        [ABI_double] = LLVMDoubleTypeInContext(context),
        [ABI_goo_string_t] = LLVMStructTypeInContext(context, string_fields, 2, 0),
        [ABI_goo_slice_t] = LLVMStructTypeInContext(context, slice_fields, 3, 0),
        [ABI_GooKeyEqFn] = pointer,
        [ABI_GooKeyHashFn] = pointer,
        [ABI_TestBody] = pointer,
        [ABI_POINTER] = pointer,
    };

    for (size_t i = 0; i < sizeof(runtime_functions) / sizeof(runtime_functions[0]); i++) {
        const RuntimeFunction* row = &runtime_functions[i];
        LLVMTypeRef parameters[MAX_PARAMETERS];
        unsigned count = 0;
        while (row->parameters[count] != ABI_void) {
            parameters[count] = types[row->parameters[count]];
            count++;
        }
        LLVMValueRef function = LLVMAddFunction(
            codegen->module, row->name, LLVMFunctionType(types[row->result], parameters, count, 0));
        if (row->is_failure) {
            // The runtime is a separate archive and there is no LTO, so only these
            // attributes tell the optimiser that the path is cold and does not return.
            add_function_attribute(context, function, "noreturn");
            add_function_attribute(context, function, "cold");
            add_function_attribute(context, function, "nounwind");
        }
    }
}

#endif // LLVM_AVAILABLE
