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

// Generate WASM memory management functions
int codegen_declare_wasm_runtime_functions(CodeGenerator* codegen) {
    if (!codegen || !codegen_is_wasm_target(codegen)) return 1;
    
    // WebAssembly memory.grow and memory.size intrinsics
    LLVMTypeRef i32_type = LLVMInt32TypeInContext(codegen->context);
    
    // i32 @llvm.wasm.memory.grow.i32(i32 %memory_index, i32 %delta)
    LLVMTypeRef grow_params[] = { i32_type, i32_type };
    LLVMTypeRef grow_type = LLVMFunctionType(i32_type, grow_params, 2, 0);
    // Declared for its side effect on the module; the handle is not needed here.
    LLVMAddFunction(codegen->module, "llvm.wasm.memory.grow.i32", grow_type);
    
    // i32 @llvm.wasm.memory.size.i32(i32 %memory_index)
    LLVMTypeRef size_params[] = { i32_type };
    LLVMTypeRef size_type = LLVMFunctionType(i32_type, size_params, 1, 0);
    LLVMAddFunction(codegen->module, "llvm.wasm.memory.size.i32", size_type);
    
    return 1;
}

// Configure concurrency for WebAssembly environment
int codegen_configure_wasm_concurrency(CodeGenerator* codegen) {
    if (!codegen || !codegen_is_wasm_target(codegen)) return 1;
    
    // For single-threaded WASM, transform goroutines to async/await
    // This will be used during function generation to emit different code
    // for go statements in WASM vs native targets
    
    // Add JavaScript async/await helper imports
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    
    // Import JavaScript Promise handling functions
    LLVMTypeRef promise_params[] = { ptr_type };
    LLVMTypeRef promise_type = LLVMFunctionType(ptr_type, promise_params, 1, 0);
    LLVMValueRef create_promise = LLVMAddFunction(codegen->module, "js_create_promise", promise_type);
    LLVMValueRef resolve_promise = LLVMAddFunction(codegen->module, "js_resolve_promise", promise_type);
    
    // Add import attributes
    codegen_add_wasm_import(codegen, create_promise, "js", "create_promise");
    codegen_add_wasm_import(codegen, resolve_promise, "js", "resolve_promise");

    return 1;
}
