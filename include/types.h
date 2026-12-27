#ifndef TYPES_H
#define TYPES_H

#include "ast.h"
#include <stddef.h>
#include <stdint.h>

// Forward declarations
typedef struct Type Type;
typedef struct TypeChecker TypeChecker;
typedef struct Scope Scope;

// Type kinds
typedef enum {
    TYPE_VOID,
    TYPE_BOOL,
    TYPE_INT8,
    TYPE_INT16,
    TYPE_INT32,
    TYPE_INT64,
    TYPE_UINT8,
    TYPE_UINT16,
    TYPE_UINT32,
    TYPE_UINT64,
    TYPE_FLOAT32,
    TYPE_FLOAT64,
    TYPE_STRING,
    TYPE_CHAR,
    
    // Compound types
    TYPE_ARRAY,
    TYPE_SLICE,
    TYPE_MAP,
    TYPE_CHANNEL,
    TYPE_FUNCTION,
    TYPE_POINTER,
    TYPE_REFERENCE,
    TYPE_STRUCT,
    TYPE_ENUM,
    TYPE_INTERFACE,
    
    // Goo extensions
    TYPE_ERROR_UNION,
    TYPE_NULLABLE,
    TYPE_QUALIFIED,  // Type with ownership/mutability qualifiers
    TYPE_CONCEPT,    // Concept type
    
    // Higher-kinded types
    TYPE_PARAM,      // Type parameter (e.g., T in Vec<T>)
    TYPE_PARAM_HKT,  // Higher-kinded type parameter (e.g., F in F<_>)
    TYPE_CONSTRUCTOR,// Type constructor (e.g., Vec, Option)
    TYPE_APPLICATION,// Type application (e.g., Vec<int>)

    // Package marker: the type of an imported package identifier
    // (e.g., the `fmt` in `fmt.Println(...)`). Selector access against
    // this kind resolves through the stdlib symbol table.
    TYPE_PACKAGE,

    TYPE_UNKNOWN,

    // P2.8 T4.2 cascade suppression: the type bound to a name whose
    // initializer already failed type-checking (see
    // register_declared_names_after_failure in type_checker.c). Distinct
    // from TYPE_UNKNOWN (the nil-literal type, which carries its own
    // specific "assignable to nilable kinds" compatibility rules that must
    // NOT apply to a poisoned binding) — a poisoned Type exists purely so a
    // later reference to the name resolves as a known variable instead of
    // re-erroring "Undefined variable", and so the handful of poison-aware
    // choke points (type_check_binary_expr) can propagate it silently
    // rather than emit a second, spurious diagnostic. Never reaches codegen:
    // any diagnostic at all — the root one that caused the poisoning, if
    // nothing else — fails type_check_program and skips code generation.
    TYPE_POISON,
    TYPE_COUNT
} TypeKind;

// Use the OwnershipKind from ast.h to avoid conflicts

// Mutability kinds
typedef enum {
    MUTABILITY_IMMUTABLE,
    MUTABILITY_MUTABLE
} MutabilityKind;

// Channel patterns (from AST)
// Already defined in ast.h as ChannelPattern

// Base type structure
struct Type {
    TypeKind kind;
    size_t size;        // Size in bytes
    size_t align;       // Alignment in bytes
    char* name;         // Type name (for debugging/error messages)
    
    // Type-specific data
    union {
        // Array type
        struct {
            Type* element_type;
            size_t length;
            // Comptime value params (fix round 4): set when this array
            // type's LENGTH expression references a comptime parameter
            // (stamped by type_from_ast's AST_ARRAY_TYPE case and the
            // array-literal checker via goo_expr_references_comptime_param).
            // In a comptime TEMPLATE body, `length` is then the placeholder
            // — const-index and literal-count validation defer to instance
            // time (the checker skips its upper-bound rejection; codegen's
            // index paths re-check against the instance's re-derived REAL
            // length and hard-fail on a genuine violation). 0 for every
            // ordinary array, whose template-time validation is unchanged.
            // Tail-appended within the union member (type_new memsets the
            // whole Type, so it starts 0 on every construction path).
            int comptime_length;
        } array;
        
        // Slice type
        struct {
            Type* element_type;
        } slice;
        
        // Map type
        struct {
            Type* key_type;
            Type* value_type;
        } map;
        
        // Channel type
        struct {
            Type* element_type;
            ChannelPattern pattern;
            char* endpoint;  // Optional network endpoint
            ChannelDirection direction;
        } channel;
        
        // Function type
        struct {
            Type** param_types;
            size_t param_count;
            Type* return_type;
            int is_variadic;
            // Concept constraints for generic functions
            struct ConceptDefinition** concept_constraints;
            size_t concept_constraint_count;
            // Fix 2 (comptime-param functions are not first-class values):
            // set by declare_function_signature whenever the FuncDeclNode
            // this signature was built from has ANY is_comptime_param
            // parameter (methods included). A function/method with this set
            // may only be the CALLEE of a direct call (identifier, method
            // selector on a concrete receiver, or package selector) — never
            // used as a plain value (interface satisfaction, var-decl init,
            // assignment, argument, return, composite storage). Without this
            // gate, aliasing such a function into a value strips away its
            // func_decl_node back-reference (a fresh Variable — e.g. a var,
            // a parameter, an interface method slot — has none), so
            // type_check_call_expr's per-argument comptime-constant check
            // (which walks checked_callee->func_decl_node) can never fire
            // again for that alias: a runtime value silently reaches the
            // comptime slot. New Type structs are calloc/memset-zeroed
            // (type_new), so every OTHER creation site defaults this to 0
            // with no explicit initialization needed.
            int has_comptime_params;
            // The ExternDeclNode of an extern "C" function, else NULL. Such a function
            // is only called, so no other value has this type. Borrowed from the AST.
            struct ASTNode* extern_decl;
        } function;
        
        // Pointer type
        struct {
            Type* pointee_type;
        } pointer;
        
        // Reference type  
        struct {
            Type* referenced_type;
            int is_mutable;
        } reference;
        
        // Struct type
        struct {
            struct StructField* fields;
            size_t field_count;
            char* name;
            // The results of a function, and not one value of a struct type:
            // `(int, string)`, not `struct{ X int; Y string }`.
            bool is_result_list;
        } struct_type;

        // Enum (tagged union) type
        struct {
            char* name;
            struct EnumVariant* variants;
            size_t variant_count;
        } enum_type;

        // Interface type
        struct {
            struct InterfaceMethod* methods;
            size_t method_count;
            char* name;
            // Metadata for synthesized interfaces
            int is_synthesized;
            struct ConceptDefinition* source_concept;
        } interface;
        
        // Error union type (!T)
        struct {
            Type* value_type;
            Type* error_type;  // Usually a standard error type
        } error_union;
        
        // Nullable type (?T)
        struct {
            Type* base_type;
        } nullable;
        
        // Qualified type (with ownership/mutability)
        struct {
            Type* base_type;
            OwnershipKind ownership;
            MutabilityKind mutability;
        } qualified;
        
        // Concept type
        struct {
            char* name;
            ASTNode* type_params;    // Type parameters
            ASTNode* requirements;   // Requirements/constraints
        } concept;
        
        // Type parameter (e.g., T in Vec<T>)
        struct {
            char* name;              // Parameter name
            int index;               // Parameter index in the context
            Type* constraint;        // Optional constraint/bound
        } type_param;
        
        // Higher-kinded type parameter (e.g., F in F<_>)
        struct {
            char* name;              // Parameter name
            int index;               // Parameter index
            size_t arity;            // Number of type parameters expected
            char* kind_signature;    // Kind signature (e.g., "* -> *")
            Type* constraint;        // Optional constraint
        } hkt_param;
        
        // Type constructor (e.g., Vec, Option)
        struct {
            char* name;              // Constructor name
            size_t arity;            // Number of type parameters
            Type** params;           // Type parameters (for generic constructors)
            size_t param_count;      // Number of parameters
            char* kind_signature;    // Kind signature
        } constructor;
        
        // Type application (e.g., Vec<int>)
        struct {
            Type* constructor;       // The type constructor
            Type** arguments;        // Applied type arguments
            size_t arg_count;        // Number of arguments
        } application;
    } data;

    // P4.3 (cross-package method resolution): the Package that declared this
    // named type, stamped by type_check_type_decl whenever
    // checker->current_package was set (i.e. this type was minted while
    // type-checking a source package's own body, not main). NULL for every
    // type declared in main and for anonymous/builtin types. A method call
    // or method-value bind on a package-owned receiver uses this to find the
    // mangled method Variable in the DECLARING package's exports scope
    // (type_checker_lookup_method, type_checker.c) — the package's own body
    // scope is torn down right after it is checked+codegen'd (see
    // compile_resolved_packages in goo.c), so main's scope chain never sees
    // it directly — and codegen mangles the emitted call/thunk symbol as
    // goo_pkg__<pkg>__T__m to match the DEFINITION side, which already
    // prefixes every package method this way (function_codegen.c). NOT
    // owned: points into TypeChecker.packages, which is freed only after
    // codegen completes (every type_checker_free call site follows codegen;
    // see goo.c) — so the pointer stays valid for the Type's entire
    // lifetime. Tail-appended per the no-header-deps convention (ast.h's M10
    // note); type_new() calloc/memsets the whole Type, so this defaults to
    // NULL on every other construction path, and type_copy's shallow `*copy
    // = *type` carries it along unchanged (correct for a non-owned pointer).
    struct Package* owner_package;
};

// Struct field
typedef struct StructField {
    char* name;
    Type* type;
    size_t offset;
    OwnershipKind ownership;
    MutabilityKind mutability;
    // Struct embedding: 1 iff this member was declared anonymously (`Base` /
    // `*Base`). Promotion (src/types/embedding.c) recurses only into flagged
    // members. Appended at the tail — rebuild needs `make clean`.
    int is_embedded;
} StructField;

// One variant of a tagged union: a named payload struct + its discriminant.
typedef struct EnumVariant {
    char* name;
    Type* payload;   // a TYPE_STRUCT (0+ fields)
    int tag;         // discriminant index, 0-based in declaration order
} EnumVariant;

// Interface method
typedef struct InterfaceMethod {
    char* name;
    Type* type;  // Function type
    struct InterfaceMethod* next;  // For linked lists
    // A method that is not exported belongs to the package that declares it: a
    // method of another package with the same name is a different one. NULL for
    // an exported method and for a method of main.
    const struct Package* package;
} InterfaceMethod;

// Variable information for type checking
typedef struct Variable {
    char* name;
    Type* type;
    OwnershipKind ownership;
    MutabilityKind mutability;
    int is_moved;           // For ownership tracking
    int is_borrowed;        // Currently borrowed
    int borrow_count;       // Number of active borrows
    int is_initialized;
    int is_builtin;         // Built-in function/variable
    Position declared_pos;
    // M11-types-const-integrate: comptime-evaluated value attached to
    // is_comptime constants. NULL for non-comptime variables and for
    // comptime constants whose RHS the engine cannot yet evaluate
    // (e.g., user-defined function calls — see M11-engine-recursion).
    // Owned by the Variable; freed in variable_free.
    struct ComptimeValue* comptime_value;
    // stdlib Phase 0: for a TYPE_PACKAGE marker Variable (an imported package
    // identifier such as `mypkg`), this points at the resolved Package whose
    // `exports` scope holds its A-Z top-level symbols, so cross-package
    // selector resolution (Task 5) can reach them. NULL for every ordinary
    // variable and for the hardcoded stdlib markers (handled by the shim).
    // NOT owned — the Package is owned by TypeChecker.packages.
    struct Package* package;
    struct Variable* next;  // For linked list in scope
    // Closures Task 2: the declaring VarDeclNode (or NULL for a binding not
    // backed by one — an if-let bind, a for-range loop variable, or a
    // 2-value `a, b := x, y` short decl/MultiAssignNode). Set at
    // registration by every VarDeclNode-backed binding site (function/
    // literal params, named return params, ordinary var-decls —
    // type_checker.c and expression_checker.c) AND by codegen's own mirror
    // re-registrations of the SAME declarations (function_codegen.c —
    // codegen re-invokes type_check_* internally during its own emission
    // pass and needs an identical, not just equivalent, capture-detection
    // outcome on re-resolution). type_check_identifier's capture path
    // (expression_checker.c) stamps is_captured on this node so codegen's
    // promotion pass can find it; a NULL (or non-AST_VAR_DECL) decl_node
    // when a capture is detected is rejected with a clear error instead of
    // silently under-promoting (see type_checker_record_capture).
    // Tail-appended per the no-header-deps convention (ast.h's M10 note).
    // A package constant has its ConstDeclNode here (init_order.c).
    struct ASTNode* decl_node;
    // Closures Task 2: set alongside decl_node's VarDeclNode->is_captured
    // (type_checker_record_capture) when a nested func literal reads or
    // writes this variable. Codegen reads the VarDeclNode flag (the AST
    // survives into codegen; this Variable does not), so this field exists
    // primarily for checker-side introspection/diagnostics parity with the
    // VarDeclNode flag it mirrors.
    int is_captured;
    // Closures Task 2 (loop-variable capture fix): set for a variable
    // declared BY a loop construct — the 3-clause for's init declaration
    // (`for i := 0; ...`, including a multi-name `for i, j := 0, 1;`) and
    // for-range key/value bindings (`for k, v := range ...`) — at
    // type_check_for_stmt's registration/marking sites (type_checker.c).
    // Capturing such a variable in a closure is REJECTED by
    // type_checker_record_capture (expression_checker.c): modern Go (1.22+)
    // gives each iteration its OWN variable. Codegen does so for a variable
    // whose ADDRESS is taken (escape_outlives_iteration, function_codegen.c),
    // and that rule does not see a capture. Until it does, a capture would
    // silently compute pre-1.22 shared-slot results (the classic loop-capture
    // bug), so it is refused; the `i := i` body-local copy is the
    // supported workaround (an ordinary local — capturable, and its slot is
    // minted per execution of the declaration; see
    // codegen_alloc_local_promoted's decl-site allocation note,
    // function_codegen.c). Tail-appended per the no-header-deps convention.
    int is_loop_var;
    // fix/const-array-length: for a const Variable (type_check_const_decl)
    // whose RHS folds to a compile-time integer via goo_fold_const_int_ctx,
    // the folded value is cached here so a later array-length reference
    // (`[N]int`, `[N+1]int`) can resolve the real length instead of the
    // pre-existing silent placeholder-10 fallback. has_const_int_value is 0
    // for every non-const variable and for any const whose RHS doesn't fold
    // to an integer (e.g. a string const, or a call). Tail-appended per the
    // no-header-deps convention.
    int has_const_int_value;
    uint64_t const_int_value;
    // The float twin of the cache above, set by type_check_const_decl when the
    // RHS folds through goo_fold_const_float_ctx. --emit-qasm3 reads it to
    // print a constant rotation angle (`qir.Rz(theta, q)`).
    int has_const_float_value;
    double const_float_value;
    // A constant with no type of its own, such as `const k = 3`. It takes the
    // type of its context, which `const k int = 3` does not.
    bool is_untyped_const;
    // Sign of the cached constant (a GooConstSign value). const_int_value
    // alone is a 64-bit pattern: -3 and 2^64-3 are the same bits. Division,
    // remainder, right shift and the float conversion need the real sign,
    // so the cache keeps it. GOO_CONST_SIGN_UNKNOWN means an intermediate
    // result left the representable range, so only the bits are valid.
    int const_int_sign;
    // Function generics Task 4: marks this Variable as a generic function
    // TEMPLATE (its FuncDeclNode has type_params != NULL). Set by
    // declare_function_signature alongside registration. generic_decl is the
    // back-reference codegen's monomorphizer (M3) will instantiate from;
    // type_param_count is the total number of type-param names across all
    // groups (tpn in declare_function_signature). is_generic is 0 and
    // generic_decl is NULL for every ordinary (non-generic) function/variable.
    int is_generic;
    struct ASTNode* generic_decl;
    size_t type_param_count;
    // Comptime value parameters (Task 2): the FuncDeclNode this Variable was
    // registered from (declare_function_signature), for EVERY function/method
    // Variable — not just generic templates (contrast generic_decl, which
    // stays NULL here). Lets the call-argument checker (expression_checker.c)
    // walk the callee's real parameter list and read each VarDeclNode's
    // is_comptime_param flag, positionally matched against param_types[idx]
    // (recv_offset already accounts for a spliced method receiver). NULL for
    // every non-function Variable (ordinary locals, consts, package markers).
    // Not owned — the FuncDeclNode is owned by the AST, freed independently.
    struct ASTNode* func_decl_node;
    // P6 M1 (comptime-wall lift): for a function EXPORT COPY published into a
    // package's `exports` scope (package_export_filter), the Package that owns
    // that function — so the comptime monomorphizer (comptime_instantiate,
    // monomorphize.c) can package-qualify the instance symbol
    // (goo_pkg__<pkg>__<base>__n<v>) and a user `func Fill` never shares an
    // instance with `cpkg.Fill`. NULL for every non-export Variable, including
    // a package's OWN inner-scope function Variable (which scope_pop frees
    // after the package's codegen) — the seed-recording guard in
    // expression_checker.c reads exactly this NULL to reject a same-package
    // internal comptime call whose inner-scope callee would dangle before the
    // main-pass monomorphizer runs. Not owned — the Package is owned by
    // TypeChecker.packages. Tail-appended per the no-header-deps convention.
    struct Package* owner_pkg;
    // The string twin of the integer cache above, set by type_check_const_decl
    // when the RHS folds through goo_fold_const_string_ctx. A later const reads
    // it to fold `Hello + World`.
    // const_string_value is OWNED (variable_free frees it), holds
    // const_string_len bytes plus a NUL, and may contain NUL bytes.
    int has_const_string_value;
    char* const_string_value;
    size_t const_string_len;
    // Set on the EXPORT COPY of a package-level `var` (package_export_filter).
    // The copy has no decl_node, so this flag is the only way a reader of
    // `pkg.Name` can tell a variable from a constant (#517).
    int is_package_var;
    // Set on the EXPORT COPY of a constant when its package is generated: the
    // LLVMValueRef that the package itself uses for the constant. An importer has
    // no other source for the value of `pkg.K`. The LLVM context owns it.
    void* emitted_constant;
} Variable;

// Closures Task 2: cap on simultaneously-open func-literal nesting tracked by
// TypeChecker.literal_stack (below) — see that field's doc comment.
#define GOO_CLOSURE_MAX_NESTING 64

// Scope for variable and type tracking
struct Scope {
    Variable* variables;
    struct Scope* parent;
    int scope_id;
    // Closures Task 2: set for the scope pushed as a function's OR a func
    // literal's own body (type_check_function_decl / type_check_func_lit,
    // and their codegen mirrors in function_codegen.c) — never for a plain
    // nested block scope (if/for/switch/etc — an ordinary scope_push leaves
    // this 0). type_check_identifier (expression_checker.c) walks ->parent
    // counting these to detect a capture: a resolution that has to leave at
    // least one such scope before finding its binding. Tail-appended per
    // the no-header-deps convention (ast.h's M10 note).
    int is_function_boundary;
    // How many `arena` blocks hold this scope. A new scope takes the number of
    // its parent, and the scope of an arena block adds one.
    size_t arena_depth;
};

// Imported package namespace. Each imported package owns an `exports` scope
// holding fresh Variable copies of its capitalised (A-Z) top-level symbols.
// `state` drives cycle detection during resolution: 0=unvisited, 1=in-progress,
// 2=done. `import_path`/`name` are owned (str_dup'd) and freed in
// type_checker_free.
typedef struct Package {
    char* import_path;      // canonical import path (owned)
    char* name;             // package identifier used at call sites (owned)
    Scope* exports;         // fresh Variable copies of exported symbols (owned)
    int state;              // 0=unvisited 1=in-progress 2=done
    struct Package* next;   // intrusive list link
    // P6 M1 (comptime-wall lift): the package's PROGRAM ASTs — ONE PER FILE,
    // since a package is the union of its files (multi-file-packages arc).
    // Ownership is transferred here from the PkgGraph
    // (compile_resolved_packages, goo.c) after the package compiles. The
    // PkgGraph is torn down (pkg_graph_free) before main is
    // type-checked/codegen'd, but a comptime-param package function's template
    // FuncDecl — reachable via an export copy's func_decl_node — must survive
    // until main's monomorphizer emits its instances (codegen_monomorphize).
    // Holding the ASTs on the Package, which outlives codegen (freed only at
    // type_checker_free), is what keeps that FuncDecl (and every package-level
    // symbol its body references) alive.
    //
    // An ARRAY, deliberately not a ->next chain: ast_node_free recurses into
    // ->next (ast.c), so chaining the per-file PROGRAM nodes would make one
    // free reach all of them and turn the per-element teardown below into a
    // double free. Each element is an independent root.
    //
    // Empty (NULL / 0) for a package whose ASTs the graph still owns (compile
    // failed, or no transfer yet). Each element is freed by ast_node_free in
    // type_checker_free.
    struct ASTNode** owned_asts;
    size_t owned_ast_count;

    // The per-file source paths those ASTs were parsed under, transferred with
    // them and freed at the same time. NOT decoration: every Position stamped
    // while parsing a file stores this exact `char*`, and diagnostics
    // dereference it whenever they are rendered. The ASTs outlive the PkgGraph
    // (that is the point of owned_asts), and a comptime template's positions can
    // still be reported during MAIN's monomorphization, long after the graph is
    // gone — so a filename owned by the graph would be freed while live
    // Positions still pointed at it. Same length as owned_asts, same lifetime.
    char** owned_file_names;
    size_t owned_file_name_count;

    // Copies of every method declaration, also of the ones that `exports`
    // leaves out (`box__Get`, `T__hidden`). NULL for a shim package, whose
    // methods are all in `exports`. type_checker_lookup_method reads it only
    // under TypeChecker.all_methods_visible.
    Scope* methods;
} Package;

// Forward declarations for enhanced interface system
struct ConstraintInferenceEngine;
struct ConceptRegistry;
struct HKTRegistry;
struct ProtocolRegistry;

// Forward declaration for compile-time integration
struct ComptimeContext;
struct ComptimeValue;

// Compile-time type computation result
typedef struct ComptimeTypeResult {
    Type* type;                     // Computed type
    struct ComptimeValue* value;    // Associated compile-time value (if any)
    int is_valid;                   // Whether computation succeeded
    char* error_message;            // Error message if computation failed
} ComptimeTypeResult;

// Type-level function for compile-time evaluation
typedef struct TypeFunction {
    char* name;                     // Function name
    Type** param_types;             // Parameter types
    size_t param_count;             // Number of parameters
    Type* return_type;              // Return type (may be computed)
    ASTNode* body;                  // Function body for compile-time evaluation
    int is_comptime_only;           // Can only be called at compile time
    struct TypeFunction* next;      // For linked lists
} TypeFunction;

// Compile-time type context for the type checker
typedef struct ComptimeTypeContext {
    struct ComptimeContext* comptime_ctx;  // Main comptime context
    TypeFunction* type_functions;          // Available type-level functions
    Type** computed_types;                 // Cache of computed types
    size_t computed_type_count;
    size_t computed_type_capacity;
} ComptimeTypeContext;

// Function generics Task 6: one resolved call-site instantiation, appended by
// type_check_record_instantiation (type_checker.c) whenever a call through a
// generic Variable (fn->is_generic) has its type arguments successfully
// inferred. `fn` is the generic template Variable itself (fn->generic_decl is
// the FuncDeclNode the monomorphizer instantiates from); `args[i]` is the
// concrete Type bound to fn's type-param index i, `n` == fn->type_param_count.
// `args` is a malloc'd COPY of the call site's inferred bindings, independent
// of that same call's CallExprNode.type_args (expression_checker.c's
// type_check_generic_call builds both from one calloc'd array but hands each
// side its own copy) — this list's node and its `args` array are owned and
// freed together by type_checker_free, entirely independent of the AST's own
// teardown (ast_node_free), so neither free path depends on the other's
// ordering or reasons about a shared pointer. Intrusive singly-linked list,
// head at TypeChecker.instantiations (below); the same {fn,args} tuple may be
// recorded more than once for repeated calls with the same type arguments —
// deduplication is the monomorphizer's job (Task 9), not this recorder's.
//
// Comptime+generic composition (sub-project 2): `comptime_values`/
// `comptime_value_n` carry the comptime axis for a function that declares
// BOTH `[T]` type params and `comptime` value params — a composed call's
// SINGLE seed on this list carries both payloads, keyed together (see
// type_check_generic_call, expression_checker.c). A generic-only function
// (no comptime params) always records `comptime_value_n == 0`,
// `comptime_values == NULL` here — the plain ComptimeInstantiation list
// below is untouched by generic calls and continues to serve ONLY
// non-generic comptime-param functions (see that struct's doc comment for
// which functions land on which list). Like `args` above, `comptime_values`
// is a malloc'd COPY the caller hands off ownership of; freed alongside
// `args` in type_checker_free, same non-double-free reasoning. Appended at
// the STRUCT TAIL per the no-header-deps convention (ast.h's note) — a
// mid-list field insertion would shift every field after it.
typedef struct GenericInstantiation {
    Variable* fn;
    Type** args;
    size_t n;
    struct GenericInstantiation* next;
    int64_t* comptime_values;
    size_t comptime_value_n;
} GenericInstantiation;

// Comptime value params Task 3: one resolved call-site instantiation for a
// comptime-parameterized function, appended by
// type_check_record_comptime_instantiation (type_checker.c) whenever a
// direct call to a has_comptime_params function type-checks successfully.
// Mirrors GenericInstantiation (the type-arg axis) but keys on int64_t
// comptime VALUES instead of concrete Types. Kept as its own list for a
// PLAIN (non-generic) comptime-parameterized function. UPDATE (sub-project 2,
// comptime+generic composition): the two axes CAN now coexist on one
// FuncDeclNode (`func kernel[T any](comptime n int, data T)`), but a
// composed function's instantiations never land here — they're recorded on
// GenericInstantiation's comptime_values/comptime_value_n tail fields
// instead (type_check_generic_call, expression_checker.c), since a call
// through a generic Variable is dispatched there entirely, never reaching
// this list's sole recording site (type_check_call_expr, gated on a plain
// non-generic identifier callee). So the split is still exact — every
// FuncDeclNode's instantiations live on exactly one of the two lists, keyed
// on whether it declares `[T]` type params — and neither axis's consumer
// (mono_instantiate's type-substitution walk vs. the comptime worklist in
// monomorphize.c) has to guard against the other's fields being
// absent/meaningless for the entries it actually walks. `fn` is the
// plain-function Variable itself (fn->func_decl_node is the FuncDeclNode the
// monomorphizer instantiates from — see that field's own doc comment: unlike
// generic_decl, it is set for EVERY function, not just templates). `values`/
// `n` are a malloc'd COPY of the call site's CallExprNode.comptime_value_args,
// independently owned and freed with this list (type_checker_free), same
// ownership split GenericInstantiation uses for its own `args`. The same
// {fn,values} tuple may be recorded more than once for repeated calls with
// identical comptime arguments — dedup is the monomorphizer's job (mirrors
// GenericInstantiation here too).
typedef struct ComptimeInstantiation {
    Variable* fn;
    int64_t* values;
    size_t n;
    struct ComptimeInstantiation* next;
} ComptimeInstantiation;

// gofmt-syntax-b Task 3 (P1.7): fallthrough legality context. Persisted
// TypeChecker state (not a call-stack parameter) so a `fallthrough` buried
// in a NESTED block — an if/for/block inside a case clause's own body, not
// the clause's direct statement list — still resolves to a meaningful
// diagnostic instead of a misleading "outside any switch" one. See
// type_check_switch_like_body's doc comment (type_checker.c) for the full
// design; save/restored around each of the three clause-body-walking call
// sites (expression switch, type switch, select) and reset to NONE for the
// duration of a nested func-literal body (expression_checker.c), mirroring
// label_count's own independent-namespace save/restore.
typedef enum {
    FALLTHROUGH_CTX_NONE = 0,     // not inside any switch/select clause body
    FALLTHROUGH_CTX_EXPR_SWITCH,  // inside an expression-switch clause body
    FALLTHROUGH_CTX_TYPE_SWITCH,  // inside a type-switch clause body
    FALLTHROUGH_CTX_SELECT,       // inside a select-case body
} FallthroughContext;

// Codegen-hardening R1-TC: per-function scratch state for the function (or
// func literal) CURRENTLY being body-checked — active generic type
// parameters, the open-func-literal stack, the label registry, the
// goto-label registry, and the arena-nesting chain the latter snapshots.
// Previously these were six separate field groups directly on TypeChecker
// (active_type_params/active_type_param_count, literal_stack/
// literal_stack_len, label_names/label_positions/label_count, goto_label_
// names/goto_label_count, arena_chain/arena_chain_depth, goto_label_arena_
// chain/goto_label_arena_depth); consolidating them here means
// type_check_function_decl and type_check_func_lit save/restore the WHOLE
// family with one struct assignment (tc_fctx_save/tc_fctx_restore) instead
// of an enumerated local-variable save/restore per field, mirroring
// ControlFlowContext's role for codegen (codegen_cfctx.h, R1) — see
// docs/superpowers/specs/2026-07-09-codegen-hardening-design.md, section
// R1-TC. NOTE this struct deliberately does NOT include fallthrough_ctx
// (TypeChecker's own field, above): that field's independent-namespace
// save/restore is unchanged by this refactor.
typedef struct TcFunctionContext {
    // Function generics Task 3: active generic type parameters, innermost
    // function's params on top. Consulted by type_from_ast so a bare `T` in
    // a generic function's signature/body resolves to its TYPE_PARAM Type
    // instead of "Unknown type 'T'". Pushed by declare_function_signature
    // and type_check_function_decl (popped on every return path of both —
    // a missed pop leaks type params into sibling functions) via
    // type_checker_push_type_param/type_checker_pop_type_params — NOT
    // reset at a func-literal boundary (a closure inherits its enclosing
    // function's type params; Go has no generic func literals of its own).
    // Fixed array, not malloc'd: type-param-list nesting is bounded by
    // source structure (Tier A functions are small).
    Type* active_type_params[32];
    size_t active_type_param_count;

    // Closures Task 2: stack of func literals currently being body-checked
    // (innermost = last, index literal_stack_len-1), pushed/popped by
    // type_check_func_lit (expression_checker.c) around its own body check,
    // symmetric with (and immediately alongside) that function's existing
    // scope_push/scope_pop. Used by type_check_identifier's capture path
    // (type_checker_record_capture) to record a capture on EVERY literal
    // between a boundary-crossing reference and its declaring scope — the
    // classic nested-closure "missing middle env" bug: an inner literal's
    // own env is populated correctly, but each INTERMEDIATE literal must
    // ALSO carry the name through its own env to relay the slot pointer
    // inward. A fixed array (not malloc'd) since literal nesting depth is
    // bounded by source structure, not runtime data — no realistic program
    // nests closures anywhere near GOO_CLOSURE_MAX_NESTING deep; a program
    // that does silently stops recording further capture relaying past the
    // cap rather than crashing (see type_check_func_lit's push).
    struct ASTNode* literal_stack[GOO_CLOSURE_MAX_NESTING];
    size_t literal_stack_len;

    // gofmt-syntax-b Task 1 (P1.5): per-function flat label registry. Labels
    // are FUNCTION-scoped in Go (not block/lexical-scoped — the same name
    // used in two disjoint sibling blocks of one function is still a
    // duplicate), so a flat array reset at function entry (and around each
    // func-literal body, which gets its own independent label namespace) is
    // the right shape, not a stack. Fixed-size like active_type_params above
    // (source-bounded, not runtime data). type_check_statement's
    // AST_LABEL_STMT case appends here (positioned duplicate-label error on
    // a name already present); labeled break/continue's "does this label
    // exist and enclose me" check is a CODEGEN-time concern (mirrors the
    // existing unlabeled break/continue, which is likewise unchecked at
    // typecheck time — see type_check_statement's AST_BREAK_STMT case).
    char* label_names[64];
    Position label_positions[64];
    size_t label_count;

    // gofmt-syntax-b Task 2 (P1.6): per-function set of every label
    // declared ANYWHERE in the body, populated by a structural pre-pass
    // (type_check_collect_goto_labels, type_checker.c) run BEFORE the
    // normal statement walk so a `goto` can validate against a label that
    // appears LATER in the source (forward references are legal in Go).
    // Deliberately a SEPARATE array from label_names above rather than
    // reused: label_names is populated incrementally, in declaration
    // order, by the main walk's AST_LABEL_STMT case (T1's duplicate-label
    // diagnostic depends on that exact ordering) — pre-populating it here
    // instead would make every label look like an immediate duplicate of
    // itself. This array tolerates duplicate names (recorded once; T1's
    // pass still reports the duplicate-label error at its own place).
    // Reset (save/restore) at function entry and around each func-literal
    // body, same convention and bound as label_names.
    char* goto_label_names[64];
    size_t goto_label_count;

    // arena-goto fix (2026-07-09, findings "goto out of an arena{} block
    // skips goo_arena_free" + "goto backward into an arena{} block
    // double-frees"): current enclosing-arena-block IDENTITY chain
    // (outermost first), maintained as scratch state by BOTH structural
    // walks that visit AST_ARENA_BLOCK — the goto_label_names pre-pass
    // (type_check_collect_goto_labels) and the main statement walk
    // (type_check_statement's own AST_ARENA_BLOCK case). Safe to share one
    // array across the two passes: each pass fully unwinds its own pushes
    // (pop mirrors push) before returning, so by the time pass N+1 begins,
    // arena_chain_depth is back to whatever pass N started it at. Entries
    // are borrowed ArenaBlockNode* AST pointers (stable for the whole
    // compilation, never freed here) used only for pointer-identity
    // comparison — never dereferenced. Bound matches codegen's own
    // arena_stack cap (codegen.h) since that is what ultimately emits the
    // frees this chain drives; nesting past it silently stops being
    // recorded (same "silently drop past the fixed depth" convention as
    // codegen_arena_push, codegen.c), not a hard error.
    void* arena_chain[16];
    size_t arena_chain_depth;

    // Per-goto-label-table-entry (parallel to goto_label_names/
    // goto_label_count above — index i here matches goto_label_names[i])
    // snapshot of arena_chain at the moment the pre-pass first recorded
    // that label. type_check_statement's AST_GOTO_STMT case uses this to
    // reject a `goto` whose OWN current arena_chain does not have this
    // snapshot as a prefix — i.e. a goto that would need to silently
    // *enter* an arena block it is not already inside (the double-free
    // SIGSEGV shape). A goto that only *exits* one or more arenas (the
    // snapshot IS a prefix of, or equal to, the goto's own chain) is
    // legal; codegen frees exactly those extra arenas, mirroring how
    // break/continue already free arenas above the target loop frame.
    void* goto_label_arena_chain[64][16];
    size_t goto_label_arena_depth[64];

    // Where the statement that is being checked hangs in its list, so that the
    // check can put a declaration in front of it. NULL outside a list.
    struct ASTNode** stmt_slot;
} TcFunctionContext;

// Whole-struct save/restore — one assignment each, so type_check_function_decl
// and type_check_func_lit save the enclosing (or outer-namespace) state,
// reset what they must for their own fresh body-check, and restore the saved
// state afterward, with no per-field enumeration to fall out of sync as this
// struct grows. Mirrors cfctx_save/cfctx_restore (codegen_cfctx.h, R1)
// exactly.
void tc_fctx_save(TcFunctionContext* out, const TcFunctionContext* ctx);
void tc_fctx_restore(TcFunctionContext* ctx, const TcFunctionContext* saved);

// Per-function/per-func-literal reset: clears the two counters that are
// UNCONDITIONALLY zeroed at every such boundary today (label_count,
// goto_label_count — see their own doc comments above for why each needs an
// explicit reset rather than self-balancing). Mirrors cfctx_reset's own
// minimal scope (codegen_cfctx.h): active_type_params/literal_stack keep
// their own dedicated push/pop APIs (type_checker_push_type_param et al.,
// the literal_stack push in type_check_func_lit) untouched by this reset,
// and arena_chain_depth's reset is func-literal-boundary-only — inlined at
// that one call site exactly like ControlFlowContext.loop_depth's own extra
// reset in codegen_generate_func_lit, rather than folded in here.
void tc_fctx_reset(TcFunctionContext* ctx);

// Type checker state
struct TypeChecker {
    Scope* current_scope;
    int next_scope_id;
    Type** builtin_types;   // Array of builtin types
    
    // Error reporting
    char* current_file;
    int error_count;
    int warning_count;
    
    // Type cache for performance
    Type** type_cache;
    size_t type_cache_size;
    size_t type_cache_capacity;
    
    // Enhanced interface system components
    struct ConstraintInferenceEngine* constraint_engine;
    struct ConceptRegistry* concept_registry;
    struct HKTRegistry* hkt_registry;
    struct ProtocolRegistry* protocol_registry;
    
    // Compile-time type computation support
    ComptimeTypeContext* comptime_type_ctx;
    // The scope of the package whose functions comptime can call. Not owned.
    Scope* comptime_scope;

    // Return type of the enclosing function — set when entering a function body
    // so that context-sensitive builtins (e.g. error()) can look it up.
    Type* current_return_type;

    // Imported-package registry (stdlib Phase 0 scaffolding). `packages` is the
    // head of a linked list of resolved packages; `current_package` is the
    // package whose body is being checked (NULL == the main package). Both are
    // NULL until Task 3 wires import resolution in.
    Package* packages;
    Package* current_package;

    // Function generics Task 6: head of the linked list of resolved
    // generic-call instantiations recorded by type_check_record_instantiation
    // during call checking. NULL until the first generic call type-checks
    // successfully. The monomorphizer (Task 9) walks this list after
    // type_check_program returns to know which concrete instantiations of
    // each generic function to emit; torn down in type_checker_free.
    GenericInstantiation* instantiations;

    // Comptime value params Task 3: head of the linked list of resolved
    // comptime-call instantiations recorded by
    // type_check_record_comptime_instantiation during call checking. NULL
    // until the first comptime call type-checks successfully. The
    // monomorphizer (codegen_monomorphize, monomorphize.c) walks this list
    // after type_check_program returns, alongside `instantiations` above, to
    // know which concrete value-specializations of each comptime-param
    // function to emit; torn down in type_checker_free.
    ComptimeInstantiation* comptime_instantiations;

    // gofmt-syntax-b Task 3 (P1.7): current fallthrough legality context —
    // see FallthroughContext's doc comment above. Explicitly set to NONE in
    // type_checker_new (the struct is malloc'd, not calloc'd, same
    // convention as label_count/goto_label_count just above).
    FallthroughContext fallthrough_ctx;

    // Codegen-hardening R1-TC: consolidated per-function scratch state —
    // formerly active_type_params/active_type_param_count, literal_stack/
    // literal_stack_len, label_names/label_positions/label_count,
    // goto_label_names/goto_label_count, arena_chain/arena_chain_depth, and
    // goto_label_arena_chain/goto_label_arena_depth as six separate field
    // groups directly on TypeChecker. See TcFunctionContext's own doc
    // comment above for the field-by-field detail and the tc_fctx_* API
    // (save/restore/reset) that replaces the old hand-enumerated per-field
    // save/reset/restore at each function- and func-literal-body-check
    // boundary (type_check_function_decl, type_checker.c;
    // type_check_func_lit, expression_checker.c) — the exact same
    // information-leakage class R1's ControlFlowContext closes off for
    // codegen (docs/superpowers/specs/2026-07-09-codegen-hardening-design.md,
    // section R1-TC). Tail-appended per the no-header-deps convention
    // (ast.h's M10 comment).
    TcFunctionContext tc_fctx;

    // P3.6 (method values): set by type_check_call_expr immediately before
    // it type-checks a selector-expression callee (call->function), so
    // type_check_selector_expr knows whether ITS result feeds a call
    // directly (receiver stays spliced as params[0] — the existing wire
    // format the call path's recv_offset logic depends on) or lands in a
    // plain value position (`f := c.get` — receiver stripped, a callable
    // func value). Tail-appended per the M10 convention (ast.h).
    int selector_call_position;

    // Set while codegen fills the interface rows (interface_convert.c): the
    // dynamic type of a value can be a type that its package does not export,
    // and an interface can ask for a method that is not exported.
    bool all_methods_visible;

    // Dependency order of package-level declarations (issues #504, #505).
    // decl_unit is the set of top-level declarations of the unit (main, or
    // one package) whose signatures are being checked. It is non-NULL only
    // during that pass, and it is what lets a use of a later const, var or
    // function check that declaration on demand
    // (type_checker_resolve_pending_decl).
    //
    // value_decl_order lists the const and var declarations of the LAST
    // unit checked: first in the order in which their checks finished, and
    // then, after the function bodies, in Go's initialisation order, constants
    // first where they can be (init_order.c). Codegen emits them in this order
    // (codegen_generate_unit_value_decls). The nodes are borrowed.
    struct DeclUnit* decl_unit;
    struct ASTNode** value_decl_order;
    size_t value_decl_order_count;
    size_t value_decl_order_cap;

    // The uses of the unit whose signatures and bodies are being checked
    // (src/types/init_order.c). NULL outside that check.
    struct InitOrder* init_order;

    // The number of names made for the results of `g(f())`.
    unsigned result_name_count;

    // Code generation runs, and checks some nodes again. Its scope can lack a
    // binding that the first check had, and a lookup then finds an outer constant
    // of the same name. So only the first check attaches a constant to a node.
    bool in_codegen;
};

// Type creation functions
Type* type_new(TypeKind kind);
Type* type_void(void);
Type* type_bool(void);
Type* type_int(int bits, int is_signed);
Type* type_float(int bits);
Type* type_string_type(void);
Type* type_char(void);
Type* type_poison(void);  // P2.8 T4.2 cascade-suppression marker — see TYPE_POISON

Type* type_array(Type* element_type, size_t length);
Type* type_slice(Type* element_type);
Type* type_map(Type* key_type, Type* value_type);
Type* type_channel(Type* element_type, ChannelPattern pattern);
// `chan<- T` or `<-chan T`. With CHANNEL_BOTH the same as type_channel.
Type* type_directed_channel(Type* element_type, ChannelDirection direction);
Type* type_function(Type** param_types, size_t param_count, Type* return_type);

// The signature a method selector yields in VALUE position: `method_type`
// minus the receiver spliced at params[0] (type_check_function_decl puts a
// receiver there for every method). Returns NULL if param_count is 0, which
// is an invariant violation rather than a method with no arguments.
//
// The result is a FRESH type that owns its params — type_function copies the
// array it is given, so passing a pointer into the middle of method_type's own
// array is safe. `is_variadic` is copied across explicitly, because
// type_function always zero-initialises it.
//
// Two consumers: the checker's method-value path (expression_checker.c) and
// codegen's bound-thunk path (composite_codegen.c), which cannot rely on the
// checker having stripped anything — see that call site.
Type* type_strip_receiver(Type* method_type);
Type* type_pointer(Type* pointee_type);
Type* type_reference(Type* referenced_type, int is_mutable);

// Goo extension types
Type* type_error_union(Type* value_type, Type* error_type);
Type* type_nullable(Type* base_type);
Type* type_qualified(Type* base_type, OwnershipKind ownership, MutabilityKind mutability);
Type* type_concept(const char* name);

// Higher-kinded type creation functions
Type* type_param(const char* name, int index, Type* constraint);
Type* type_param_hkt(const char* name, int index, size_t arity, const char* kind_signature, Type* constraint);
Type* type_constructor(const char* name, size_t arity, const char* kind_signature);

// Type operations
void type_free(Type* type);
Type* type_copy(const Type* type);
int type_equals(const Type* a, const Type* b);
int type_compatible(const Type* from, const Type* to);
// The first method of the interface `want` that the interface `have` does not
// have, or NULL when a value of type `have` can go into a `want`. A `have` that is
// not an interface has no methods.
const InterfaceMethod* type_interface_missing(const Type* have, const Type* want);
const char* type_to_string(const Type* type);
size_t type_size(const Type* type);
size_t type_align(const Type* type);

// Method support: a method `func (T) m()` lowers to an ordinary function
// named "T__m" (see type_method_mangled_name). type_receiver_name extracts
// the receiver's struct name (unwrapping a *T pointer receiver) for mangling.
char* type_method_mangled_name(const char* type_name, const char* method_name);
const char* type_receiver_name(const Type* type);

// P4.3 (packages-B, cross-package methods): the Package that owns the
// receiver type type_receiver_name resolves to (same *T-unwrap rule) — i.e.
// type->owner_package after unwrapping a pointer receiver. NULL when the
// type was declared in main or is anonymous/builtin.
struct Package* type_receiver_owner_package(const Type* type);

// A string that is equal for two types when Go calls them identical, and for no
// others. `bindings` gives the types of the type parameters in a generic
// instance, and it can be NULL. Use this to compare types or to key a cache, and
// never Type.name, which is only for messages. The caller frees the result.
char* type_identity(const Type* t, Type* const* bindings, size_t binding_count);

// P4-3: does `concrete`'s method set satisfy interface `iface`? Returns 1 if so
// (or for the empty interface). On failure returns 0 and writes the offending
// method name and reason ("missing" / "signature mismatch" / "comptime" — a
// method with a `comptime` parameter, see report_comptime_method_not_satisfied
// below) to the out params.
int type_interface_satisfied(TypeChecker* checker, Type* iface,
                             Type* concrete, const char** method_out,
                             const char** reason_out);

// Fix 2 (comptime-param functions are not first-class values): shared
// diagnostic for the reason_out == "comptime" case above — every caller of
// type_interface_satisfied special-cases that reason with this instead of
// its own generic "X does not implement Y" message, so the wording stays in
// one place. `method` is the offending method name (method_out).
void report_comptime_method_not_satisfied(TypeChecker* checker, Position pos,
                                          const char* method);

// Validate assigning `src` into a `target`-typed location. For an interface
// target this accepts a concrete type or an interface that has its methods
// (emitting "X does not implement Y" otherwise); for a non-interface target it
// falls back to type_compatible. Returns 1 if the assignment is allowed.
int check_interface_assign(TypeChecker* checker, Type* src, Type* target,
                           Position pos);

// Fix 2 (comptime-param functions are not first-class values): a function
// with any `comptime` parameter may only be the CALLEE of a direct call
// (identifier, method selector on a concrete receiver, or package selector)
// — never captured as a plain value. `t` is the VALUE's type at a
// value-consuming site (var-decl init, assignment RHS, call argument, return
// expression, composite storage — NOT the callee position of a call, which
// must stay unchecked here). No-ops (returns 1) unless `t` is a TYPE_FUNCTION
// with has_comptime_params set. `src_expr`, if the identifier or bound-method
// selector the value came from, supplies the function's declared name for
// the diagnostic; pass NULL if unavailable (falls back to the type's
// rendered name). `context` is a short verb phrase completing "function 'x'
// has comptime parameters and cannot be <context>" (e.g. "used as a value",
// "passed as an argument", "returned"). Emits that diagnostic and returns 0
// on rejection.
int reject_comptime_function_value(TypeChecker* checker, struct ASTNode* src_expr,
                                   Type* t, Position pos, const char* context);

// Type checking utilities
int type_is_integer(const Type* type);
int type_is_float(const Type* type);
int type_is_numeric(const Type* type);
int type_is_signed(const Type* type);
int type_is_pointer_like(const Type* type);
int type_is_nilable_ref_kind(const Type* type);
int type_is_nullable(const Type* type);
int type_is_error_union(const Type* type);
int type_is_error(const Type* type);
int type_is_poison(const Type* type);
// Whether `t` is the results of a function with two or more of them.
static inline bool type_is_result_list(const Type* t) {
    return t && t->kind == TYPE_STRUCT && t->data.struct_type.is_result_list;
}
int type_is_error_result_tuple(const Type* type);
int type_struct_fields_comparable(const Type* type);
// The first leaf type that stops `==` on `type`, or NULL when comparable.
// `*unsupported` is set to 1 when Go allows it but the v1 comparator cannot
// lower it (an interface). `unsupported` may be NULL.
const Type* type_struct_uncomparable_field(const Type* type, int* unsupported);

// Type checker functions
TypeChecker* type_checker_new(void);
void type_checker_free(TypeChecker* checker);

// Package registry (stdlib Phase 0). find is a linear search by import path;
// add str_dup's both strings, allocates a fresh exports scope, and pushes onto
// the checker's package list. package_export_filter copies every A-Z-leading
// top-level symbol of `pkg_scope` into `exports` as a FRESH Variable (so the two
// scopes never share ownership of the same Variable node).
Package* type_checker_find_package(TypeChecker* checker, const char* import_path);
Package* type_checker_add_package(TypeChecker* checker, const char* import_path, const char* name);
void package_export_filter(Scope* pkg_scope, Scope* exports, struct Package* owner);

// Seed a TYPE_PACKAGE marker for an imported package into the current scope,
// carrying the resolved Package*. This is the SINGLE seeding path for both the
// conditional stdlib-shim markers (driver, on real `import`) and user-package
// markers, replacing the former always-on seeding in
// type_checker_add_builtin_functions. Returns the marker or NULL.
Variable* type_checker_seed_package_marker(TypeChecker* checker,
                                           const char* name, Package* package);

// Task B (alias imports): the single choke point for resolving a package-
// qualified selector's dispatch key. `ident_name` is the SOURCE-LEVEL text
// used at the use site (e.g. "f" in `f.Println(...)` after `import f
// "fmt"`) — resolve it to the package marker's canonical import_path
// (Package->import_path, set once from the import declaration and immune
// to whatever alias spelling the call site uses) so shim-table lookups
// (stdlib_package_lookup, shim_signature_*, and every codegen `pkg->name`
// strcmp against a hardcoded shim name) key off the package's REAL identity
// instead of the alias. Falls back to `ident_name` unchanged when no
// marker/package is found (non-package identifiers, or a lookup miss) —
// every unaliased call site is a no-op through here, since import_path ==
// the bare name in that case anyway.
const char* type_checker_pkg_dispatch_name(TypeChecker* checker, const char* ident_name);

// Scope management
Scope* scope_new(Scope* parent);
void scope_free(Scope* scope);
void scope_push(TypeChecker* checker);
void scope_pop(TypeChecker* checker);

// Variable management
Variable* variable_new(const char* name, Type* type, Position pos);
void variable_free(Variable* var);
int scope_add_variable(Scope* scope, Variable* var);
Variable* scope_lookup_variable(Scope* scope, const char* name);

// Check, now, a package-level const, var or function named `name` that the
// current unit declares but has not checked yet. `use_pos` is the position
// of the use, for the cycle diagnostic.
//   1  a declaration of `name` was checked: look the name up again.
//   0  no unchecked declaration has this name.
//  -1  the declaration failed, or it is being checked already (a cycle).
//      The diagnostic was printed.
int type_checker_resolve_pending_decl(TypeChecker* checker, const char* name,
                                      Position use_pos);
Variable* type_checker_lookup_variable(TypeChecker* checker, const char* name);

// P4.3 (packages-B, cross-package methods): resolve a method Variable for
// `recv_type`, routed by the receiver type's OWNING package (Type.owner_
// package) — NOT by whichever scope resolves the bare name first. For a
// CROSS-package receiver (owner set and != current_package) the declaring
// package's exports scope is the ONLY source consulted (Go: methods on a
// package's type can only be defined in that package) — a bare current-scope
// hit would be a same-named MAIN type's method silently hijacking dispatch
// (review-fix CRITICAL; see pkg_method_hijack_probe). The package's own body
// scope is torn down right after it is checked+codegen'd (compile_resolved_
// packages, goo.c), so main's scope chain never legitimately holds these
// methods. Intra-package (owner == current_package) and main-owned (owner
// NULL) receivers resolve in the current scope chain as always. The exports
// path demands `method_name` itself start with an uppercase letter (Go's
// per-identifier export rule): the combined mangled name can start uppercase
// purely from an exported RECEIVER type even when the method name is
// lowercase (unexported) — e.g. "Point__secret" — so gating on the type's
// own leading letter (package_export_filter's check) is not sufficient here.
// `mangled_name` is always the BARE "T__m" string, never package-symbol-
// prefixed — callers needing the prefixed LLVM symbol derive it separately
// (see codegen_pkg_mangled_symbol, codegen.h) with
// type_receiver_owner_package.
// Whether another package can use a declaration with this name.
bool name_is_exported(const char* name);
Variable* type_checker_lookup_method(TypeChecker* checker, const Type* recv_type,
                                      const char* method_name, const char* mangled_name);

// Function generics Task 3: active-type-param stack (see TypeChecker's
// active_type_params field above). Push/pop bracket a function's signature
// and body checking; lookup is consulted by type_from_ast before it would
// otherwise report "Unknown type '<name>'".
void type_checker_push_type_param(TypeChecker* checker, Type* tp);
void type_checker_pop_type_params(TypeChecker* checker, size_t to_count);
Type* type_checker_lookup_type_param(TypeChecker* checker, const char* name);

// Function generics Task 5: standalone helpers for generic-call inference
// (Task 6 wires them in). type_substitute replaces every TYPE_PARAM of index
// i < n with bindings[i], recursing through slice/pointer/function (Tier-A
// scope; TYPE_ARRAY/TYPE_MAP are not recursed). unify_types structurally
// matches a possibly-TYPE_PARAM `param` against a concrete `arg`, inferring
// bindings; returns 0 on structural mismatch or a conflicting binding.
Type* type_substitute(Type* t, Type** bindings, size_t n);
int unify_types(Type* param, Type* arg, Type** bindings, size_t n);

// Fix round 7 (I-r6), exposed non-static for sub-project 2: does `t` contain
// a TYPE_PARAM anywhere in its structure (Tier-A recursion: slice/pointer/
// array/nullable/function)? Originally private to expression_checker.c's
// generic-call inference; declare_function_signature (type_checker.c) now
// reuses it for the `comptime n T` declaration wall (a comptime parameter
// typed by, or containing, a type parameter is rejected) instead of growing
// a near-duplicate walker in a second file.
int type_contains_type_param(const Type* t);

// Function generics Task 6: append {fn, args, n} to checker->instantiations.
// Takes ownership of `args` (the caller's calloc'd bindings array — do not
// free or reuse it after this call). `call_site` is the call expression that
// produced this instantiation; kept for a possible future per-callsite
// diagnostic (not read by Task 9's monomorphizer, which only needs fn/args/n).
//
// Comptime+generic composition (sub-project 2): `comptime_values`/
// `comptime_value_n` extend this same recorder to carry the comptime axis
// for a composed call (see GenericInstantiation's doc comment above) —
// takes ownership of `comptime_values` exactly like `args`. A generic-only
// call passes NULL/0, matching GenericInstantiation's 0/NULL default for a
// generic-only seed.
void type_check_record_instantiation(TypeChecker* checker, Variable* fn,
                                     Type** args, size_t n,
                                     int64_t* comptime_values, size_t comptime_value_n,
                                     struct ASTNode* call_site);

// Comptime value params Task 3: append {fn, values, n} to
// checker->comptime_instantiations. Takes ownership of `values` (a malloc'd
// copy the caller must not free or reuse afterward) — mirrors
// type_check_record_instantiation's ownership contract for `args` above,
// one axis over.
void type_check_record_comptime_instantiation(TypeChecker* checker, Variable* fn,
                                               int64_t* values, size_t n,
                                               struct ASTNode* call_site);

// Type checking entry points
int type_check_program(TypeChecker* checker, ASTNode* program);

// The entry package, which may be several files (`goo build .`). Same rule as
// type_check_package: every pass runs over ALL files before the next begins, so
// a declaration in one file of the entry package is visible to the others no
// matter which file the resolver sorted first. type_check_program above is the
// one-file wrapper over this, kept for callers outside the compiler driver.
int type_check_program_files(TypeChecker* checker, ASTNode** programs,
                             size_t program_count);

// stdlib Phase 0 (Task 4): type-check one imported package's body. Sets
// checker->current_package = pkg, pushes a fresh package scope, runs the same
// declaration loop as type_check_program, then publishes the package's A-Z
// top-level symbols into pkg->exports via package_export_filter.
//
// `programs` holds ONE PROGRAM AST PER FILE (multi-file-packages arc); a
// package is the union of its files, so every pass below runs over ALL files
// before the next pass starts. That ordering is what it means for a package to
// be the compilation unit: a signature in a.go may name a type declared in
// b.go, and a body in b.go may call a function declared in a.go, regardless of
// which file the resolver happened to sort first.
//
// LIFETIME CONTRACT (asymmetric BY DESIGN): on success this returns with the
// package scope STILL PUSHED and current_package STILL SET. The caller codegens
// the package while that scope is live (codegen recovers each function's
// signature by looking it up under its bare name in this scope) and only then
// calls scope_pop() and clears current_package. Popping here would hide the
// package's functions from codegen and drop their parameters.
int type_check_package(TypeChecker* checker, Package* pkg,
                       ASTNode** programs, size_t program_count);
// P4.6/P4.7, moved to type_checker.c under P6 M2-B1 Task 10: populate the
// sync/time shim packages' bespoke struct+method exports on `pkg`. Called
// from BOTH goo.c's seed_imported_stdlib_markers (main's own import) and
// type_checker.c's seed_package_own_shim_imports (a vendored/local
// package's own import) — see either call site's doc comment.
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
Type* type_check_expression(TypeChecker* checker, ASTNode* expr);
int type_check_statement(TypeChecker* checker, ASTNode* stmt);
int type_check_declaration(TypeChecker* checker, ASTNode* decl);
// gofmt-syntax-b Task 2 (P1.6): goto forward-reference label pre-pass (see
// its doc comment in type_checker.c). Exposed here (not static) because
// expression_checker.c's func-literal check needs it too, mirroring
// type_check_statement's own function-decl/func-literal dual call sites.
void type_check_collect_goto_labels(TypeChecker* checker, ASTNode* stmt);

// Declaration type checking functions
int type_check_function_decl(TypeChecker* checker, ASTNode* decl);
int type_check_var_decl(TypeChecker* checker, ASTNode* decl);
int type_check_multi_assign(TypeChecker* checker, ASTNode* stmt);
bool type_check_is_comma_ok_form(const ASTNode* value);
Type* type_check_comma_ok_pair(const TypeChecker* checker, Type* value_type);
int type_check_const_decl(TypeChecker* checker, ASTNode* decl);
int type_check_type_decl(TypeChecker* checker, ASTNode* decl);
int type_check_concept_decl(TypeChecker* checker, ASTNode* decl);

// Statement type checking functions
int type_check_block_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_expr_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_if_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_for_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_return_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_switch_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_go_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_defer_stmt(TypeChecker* checker, ASTNode* stmt);
int type_check_select_stmt(TypeChecker* checker, ASTNode* stmt);
// Type assertions branch, Task 3: `switch [v :=] x.(type) { case … }`.
int type_check_type_switch_stmt(TypeChecker* checker, ASTNode* stmt);

// P2.4 (missing-return analysis): the Go-spec terminating-statement
// predicate, extended for Goo (if-let, arena{}, type-switch as a distinct
// node) — see src/types/terminating_stmt.c for the full binding-spec
// citation and implementation. Exposed here (not static) because both
// type_check_function_decl (type_checker.c) and type_check_func_lit
// (expression_checker.c) need it on their own body, from their own
// translation unit — the same cross-file-helper shape as
// type_check_collect_goto_labels just above.
int stmt_is_terminating(ASTNode* body);

// Whether `stmt` always evaluates `call`, once, and before anything else that a
// program can observe. See src/types/eval_order.c.
bool stmt_evaluates_first(const ASTNode* stmt, const ASTNode* call);

// Helper functions
Type* type_from_ast(TypeChecker* checker, ASTNode* type_node);

// Named-return-parameter helper (P3-5): true iff `n` is a synthetic
// `_0`/`_1`/... placeholder for an anonymous tuple-return field (not a
// user-named result). Shared by the type checker and codegen.
int is_synthetic_result_name(const char* n);

// Expression type checking functions
Type* type_check_identifier(TypeChecker* checker, ASTNode* expr);
Type* type_check_literal(TypeChecker* checker, ASTNode* expr);
Type* type_check_binary_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_unary_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_call_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_make_chan_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr);
Type* type_check_index_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_slice_index_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_selector_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_struct_literal(TypeChecker* checker, ASTNode* expr);
Type* type_check_match_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_try_expr(TypeChecker* checker, ASTNode* expr);
Type* type_check_catch_expr(TypeChecker* checker, ASTNode* expr);

// Expression helper functions
Type* type_check_arithmetic_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
Type* type_check_comparison_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
// `value_expr` is the RHS expression node (Task 1, correctness-followups arc
// 3: needed to detect an untyped-int-constant send and representability-gate
// it against the channel's element type — see the definition's doc comment);
// pass NULL if unavailable, same convention as type_check_assignment_op's
// value_expr above.
Type* type_check_channel_send_op(TypeChecker* checker, Type* channel_type, Type* value_type, ASTNode* value_expr, Position pos);
Type* type_check_channel_receive_op(TypeChecker* checker, Type* channel_type, Position pos);
// The direction of `channel` permits a send, or a receive. If not, they report an error:
// `use` is the verb, for example "send to" or "close".
bool type_check_can_send(TypeChecker* checker, const Type* channel, const char* use, Position pos);
bool type_check_can_receive(TypeChecker* checker, const Type* channel, const char* use, Position pos);
Type* type_check_logical_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
Type* type_check_bitwise_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
// `value_expr` is the RHS expression node (Fix 2: supplies a captured
// comptime-parameterized function's declared name for its rejection
// diagnostic — see reject_comptime_function_value); pass NULL if unavailable.
Type* type_check_assignment_op(TypeChecker* checker, ASTNode* target, Type* target_type, Type* value_type, ASTNode* value_expr, Position pos);

// Fold an integer constant expression at 128-bit precision (see
// expression_helpers.c). Returns 1 and sets *out on success; 0 if the
// expression is not a pure compile-time integer constant. Used by const-decl
// type-checking and codegen so masks like `1<<32 - 1` / `1<<64 - 1` evaluate to
// their true value instead of a width-truncated LLVM shift.
int goo_fold_const_int(ASTNode* expr, uint64_t* out);

// A folded integer constant with its sign (GOO_CONST_* below). Go untyped integer constants are
// arbitrary precision, and this representation covers [-2^63, 2^64): the
// 64-bit pattern `bits` plus a sign that says how to read it.
//   GOO_CONST_NONNEG  value = bits read as unsigned, in [0, 2^64)
//   GOO_CONST_NEG     value = bits read as signed, in [-2^63, -1]
//   GOO_CONST_UNKNOWN an intermediate left [-2^63, 2^64). `bits` still holds
//                     the 64-bit modular result (what the old folder gave).
// Zero is always NONNEG.
#define GOO_CONST_SIGN_UNKNOWN 0
#define GOO_CONST_NONNEG 1
#define GOO_CONST_NEG 2

typedef struct {
    uint64_t bits;
    int sign;
} GooConstInt;

// Fold with Go's signed constant semantics (division truncates toward zero,
// the remainder takes the dividend's sign, >> on a negative value is
// arithmetic). `checker` may be NULL, which gives the context-free folder.
// goo_fold_const_int and goo_fold_const_int_ctx return the `bits` of this.
int goo_fold_const_int_signed(TypeChecker* checker, ASTNode* expr,
                              GooConstInt* out);
// A new literal of `value`, below a minus if it is negative, with the type `type`.
ASTNode* goo_int_literal_of(const GooConstInt* value, Type* type, Position pos);

// Does the folded value need uint64 as its default type (a value above
// INT64_MAX)? When the sign is UNKNOWN, falls back to the old rule that a
// negative-rooted expression stays int64.
int goo_const_int_needs_uint64(const GooConstInt* c, ASTNode* expr);

// Checker-aware sibling of goo_fold_const_int: additionally resolves
// AST_IDENTIFIER by looking the name up in checker's scope chain and using
// its cached Variable->const_int_value (set by type_check_const_decl), and
// recurses through unary/binary operators WITH that same context so a
// const-expression built on a const-identifier (`[N+1]int`) folds too. Falls
// back to goo_fold_const_int for literals and anything else it doesn't
// special-case. Introduced for fix/const-array-length (array-length
// resolution); the original context-free goo_fold_const_int above is
// unchanged and keeps its existing (non-identifier) call sites.
int goo_fold_const_int_ctx(TypeChecker* checker, ASTNode* expr, uint64_t* out);

// Float sibling of goo_fold_const_int_ctx. Returns 1 and sets *out for a float
// or integer literal, an identifier or `pkg.K` selector bound to a const (a
// `comptime const` too) whose initializer folded, unary + and -, and binary
// + - * /. Returns 0 for anything else, for a division by zero and for a
// non-finite result, so a caller never sees a value that the source did not
// give.
int goo_fold_const_float_ctx(TypeChecker* checker, ASTNode* expr, double* out);
// Folds an untyped constant expression with the rules of Go: `7 / 2` is the
// integer 3, `7 / 2.0` is 3.5. Returns the kind of the constant and sets *out to
// its value as float64. GOO_UNTYPED_NONE when a part has a type (a variable, a
// call, `const k int = 3`), or when the value has no finite float64 form.
typedef enum { GOO_UNTYPED_NONE, GOO_UNTYPED_INT, GOO_UNTYPED_FLOAT } GooUntypedKind;
GooUntypedKind goo_fold_untyped_const(TypeChecker* checker, ASTNode* expr, double* out);
// A new float literal that parses to exactly `value`. Its text is the short form
// where possible, because a diagnostic shows it: 1e+39, not 9.9999999999999994e+38.
ASTNode* goo_float_literal_of(double value, Position pos);
// 1 and *out set when name is a float constant of Go's math package (Pi, E, Sqrt2, Phi, Ln2).
int goo_math_const(const char* name, double* out);

// Arc 12 (p): resolve a `pkg.K` selector expression to the imported
// package's exported Variable, or NULL when the shape doesn't match
// (not a selector, base not an identifier, base not an imported-package
// marker, or no such export). The returned Variable is owned by the
// package's exports scope — callers read, never free. Single resolution
// point for cross-package const machinery: the checker-aware folder's
// selector arm, the shared representability core's shape reconstruction,
// and codegen's package-const materialization all route through it.
Variable* goo_lookup_pkg_const(TypeChecker* checker, const ASTNode* expr);

// Go untyped-int-constant representability machinery (type_checker.c): an
// untyped integer constant (a bare literal, a unary-minus over one, or
// constant arithmetic recursively built from those) unifies with a
// DIFFERENTLY-KINDED integer target iff its folded value is representable
// there — the rule `return 300` (int8 fn), `case 300:` (int8 tag), and
// `ch <- 300` (chan int8) all share. Originally `static` to type_checker.c
// (return_stmt's and switch_stmt's own gates live in that TU); promoted
// here, unchanged, for Task 1 (chan-send representability, correctness-
// followups arc 3) so expression_checker.c's type_check_channel_send_op can
// reuse the identical gate instead of forking a copy — see that function's
// call site and type_check_switch_stmt's doc comment (type_checker.c) for
// the full case tables and the negated/bare_literal conjunction rationale.
int is_untyped_int_const_expr(ASTNode* node);
int is_negated_int_const_expr(ASTNode* node);
int is_bare_int_literal(ASTNode* node);
int int_const_fits_expected(uint64_t raw, Type* expected, int negated,
                             int bare_literal);

// Gives an untyped constant that a variable shifts (`1 << n`) the integer type
// `expected` of its context. Returns 1 when it did so, 0 when `value` has no
// such form, and -1 after a diagnostic.
int adapt_int_shift(TypeChecker* checker, ASTNode* value, Type* expected);

// Whether `value`, of type `type`, is an integer of another width than `target`
// (or than the base type of a `?T` target) and is not a constant that fits.
// The `?T` rule serves the map value and map store checks. A `?T` struct field
// does not call this function, because its value keeps its own sign there.
// Returns 0 = no, 1 = yes (the caller reports), -1 = a constant that does not
// fit (reported here).
int int_width_mismatch(TypeChecker* checker, ASTNode* value, const Type* type, Type* target);

// Stamp an untyped-int-constant-rooted expression subtree (is_untyped_int_
// const_expr's exact shape) to `target` at every level, so codegen emits the
// constant at the unified target's width. Only call AFTER int_const_fits_
// expected has confirmed representability — see type_check_switch_stmt
// (type_checker.c) for the full rationale; promoted alongside the
// predicates above for the same cross-TU reuse (Task 1).
void stamp_int_const_expr_type(TypeChecker* checker, ASTNode* node, Type* target);
// Give an integer constant that fits `target` the literal of its result (see
// ast_constant_slot), so that no part of it is computed in the width of `target`.
// False if `value` is no such constant or if its exact value is unknown. Each path that
// makes a constant narrow calls this one, also an argument of a C function.
bool store_int_constant(TypeChecker* checker, ASTNode* value, Type* target);

// Correctness arc 4 (j): the shared chan-send representability gate — the
// arc-3 literal gate deduped from its two send-sink copies and extended to
// const-IDENTIFIER-bearing constant expressions (admission = "the checker-
// aware folder folds it", closing the `const k = 300; ch <- k` fail-open).
// Returns 0 = not applicable (caller falls through to its type_compatible
// check), 1 = representable and handled (literal-only shapes stamped),
// -1 = rejected (diagnostic already reported). See the definition
// (type_checker.c) for the negated/bare_literal reconstruction rules.
int chan_send_const_int_gate(TypeChecker* checker, ASTNode* value_expr,
                             Type* value_type, Type* elem_type);

// Arc 5 (h): the shared screen->fold->reconstruct->fit core behind every
// ident-aware constant sink (the chan-send gate above; the typed-const and
// var decl gates). Returns 0 = not applicable (not a foldable constant /
// non-integer target / comptime-param-tainted — caller falls back to its
// ordinary path), 1 = folded value fits `target`, -1 = overflow (the
// "constant %lld overflows %s" diagnostic already emitted at expr's
// position). See the definition (type_checker.c) for the negated/
// bare_literal reconstruction rules per shape class.
int check_const_int_expr_fits(TypeChecker* checker, ASTNode* expr,
                              Type* target);

// The type node of the `type name ...` declaration of the unit that is checked now,
// or NULL.
struct ASTNode* type_checker_declared_type_node(const TypeChecker* checker, const char* name);
// A declaration of a program can take the name of a builtin such as len or close:
// remove the builtin from the current scope.
void type_checker_evict_builtin(TypeChecker* checker, const char* name);
// Adapt a constant initializer to the declared type. 0 after a diagnostic.
int adapt_var_decl_initializer(TypeChecker* checker, ASTNode* value, Type* declared);
// An untyped integer constant in the variable part of a C call has 32 bits. 0: `value`
// is no untyped integer constant. 1: it has 32 bits now. -1: too large, reported.
int adapt_untyped_int_to_word(TypeChecker* checker, ASTNode* value);

// Comptime value params Task 3 (fix round 2): does `t` contain a TYPE_ARRAY
// anywhere in its structure (through nested arrays, slices, pointers,
// nullables)? Used by comptime-instance codegen (function_codegen.c /
// composite_codegen.c) to decide whether a template-cached Type must be
// re-derived from its AST type node under the instance's comptime-param
// binding — only array LENGTHS can differ per instance, so anything with no
// array anywhere can keep the cached Type object untouched.
int goo_type_contains_array(const Type* t);

// Comptime value params (fix round 6, C-r5): does `t` contain a
// comptime_length-FLAGGED array anywhere in its structure (recursing
// through array ELEMENTS as well as slices/pointers/nullables — `[2][n]int`
// is unflagged outside, flagged inside)? This — not the any-array walk
// above — is the correct gate for the comptime instance re-derivation
// sites: gating on ANY array re-derived types whose template resolution was
// never placeholder-tainted, so a block-local `const n = 3` SHADOWING the
// comptime param split-brained (the checker resolved the shadow's length,
// while codegen's mirror-scope re-derivation resolved the PARAM instead —
// wrong length, or a false instance-named rejection). An unflagged array's
// template type is already correct and must be left untouched.
int goo_type_contains_comptime_array(const Type* t);

// Comptime value params (fix round 6, M-r5c): set comptime_length on an
// array Type AND rewrite its display name so diagnostics render the
// comptime dimension as `[<param-name>]` (identifier length expression) or
// `[comptime]` (compound expression) instead of the template placeholder
// ("[1]int64"). The single stamping entry point — both stamp sites
// (type_from_ast's AST_ARRAY_TYPE case, the array-literal checker) call
// this instead of setting the flag directly.
void type_array_mark_comptime(Type* t, ASTNode* length_expr);

// Comptime value params (fix round 3/4): does `expr` contain any identifier
// that resolves, in checker's CURRENT scope, to a comptime PARAMETER
// (Variable whose decl_node is a VarDeclNode with is_comptime_param)?
// Recurses through the same expression shapes goo_fold_const_int_ctx folds.
// Three consumers: the comptime-argument capture site (expression_checker.c
// — keeps the const folder away from the enclosing param's placeholder),
// the array-literal checker (defer count-vs-length validation to instance
// time), and type_from_ast's AST_ARRAY_TYPE case (stamp
// Type.data.array.comptime_length so const-index validation defers too).
int goo_expr_references_comptime_param(TypeChecker* checker, ASTNode* expr);

// 1 if a variable or a function of the program hides the builtin `name`, so a
// call through the name is not a call of the builtin.
int name_is_user_shadowed(TypeChecker* checker, const char* name);

// Fold a compile-time string constant — string literals joined by `+` — into a
// freshly malloc'd byte buffer. On success returns 1, writes *out (the buffer,
// which the caller must free) and *out_len (the byte length, embedded NULs
// preserved). Returns 0 for anything that is not a pure string-literal
// concatenation. Enables package/local `const` string tables built by `+`
// (e.g. the math/bits len8tab), which otherwise lower to a runtime
// goo_string_concat call that is not a compile-time constant.
int goo_fold_const_string(ASTNode* expr, char** out, size_t* out_len);

// Checker-aware sibling of goo_fold_const_string, as goo_fold_const_int_ctx is
// of goo_fold_const_int: an identifier or a `pkg.K` selector that names a
// string const folds to its cached bytes (Variable.const_string_value). With a
// NULL checker it is goo_fold_const_string.
int goo_fold_const_string_ctx(TypeChecker* checker, ASTNode* expr, char** out, size_t* out_len);

// Give `var` its own copy of the `len` bytes at `bytes` as its cached string
// const value. Returns 0 when the allocation fails, and then `var` has no
// cached value.
int variable_set_const_string(Variable* var, const char* bytes, size_t len);

// Error reporting
void type_error(TypeChecker* checker, Position pos, const char* format, ...);
// Like type_error, plus a help line. `help` is code the reader can paste to
// fix the error; build it from the user's own identifiers, never from a name
// that is not in scope at the error site. NULL means no help line.
void type_error_help(TypeChecker* checker, Position pos, const char* help, const char* format, ...)
    __attribute__((format(printf, 4, 5)));

// Formats help text into buf. Returns false when it does not fit, so the
// caller prints no help rather than cut text.
bool type_help_format(char* buf, size_t cap, const char* format, ...)
    __attribute__((format(printf, 3, 4)));
void type_warning(TypeChecker* checker, Position pos, const char* format, ...);

// Copies the user's own call, as written in the source, into buf for a help
// line. Returns false when it cannot, and the caller must then print no help.
bool type_call_help_text(const ASTNode* call, char* buf, size_t cap);

// True when `name` is declared in the innermost scope at the error site. A
// help line that declares a name with `:=` must test this first: the pasted
// line fails with "already declared in this scope" when it is true.
bool type_name_in_current_scope(const TypeChecker* checker, const char* name);

// The name the current file imports package `import_path` under, or NULL when
// no visible binding is that package (an alias can be shadowed by a local).
// A help line that writes `<pkg>.Func(...)` must use this name, not a guess.
const char* type_package_alias(TypeChecker* checker, const char* import_path);

// Builtin types access
void type_checker_init_builtins(TypeChecker* checker);
void type_checker_add_builtin_functions(TypeChecker* checker);
Type* type_checker_get_builtin(const TypeChecker* checker, TypeKind kind);

// The v1 representation of Go's `error` interface: a nullable pointer
// (`?*int8`). Single source of truth — the type checker (`error` keyword,
// the n,err destructure bind, errors.New) and codegen (destructure, errors.New)
// all build the error type through this, so Phase 6 (real error struct /
// `.Error()`) changes one place instead of five.
Type* type_checker_error_type(const TypeChecker* checker);

// Channel helper functions
const char* channel_pattern_string(ChannelPattern pattern);

// Compile-time type integration functions
ComptimeTypeContext* comptime_type_context_new(struct ComptimeContext* comptime_ctx);
void comptime_type_context_free(ComptimeTypeContext* ctx);

// Type-level function management
TypeFunction* type_function_new(const char* name, Type** param_types, size_t param_count, 
                               Type* return_type, ASTNode* body);
void type_function_free(TypeFunction* func);
int comptime_type_register_function(ComptimeTypeContext* ctx, TypeFunction* func);
TypeFunction* comptime_type_lookup_function(ComptimeTypeContext* ctx, const char* name);

// Compile-time type computation
ComptimeTypeResult* comptime_type_evaluate(TypeChecker* checker, ASTNode* expr);
Type* comptime_type_call_function(TypeChecker* checker, const char* func_name, 
                                 struct ComptimeValue** args, size_t arg_count);
Type* comptime_type_from_value(struct ComptimeValue* value);

// Type checking with compile-time support
Type* type_check_comptime_expr(TypeChecker* checker, ASTNode* expr);
int type_check_comptime_block(TypeChecker* checker, ASTNode* block);

// Dependent type support with comptime values
Type* type_create_dependent(Type* base_type, struct ComptimeValue* constraint_value);
int type_validate_dependent_constraint(Type* dependent_type, struct ComptimeValue* value);

// Result management
ComptimeTypeResult* comptime_type_result_new(Type* type, struct ComptimeValue* value);
void comptime_type_result_free(ComptimeTypeResult* result);

// Built-in type-level functions
void comptime_type_register_builtins(ComptimeTypeContext* ctx);

// TypeChecker integration functions
int type_checker_init_comptime(TypeChecker* checker, struct ComptimeContext* comptime_ctx);
void type_checker_cleanup_comptime(TypeChecker* checker);

#endif // TYPES_H
