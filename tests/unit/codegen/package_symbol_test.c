// codegen_pkg_mangled_symbol() must give two symbols for two (import path, name) pairs.
//
// LLVM finds a function by its symbol, so an equal symbol calls the function of another
// package, with no message. Issue #654 was such a defect: the symbol had the name of the
// package and not its path. A path can hold `_`, and `__` also separates the parts of a
// symbol, so the rows below are the paths that can take the place of a separator.

#include "codegen.h"
#include "goo_check.h"
#include "src/codegen/symbols.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    int row;
    const char* label;
    const char* path_a;
    const char* base_a;
    const char* path_b;
    const char* base_b;
} DifferentRow;

static const DifferentRow different[] = {
    {1, "two packages with one name", "a/util", "F", "b/util", "F"},
    {2, "the separator in a path or in a method", "a__b", "c", "a", "b__c"},
    {3, "`_` at the end of a path or at the start of a name", "a_", "b", "a", "_b"},
    {4, "three `_` in a row", "a___b", "c", "a", "_b__c"},
    {5, "the escape form itself as a path", "a%5f", "b", "a_", "b"},
    {6, "the escape form of `%` as a path", "a%25", "b", "a%", "b"},
};

typedef struct {
    int row;
    const char* path;
    const char* base;
    const char* symbol;
} ExactRow;

// The probes of the emitted IR and the profiles of users read these names.
static const ExactRow exact[] = {
    {7, "strings", "Join", "goo_pkg__strings__Join"},
    {8, "a_b/util", "T__get", "goo_pkg__a_b/util__T__get"},
    {9, "x_", "F", "goo_pkg__x%5f__F"},
};

int main(void) {
    goo_check_expect(10);
    for (size_t i = 0; i < sizeof(different) / sizeof(different[0]); i++) {
        const DifferentRow* row = &different[i];
        goo_check_row(row->row, row->label);
        char* a = codegen_pkg_mangled_symbol(row->path_a, row->base_a);
        char* b = codegen_pkg_mangled_symbol(row->path_b, row->base_b);
        goo_check(a && b && (strcmp(a, b) != 0), row->label);
        free(a);
        free(b);
    }
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
        const ExactRow* row = &exact[i];
        goo_check_row(row->row, row->symbol);
        char* symbol = codegen_pkg_mangled_symbol(row->path, row->base);
        goo_check(symbol && (strcmp(symbol, row->symbol) == 0), row->symbol);
        free(symbol);
    }
    goo_check_row(10, "main has no path, so its names stay bare");
    goo_check(codegen_pkg_mangled_symbol(NULL, "main") == NULL, "no path gives no symbol");
    return goo_check_done("package_symbol");
}
