// Checks the files of a package: their imports, and the order of the declarations.
#include "init_functions.h"
#include "init_order.h"
#include "types.h"
#include "shim_signatures.h"
#include "extern_check.h"
#include "comptime.h"
#include "lane_ownership.h"
#include "qir_ownership.h"
#include "src/types/fpga_check.h"
#include "src/types/package_exports.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/type_checker_internal.h"
#include "src/types/type_set.h"

// ---------------------------------------------------------------------------
// Dependency order of package-level declarations (issues #504, #505)
//
// Go lets a package-level const, var or function be used above its
// declaration, and in a file that sorts before its own. The signature pass
// walks the declarations in source order, so by itself it sees such a use
// before the name exists.
//
// The fix is the one go/types uses: a use that finds no binding asks whether
// the unit declares the name further on, and if so that declaration is
// checked at once, in the package scope, before the use continues. Source
// order stays the default, so a program with no forward use is checked in
// exactly the order it always was. A declaration that is asked for while its
// own check is running depends on itself, which is Go's "initialization
// cycle".
//
// The order in which the const and var checks FINISH is a dependency order,
// and it is recorded in checker->value_decl_order for code generation.
//
// Bodies are checked after every signature, so this order does not see a use
// in a function body. init_order.c puts the variables in Go's order after the
// bodies.
// ---------------------------------------------------------------------------

typedef enum {
    DECL_PENDING = 0,   // not checked yet
    DECL_ACTIVE,        // its check is running: a use of it now is a cycle
    DECL_DONE,
    DECL_FAILED,        // checked, and its diagnostic was printed
} DeclState;

typedef struct {
    ASTNode* decl;
    size_t file;        // index of the file that holds it
    DeclState state;
} UnitDecl;

struct DeclUnit {
    UnitDecl* decls;        // every top-level declaration, files in order
    size_t count;
    Scope* scope;           // the package-level scope of the unit
};

// The files of the unit, and for each file a scope with the packages that it imports.
struct FileScopes {
    ASTNode** programs;
    Scope** scopes;
    size_t count;
};

// Does `decl` bind `name` at package level in a way a bare identifier can
// reach? A method is reached through its receiver, never by its bare name.
static int decl_binds_name(const ASTNode* decl, const char* name) {
    char* const* names = NULL;
    size_t name_count = 0;
    if (decl->type == AST_FUNC_DECL) {
        const FuncDeclNode* func = (const FuncDeclNode*)decl;
        return !func->receiver && func->name && strcmp(func->name, name) == 0;
    }
    if (decl->type == AST_EXTERN_DECL) {
        return strcmp(((const ExternDeclNode*)decl)->name, name) == 0;
    }
    if (decl->type == AST_CONST_DECL) {
        names = ((const ConstDeclNode*)decl)->names;
        name_count = ((const ConstDeclNode*)decl)->name_count;
    } else if (decl->type == AST_VAR_DECL) {
        names = ((const VarDeclNode*)decl)->names;
        name_count = ((const VarDeclNode*)decl)->name_count;
    }
    for (size_t i = 0; i < name_count; i++) {
        if (names[i] && strcmp(names[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int record_value_decl(TypeChecker* checker, ASTNode* decl) {
    if (checker->value_decl_order_count == checker->value_decl_order_cap) {
        size_t cap = checker->value_decl_order_cap * (size_t)2 + (size_t)16;
        ASTNode** grown = realloc(checker->value_decl_order, cap * sizeof(ASTNode*));
        if (!grown) {
            type_error(checker, decl->pos, "out of memory recording declaration order");
            return 0;
        }
        checker->value_decl_order = grown;
        checker->value_decl_order_cap = cap;
    }
    checker->value_decl_order[checker->value_decl_order_count++] = decl;
    return 1;
}

ASTNode* type_checker_declared_type_node(const TypeChecker* checker, const char* name) {
    const struct DeclUnit* unit = checker->decl_unit;
    for (size_t i = 0; unit && i < unit->count; i++) {
        const ASTNode* decl = unit->decls[i].decl;
        if (decl->type != AST_TYPE_DECL) {
            continue;
        }
        const TypeDeclNode* type = (const TypeDeclNode*)decl;
        if (type->name && strcmp(type->name, name) == 0) {
            return type->type;
        }
    }
    return NULL;
}

static bool type_check_in_progress(const struct DeclUnit* unit) {
    size_t i = 0;
    while ((i < unit->count) && ((unit->decls[i].state != DECL_ACTIVE) ||
                                 (unit->decls[i].decl->type != AST_TYPE_DECL))) {
        i++;
    }
    return i < unit->count;
}

// Check one declaration of the unit, once. Safe to call from inside the
// check of another declaration: it runs in the package scope, under the
// imports of the declaration's own file, with a clean function context, and
// puts all of that back.
static int unit_check_decl(TypeChecker* checker, struct DeclUnit* unit, size_t index) {
    UnitDecl* entry = &unit->decls[index];
    if (entry->state != DECL_PENDING) {
        return entry->state == DECL_DONE;
    }
    entry->state = DECL_ACTIVE;

    Scope* saved_scope = checker->current_scope;
    Scope* saved_file_scope = unit->scope->parent;
    Type* saved_return_type = checker->current_return_type;
    FallthroughContext saved_fallthrough = checker->fallthrough_ctx;
    int saved_call_position = checker->selector_call_position;
    // A use inside a function literal reaches here with that literal on the
    // stack. The declaration is not inside the literal, so it gets a clean
    // function context. The saved copy is on the heap: it is about 10 KB,
    // and one level of this function is live for each link of a chain of
    // forward uses.
    TcFunctionContext* saved_fctx = NULL;
    if (saved_scope != unit->scope) {
        saved_fctx = malloc(sizeof(*saved_fctx));
        if (!saved_fctx) {
            type_error(checker, entry->decl->pos, "out of memory checking a declaration");
            entry->state = DECL_FAILED;
            return 0;
        }
        tc_fctx_save(saved_fctx, &checker->tc_fctx);
        memset(&checker->tc_fctx, 0, sizeof(checker->tc_fctx));
        checker->current_return_type = NULL;
        checker->fallthrough_ctx = FALLTHROUGH_CTX_NONE;
        checker->selector_call_position = 0;
    }
    checker->current_scope = unit->scope;
    unit->scope->parent = checker->files->scopes[entry->file];

    const ASTNode* saved_user = init_order_enter(checker, entry->decl);
    int ok = (entry->decl->type == AST_FUNC_DECL)
        ? declare_function_signature(checker, (FuncDeclNode*)entry->decl)
        : type_check_declaration(checker, entry->decl);
    (void)init_order_enter(checker, saved_user);

    unit->scope->parent = saved_file_scope;
    checker->current_scope = saved_scope;
    checker->current_return_type = saved_return_type;
    checker->fallthrough_ctx = saved_fallthrough;
    checker->selector_call_position = saved_call_position;
    if (saved_fctx) {
        tc_fctx_restore(&checker->tc_fctx, saved_fctx);
        free(saved_fctx);
    }

    if (ok && (entry->decl->type == AST_CONST_DECL || entry->decl->type == AST_VAR_DECL)) {
        ok = record_value_decl(checker, entry->decl);
    }
    entry->state = ok ? DECL_DONE : DECL_FAILED;
    if (ok && checker->waiting_types && !type_check_in_progress(unit)) {
        return check_awaited_types(checker) ? 1 : 0;
    }
    return ok;
}

// Another type or a comptime constant can use a type from further down.
bool check_pending_type(TypeChecker* checker, const char* name) {
    struct DeclUnit* unit = checker->decl_unit;
    for (size_t i = 0; unit && i < unit->count; i++) {
        const UnitDecl* entry = &unit->decls[i];
        if (entry->state != DECL_PENDING || entry->decl->type != AST_TYPE_DECL) continue;
        const char* declared = ((const TypeDeclNode*)entry->decl)->name;
        if (declared && strcmp(declared, name) == 0) {
            return unit_check_decl(checker, unit, i) != 0;
        }
    }
    return true;
}

// The type that `name` is bound to, or NULL when the name is not bound to a type.
// Types and values have one table. type_check_type_decl marks a type with is_builtin, and
// no declaration of a variable, a constant or a parameter sets it. Without that test,
// `new(n)` with a variable n is a pointer to the zero value of the type of n (#767).
static Type* bound_type(TypeChecker* checker, const char* name) {
    const Variable* named = type_checker_lookup_variable(checker, name);
    if (!named || !named->type || !named->is_builtin || (named->type->kind == TYPE_PACKAGE) ||
        (named->type->kind == TYPE_FUNCTION)) {
        return NULL;
    }
    return named->type;
}

// The type that the program declares as `name`. Go gives the order of the
// declarations no meaning, so a type that comes later is checked at once. NULL means
// that no such type exists, or that its own check failed: `*failed` tells which.
Type* find_declared_type(TypeChecker* checker, const char* name, bool* failed) {
    *failed = false;
    Type* type = bound_type(checker, name);
    if (!type) {
        *failed = !check_pending_type(checker, name);
        type = *failed ? NULL : bound_type(checker, name);
    }
    return type;
}

Type* type_of_name(TypeChecker* checker, const char* name, Position pos) {
    bool failed = false;
    Type* declared = find_declared_type(checker, name, &failed);
    if (!declared && !failed) {
        // A name with is_builtin can be a declared function type (#769), so do not say
        // that it is not a type.
        const Variable* value = type_checker_lookup_variable(checker, name);
        if (!value && (strcmp(name, "comparable") == 0)) {
            return type_set_comparable();
        }
        if (value && !value->is_builtin) {
            type_error(checker, pos, "'%s' is not a type", name);
        } else {
            type_error(checker, pos, "Unknown type '%s'", name);
        }
    }
    return declared;
}

// The package of the type name `type`, which can be in a file that the checker does not
// check now: a constant of one file can call a comptime function of another.
static const Package* imported_in_file_of(TypeChecker* checker, const BasicTypeNode* type) {
    if (type->package_path || !checker->files) {
        return type_checker_find_package(checker, type->package_path);
    }
    for (size_t i = 0; i < checker->files->count; i++) {
        const char* filename = checker->files->programs[i]->pos.filename;
        if (filename && type->base.pos.filename && (strcmp(filename, type->base.pos.filename) == 0)) {
            const Variable* import = scope_own_variable(checker->files->scopes[i], type->package);
            return import ? import->package : NULL;
        }
    }
    return NULL;
}

// The ComptimeTypeResolver of a type checker. The answer is the type that the name
// has in the package of the function, not at the constant that is evaluated. It
// prints nothing: the check of the function body reports a bad name.
TypeKind comptime_declared_kind(void* env, ASTNode* type_node) {
    TypeChecker* checker = env;
    const bool basic = (type_node->type == AST_BASIC_TYPE);
    if (!basic && type_node->type != AST_IDENTIFIER) return TYPE_UNKNOWN;
    const char* name = basic ? ((BasicTypeNode*)type_node)->name : ((IdentifierNode*)type_node)->name;
    const char* package = basic ? ((BasicTypeNode*)type_node)->package : NULL;

    Scope* scope = checker->comptime_scope;
    if (package) {
        const Package* imported = imported_in_file_of(checker, (const BasicTypeNode*)type_node);
        scope = imported ? imported->exports : NULL;
    } else {
        const Type* predeclared = predeclared_type(checker, name);
        if (predeclared) return predeclared->kind;
        if (!scope_lookup_variable(scope, name)) {
            (void)check_pending_type(checker, name);
        }
    }
    const Variable* named = scope_lookup_variable(scope, name);
    // is_builtin marks a type name: see the qualified arm of type_from_ast.
    return (named && named->type && named->is_builtin) ? named->type->kind : TYPE_UNKNOWN;
}

int type_checker_resolve_pending_decl(TypeChecker* checker, const char* name,
                                      Position use_pos) {
    if (!checker || !name) {
        return 0;
    }
    struct DeclUnit* unit = checker->decl_unit;
    if (!unit) {
        return 0;   // not in a signature pass: every declaration is checked
    }
    for (size_t i = 0; i < unit->count; i++) {
        const UnitDecl* entry = &unit->decls[i];
        if (entry->state == DECL_DONE || !decl_binds_name(entry->decl, name)) {
            continue;
        }
        if (entry->state == DECL_FAILED) {
            return -1;   // its diagnostic was printed: add no "Undefined"
        }
        if (entry->state == DECL_ACTIVE) {
            type_error(checker, use_pos,
                       "initialization cycle: '%s' depends on itself", name);
            return -1;
        }
        return unit_check_decl(checker, unit, i) ? 1 : -1;
    }
    return 0;
}

// The signature pass of one unit: every type, const and var declaration in
// full and every function signature, over ALL files. The types come first, then the
// methods, then the others. Each group is in source order except where a use pulls a
// later declaration forward.
static int check_unit_signatures(TypeChecker* checker, ASTNode** programs,
                                 size_t program_count) {
    struct DeclUnit unit = {0};
    unit.scope = checker->current_scope;
    for (size_t i = 0; i < program_count; i++) {
        for (const ASTNode* d = ((ProgramNode*)programs[i])->decls; d; d = d->next) {
            unit.count++;
        }
    }
    checker->value_decl_order_count = 0;
    if (unit.count == (size_t)0) {
        return 1;
    }
    unit.decls = calloc(unit.count, sizeof(UnitDecl));
    if (!unit.decls) {
        type_error(checker, programs[0]->pos, "out of memory ordering declarations");
        return 0;
    }
    size_t n = 0;
    for (size_t i = 0; i < program_count; i++) {
        for (ASTNode* d = ((ProgramNode*)programs[i])->decls; d && n < unit.count; d = d->next) {
            unit.decls[n].decl = d;
            unit.decls[n].file = i;
            n++;
        }
    }
    // Equal to the first count. The GCC analyser does not see that, and reports an
    // entry that the loop above did not fill.
    unit.count = n;

    struct DeclUnit* saved_unit = checker->decl_unit;
    checker->decl_unit = &unit;
    int ok = 1;
    // The types first: a value, a function signature or a method can stand above the
    // type that it uses, and it needs the complete type.
    for (size_t i = 0; ok && i < unit.count; i++) {
        if (unit.decls[i].decl->type == AST_TYPE_DECL) {
            ok = unit_check_decl(checker, &unit, i);
        }
    }
    // The methods come second: the initial value of a variable can stand above the
    // method that it calls, or that makes its type satisfy an interface.
    for (size_t i = 0; ok && i < unit.count; i++) {
        const ASTNode* decl = unit.decls[i].decl;
        if (decl->type == AST_FUNC_DECL && ((const FuncDeclNode*)decl)->receiver) {
            ok = unit_check_decl(checker, &unit, i);
        }
    }
    for (size_t i = 0; ok && i < unit.count; i++) {
        ok = unit_check_decl(checker, &unit, i);
    }
    checker->decl_unit = saved_unit;
    free(unit.decls);
    return ok;
}

// Makes the functions of one package the functions that comptime can call, in
// place of those of the package before it. The driver checks and compiles the
// packages one at a time, with the entry package last. A name belongs to its
// package: a private `helper` of an import is not the `helper` of main. A method
// is not callable by its bare name, so it is not bound. The current scope is the
// scope of the package.
static void bind_comptime_functions(TypeChecker* checker, ASTNode** programs, size_t program_count) {
    checker->comptime_scope = checker->current_scope;
    if (!checker->comptime_type_ctx || !checker->comptime_type_ctx->comptime_ctx) return;
    ComptimeContext* ctx = checker->comptime_type_ctx->comptime_ctx;
    comptime_context_clear_funcs(ctx);
    for (size_t i = 0; i < program_count; i++) {
        for (ASTNode* d = ((ProgramNode*)programs[i])->decls; d; d = d->next) {
            if (d->type != AST_FUNC_DECL) continue;
            FuncDeclNode* func = (FuncDeclNode*)d;
            if (func->name && !func->receiver) {
                comptime_context_bind_func(ctx, func->name, d);
            }
        }
    }
}

// Single-AST wrapper, kept so the three non-driver callers (src/main.c,
// src/main_simple.c, attic/src/ide/lsp_enhanced.c) are untouched. The entry package
// can now be several files, so the compiler driver calls the N-file form below.
int type_check_program(TypeChecker* checker, ASTNode* program) {
    if (!program) return 0;
    return type_check_program_files(checker, &program, 1);
}

static int check_entry_files(TypeChecker* checker, ASTNode** programs, size_t program_count);
static int file_scopes_open(TypeChecker* checker, ASTNode** programs, size_t count);
static void file_scopes_close(TypeChecker* checker, Scope* unit_scope, Scope* parent);

int type_check_program_files(TypeChecker* checker, ASTNode** programs,
                             size_t program_count) {
    if (!checker || !programs || program_count == 0) return 0;

    // A lexical error (e.g. a malformed char literal '', '\z', or an
    // unterminated 'a) is mapped to an unknown token and SILENTLY SKIPPED by the
    // Bison bridge, so the parse can succeed with the bad token simply gone and
    // the program would otherwise compile to a running binary. Refuse to emit
    // code when the lexer flagged any such error — this is the clean rejection.
    // The lexer already printed a positioned diagnostic for each one.
    extern int goo_lexer_error_count;
    if (goo_lexer_error_count > 0) {
        return 0;
    }

    for (size_t i = 0; i < program_count; i++) {
        if (!programs[i] || programs[i]->type != AST_PROGRAM) {
            type_error(checker, programs[i] ? programs[i]->pos : (Position){0},
                       "Expected program node");
            return 0;
        }
    }

    // The entry package has its declarations in the scope of the builtins, so the
    // imports of the current file go above that scope.
    Scope* scope = checker->current_scope;
    Scope* parent = scope->parent;
    checker->in_codegen = false;
    int ok = file_scopes_open(checker, programs, program_count);
    if (ok) {
        ok = check_entry_files(checker, programs, program_count);
    }
    file_scopes_close(checker, scope, parent);
    checker->in_codegen = true;
    return ok;
}

static int check_entry_files(TypeChecker* checker, ASTNode** programs, size_t program_count) {
    Scope* scope = checker->current_scope;

    // Same rule as type_check_package: EVERY pass runs over ALL files before the
    // next pass starts, so a declaration in one file of the entry package is
    // visible to every other file regardless of filename order.

    if (!init_functions_name(checker, programs, program_count)) { return 0; }

    // Pre-pass: register every top-level function in the comptime engine
    // context so an `is_comptime` const RHS like `fib(10)` can resolve user-
    // defined calls regardless of decl ordering. Mirrors the type checker's
    // own forward-reference handling in type_check_function_decl (which adds
    // the function to scope before walking its body). Without this, the
    // engine's lookup_func returns NULL and comptime const evaluation falls
    // through to the codegen's "must be compile-time constant" rejection.
    bind_comptime_functions(checker, programs, program_count);

    // P2.3/T1: pre-pass — register every top-level struct/enum's empty shell
    // BEFORE pass 1 resolves any declaration body, so a forward reference
    // (`type A struct { b *B }` declared before `type B`) or mutual pair
    // (A<->B pointer fields, either order) finds its target already in scope.
    // Must run before pass 1 (not folded into it) because pass 1 resolves
    // bodies interleaved with registrations in source order — exactly the
    // ordering this pre-pass exists to break.
    for (size_t i = 0; i < program_count; i++) {
        ProgramNode* prog = (ProgramNode*)programs[i];
        scope->parent = checker->files->scopes[i];
        if (!declare_type_shells(checker, prog->decls)) return 0;
    }

    // Two-pass declaration walk (Go package-scope semantics: a function body may
    // reference any function declared anywhere in the file, not just above it).
    //   Pass 1: register every declaration's SIGNATURE in source order — types,
    //   vars and consts fully (type_check_declaration), function/method
    //   signatures via declare_function_signature. Processing in order means a
    //   signature still resolves the types declared before it, exactly as Go
    //   requires.
    //   Pass 2: check function BODIES, with every sibling signature now visible.
    if (!init_order_begin(checker, programs, program_count)) {
        return 0;
    }
    if (!check_unit_signatures(checker, programs, program_count)) return 0;
    for (size_t i = 0; i < program_count; i++) {
        ProgramNode* prog = (ProgramNode*)programs[i];
        scope->parent = checker->files->scopes[i];
        for (ASTNode* decl = prog->decls; decl; decl = decl->next) {
            if (decl->type == AST_FUNC_DECL) {
                if (!type_check_function_decl(checker, decl)) return 0;
            }
        }
    }
    if (!init_order_finish(checker)) {
        return 0;
    }

    // P6 M1 Task 5: lanes-specific ownership checks (lane_ownership.c,
    // Component 4 of docs/superpowers/specs/2026-07-11-p6-lanes-m1-design.md).
    // Deliberately run AFTER pass 2, not folded into it: Task 6's obligations
    // 3/4 (extending this same walk) need every FuncLitNode.captured_names
    // fully populated, which only holds once every function body has been
    // type-checked (see docs/superpowers/specs/2026-07-11-p6-lanes-m1-spike-
    // findings.md Section 2.0). Per file: the walk is over one AST at a time.
    for (size_t i = 0; i < program_count; i++) {
        scope->parent = checker->files->scopes[i];
        if (!lane_ownership_check_program(checker, programs[i])) return 0;
        if (!qir_ownership_check_program(checker, programs[i])) {
            return 0;
        }
        if (!fpga_check_program(checker, programs[i], 0)) {
            return 0;
        }
    }

    return checker->error_count == 0;
}

// `strings`, `math` and `os` are not in the list: goostd has source for them, and the
// shim keeps only a part of their functions.
bool type_checker_is_shim_import(const char* path) {
    static const char* const shim[] = {"fmt", "errors", "sync", "time", "far", "testing", "qir", "qsim"};
    for (size_t i = 0; i < sizeof(shim) / sizeof(shim[0]); i++) {
        if (strcmp(path, shim[i]) == 0) return true;
    }
    return false;
}

// The package that an import names, or NULL when the driver did not compile it (a
// caller without the driver, such as a unit test, resolves no source package).
//
// A shim package has an empty exports scope, because the table of shim_signatures.c
// knows its functions. That table cannot spell a type with methods, so the packages
// that have one also get exports. The seeders do nothing the second time.
static Package* imported_package(TypeChecker* checker, const ImportSpecNode* spec) {
    if (spec->package_path) {
        return type_checker_find_package(checker, spec->package_path);
    }
    if (!spec->path || !type_checker_is_shim_import(spec->path)) {
        return NULL;
    }
    Package* package = type_checker_add_package(checker, spec->path, spec->path);
    if (strcmp(spec->path, "sync") == 0) {
        seed_sync_package_exports(checker, package);
    } else if (strcmp(spec->path, "time") == 0) {
        seed_time_package_exports(checker, package);
    } else if (strcmp(spec->path, "testing") == 0) {
        seed_testing_package_exports(checker, package);
    } else if (strcmp(spec->path, "qir") == 0) {
        seed_qir_package_exports(checker, package);
    } else {
        // The signature table has every name of the other packages.
    }
    return package;
}

// Puts the packages that one file imports into the scope of that file, under the
// names that the file gives them.
static int bind_file_imports(TypeChecker* checker, Scope* file_scope, const ASTNode* imports) {
    Scope* saved_scope = checker->current_scope;
    checker->current_scope = file_scope;
    int ok = 1;
    for (const ASTNode* imp = imports; ok && imp; imp = imp->next) {
        const ImportSpecNode* spec = (const ImportSpecNode*)imp;
        Package* package = (imp->type == AST_IMPORT_SPEC) ? imported_package(checker, spec) : NULL;
        const char* name = spec->alias ? spec->alias : (package ? package->name : NULL);
        if (!package || (strcmp(name, "_") == 0)) {
            continue;
        }
        const Variable* bound = scope_own_variable(file_scope, name);
        if (!bound) {
            type_checker_seed_package_marker(checker, name, package);
        } else if (bound->package != package) {
            type_error(checker, imp->pos, "'%s' names two imported packages in this file: \"%s\" and \"%s\"",
                       name, bound->package->import_path, package->import_path);
            ok = 0;
        } else {
            // The file imports one package two times.
        }
    }
    checker->current_scope = saved_scope;
    return ok;
}

// Go does not let a package declare a name that one of its files gives to an import.
// Without this check the declaration hides the import, in every file.
static int check_import_names(TypeChecker* checker, const Scope* file_scope, ASTNode** programs, size_t count) {
    for (const Variable* import = file_scope->variables; import; import = import->next) {
        for (size_t i = 0; i < count; i++) {
            for (const ASTNode* decl = ((ProgramNode*)programs[i])->decls; decl; decl = decl->next) {
                const bool is_type = (decl->type == AST_TYPE_DECL) && ((const TypeDeclNode*)decl)->name &&
                                     (strcmp(((const TypeDeclNode*)decl)->name, import->name) == 0);
                if (is_type || decl_binds_name(decl, import->name)) {
                    type_error(checker, decl->pos, "'%s' is declared here, and it is also the name of the import \"%s\"",
                               import->name, import->package->import_path);
                    return 0;
                }
            }
        }
    }
    return 1;
}

// Makes one scope for each file of a unit, with the imports of that file. Imports are
// per file, as Go requires: file A must not reach a package that only file B imports,
// and two files can give one name to two packages.
//
// The scope of a file is the PARENT of the current scope, which is the scope of the
// unit. The check of each file puts its own scope there. As a child it would receive
// the declarations of the file, and it would be found after those of the unit.
static int file_scopes_open(TypeChecker* checker, ASTNode** programs, size_t count) {
    struct FileScopes* files = xcalloc(1, sizeof(*files));
    files->programs = programs;
    files->scopes = xcalloc(count, sizeof(Scope*));
    files->count = count;
    checker->files = files;
    for (size_t i = 0; i < count; i++) {
        files->scopes[i] = scope_new(checker->current_scope->parent);
        if (!files->scopes[i] ||
            !bind_file_imports(checker, files->scopes[i], ((ProgramNode*)programs[i])->imports) ||
            !check_import_names(checker, files->scopes[i], programs, count)) {
            return 0;
        }
    }
    return 1;
}

// Puts `parent` back above the scope of the unit, and frees the scopes of the files.
static void file_scopes_close(TypeChecker* checker, Scope* unit_scope, Scope* parent) {
    unit_scope->parent = parent;
    struct FileScopes* files = checker->files;
    checker->files = NULL;
    for (size_t i = 0; i < files->count; i++) {
        scope_free(files->scopes[i]);
    }
    free(files->scopes);
    free(files);
}

// stdlib Phase 0 (Task 4): type-check one imported package in its own scope,
// then publish its exported (A-Z) top-level symbols into pkg->exports.
//
// This mirrors the declaration loop of type_check_program and does not call it: the
// lexer-error guard must not run again (it already ran for the whole build).
int type_check_package(TypeChecker* checker, Package* pkg,
                       ASTNode** programs, size_t program_count) {
    if (!checker || !pkg || !programs || program_count == 0) return 0;

    GOO_ASSERT(checker->current_package == pkg);
    checker->in_codegen = false;
    // For qualify_own_shim_call (expression_checker.c). The code generator checks some
    // expressions again, and only this scope is still there then.
    if (shim_signature_has_package(pkg->import_path)) {
        type_checker_seed_package_marker(checker, pkg->import_path, pkg);
    }

    for (size_t i = 0; i < program_count; i++) {
        if (!programs[i] || programs[i]->type != AST_PROGRAM) {
            type_error(checker, programs[i] ? programs[i]->pos : (Position){0},
                       "Expected program node");
            return 0;
        }
    }

    if (!init_functions_name(checker, programs, program_count)) { return 0; }

    // EVERY pass below runs over ALL FILES before the next pass begins. That is
    // the whole content of "the package is the compilation unit": a signature in
    // one file may name a type declared in another, and a body in one file may
    // call a function declared in another, no matter which file
    // resolve_package_dir sorted first. Running the passes per-file instead
    // would make cross-file resolution depend on filename order.

    // Each pass puts the scope of the current file above the package scope (see
    // file_scopes_open). pkg_parent must be back before this function returns: codegen
    // has no file scopes.
    Scope* pkg_scope = checker->current_scope;
    Scope* pkg_parent = pkg_scope->parent;
    if (!file_scopes_open(checker, programs, program_count)) {
        file_scopes_close(checker, pkg_scope, pkg_parent);
        return 0;
    }

    // Mirror type_check_program's comptime pre-pass so an intra-package
    // `is_comptime` const RHS can resolve forward-declared calls.
    bind_comptime_functions(checker, programs, program_count);
    // Name binding only — no expression is resolved above, so it needs no
    // file-import context.

    // P2.3/T1: mirror type_check_program's shell pre-pass so forward and
    // mutual struct/enum references resolve inside a vendored stdlib package
    // too — real upstream Go source relies on this pervasively. Across ALL
    // files first, so a signature in a.go can name a type declared in b.go.
    for (size_t i = 0; i < program_count; i++) {
        ProgramNode* prog = (ProgramNode*)programs[i];
        pkg_scope->parent = checker->files->scopes[i];
        if (!declare_type_shells(checker, prog->decls)) {
            file_scopes_close(checker, pkg_scope, pkg_parent);
            return 0;
        }
    }

    // Two-pass declaration walk (same as type_check_program): register all
    // signatures in source order (pass 1), then check function bodies (pass 2),
    // so a package function may reference another regardless of declaration
    // order — the case that pervades real upstream Go source (e.g.
    // bits.LeadingZeros calls Len, defined far below it). With N files the same
    // argument applies across file boundaries, which is why each of these two
    // loops completes over every file before the next one starts.
    if (!init_order_begin(checker, programs, program_count) ||
        !check_unit_signatures(checker, programs, program_count)) {
        file_scopes_close(checker, pkg_scope, pkg_parent);
        return 0;
    }
    for (size_t i = 0; i < program_count; i++) {
        ProgramNode* prog = (ProgramNode*)programs[i];
        pkg_scope->parent = checker->files->scopes[i];
        for (ASTNode* decl = prog->decls; decl; decl = decl->next) {
            if (decl->type == AST_FUNC_DECL) {
                if (!type_check_function_decl(checker, decl)) {
                    file_scopes_close(checker, pkg_scope, pkg_parent);
                    return 0;
                }
            }
        }
    }

    if (!init_order_finish(checker)) {
        file_scopes_close(checker, pkg_scope, pkg_parent);
        return 0;
    }

    // Publish the package's exported (capitalised) top-level symbols so
    // cross-package selector resolution (Task 5) can reach them by name. Run
    // ONCE over the finished package scope, which now holds every file's
    // top-level symbols — exports are a property of the package, not of a file.
    // Ahead of the cleanup below, while no file scope is attached to confuse it.
    pkg_scope->parent = pkg_parent;
    package_export_filter(checker->current_scope, pkg->exports, pkg);

    // Codegen has no file scopes. A node that names a package keeps the import path
    // that this check found (type_checker_named_package).
    file_scopes_close(checker, pkg_scope, pkg_parent);
    checker->in_codegen = true;
    return checker->error_count == 0;
}

int type_check_declaration(TypeChecker* checker, ASTNode* decl) {
    if (!checker || !decl) return 0;
    
    switch (decl->type) {
        case AST_FUNC_DECL:
            return type_check_function_decl(checker, decl);
        case AST_VAR_DECL:
            return type_check_var_decl(checker, decl);
        case AST_CONST_DECL:
            return type_check_const_decl(checker, decl);
        case AST_TYPE_DECL:
            return type_check_type_decl(checker, decl);
        case AST_CONCEPT_DECL:
            return type_check_concept_decl(checker, decl);
        case AST_EXTERN_DECL:
            return type_check_extern_decl(checker, (ExternDeclNode*)decl);
        default:
            type_error(checker, decl->pos, "Unknown declaration type");
            return 0;
    }
}

// A result field is a *named* result (P3-5) iff its name is not one of the
// synthetic `_0`, `_1`, ... placeholders the parser assigns to anonymous
// tuple-return fields. Synthetic = `_` followed by one or more digits and
// nothing else.
int is_synthetic_result_name(const char* n) {
    if (!n || n[0] != '_' || n[1] == '\0') return 0;
    for (const char* p = n + 1; *p; p++)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}
