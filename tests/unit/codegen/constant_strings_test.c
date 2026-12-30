// codegen_const_string_value(): the bytes, the length, and the header before the bytes.
//
// A release reads the header at `data - 16`. Without one it gives an address of read-only memory
// to free().

#include "codegen.h"
#include "runtime.h"
#include "goo_check.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/generator.h"
#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <string.h>

static unsigned long long length_of(LLVMValueRef string) {
    return LLVMConstIntGetZExtValue(LLVMGetAggregateElement(string, 1));
}

static LLVMValueRef global_of(LLVMValueRef string) {
    return LLVMGetOperand(LLVMGetAggregateElement(string, 0), 0);
}

// The header is the first field of the object, and the count is the first word of the header.
static bool is_immortal(LLVMValueRef string) {
    LLVMValueRef header = LLVMGetAggregateElement(LLVMGetInitializer(global_of(string)), 0);
    return LLVMConstIntGetZExtValue(LLVMGetAggregateElement(header, 0)) == GOO_RC_IMMORTAL;
}

int main(void) {
    goo_check_expect(5);
    CodeGenerator* cg = codegen_new("constant_strings_test");

    goo_check_row(1, "a NUL is a byte of the string");
    LLVMValueRef string = codegen_const_string_value(cg, "a\0b", 3);
    goo_check(LLVMIsConstant(string), "a constant, with no builder position");
    goo_check(length_of(string) == 3U, "the length");
    LLVMValueRef global = global_of(string);
    LLVMValueRef object = LLVMGetInitializer(global);
    size_t size = 0;
    const char* bytes = LLVMGetAsString(LLVMGetAggregateElement(object, 1), &size);
    goo_check(size == 4U && memcmp(bytes, "a\0b", 4) == 0, "the bytes, and one NUL after them");

    goo_check_row(2, "the header says that nothing can free the string");
    goo_check(is_immortal(string), "the count of references");

    goo_check_row(3, "the data comes directly after the header");
    LLVMTypeRef type = LLVMGlobalGetValueType(global);
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(cg->module);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(cg->context);
    LLVMValueRef field[] = {LLVMConstInt(i32, 0, 0), LLVMConstInt(i32, 1, 0)};
    goo_check(LLVMGetAggregateElement(string, 0) == LLVMConstInBoundsGEP2(type, global, field, 2),
              "the pointer to the bytes");
    goo_check(LLVMOffsetOfElement(layout, type, 1) == GOO_OBJ_HEADER_SIZE, "the offset");
    goo_check(LLVMGetAlignment(global) == GOO_OBJ_HEADER_SIZE, "the alignment");

    goo_check_row(4, "the global is private and constant");
    goo_check(LLVMGetLinkage(global) == LLVMPrivateLinkage, "the linkage");
    goo_check(LLVMIsGlobalConstant(global), "constant");

    goo_check_row(5, "an empty string has a header too");
    LLVMValueRef empty = codegen_const_string_value(cg, "", 0);
    goo_check(length_of(empty) == 0U, "the length");
    goo_check(is_immortal(empty), "the count of references");

    codegen_free(cg);
    return goo_check_done("a constant string");
}
