#include "src/codegen/release_calls.h"

#include "goo_assert.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

// Reads the digits at `text` as a number of 1 or more. Returns what follows them, or NULL.
static const char* parse_release_number(const char* text, uint64_t* out) {
    uint64_t value = 0U;
    const char* at = text;
    while ((*at >= '0') && (*at <= '9')) {
        const uint64_t digit = (uint64_t)*at - (uint64_t)'0';
        if (value > ((UINT64_MAX - digit) / 10U)) {
            return NULL;
        }
        value = (value * 10U) + digit;
        at++;
    }
    *out = value;
    return (value > 0U) ? at : NULL;
}

bool arc_release_range_parse(const char* text, ArcReleaseRange* out) {
    if (strcmp(text, "list") == 0) {
        *out = (ArcReleaseRange){ .list = true };
        return true;
    }
    if ((strcmp(text, "none") == 0) || (strcmp(text, "1..0") == 0)) {
        *out = (ArcReleaseRange){ .limited = true, .first = 1U, .last = 0U };
        return true;
    }
    ArcReleaseRange range = { .limited = true };
    const char* rest = parse_release_number(text, &range.first);
    if ((rest == NULL) || (strncmp(rest, "..", 2U) != 0)) {
        return false;
    }
    rest = parse_release_number(rest + 2, &range.last);
    if ((rest == NULL) || (*rest != '\0') || (range.last < range.first)) {
        return false;
    }
    *out = range;
    return true;
}

#if LLVM_AVAILABLE
static const char* const kKindNames[RELEASE_KIND_COUNT] = {
    [RELEASE_SCOPE_EXIT] = "scope exit",
    [RELEASE_ITERATION_END] = "end of iteration",
    [RELEASE_BEFORE_STORE] = "before a store",
    [RELEASE_REPLACED_BUFFER] = "replaced buffer",
    [RELEASE_SLICE_ELEMENTS] = "slice elements",
    [RELEASE_STRING_OPERAND] = "string operand",
    [RELEASE_ERROR_MESSAGE] = "error message",
    [RELEASE_GOROUTINE_BOX] = "goroutine box",
    [RELEASE_MAP_KEY] = "map key",
};

// One row: number, file, line, function, local and kind, with a tab between them.
static void print_release_row(const CodeGenerator* codegen, ReleaseNote note) {
    const FunctionInfo* fi = codegen->current_function_info;
    const Position* pos = note.pos;
    if ((pos == NULL) && (fi != NULL)) {
        pos = &fi->statement_pos;
    }
    const char* file = "-";
    int line = 0;
    if (pos != NULL) {
        file = pos->filename ? pos->filename : "-";
        line = pos->line;
    }
    printf("%" PRIu64 "\t%s\t%d\t%s\t%s\t%s\n", codegen->arc_release_number, file, line,
           (fi && fi->name) ? fi->name : "-", note.local ? note.local : "-",
           kKindNames[note.kind]);
}

bool codegen_number_release(CodeGenerator* codegen, ReleaseNote note) {
    const uint64_t number = ++codegen->arc_release_number;
    const ArcReleaseRange* range = &codegen->arc_releases;
    if (range->list) {
        print_release_row(codegen, note);
    }
    return !range->limited || ((number >= range->first) && (number <= range->last));
}

// The function `name` of the runtime, declared in the module if it is not there yet.
static LLVMValueRef runtime_function(CodeGenerator* codegen, const char* name, LLVMTypeRef type) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, name);
    return fn ? fn : LLVMAddFunction(codegen->module, name, type);
}

// goo_release is a no-op on NULL, on goo_zerobase and on an immortal header
// (include/runtime.h), so no guard is emitted for those.
bool codegen_call_release(CodeGenerator* codegen, LLVMValueRef obj, const char* dtor,
                          ReleaseNote note) {
    GOO_ASSERT(obj != NULL);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef one_ptr_ty = LLVMFunctionType(void_ty, &ptr_ty, 1, 0);
    if (!dtor) {
        LLVMValueRef rel = runtime_function(codegen, "goo_release", one_ptr_ty);
        if (!rel) {
            return false;
        }
        if (codegen_number_release(codegen, note)) {
            LLVMBuildCall2(codegen->builder, one_ptr_ty, rel, &obj, 1, "");
        }
        return true;
    }

    // The object owns CONTENTS that one goo_free cannot reach. The runtime runs
    // the destructor only on the release that takes the count to zero, which is
    // why this is not a clear-then-release pair -- that shape is correct only
    // while every count is 1, and a goroutine's reference makes it 2.
    LLVMTypeRef relw_params[] = { ptr_ty, LLVMPointerType(one_ptr_ty, 0) };
    LLVMTypeRef relw_ty = LLVMFunctionType(void_ty, relw_params, 2, 0);
    LLVMValueRef dfn = runtime_function(codegen, dtor, one_ptr_ty);
    LLVMValueRef relw = runtime_function(codegen, "goo_release_with", relw_ty);
    // No destructor call means no release at all, rather than a release that
    // leaves the contents unreachable.
    if (!dfn || !relw) {
        return false;
    }
    if (codegen_number_release(codegen, note)) {
        LLVMValueRef args[] = { obj, dfn };
        LLVMBuildCall2(codegen->builder, relw_ty, relw, args, 2, "");
    }
    return true;
}

bool codegen_call_release_elements(CodeGenerator* codegen, LLVMValueRef buffer, LLVMValueRef len,
                                   int64_t stride, ReleaseNote note) {
    GOO_ASSERT(buffer != NULL && len != NULL && stride > 0);
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_slice_release_elems");
    if (!fn) {
        return false;
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef params[] = { LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0), i64, i64 };
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), params, 3, 0);
    if (codegen_number_release(codegen, note)) {
        LLVMValueRef args[] = { buffer, len, LLVMConstInt(i64, (unsigned long long)stride, 0) };
        LLVMBuildCall2(codegen->builder, fn_ty, fn, args, 3, "");
    }
    return true;
}
#endif
