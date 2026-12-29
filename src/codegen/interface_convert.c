#include "codegen.h"
#include "goo_assert.h"
#include "xalloc.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/interfaces_internal.h"
#include <stdlib.h>
#include <string.h>

// From one interface type to another, at run time.
//
// The first word of an interface value is the vtable for the pair (dynamic
// type, static interface type). A conversion must find the vtable of the same
// dynamic type for the other interface, and the static type does not tell which
// dynamic type that is. So each type descriptor has a row of vtables, one for
// each interface that the program converts to, and the runtime function
// goo_iface_convert reads the row.
//
// A package can convert a value whose type main declares later. The rows are
// therefore empty until codegen_fill_interface_rows, which runs one time, after
// the last function body.

#if LLVM_AVAILABLE

typedef struct {
    Type* type;            // for the pointer form, the type that it points to
    int pointer_form;
    LLVMValueRef desc;
} BoxedType;

typedef struct {
    Type* iface;
    char* identity;
} ConversionTarget;

struct InterfaceRows {
    BoxedType* boxed;
    size_t boxed_count;
    size_t boxed_capacity;
    ConversionTarget* targets;
    size_t target_count;
    size_t target_capacity;
};

static struct InterfaceRows* interface_rows(CodeGenerator* codegen) {
    if (codegen->interface_rows == NULL) {
        codegen->interface_rows = xcalloc(1, sizeof(struct InterfaceRows));
    }
    return codegen->interface_rows;
}

void codegen_interface_rows_free(struct InterfaceRows* rows) {
    if (rows == NULL) {
        return;
    }
    for (size_t i = 0; i < rows->target_count; i++) {
        free(rows->targets[i].identity);
    }
    free(rows->targets);
    free(rows->boxed);
    free(rows);
}

void codegen_record_boxed_type(CodeGenerator* codegen, Type* type, int pointer_form,
                               LLVMValueRef desc) {
    struct InterfaceRows* rows = interface_rows(codegen);
    if (rows->boxed_count == rows->boxed_capacity) {
        rows->boxed_capacity = (rows->boxed_capacity != 0U) ? (rows->boxed_capacity * 2U) : 16U;
        rows->boxed = xrealloc(rows->boxed, rows->boxed_capacity * sizeof(BoxedType));
    }
    rows->boxed[rows->boxed_count] = (BoxedType){type, pointer_form, desc};
    rows->boxed_count++;
}

// The column of `iface` in each row.
static size_t target_index(CodeGenerator* codegen, Type* iface) {
    struct InterfaceRows* rows = interface_rows(codegen);
    char* identity = type_identity(iface, NULL, 0U);
    for (size_t i = 0; i < rows->target_count; i++) {
        if (strcmp(rows->targets[i].identity, identity) == 0) {
            free(identity);
            return i;
        }
    }
    if (rows->target_count == rows->target_capacity) {
        rows->target_capacity = (rows->target_capacity != 0U) ? (rows->target_capacity * 2U) : 8U;
        rows->targets = xrealloc(rows->targets, rows->target_capacity * sizeof(ConversionTarget));
    }
    rows->targets[rows->target_count] = (ConversionTarget){iface, identity};
    rows->target_count++;
    return rows->target_count - 1U;
}

bool codegen_needs_interface_box(const CodeGenerator* codegen, Type* to, Type* from) {
    if ((to == NULL) || (from == NULL)) {
        return false;
    }
    const Type* target = codegen_instance_type(codegen, to);
    const Type* source = codegen_instance_type(codegen, from);
    if (target->kind != TYPE_INTERFACE) {
        return false;
    }
    if (source->kind != TYPE_INTERFACE) {
        return true;
    }
    char* target_id = type_identity(target, NULL, 0U);
    char* source_id = type_identity(source, NULL, 0U);
    const bool same = strcmp(target_id, source_id) == 0;
    free(target_id);
    free(source_id);
    return !same;
}

LLVMValueRef codegen_interface_convert(CodeGenerator* codegen, Type* iface, LLVMValueRef value) {
    GOO_ASSERT((iface != NULL) && (iface->kind == TYPE_INTERFACE) && (value != NULL));
    LLVMValueRef convert = LLVMGetNamedFunction(codegen->module, "goo_iface_convert");
    LLVMTypeRef pair = codegen_type_to_llvm(codegen, iface);
    if (!convert || !pair) {
        return NULL;
    }
    LLVMValueRef vtable = LLVMBuildExtractValue(codegen->builder, value, 0, "conv.from");
    LLVMValueRef column = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                       target_index(codegen, iface), 0);
    LLVMValueRef args[2] = {vtable, column};
    LLVMValueRef found = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(convert), convert,
                                        args, 2, "conv.vt");
    return LLVMBuildInsertValue(codegen->builder, value, found, 0, "conv");
}

LLVMValueRef codegen_interface_payload(CodeGenerator* codegen, Type* to, Type* from,
                                       LLVMValueRef value) {
    const bool is_interface =
        (from != NULL) && (codegen_instance_type(codegen, from)->kind == TYPE_INTERFACE);
    if (!is_interface || !codegen_needs_interface_box(codegen, to, from)) {
        return value;
    }
    return codegen_interface_convert(codegen, to, value);
}

LLVMValueRef codegen_interface_target_match(CodeGenerator* codegen, LLVMValueRef iface_val,
                                            Type* target_iface, LLVMValueRef* built_out) {
    LLVMValueRef converted = codegen_interface_convert(codegen, target_iface, iface_val);
    if (!converted) {
        return NULL;
    }
    LLVMValueRef found = LLVMBuildExtractValue(codegen->builder, converted, 0, "itm.vt");
    LLVMValueRef match = LLVMBuildIsNotNull(codegen->builder, found, "itm.match");
    // A miss gives the nil interface, whose second word is null too.
    *built_out = LLVMBuildSelect(codegen->builder, match, converted,
                                 LLVMConstNull(LLVMTypeOf(converted)), "itm.built");
    return match;
}

static bool boxed_type_satisfies(CodeGenerator* codegen, TypeChecker* checker, Type* iface,
                                 const BoxedType* boxed) {
    Type* form = boxed->pointer_form ? type_pointer(boxed->type) : boxed->type;
    const char* method = NULL;
    const char* reason = NULL;
    // `x.(I)` for a shim type (sync.Mutex) gives false when a method has no
    // function to put in the table. A program that only boxes the value compiles.
    return (type_interface_satisfied(checker, iface, form, &method, &reason) != 0) &&
           !codegen_shim_method_lacks_code(codegen, checker, boxed->type, iface);
}

static int fill_interface_rows(CodeGenerator* codegen, TypeChecker* checker) {
    const struct InterfaceRows* rows = interface_rows(codegen);
    const size_t columns = rows->target_count;
    if (columns == 0U) {
        return 1;
    }
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef row_type = LLVMArrayType(ptr_type, (unsigned)columns);
    LLVMValueRef* row = xmalloc(columns * sizeof(LLVMValueRef));
    // A vtable can be the first user of another descriptor, so the count can
    // grow in this loop.
    for (size_t i = 0; i < rows->boxed_count; i++) {
        const BoxedType boxed = rows->boxed[i];
        for (size_t k = 0; k < columns; k++) {
            row[k] = LLVMConstNull(ptr_type);
            Type* iface = rows->targets[k].iface;
            if (!boxed_type_satisfies(codegen, checker, iface, &boxed)) {
                continue;
            }
            row[k] = codegen_interface_vtable(codegen, checker, iface, boxed.type,
                                              boxed.pointer_form, (Position){0});
            if (!row[k]) {
                free(row);
                return 0;
            }
        }
        LLVMValueRef table = LLVMAddGlobal(codegen->module, row_type, "goo.ifacerow");
        LLVMSetInitializer(table, LLVMConstArray(ptr_type, row, (unsigned)columns));
        LLVMSetLinkage(table, LLVMPrivateLinkage);
        LLVMSetGlobalConstant(table, 1);
        LLVMValueRef old = LLVMGetInitializer(boxed.desc);
        LLVMValueRef fields[4] = {LLVMGetOperand(old, 0), LLVMGetOperand(old, 1),
                                  LLVMGetOperand(old, 2), table};
        LLVMSetInitializer(boxed.desc, LLVMConstStructInContext(codegen->context, fields, 4, 0));
    }
    free(row);
    // No method body is made here, so no new conversion can appear.
    GOO_ASSERT(rows->target_count == columns);
    return 1;
}

int codegen_fill_interface_rows(CodeGenerator* codegen, TypeChecker* checker) {
    checker->all_methods_visible = true;
    const int ok = fill_interface_rows(codegen, checker);
    checker->all_methods_visible = false;
    return ok;
}

#endif // LLVM_AVAILABLE
