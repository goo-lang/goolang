// The package whose code is checked or compiled, and the names that this code sees.
#ifndef GOO_TYPES_PACKAGE_SCOPE_H
#define GOO_TYPES_PACKAGE_SCOPE_H

#include "types.h"

// What was current before type_checker_enter_package.
typedef struct {
    Package* package;       // NULL for the entry package
    Scope* scope;
    Scope* comptime_scope;
} PackageOuter;

// Makes `pkg` the current package: a name in its code is a name of `pkg` or a builtin,
// and never a name of the package around it. The first call makes the scope of the
// package, and each later call gives the same scope. Leave a package before you enter it
// again.
PackageOuter type_checker_enter_package(TypeChecker* checker, Package* pkg);

// Ends the innermost type_checker_enter_package, which returned `outer`. The scope of the
// package stays: a later call can make an instance of a comptime function of the package.
void type_checker_leave_package(TypeChecker* checker, PackageOuter outer);

#endif // GOO_TYPES_PACKAGE_SCOPE_H
