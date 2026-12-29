#include "src/codegen/symbols.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// P4.3 (packages-B): the single source of truth for the `goo_pkg__<pkg>__
// <base>` mangling scheme, taking the package NAME directly rather than
// reading it off checker->current_package. codegen_package_symbol_name
// (below) covers the DEFINITION side, where the current package being
// codegen'd IS the owner. Cross-package method CALL/VALUE sites need the
// opposite direction: codegen'ing main (current_package == NULL) but
// calling a method whose RECEIVER type is owned by some OTHER, already-
// compiled package (type_receiver_owner_package, types.h) — this variant
// lets those call sites build the exact same symbol from that package's own
// name. Returns NULL if either argument is NULL/empty; malloc'd, caller frees.
char* codegen_pkg_mangled_symbol(const char* pkg_name, const char* base) {
    if (!pkg_name || !pkg_name[0] || !base) return NULL;
    size_t need = strlen("goo_pkg__") + strlen(pkg_name) + strlen("__")
                + strlen(base) + 1;
    char* out = malloc(need);
    if (!out) return NULL;
    snprintf(out, need, "goo_pkg__%s__%s", pkg_name, base);
    return out;
}

// stdlib Phase 0 (Task 4): compute the LLVM symbol name for a top-level symbol
// emitted while codegenning a non-main package. For the main package
// (checker->current_package == NULL) this returns NULL and a method keeps the
// BARE name `T__m` (codegen_symbol_name has the other names). Otherwise it returns a
// malloc'd `goo_pkg__<pkg>__<base>` (caller frees). `base` is the type-checker
// lookup key — the bare function name for a plain/top-level function, or the
// method-mangled `T__m` for a method — so BOTH plain functions and methods (and
// any future top-level symbol) get the package prefix and never collide with
// main's bare symbols. This is the single source of truth for cross-package
// mangling, shared by function_codegen.c and error_union_codegen.c.
char* codegen_package_symbol_name(TypeChecker* checker, const char* base) {
    if (!checker || !checker->current_package
                 || !checker->current_package->name || !base) {
        return NULL;
    }
    return codegen_pkg_mangled_symbol(checker->current_package->name, base);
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
