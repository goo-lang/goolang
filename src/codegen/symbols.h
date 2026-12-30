// The LLVM names of the symbols of a package.
#ifndef SYMBOLS_H
#define SYMBOLS_H

#include "codegen.h"

// stdlib Phase 0 (Task 4): cross-package symbol mangling. Returns a malloc'd
// `goo_pkg__<path>__<base>` when codegenning a non-main package, or NULL for the
// main package (callers keep the bare `base`). Single source of truth shared by
// the plain-function and error-union codegen paths. Caller frees the result.
char* codegen_package_symbol_name(TypeChecker* checker, const char* base);

// The LLVM symbol of a top-level function, variable or constant NAME (not a method).
// NULL: the symbol is the bare name. Malloc'd, caller frees.
char* codegen_symbol_name(const CodeGenerator* codegen, TypeChecker* checker, const char* name);

// The symbol of `base` in the package with this import path, for a use from another
// package. Two packages never share a symbol, also when they have one name. The caller
// frees the result. NULL if an argument is NULL or the path is empty.
char* codegen_pkg_mangled_symbol(const char* path, const char* base);

// Resolve a bare identifier to its module-level (non-local) function global,
// if any. A function is emitted under the symbol of codegen_symbol_name
// (goo_pkg__<path>__<name>, or goo_main.<name>), so a reference must resolve that
// symbol FIRST; the bare name is the fallback for main itself, for an object of
// --target and for runtime/shim symbols.
// (Without this, any package whose functions call each other — every real
// stdlib leaf — fails codegen with "Undefined identifier".)
//
// Shared by codegen_generate_identifier (expression_codegen.c), which wraps the
// result into the universal fat-pointer VALUE, and codegen_resolve_callee's
// direct-call bypass (call_codegen.c), which takes it BARE.
LLVMValueRef codegen_lookup_global_function(CodeGenerator* codegen, TypeChecker* checker,
                                            const char* name);

#endif
