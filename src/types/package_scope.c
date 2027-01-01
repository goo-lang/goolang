#include "src/types/package_scope.h"
#include <stdlib.h>
#include "comptime.h"

// Gives the checker the comptime functions of a package and puts those of the package around
// it in their place. A second call puts both back.
static void exchange_comptime_functions(TypeChecker* checker, ComptimeFuncTable* functions) {
    ComptimeContext* context = checker->comptime_type_ctx ? checker->comptime_type_ctx->comptime_ctx : NULL;
    if (context) {
        comptime_context_exchange_funcs(context, functions);
    }
}

PackageOuter type_checker_enter_package(TypeChecker* checker, Package* pkg) {
    GOO_ASSERT(checker->current_package != pkg);
    const PackageOuter outer = {checker->current_package, checker->current_scope, checker->comptime_scope};
    if (!pkg->scope) {
        pkg->scope = scope_new(checker->import_builtins);
        pkg->scope->scope_id = checker->next_scope_id;
        checker->next_scope_id++;
        pkg->comptime_functions = xcalloc(1, sizeof(ComptimeFuncTable));
    }
    if (!checker->current_package) {
        checker->main_scope = checker->current_scope;
    }
    checker->current_package = pkg;
    checker->current_scope = pkg->scope;
    checker->comptime_scope = pkg->scope;
    exchange_comptime_functions(checker, pkg->comptime_functions);
    return outer;
}

void type_checker_leave_package(TypeChecker* checker, PackageOuter outer) {
    GOO_ASSERT(checker->current_package != NULL);
    GOO_ASSERT(checker->current_scope == checker->current_package->scope);
    exchange_comptime_functions(checker, checker->current_package->comptime_functions);
    checker->current_package = outer.package;
    checker->current_scope = outer.scope;
    checker->comptime_scope = outer.comptime_scope;
}
