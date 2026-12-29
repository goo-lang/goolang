// Registers the packages that a fixture imports, as the driver does before it
// type-checks a program (seed_imported_stdlib_markers in src/compiler/goo.c).
//
// type_check_program alone does not know `fmt` or `strings`. It reports an error
// for each package call and records no SelectorExprNode.package_path, so the
// analyses see a program that the compiler refuses.
//
// Each package but qir has empty exports. That is enough for a function of the
// shim table (shim_signatures.c), but not for a type such as sync.Mutex.
#ifndef GOO_TESTS_UNIT_TYPES_SEED_IMPORTS_H
#define GOO_TESTS_UNIT_TYPES_SEED_IMPORTS_H

#include "ast.h"
#include "types.h"
#include "src/types/package_exports.h"
#include "../goo_check.h"
#include <string.h>

static inline void seed_imports(TypeChecker* checker, const ASTNode* program) {
    for (const ASTNode* imp = ((const ProgramNode*)program)->imports; imp; imp = imp->next) {
        const ImportSpecNode* spec = (const ImportSpecNode*)imp;
        if (imp->type != AST_IMPORT_SPEC || !spec->path) continue;
        const char* name = spec->alias ? spec->alias : spec->path;
        Package* package = type_checker_add_package(checker, spec->path, name);
        goo_check(package != NULL, "the imported package is registered");
        if (!package) continue;
        if (strcmp(spec->path, "qir") == 0) seed_qir_package_exports(checker, package);
        type_checker_seed_package_marker(checker, name, package);
    }
}

#endif // GOO_TESTS_UNIT_TYPES_SEED_IMPORTS_H
