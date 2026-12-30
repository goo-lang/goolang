#include "src/codegen/wasm.h"

#include <string.h>

// Check if target is WebAssembly
int codegen_is_wasm_target(CodeGenerator* codegen) {
    if (!codegen || !codegen->target_triple) return 0;
    return strstr(codegen->target_triple, "wasm32") != NULL;
}

// Generate WebAssembly export attribute
int codegen_add_wasm_export(CodeGenerator* codegen, LLVMValueRef function, const char* export_name) {
    if (!codegen || !function || !export_name) return 0;
    if (!codegen_is_wasm_target(codegen)) return 1; // No-op for non-WASM targets
    
    // Add export attribute to function
    LLVMAttributeRef export_attr = LLVMCreateStringAttribute(codegen->context, 
                                                            "wasm-export-name", 16,
                                                            export_name, strlen(export_name));
    LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex, export_attr);
    
    // Make function externally visible
    LLVMSetLinkage(function, LLVMExternalLinkage);
    
    return 1;
}

// Generate WebAssembly import attribute  
int codegen_add_wasm_import(CodeGenerator* codegen, LLVMValueRef function, 
                           const char* module_name, const char* import_name) {
    if (!codegen || !function || !module_name || !import_name) return 0;
    if (!codegen_is_wasm_target(codegen)) return 1; // No-op for non-WASM targets
    
    // Add import module attribute
    LLVMAttributeRef module_attr = LLVMCreateStringAttribute(codegen->context,
                                                           "wasm-import-module", 18,
                                                           module_name, strlen(module_name));
    LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex, module_attr);
    
    // Add import name attribute
    LLVMAttributeRef name_attr = LLVMCreateStringAttribute(codegen->context,
                                                         "wasm-import-name", 16,
                                                         import_name, strlen(import_name));
    LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex, name_attr);
    
    return 1;
}
