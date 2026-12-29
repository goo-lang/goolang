// The LLVM names of the symbols of a package.
#ifndef SYMBOLS_H
#define SYMBOLS_H

#include "codegen.h"

// stdlib Phase 0 (Task 4): cross-package symbol mangling. Returns a malloc'd
// `goo_pkg__<pkg>__<base>` when codegenning a non-main package, or NULL for the
// main package (callers keep the bare `base`). Single source of truth shared by
// the plain-function and error-union codegen paths. Caller frees the result.
char* codegen_package_symbol_name(TypeChecker* checker, const char* base);

// The LLVM symbol of a top-level function, variable or constant NAME (not a method).
// NULL: the symbol is the bare name. Malloc'd, caller frees.
char* codegen_symbol_name(const CodeGenerator* codegen, TypeChecker* checker, const char* name);

// P4.3 (packages-B): same `goo_pkg__<pkg>__<base>` scheme, taking the
// package name directly (for a cross-package method call/value site, where
// the OWNING package of the receiver type is not checker->current_package —
// see type_receiver_owner_package, types.h). Malloc'd; caller frees. NULL if
// either argument is NULL/empty.
char* codegen_pkg_mangled_symbol(const char* pkg_name, const char* base);

#endif
