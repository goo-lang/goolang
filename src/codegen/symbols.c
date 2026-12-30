#include "src/codegen/symbols.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// The symbol of `base` in the package with the import path `path`:
// `goo_pkg__<path>__<base>`. The path and not the name of the package, because a
// program can import `a/util` and `b/util`. The caller frees the result.
//
// Two different pairs never give one symbol. The first `__` after the prefix ends
// the path, so each `_` that could make an earlier one goes in as `%5f`, and `%`
// goes in as `%25`.
char* codegen_pkg_mangled_symbol(const char* path, const char* base) {
    if (!path || !path[0] || !base) { return NULL; }
    static const char prefix[] = "goo_pkg__";
    static const char escaped_underscore[] = "%5f";
    static const char escaped_percent[] = "%25";
    const size_t path_len = strlen(path);
    char* symbol = xmalloc(sizeof(prefix) + (path_len * (sizeof(escaped_percent) - 1U)) + strlen(base) + 2U);
    char* out = stpcpy(symbol, prefix);
    for (size_t i = 0; i < path_len; i++) {
        const bool can_end_path = (path[i] == '_') && ((path[i + 1U] == '_') || (path[i + 1U] == '\0'));
        if (can_end_path) {
            out = stpcpy(out, escaped_underscore);
        } else if (path[i] == '%') {
            out = stpcpy(out, escaped_percent);
        } else {
            *out = path[i];
            out++;
        }
    }
    (void)stpcpy(stpcpy(out, "__"), base);
    return symbol;
}

// stdlib Phase 0 (Task 4): compute the LLVM symbol name for a top-level symbol
// emitted while codegenning a non-main package. For the main package
// (checker->current_package == NULL) this returns NULL and a method keeps the
// BARE name `T__m` (codegen_symbol_name has the other names). Otherwise it returns a
// malloc'd `goo_pkg__<path>__<base>` (caller frees). `base` is the type-checker
// lookup key — the bare function name for a plain/top-level function, or the
// method-mangled `T__m` for a method — so BOTH plain functions and methods (and
// any future top-level symbol) get the package prefix and never collide with
// main's bare symbols. This is the single source of truth for cross-package
// mangling, shared by function_codegen.c and error_union_codegen.c.
char* codegen_package_symbol_name(TypeChecker* checker, const char* base) {
    if (!checker || !checker->current_package) {
        return NULL;
    }
    return codegen_pkg_mangled_symbol(checker->current_package->import_path, base);
}

// A bare name of package main is also a C name (issue #723): the linker gives a
// function `write` of the program to the runtime, and the optimiser takes a function
// `sqrt` for the C function. So the main package has a prefix too, with a dot, which no
// name in C or Goo has. A method (T__m) and a generic instance (f__int64) keep their names.
// The names in an object of --target stay, because C calls them.
char* codegen_symbol_name(const CodeGenerator* codegen, TypeChecker* checker, const char* name) {
    GOO_ASSERT(codegen != NULL && checker != NULL && name != NULL);
    if (checker->current_package) {
        return codegen_package_symbol_name(checker, name);
    }
    if (codegen->freestanding || (strcmp(name, "main") == 0)) {
        return NULL;
    }
    static const char prefix[] = "goo_main.";
    const size_t size = sizeof(prefix) + strlen(name);
    char* symbol = xmalloc(size);
    snprintf(symbol, size, "%s%s", prefix, name);
    return symbol;
}

LLVMValueRef codegen_lookup_global_function(CodeGenerator* codegen, TypeChecker* checker,
                                            const char* name) {
    LLVMValueRef func_val = NULL;
    char* pkg_sym = codegen_symbol_name(codegen, checker, name);
    if (pkg_sym) {
        func_val = LLVMGetNamedFunction(codegen->module, pkg_sym);
        free(pkg_sym);
    }
    if (!func_val) {
        func_val = LLVMGetNamedFunction(codegen->module, name);
    }
    return func_val;
}
