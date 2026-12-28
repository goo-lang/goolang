#include "src/codegen/values.h"
#include "xalloc.h"
#include <stdlib.h>
#include <string.h>

#if LLVM_AVAILABLE

// Value management
ValueInfo* value_info_new(const char* name, LLVMValueRef llvm_value, Type* goo_type) {
    ValueInfo* info = xmalloc(sizeof(ValueInfo));
    if (!info) return NULL;
    
    info->name = name ? xstrdup(name) : NULL;
    info->llvm_value = llvm_value;
    info->goo_type = goo_type;
    info->is_lvalue = 0;
    info->is_moved = 0;
    info->is_initialized = 1;
    
    return info;
}

void value_info_free(ValueInfo* info) {
    if (!info) return;
    free(info->name);
    free(info);
}

ValueInfo* codegen_lookup_value(CodeGenerator* codegen, const char* name) {
    if (!codegen || !name) return NULL;

    // Search from the end so the most-recently added binding shadows earlier
    // ones.  This gives correct LIFO (innermost-scope-wins) semantics without
    // a full scope stack.  It also fixes the multiple-catch-block bug where
    // each `catch e {}` adds a new entry for `e`; FIFO would always return the
    // first entry (wrong alloca), whereas LIFO correctly returns the latest.
    for (size_t i = codegen->value_table_size; i > 0; i--) {
        ValueInfo* info = codegen->value_table[i - 1];
        if (info && info->name && strcmp(info->name, name) == 0) {
            return info;
        }
    }

    return NULL;
}

int codegen_add_value(CodeGenerator* codegen, ValueInfo* info) {
    if (!codegen || !info) return 0;
    
    // Resize table if needed
    if (codegen->value_table_size >= codegen->value_table_capacity) {
        size_t new_capacity = codegen->value_table_capacity == 0 ? 16 : codegen->value_table_capacity * 2;
        ValueInfo** new_table = realloc(codegen->value_table, sizeof(ValueInfo*) * new_capacity);
        if (!new_table) return 0;
        
        codegen->value_table = new_table;
        codegen->value_table_capacity = new_capacity;
    }
    
    codegen->value_table[codegen->value_table_size++] = info;
    return 1;
}

#endif // LLVM_AVAILABLE
