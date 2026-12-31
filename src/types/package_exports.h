// What the packages sync, qir, testing and time export to the type checker without the signature table.
#ifndef GOO_TYPES_PACKAGE_EXPORTS_H
#define GOO_TYPES_PACKAGE_EXPORTS_H

#include "types.h"

// The signature table cannot describe a type with a method set. These functions
// fill the exports of `pkg`. imported_package (type_checker.c) calls them for each
// file that imports the package. The second call does nothing.
void seed_sync_package_exports(const TypeChecker* checker, Package* pkg);
// `goo test`: testing.T plus Run/Summary. Bespoke like sync (a type with a
// method set) and impossible in SHIM_TABLE (no func ParamKind for Run's callback).
void seed_testing_package_exports(const TypeChecker* checker, Package* pkg);
void seed_time_package_exports(const TypeChecker* checker, Package* pkg);
void seed_qir_package_exports(const TypeChecker* checker, Package* pkg);

#endif // GOO_TYPES_PACKAGE_EXPORTS_H
