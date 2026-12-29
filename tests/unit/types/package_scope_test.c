// The code of a package sees the names of its own package and the builtins, and never
// the names of the package around it. That holds again after the package was left: the
// code of a comptime function is made much later, for a call in another package (#672).

#include "comptime.h"
#include "goo_check.h"
#include "src/types/package_scope.h"
#include "types.h"

static Variable* declare(TypeChecker* checker, const char* name) {
    Variable* var = variable_new(name, type_checker_get_builtin(checker, TYPE_INT64), (Position){0});
    return scope_add_variable(checker->current_scope, var) ? var : NULL;
}

static const void* found(TypeChecker* checker, const char* name) {
    return type_checker_lookup_variable(checker, name);
}

static ASTNode* comptime_function(const TypeChecker* checker, const char* name) {
    return comptime_context_lookup_func(checker->comptime_type_ctx->comptime_ctx, name);
}

static void bind_comptime(const TypeChecker* checker, const char* name, ASTNode* decl) {
    comptime_context_bind_func(checker->comptime_type_ctx->comptime_ctx, name, decl);
}

int main(void) {
    goo_check_expect(4);
    TypeChecker* checker = type_checker_new();
    Package* one = type_checker_add_package(checker, "one", "one");
    Package* two = type_checker_add_package(checker, "two", "two");
    ASTNode helper_of_main = {.type = AST_FUNC_DECL};
    ASTNode helper_of_one = {.type = AST_FUNC_DECL};

    goo_check_row(1, "a package sees its own names, and the entry package does not");
    PackageOuter outer = type_checker_enter_package(checker, one);
    const Variable* k_of_one = declare(checker, "k");
    bind_comptime(checker, "helper", &helper_of_one);
    goo_check(k_of_one != NULL && found(checker, "k") == k_of_one, "k of one");
    goo_check(checker->current_package == one, "one is current");
    type_checker_leave_package(checker, outer);
    goo_check(checker->current_package == NULL, "the entry package is current");
    goo_check(found(checker, "k") == NULL, "no k in the entry package");
    goo_check(comptime_function(checker, "helper") == NULL, "no helper in the entry package");

    goo_check_row(2, "a second entry sees the same names, also when main has them too");
    const Variable* k_of_main = declare(checker, "k");
    declare(checker, "only_main");
    bind_comptime(checker, "helper", &helper_of_main);
    outer = type_checker_enter_package(checker, one);
    goo_check(found(checker, "k") == k_of_one, "k of one, not k of main");
    goo_check(found(checker, "only_main") == NULL, "a name of main only is not found");
    goo_check(comptime_function(checker, "helper") == &helper_of_one, "helper of one");

    goo_check_row(3, "a package inside another package, then back");
    const PackageOuter inside_one = type_checker_enter_package(checker, two);
    goo_check(found(checker, "k") == NULL, "no k in two");
    goo_check(comptime_function(checker, "helper") == NULL, "no helper in two");
    type_checker_leave_package(checker, inside_one);
    goo_check(found(checker, "k") == k_of_one, "k of one again");
    goo_check(comptime_function(checker, "helper") == &helper_of_one, "helper of one again");
    type_checker_leave_package(checker, outer);
    goo_check(found(checker, "k") == k_of_main, "k of main again");
    goo_check(comptime_function(checker, "helper") == &helper_of_main, "helper of main again");

    goo_check_row(4, "a builtin that main replaces stays a builtin in a package");
    type_checker_evict_builtin(checker, "max");
    const Variable* max_of_main = declare(checker, "max");
    goo_check(max_of_main != NULL && found(checker, "max") == max_of_main, "max of main");
    outer = type_checker_enter_package(checker, one);
    const Variable* builtin = found(checker, "max");
    goo_check(builtin != NULL && builtin->is_builtin, "the builtin max in one");
    type_checker_leave_package(checker, outer);

    type_checker_free(checker);
    return goo_check_done("package_scope");
}
