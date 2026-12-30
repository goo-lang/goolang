// The symbol of a generic or comptime instance, and the function name that a call holds.
//
// LLVM finds a function by its symbol. If two instances get one symbol, a call runs the code
// of the other instance, with no message. So the first table holds pairs that must differ.

#include "src/codegen/instance_names.h"
#include "ast.h"
#include "goo_check.h"
#include "types.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ARGS 2

typedef struct {
    const char* base;
    Type* types[MAX_ARGS];
    size_t type_count;
    int64_t values[MAX_ARGS];
    size_t value_count;
} Instance;

static char* name_of(const Instance* i) {
    return codegen_mangle_combined_instance(i->base, i->types, i->type_count, i->values,
                                            i->value_count);
}

static void check_different(int number, const char* label, const Instance* a, const Instance* b) {
    goo_check_row(number, label);
    char* x = name_of(a);
    char* y = name_of(b);
    goo_check(x && y && strcmp(x, y) != 0, x ? x : "no name");
    free(x);
    free(y);
}

static void check_exact(int number, const char* expected, char* name) {
    goo_check_row(number, expected);
    goo_check(name && strcmp(name, expected) == 0, name ? name : "no name");
    free(name);
}

static void check_names_differ(void) {
    Type* i64 = type_int(64, 1);
    Type* u64 = type_int(64, 0);
    Type* text = type_string_type();

    check_different(1, "the order of the type arguments",
                    &(Instance){.base = "f", .types = {i64, text}, .type_count = 2},
                    &(Instance){.base = "f", .types = {text, i64}, .type_count = 2});
    check_different(2, "a signed and an unsigned argument",
                    &(Instance){.base = "f", .types = {i64}, .type_count = 1},
                    &(Instance){.base = "f", .types = {u64}, .type_count = 1});
    check_different(3, "a slice and its element",
                    &(Instance){.base = "f", .types = {type_slice(i64)}, .type_count = 1},
                    &(Instance){.base = "f", .types = {i64}, .type_count = 1});
    check_different(4, "the digits of two comptime values",
                    &(Instance){.base = "f", .values = {1, 23}, .value_count = 2},
                    &(Instance){.base = "f", .values = {12, 3}, .value_count = 2});
    check_different(5, "a value and its negative",
                    &(Instance){.base = "f", .values = {4}, .value_count = 1},
                    &(Instance){.base = "f", .values = {-4}, .value_count = 1});
}

static void check_exact_names(void) {
    Type* args[] = {type_int(64, 1), type_string_type()};
    const int64_t values[] = {INT64_MIN, 7};

    check_exact(6, "Map__int64__string", codegen_mangle_instance("Map", args, 2));
    check_exact(7, "Map", codegen_mangle_instance("Map", args, 0));
    // The longest value: the buffer has a fixed size for each value.
    check_exact(8, "fill__n-9223372036854775808__n7",
                codegen_mangle_comptime_instance("fill", values, 2));
    check_exact(9, "kernel__int64__n7",
                codegen_mangle_combined_instance("kernel", args, 1, values + 1, 1));

    goo_check_row(10, "no base name gives no symbol");
    goo_check(codegen_mangle_comptime_instance(NULL, values, 1) == NULL, "comptime");
    goo_check(codegen_mangle_combined_instance(NULL, args, 1, values, 1) == NULL, "combined");
}

static void check_callee(void) {
    IdentifierNode name = {.base.type = AST_IDENTIFIER, .name = "f"};
    IndexExprNode with_types = {.base.type = AST_INDEX_EXPR, .expr = (ASTNode*)&name};
    SelectorExprNode member = {.base.type = AST_SELECTOR_EXPR, .expr = (ASTNode*)&name};
    IndexExprNode of_member = {.base.type = AST_INDEX_EXPR, .expr = (ASTNode*)&member};

    goo_check_row(11, "f(...) and f[int](...) name f");
    goo_check(codegen_call_ident_callee((ASTNode*)&name) == &name, "f(...)");
    goo_check(codegen_call_ident_callee((ASTNode*)&with_types) == &name, "f[int](...)");

    goo_check_row(12, "x.f(...), x.f[int](...) and no callee name no function");
    goo_check(codegen_call_ident_callee((ASTNode*)&member) == NULL, "x.f(...)");
    goo_check(codegen_call_ident_callee((ASTNode*)&of_member) == NULL, "x.f[int](...)");
    goo_check(codegen_call_ident_callee(NULL) == NULL, "no callee");
}

int main(void) {
    goo_check_expect(12);
    check_names_differ();
    check_exact_names();
    check_callee();
    return goo_check_done("the names of instances");
}
