// What the packages sync, os, qir, testing and time export to the type checker without the signature table.
#ifndef GOO_TYPES_PACKAGE_EXPORTS_H
#define GOO_TYPES_PACKAGE_EXPORTS_H

#include "types.h"

// The signature table cannot describe a type with a method set. These functions
// fill the exports of `pkg`. goo.c's seed_imported_stdlib_markers calls them for
// an import of the main package. type_checker.c's seed_package_own_shim_imports
// calls them for an import of a vendored or local package.
void seed_sync_package_exports(const TypeChecker* checker, Package* pkg);
// `goo test`: testing.T plus Run/Summary. Bespoke like sync (a type with a
// method set) and impossible in SHIM_TABLE (no func ParamKind for Run's callback).
void seed_testing_package_exports(const TypeChecker* checker, Package* pkg);
void seed_time_package_exports(const TypeChecker* checker, Package* pkg);
// os.File plus its Write method. Bespoke for the same reason as sync: a TYPE
// with a method set, which stdlib_package_lookup cannot model. Write's
// implementation is a codegen-emitted adapter, not a Goo function.
void seed_os_package_exports(const TypeChecker* checker, Package* pkg);
void seed_qir_package_exports(const TypeChecker* checker, Package* pkg);

#endif // GOO_TYPES_PACKAGE_EXPORTS_H
