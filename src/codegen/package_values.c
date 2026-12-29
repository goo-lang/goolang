#include "src/codegen/package_values.h"
#include <stdlib.h>
#include "src/codegen/values.h"

#if LLVM_AVAILABLE

// The value table of a package. While the package is current, this holds the table of the
// package around it.
typedef struct PackageValues {
    const Package* package;
    ValueInfo** values;
    size_t size;
    size_t capacity;
    struct PackageValues* next;
} PackageValues;

static PackageValues* values_of(CodeGenerator* codegen, const Package* pkg) {
    for (PackageValues* entry = codegen->package_values; entry; entry = entry->next) {
        if (entry->package == pkg) {
            return entry;
        }
    }
    PackageValues* added = xcalloc(1, sizeof(*added));
    added->package = pkg;
    added->next = codegen->package_values;
    codegen->package_values = added;
    return added;
}

static void exchange_value_tables(CodeGenerator* codegen, PackageValues* other) {
    const PackageValues current = {
        .values = codegen->value_table,
        .size = codegen->value_table_size,
        .capacity = codegen->value_table_capacity,
    };
    codegen->value_table = other->values;
    codegen->value_table_size = other->size;
    codegen->value_table_capacity = other->capacity;
    other->values = current.values;
    other->size = current.size;
    other->capacity = current.capacity;
}

PackageOuter codegen_enter_package(CodeGenerator* codegen, TypeChecker* checker, Package* pkg) {
    GOO_ASSERT(codegen->current_function == NULL);
    exchange_value_tables(codegen, values_of(codegen, pkg));
    return type_checker_enter_package(checker, pkg);
}

void codegen_leave_package(CodeGenerator* codegen, TypeChecker* checker, PackageOuter outer) {
    exchange_value_tables(codegen, values_of(codegen, checker->current_package));
    type_checker_leave_package(checker, outer);
}

void codegen_free_package_values(CodeGenerator* codegen) {
    PackageValues* entry = codegen->package_values;
    while (entry) {
        PackageValues* next = entry->next;
        for (size_t i = 0; i < entry->size; i++) {
            value_info_free(entry->values[i]);
        }
        free(entry->values);
        free(entry);
        entry = next;
    }
    codegen->package_values = NULL;
}

#endif // LLVM_AVAILABLE
