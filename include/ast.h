#ifndef AST_H
#define AST_H

#include "token.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declarations
typedef struct ASTNode ASTNode;
typedef struct Type Type;

// AST Node Types
typedef enum {
    // Declarations
    AST_PROGRAM,
    AST_PACKAGE_DECL,
    AST_IMPORT_SPEC,
    AST_FUNC_DECL,
    AST_VAR_DECL,
    AST_CONST_DECL,
    AST_TYPE_DECL,
    AST_CONCEPT_DECL,       // concept definition
    AST_HKT_PARAM,          // higher-kinded type parameter
    
    // Statements
    AST_BLOCK_STMT,
    AST_EXPR_STMT,
    AST_IF_STMT,
    AST_IF_LET_STMT,
    AST_FOR_STMT,
    AST_RETURN_STMT,
    AST_BREAK_STMT,
    AST_CONTINUE_STMT,
    AST_DEFER_STMT,
    AST_GO_STMT,
    AST_SELECT_STMT,
    AST_SELECT_CASE,
    AST_SWITCH_STMT,
    AST_CASE_CLAUSE,
    AST_DEFAULT_CLAUSE,
    AST_UNSAFE_STMT,
    AST_ASM_STMT,
    
    // Expressions
    AST_IDENTIFIER,
    AST_LITERAL,
    AST_BINARY_EXPR,
    AST_UNARY_EXPR,
    AST_POSTFIX_EXPR,
    AST_CALL_EXPR,
    AST_INDEX_EXPR,
    AST_SELECTOR_EXPR,
    AST_SLICE_EXPR,
    AST_TYPE_ASSERT_EXPR,
    AST_PAREN_EXPR,
    
    // Types
    AST_BASIC_TYPE,
    AST_ARRAY_TYPE,
    AST_SLICE_TYPE,
    AST_MAP_TYPE,
    AST_CHAN_TYPE,
    AST_FUNC_TYPE,
    AST_INTERFACE_TYPE,
    AST_STRUCT_TYPE,
    AST_POINTER_TYPE,
    AST_REFERENCE_TYPE,
    
    // Goo Extensions
    AST_ERROR_UNION_TYPE,   // !T
    AST_NULLABLE_TYPE,      // ?T
    AST_TRY_EXPR,          // try expression
    AST_CATCH_EXPR,        // catch expression
    AST_COMPTIME_BLOCK,    // comptime { ... }
    AST_OWNERSHIP_QUAL,    // owned, borrowed, shared
    AST_UNSAFE_PTR_TYPE,   // *unsafe.Pointer
    AST_PTR_ARITHMETIC,    // pointer arithmetic expressions
    AST_PTR_DEREF,         // @ptr (explicit dereference)
    AST_ADDR_OF,           // &var (address-of)
    AST_PORT_IO,           // port I/O operations
    AST_MMIO_ACCESS,       // memory-mapped I/O access
    AST_EXTERN_DECL,       // extern function declaration
    AST_ATTRIBUTE,         // @attribute
    AST_VOLATILE_EXPR,     // volatile memory access
    AST_PARALLEL_FOR,      // parallel for loop
    AST_PARALLEL_REDUCE,   // parallel reduction
    AST_BARRIER_CALL,      // barrier synchronization
    AST_ATOMIC_EXPR,       // atomic operation
    AST_THREAD_LOCAL_DECL, // thread-local variable declaration
    AST_MATCH_EXPR,        // match expression
    AST_MATCH_CASE,        // match case clause
    AST_PATTERN,           // pattern in match case
    AST_GUARD_CONDITION,   // guard condition (if clause in pattern)
    AST_KERNEL_DECL,       // GPU kernel function declaration
    AST_KERNEL_LAUNCH,     // GPU kernel launch expression
    AST_GPU_MEMORY_ALLOC,  // GPU memory allocation
    AST_GPU_MEMORY_COPY,   // GPU memory copy operation
    AST_GPU_SYNC,          // GPU synchronization
    AST_GPU_INTRINSIC,     // GPU-specific intrinsic function
    
    // Contract Programming Support
    AST_CONTRACT_CLAUSE,   // generic contract clause
    AST_REQUIRES_CLAUSE,   // requires precondition
    AST_ENSURES_CLAUSE,    // ensures postcondition
    AST_INVARIANT_CLAUSE,  // loop invariant
    AST_ASSERT_STMT,       // assertion statement
    AST_ASSUME_STMT,       // assumption statement
    AST_CONTRACT_BLOCK,    // block of contract clauses
    
    // WebAssembly Support
    AST_WASM_EXPORT,       // WebAssembly export declaration
    AST_WASM_IMPORT,       // WebAssembly import declaration
    AST_WASM_MEMORY,       // WebAssembly linear memory declaration
    AST_WASM_TABLE,        // WebAssembly table declaration
    AST_WASM_GLOBAL,       // WebAssembly global variable
    AST_WASM_TYPE,         // WebAssembly type declaration
    AST_WASM_START,        // WebAssembly start function
    AST_WASM_ELEM,         // WebAssembly element segment
    AST_WASM_DATA,         // WebAssembly data segment
    AST_JS_INTEROP,        // JavaScript interop call
    AST_DOM_ACCESS,        // DOM API access
    
    // M10: composite literals. Added at the tail so it doesn't shift the
    // values of pre-existing enum entries — those values are baked into
    // switch-by-int dispatches across the codebase.
    AST_STRUCT_LITERAL,    // Point{x: 3, y: 4} and Point{3, 4}
    AST_ENUM_TYPE,         // type X enum { Variant{...} ... }
    AST_ENUM_VARIANT,      // a single enum variant: Name{ field: T ... }

    // F5: `s[low:high]` slice/substring. Appended at the tail (per the M10
    // convention above) so it doesn't shift any pre-existing enum value —
    // important because the Makefile lacks header dependencies, so an
    // incremental rebuild after a mid-list insertion leaves un-recompiled
    // objects with stale enum values and silently misidentifies nodes.
    AST_SLICE_INDEX_EXPR,  // expr[low:high]

    // F6: `a, b := 1, 2` and `a, b = b, a` — N targets, N independent RHS
    // values (distinct from the single-multi-value `a, b := f()` destructure,
    // which stays a VarDeclNode). Tail-appended per the convention above.
    AST_MULTI_ASSIGN,

    // Array composite literal `[N]T{e...}`. Tail-appended per the convention
    // above (Makefile has no header deps).
    AST_ARRAY_LITERAL,
    AST_KEYED_ELEMENT,     // `index: value` element inside an array/slice literal

    // Closures Branch B, Task 1: func literal `func(params) result { body }`
    // in EXPRESSION position (assignable, passable, immediately invocable,
    // returnable — see docs/superpowers/specs/2026-07-03-closures-design.md
    // "Grammar"). Tail-appended per the M10 convention above (Makefile has
    // no header deps).
    AST_FUNC_LIT,

    // Task 2 (stdlib unblockers): `[]T(expr)` conversion form — in v1 only
    // []byte(string) is admitted (enforced by the type checker, not the
    // grammar). Tail-appended per the M10 convention above (Makefile has no
    // header deps).
    AST_SLICE_CONVERSION,

    // Type assertions branch, Task 1: `x.(T)` type assertion. Tail-appended
    // per the M10 convention above (Makefile has no header deps). Note:
    // AST_TYPE_ASSERT_EXPR already exists above (line ~53) but is unused
    // dead code (no struct, no grammar production) — this is a distinct,
    // newly-wired node type, not a rename of that one.
    AST_TYPE_ASSERT,

    // Type assertions branch, Task 3: `switch v := x.(type) { case T1: … }`.
    // Tail-appended per the M10 convention above (Makefile has no header
    // deps). A distinct pair from AST_SWITCH_STMT/AST_CASE_CLAUSE (not a
    // reuse) — see TypeSwitchNode/TypeCaseNode's doc comments for why.
    AST_TYPE_SWITCH,
    AST_TYPE_CASE,

    // arena { ... } block statement (bump-allocated scope), Task 5.
    // Tail-appended per the M10 convention above (Makefile has no header
    // deps). Mirrors AST_UNSAFE_STMT's shape (a wrapped body block).
    AST_ARENA_BLOCK,

    // gofmt-syntax-b Task 1 (P1.5): labeled statements + `break label` /
    // `continue label`. Three DISTINCT node types — AST_BREAK_LABEL_STMT and
    // AST_CONTINUE_LABEL_STMT are NOT the existing bare AST_BREAK_STMT/
    // AST_CONTINUE_STMT with a label field bolted on: every bare-break/
    // continue alloc site builds a plain ASTNode (ast_break_stmt_new /
    // ast_continue_stmt_new — #167 R3 rider, P2.9/T3), so casting one of
    // those to a derived struct with a trailing `char* label` would be an
    // out-of-bounds read on every existing call site (the same
    // ast_node_copy failure class documented in the skill's memory notes).
    // Tail-appended per the M10 convention above (Makefile has no header
    // deps).
    AST_LABEL_STMT,          // `L: stmt`
    AST_BREAK_LABEL_STMT,    // `break L`
    AST_CONTINUE_LABEL_STMT, // `continue L`

    // gofmt-syntax-b Task 2 (P1.6): `goto label`. Tail-appended per the M10
    // convention above (Makefile has no header deps).
    AST_GOTO_STMT,

    // gofmt-syntax-b Task 3 (P1.7): `fallthrough`. A bare marker node, no
    // extra fields — same shape as AST_BREAK_STMT/AST_CONTINUE_STMT (built
    // via ast_fallthrough_stmt_new — #167 R3 rider, P2.9/T3 — no
    // ast_node_free case needed since there is nothing to free beyond the
    // base node). Placement legality (final statement of a non-last
    // expression-switch clause; illegal in a type switch, select, or
    // outside any switch) is entirely semantic — see
    // type_check_switch_like_body's doc comment, type_checker.c. Tail-
    // appended per the M10 convention above (Makefile has no header deps).
    AST_FALLTHROUGH_STMT,

    AST_NODE_COUNT
} ASTNodeType;

// Channel patterns for Goo extensions
typedef enum {
    CHAN_PATTERN_BASIC,
    CHAN_PATTERN_PUB,
    CHAN_PATTERN_SUB,
    CHAN_PATTERN_REQ,
    CHAN_PATTERN_REP,
    CHAN_PATTERN_PUSH,
    CHAN_PATTERN_PULL
} ChannelPattern;

// What a program can do with a channel. The runtime has one kind of channel, so only
// the checker uses this.
typedef enum {
    CHANNEL_BOTH,          // chan T
    CHANNEL_SEND_ONLY,     // chan<- T
    CHANNEL_RECEIVE_ONLY   // <-chan T
} ChannelDirection;

// Ownership kinds for Goo extensions
typedef enum {
    OWNERSHIP_NONE,
    OWNERSHIP_OWNED,
    OWNERSHIP_BORROWED,
    OWNERSHIP_SHARED
} OwnershipKind;

// Pattern matching types
typedef enum {
    PATTERN_LITERAL,        // literal pattern (e.g., 42, "hello", true)
    PATTERN_IDENTIFIER,     // variable binding pattern (e.g., x, name)
    PATTERN_WILDCARD,       // wildcard pattern (e.g., _)
    PATTERN_DESTRUCTURE,    // destructuring pattern (e.g., Person{Name: name})
    PATTERN_TYPE,           // type pattern (e.g., err: SomeError)
    PATTERN_OR              // alternative patterns (e.g., 1 | 2 | 3)
} PatternType;

// GPU memory types
typedef enum {
    GPU_MEMORY_GLOBAL,      // Global device memory
    GPU_MEMORY_SHARED,      // Shared memory (block-local)
    GPU_MEMORY_CONSTANT,    // Constant memory
    GPU_MEMORY_LOCAL,       // Local/private memory
    GPU_MEMORY_TEXTURE      // Texture memory
} GPUMemoryType;

// GPU execution contexts
typedef enum {
    GPU_CONTEXT_HOST,       // Host (CPU) execution
    GPU_CONTEXT_DEVICE,     // Device (GPU) execution
    GPU_CONTEXT_KERNEL      // Kernel function context
} GPUExecutionContext;

// GPU target architectures
typedef enum {
    GPU_TARGET_NVPTX,       // NVIDIA PTX
    GPU_TARGET_AMDGPU,      // AMD GPU
    GPU_TARGET_SPIRV,       // SPIR-V (Vulkan/OpenCL)
    GPU_TARGET_METAL        // Metal Shading Language
} GPUTargetArch;

// WebAssembly target environments
typedef enum {
    WASM_ENV_BROWSER,       // Browser environment
    WASM_ENV_NODE,          // Node.js environment
    WASM_ENV_WASI,          // WASI (WebAssembly System Interface)
    WASM_ENV_EMBEDDED       // Embedded/standalone runtime
} WasmEnvironment;

// WebAssembly value types
typedef enum {
    WASM_TYPE_I32,          // 32-bit integer
    WASM_TYPE_I64,          // 64-bit integer
    WASM_TYPE_F32,          // 32-bit float
    WASM_TYPE_F64,          // 64-bit float
    WASM_TYPE_V128,         // 128-bit vector (SIMD)
    WASM_TYPE_FUNCREF,      // Function reference
    WASM_TYPE_EXTERNREF     // External reference
} WasmValueType;

// JavaScript interop types
typedef enum {
    JS_INTEROP_CALL,        // Call JavaScript function
    JS_INTEROP_GET,         // Get JavaScript property
    JS_INTEROP_SET,         // Set JavaScript property
    JS_INTEROP_NEW,         // Create JavaScript object
    JS_INTEROP_TYPEOF       // Get typeof JavaScript value
} JSInteropType;

// Base AST node structure
struct ASTNode {
    ASTNodeType type;
    Position pos;
    Type* node_type;        // Type information (filled during type checking)
    struct ASTNode* next;   // For linked lists of nodes
    struct ASTNode* tail;   // Tail pointer for O(1) appending in ast_add_child
};

// Program (root node)
typedef struct {
    ASTNode base;
    char* package_name;
    struct ASTNode* imports;    // List of import specs
    struct ASTNode* decls;      // List of declarations
} ProgramNode;

// Package declaration
typedef struct {
    ASTNode base;
    char* name;
} PackageDeclNode;

// Import specification
typedef struct {
    ASTNode base;
    char* path;
    char* alias;    // Optional alias
    // The path that identifies the package, also when two files spell it in two
    // ways ("p" and "./p"). The driver writes it when it resolves the import. NULL
    // for a package with no source, such as "fmt", whose `path` identifies it.
    char* package_path;
} ImportSpecNode;

// Function declaration
typedef struct {
    ASTNode base;
    char* name;
    struct ASTNode* params;     // Parameter list
    struct ASTNode* return_type; // Return type (can be error union)
    struct ASTNode* body;       // Function body
    struct ASTNode* annotations; // List of annotations/attributes
    int is_comptime;           // Goo extension: comptime function
    int is_unsafe;             // Goo extension: unsafe function
    // Method receiver (`func (p T) m()`). NULL for ordinary functions.
    // Non-owning alias: the receiver is spliced as the head of `params`,
    // so it is freed via the params chain — do not free it separately.
    struct ASTNode* receiver;
    // Generic type parameters (`func F[T, U any](...)`). NULL for ordinary
    // functions. Linked list of VarDeclNode: names[] = a type-param group's
    // names, type = the constraint (Tier A: always `any`). Owned by this node.
    struct ASTNode* type_params;
    // The place of this declaration in the summaries of param_escape, plus 1. Only that
    // pass reads and writes it. 0 before the pass runs.
    size_t escape_slot;
    bool no_heap;              // `//goo:noheap`, set by directives_apply
} FuncDeclNode;

// Every function and method of the files of one package, file after file, in source order.
// The escape analyses read a package through it, so they all number its functions alike.
typedef struct {
    ASTNode* const* files;     // the files that are left
    size_t file_count;
    ASTNode* decl;             // the next declaration of the current file
} FuncCursor;

FuncCursor func_cursor(ASTNode* const* files, size_t file_count);
// The next function that has a name, or NULL at the end.
FuncDeclNode* func_cursor_next(FuncCursor* at);

// Variable declaration
typedef struct {
    ASTNode base;
    char** names;              // Variable names
    size_t name_count;
    struct ASTNode* type;      // Type specification
    struct ASTNode* values;    // Initial values
    OwnershipKind ownership;   // Goo extension: ownership qualifier
    int is_short_decl;         // True for := declarations
    // Task 2 (variadic params): set when this VarDeclNode is a function
    // parameter written `name ...T`. `type` still holds the ELEMENT type T
    // as parsed (see parser.y's func_param production) — the variadic-ness
    // is carried on this flag, not the type node, so every consumer that
    // wraps `type` in a slice (signature building, body param binding, call-
    // site checking) does so explicitly. Only meaningful (and only valid) on
    // the LAST parameter of a function's param list; appended at the STRUCT
    // TAIL per the no-header-deps convention above (see :123-133) — a
    // mid-list field insertion would shift every field after it and silently
    // miscompile any translation unit rebuilt without `make clean`.
    int is_variadic_param;
    // Closures Task 2: set by the checker (expression_checker.c's
    // type_check_identifier, via type_checker_record_capture) when a nested
    // func literal reads or writes this declaration. Codegen's promotion
    // pass (function_codegen.c) reads this at the var-decl alloca / param-
    // binding site to allocate the slot on the heap (goo_alloc) instead of
    // the stack, so every capturing closure's env can hold a pointer to it
    // that outlives this declaration's own frame. Appended at the STRUCT
    // TAIL per the no-header-deps convention (see :123-133) — same rule
    // is_variadic_param documents above.
    int is_captured;
    // Struct embedding: set by the parser on an anonymous (embedded) struct
    // field — `Base` or `*Base` inside a struct body. The field is otherwise
    // an ordinary named field (names[0] == the unqualified type name), so
    // layout/literals/explicit paths need no special cases; promotion logic
    // (src/types/embedding.c) keys off this flag. Appended at the STRUCT TAIL
    // per the no-header-deps convention above.
    int is_embedded;
    // Comptime-value-specialized functions: set on a parameter written
    // `comptime name type`. The argument bound to it at a call must be a
    // compile-time constant; the function is monomorphized per distinct value
    // (the value is substituted as a literal in the specialized body). Appended
    // at the STRUCT TAIL per the no-header-deps convention above.
    int is_comptime_param;
} VarDeclNode;

// Constant declaration
typedef struct {
    ASTNode base;
    char** names;
    size_t name_count;
    struct ASTNode* type;
    struct ASTNode* values;
    int is_comptime;           // Goo extension: compile-time constant
    // Why comptime gave no value, and the place of the cause. The type checker
    // sets them. Code generation prints them if it finds no constant either.
    char* comptime_refusal;    // NULL when there is no reason to print
    Position comptime_refusal_pos;
    // `const k = 3`, not `const k int = 3`: the type checker sets it, and code generation
    // reads it when it registers a local constant again.
    bool is_untyped_int;
} ConstDeclNode;

// Type declaration
typedef struct {
    ASTNode base;
    char* name;
    struct ASTNode* type;
} TypeDeclNode;

// Concept declaration
typedef struct {
    ASTNode base;
    char* name;                    // Concept name
    struct ASTNode* type_params;   // Type parameters (linked list)
    struct ASTNode* requirements;  // Requirements block (contains constraints)
} ConceptDeclNode;

// Block statement
typedef struct {
    ASTNode base;
    struct ASTNode* statements; // List of statements
} BlockStmtNode;

// Expression statement
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
} ExprStmtNode;

// If statement
typedef struct {
    ASTNode base;
    struct ASTNode* condition;
    struct ASTNode* then_stmt;
    struct ASTNode* else_stmt;  // Optional
} IfStmtNode;

// If-let statement for nullable unwrapping
typedef struct {
    ASTNode base;
    char* var_name;             // Variable name to bind the unwrapped value
    struct ASTNode* nullable_expr; // Expression that evaluates to nullable type
    struct ASTNode* then_stmt;  // Block to execute if not null
    struct ASTNode* else_stmt;  // Optional else block
} IfLetStmtNode;

// For statement
typedef struct {
    ASTNode base;
    struct ASTNode* init;       // Optional initialization
    struct ASTNode* condition;  // Optional condition
    struct ASTNode* post;       // Optional post statement
    struct ASTNode* body;
    // for-range fields. range_expr is non-NULL only for range loops
    // (`for i := range sl` / `for i, v := range sl`). In that mode,
    // init/condition/post are NULL and the codegen desugars to an
    // indexed traversal using key_name as the index var and (if set)
    // value_name as the per-iteration loaded element.
    struct ASTNode* range_expr;
    char* key_name;
    char* value_name;
    // `for x = range e`: the node of x, which the first statement of the body owns.
    struct ASTNode* key_target;
} ForStmtNode;

// Return statement
typedef struct {
    ASTNode base;
    struct ASTNode* values;     // Return values
} ReturnStmtNode;

// Go statement
typedef struct {
    ASTNode base;
    struct ASTNode* call;       // Function call to execute as goroutine
} GoStmtNode;

// Select statement
typedef struct {
    ASTNode base;
    struct ASTNode* cases;      // List of case clauses
} SelectStmtNode;

// Select case clause
typedef struct {
    ASTNode base;
    struct ASTNode* comm;       // Communication operation (send/recv)
    struct ASTNode* body;       // Case body
    // gofmt-syntax-b Task 4 (P1.10): select value-binding cases (`case v :=
    // <-ch:` / `case v = <-ch:`). NULL/0 for every pre-existing case shape
    // (plain comm, default) — tail-appended, so audit EVERY
    // ast_select_case_new call site to leave these at their zero value
    // unless it's actually building a binding case (malloc-garbage hazard
    // per the goo-grammar skill).
    char* bind_name;            // bound identifier's name, or NULL = no bind
    // 1 = `:=` (declare a new variable, scoped to the case body)
    // 0 = `=` (assign into an existing, already-declared variable)
    // -1 = `v, ok := <-ch` (comma-ok binding) — grammar-accepted so the
    //      diagnostic can be a specific, positioned "requires close()"
    //      message instead of a generic parse error; ALWAYS rejected in
    //      type_check_select_stmt (close() is unsupported in v1, P3.1) and
    //      never reaches codegen. bind_name is NULL for this sentinel (the
    //      first identifier is freed, unused — the case is rejected either
    //      way, so nothing downstream needs its name).
    int is_declare;
} SelectCaseNode;

// Switch statement (Go-style expression switch)
typedef struct {
    ASTNode base;
    struct ASTNode* tag;        // Switch expression; NULL = expression-less switch
    struct ASTNode* cases;      // List of CaseClauseNode
} SwitchStmtNode;

// Case clause within a switch. exprs == NULL denotes the `default` clause.
typedef struct {
    ASTNode base;
    struct ASTNode* exprs;      // Case match expression(s), linked via next; NULL for default
    struct ASTNode* body;       // Statement list for this clause
} CaseClauseNode;

// Defer statement  
typedef struct {
    ASTNode base;
    struct ASTNode* call;       // Function call to defer
} DeferStmtNode;

// Unsafe statement
typedef struct {
    ASTNode base;
    struct ASTNode* body;       // Block statement containing unsafe operations
} UnsafeStmtNode;

// Arena region statement (bump-allocated scope)
typedef struct {
    ASTNode base;
    struct ASTNode* body;   // Block statement whose allocations use the arena
    size_t depth;           // set by the checker: 1 for an outermost block, 0 if not checked
} ArenaBlockNode;

// Inline assembly statement
typedef struct {
    ASTNode base;
    char* assembly_code;        // Assembly code string
    struct ASTNode* outputs;    // Output operands (optional)
    struct ASTNode* inputs;     // Input operands (optional)
    char** clobbers;            // Clobbered registers (optional)
    size_t clobber_count;
} AsmStmtNode;

// Where the variable lives that an identifier names. The checker records it at
// each resolution. A pass that knows variables by name only (the escape passes,
// the release plan) needs it, because a local of an inner block can have the
// name of a package variable or of a parameter.
typedef enum {
    IDENT_UNRESOLVED = 0,   // not checked: a pass must assume the worst
    IDENT_PACKAGE_LEVEL,
    IDENT_FUNCTION_SCOPE,   // a parameter, a result, or a local of the outermost block
    IDENT_BLOCK_SCOPE,      // a local of an inner block
} IdentBinding;

// Identifier
typedef struct {
    ASTNode base;
    char* name;
    bool reuses_variable;      // a target of `:=` that this scope already declares
    struct ASTNode* constant;  // see ast_constant_slot
    IdentBinding binding;
    size_t arena_depth;        // how many arena blocks hold the DECLARATION (Scope.arena_depth)
} IdentifierNode;

// Literal
typedef struct {
    ASTNode base;
    TokenType literal_type;
    char* value;
    // Byte length of `value`. For non-string literals this equals strlen(value)
    // (set by ast_literal_new). For strings it is the true decoded length, which
    // may exceed strlen when the literal contains embedded NUL bytes (e.g. the
    // math/bits lookup tables begin with "\x00..."). Codegen must use this, not
    // strlen, to emit the correct string length.
    size_t length;
    // TOKEN_INT only: the source value was above UINT64_MAX. The bridge
    // clamps it, so `value` alone cannot say so. The type checker refuses it.
    bool int_overflow;
    // TOKEN_INT only: the source is a character literal, so the default type is rune.
    bool is_rune;
} LiteralNode;

// Binary expression
typedef struct {
    ASTNode base;
    struct ASTNode* left;
    TokenType operator;
    struct ASTNode* right;
    // The checker gave this integer operation, which is not constant, the type of
    // its context, as in `var x uint8 = 600/3 + 1<<n`. Its constant operands keep
    // their own type, and codegen converts them.
    bool takes_context_type;
    struct ASTNode* constant;  // see ast_constant_slot
} BinaryExprNode;

// Unary expression
typedef struct {
    ASTNode base;
    TokenType operator;
    struct ASTNode* operand;
    bool takes_context_type; // as in BinaryExprNode
    struct ASTNode* constant;  // see ast_constant_slot
} UnaryExprNode;

// Postfix expression (for operators like forced unwrap !)
typedef struct {
    ASTNode base;
    struct ASTNode* operand;
    TokenType operator;
} PostfixExprNode;

// Function call
typedef struct {
    ASTNode base;
    struct ASTNode* function;
    struct ASTNode* args;       // Argument list
    int has_spread;             // final arg is `expr...` (Go spread); malloc'd
                                // call sites must zero it — see parser arms
    // Function generics Task 6: the concrete type-arg tuple inferred for this
    // call site when `function` resolves to a generic Variable (is_generic).
    // Set by type_check_generic_call (expression_checker.c) alongside the
    // call's substituted result type; NULL/0 for every non-generic call.
    // type_args[i] is the concrete Type bound to the callee's type-param
    // index i — owned by the type checker/interning system (same model as
    // node_type below), NOT by this node; only the array itself is freed
    // here. Codegen's monomorphizer (Task 9/10) reads these directly off the
    // call node to select/emit the right instantiation. malloc'd call sites
    // (the parser arms building CallExprNode directly) must zero both.
    struct Type** type_args;
    size_t type_arg_count;
    // Comptime-value-specialized calls: the compile-time int value bound to
    // each comptime parameter at THIS call site, in parameter order (0 for
    // non-comptime positions is not stored — index by comptime-param slot).
    // Set by the type checker (Task 2/3), read by the monomorphizer.
    // Tail-appended, no-header-deps convention.
    //
    // Invariant (fix round 3): zeroed at construction — every parser.y
    // call_expr arm NULLs both, exactly like type_args above — and owned
    // by the type checker thereafter: type_check_call_expr's FIRST visit
    // to the node (discriminated via base.node_type, NULL until the first
    // successful check stamps it) captures the values; every re-visit
    // (codegen re-invokes the checker on the same node — method-call
    // return-type recomputation, defer re-emission) leaves them untouched,
    // so once captured they are stable for the node's lifetime. No code
    // other than type_check_call_expr may write them. Freed exactly once,
    // in ast_node_free's AST_CALL_EXPR case.
    int64_t* comptime_value_args;
    size_t   comptime_value_arg_count;
    // `make([]T, n)` with a constant n: its value, set by the type checker while
    // the scopes of n are live.
    bool     make_len_known;
    uint64_t make_len;
    // The program declares the function or the variable that the callee names.
    // The type checker sets it. A name alone does not say so: `len` can be the
    // builtin, or a function that another file of the package declares.
    bool     callee_is_declared;
    // `(*T)(nil)` or `T(nil)`, where T names a type. The type checker sets it, because
    // the same form can be the call of a function.
    bool     converts_nil;
    struct ASTNode* constant;  // see ast_constant_slot
} CallExprNode;

// Index expression
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
    struct ASTNode* index;
} IndexExprNode;

// F5: slice/substring expression `expr[low:high]`. Open-ended forms `[low:]`,
// `[:high]`, and `[:]` are also supported — a NULL low/high is filled in by
// codegen (low defaults to 0, high to len). Shares the base's backing
// storage — codegen synthesizes a new string/slice header, no copy.
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
    struct ASTNode* low;
    struct ASTNode* high;
} SliceIndexExprNode;

// F6: multiple assignment `a, b := 1, 2` / `a, b = b, a`. `targets` and
// `values` are each a `next`-chained list of length `count`. For `=`,
// Go evaluates every value before any store (so the swap works); codegen
// honours that by computing all RHS rvalues first, then storing.
typedef struct {
    ASTNode base;
    struct ASTNode* targets;   // LHS list (identifiers in v1)
    struct ASTNode* values;    // RHS list, same length
    size_t count;
    int is_short_decl;         // 1 for `:=`, 0 for `=`
} MultiAssignNode;

// Whether the statement declares `target`. In `a, b := 1, 2`, a name that the
// scope already has is assigned, as with `=`. The type checker marks it.
static inline bool multi_assign_declares(const MultiAssignNode* ma, const struct ASTNode* target) {
    return ma->is_short_decl
           && !(target->type == AST_IDENTIFIER && ((const IdentifierNode*)target)->reuses_variable);
}

// Selector expression (dot notation)
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
    char* selector;
    struct ASTNode* constant;  // see ast_constant_slot
    // The import path of the package that `expr` names, set by the type checker.
    // NULL when `expr` is anything else. The text of `expr` does not say this:
    // `strings` can be a variable, an alias, or a user package. Borrowed from the
    // Package, which the type checker owns.
    const char* package_path;
    // The FuncDecl of the method, or of the package function, that the selector resolves to.
    // The type checker sets it. NULL for a field, a package variable, a C function, a method
    // of an interface and a type parameter. Borrowed from the program.
    const struct ASTNode* func_decl;
} SelectorExprNode;

// Basic type
typedef struct {
    ASTNode base;
    char* name;
    // P4.2/B1: package qualifier for `pkg.Type` (NULL for an unqualified
    // type name). Tail-appended per the no-header-deps convention (see
    // .claude/skills/goo-grammar/references/workarounds.md #8). Every mint
    // site (parser.y's type_name arms, the embedded-field helper,
    // ast_type_clone) must initialize/clone this explicitly.
    char* package;
    // The import path of `package`, which the type checker writes when it finds the
    // type. Codegen has no scope with the imports of the file. The Package owns it.
    const char* package_path;
} BasicTypeNode;

// Array type
typedef struct {
    ASTNode base;
    struct ASTNode* length;     // Array length expression. NULL for `[...]T`
                                // until the checker sees the literal
    struct ASTNode* element_type;
} ArrayTypeNode;

// Slice type
typedef struct {
    ASTNode base;
    struct ASTNode* element_type;
} SliceTypeNode;

// Map type
typedef struct {
    ASTNode base;
    struct ASTNode* key_type;
    struct ASTNode* value_type;
} MapTypeNode;

// Channel type
typedef struct {
    ASTNode base;
    struct ASTNode* element_type;
    ChannelPattern pattern;     // Goo extension: channel pattern
    char* endpoint;             // Goo extension: network endpoint
    ChannelDirection direction;
} ChanTypeNode;

// Function type
typedef struct {
    ASTNode base;
    struct ASTNode* params;
    struct ASTNode* return_type;
} FuncTypeNode;

// Function literal (Closures Branch B, Task 1): `func(params) result { body }`
// as a primary expression. `params` and `return_type` follow the exact same
// shapes FuncDeclNode's do (params: a `next`-chained VarDeclNode list built
// from func_params via reinterpret_grouped_names; return_type: a type node,
// a StructTypeNode for a parenthesized/multi/named result list, or NULL for
// no declared return). NO captures in T1 — see the codegen literal emitter
// (function_codegen.c) for how the body's scope is bounded at the literal
// boundary. Emitted as `__goo_lit_<n>` (module-unique) with env as LLVM
// parameter 0 (present but unused in T1 — Branch B's Task 2 wires captures
// through it); the literal's VALUE is the universal fat-pointer pair
// `{__goo_lit_n, NULL}` (see docs/superpowers/specs/2026-07-03-closures-
// design.md "Representation").
typedef struct {
    ASTNode base;
    struct ASTNode* params;
    struct ASTNode* return_type;
    struct ASTNode* body;
    // Closures Task 2: names captured from an enclosing function/literal, in
    // FIRST-CAPTURED order — set by the checker (expression_checker.c's
    // type_checker_record_capture) as it detects each boundary-crossing
    // reference inside this literal's body (or, for a TRANSITIVE capture,
    // relayed in from a nested literal's own capture — see
    // TypeChecker.literal_stack's doc comment, types.h). Codegen (function_
    // codegen.c's codegen_generate_func_lit) reads this TWICE against the
    // SAME array, in the SAME order — once at the literal's closure-creation
    // site (env build: GEP field i <- current slot address of
    // captured_names[i]) and once in the literal's own prologue (GEP field i
    // of the env PARAMETER -> rebind captured_names[i] to the loaded slot
    // pointer). BUILD ORDER = PROLOGUE ORDER is a change-together contract
    // between those two sites — see the doc comment at each. Owned (each
    // name is strdup'd); NULL/0 for a non-capturing literal (T1's only
    // case).
    char** captured_names;
    size_t captured_count;
} FuncLitNode;

// Pointer type
typedef struct {
    ASTNode base;
    struct ASTNode* element_type;
} PointerTypeNode;

// Reference type (for borrowing)
typedef struct {
    ASTNode base;
    struct ASTNode* element_type;
    int is_mutable;  // mut &T vs &T
} ReferenceTypeNode;

// Unsafe pointer type (*unsafe.Pointer)
typedef struct {
    ASTNode base;
    struct ASTNode* element_type;  // Optional element type
} UnsafePtrTypeNode;

// Struct type definition: `struct { x int; y int }`
// Fields are a `next`-chained list of VarDeclNode entries (same shape
// as function parameters — name + type, no initial value).
//
// `is_result_tuple` marks a struct node synthesized by the parser to carry
// a function's named/multi result list `(x int, y int)` — NOT a user-written
// `struct{...}` type. It lets the type system collapse a *single*-field
// result tuple (`func f() (r int)`) back to a scalar return ABI (Go-faithful)
// while still binding `r` as an in-scope local, and lets a bare `return` be
// rejected for an *unnamed* multi-result function. A user struct return
// (`func f() Point`) has this flag clear and keeps its struct ABI.
typedef struct {
    ASTNode base;
    struct ASTNode* fields;
    int is_result_tuple;
} StructTypeNode;

// The result list of a function that returns `return_type`: two or more
// results, or one with a name. NULL for a `struct{ X int }` in the source: it
// is one value, and its fields declare no name in the function.
static inline struct ASTNode* result_list_fields(const struct ASTNode* return_type) {
    if (!return_type || return_type->type != AST_STRUCT_TYPE) { return NULL; }
    const StructTypeNode* st = (const StructTypeNode*)return_type;
    return st->is_result_tuple ? st->fields : NULL;
}

// Enum (tagged union) type: `enum { Circle{radius int}  Rect{w int; h int} }`.
// `variants` is a next-chained list of EnumVariantNode.
typedef struct {
    ASTNode base;
    struct ASTNode* variants;
} EnumTypeNode;

// Interface type: `interface { Area() int  Name() string }` (or the empty
// `interface {}`). `methods` is a next-chained list of FuncDeclNode method
// SIGNATURES — name + params + return_type, with body == NULL. type_from_ast
// walks them to build the TYPE_INTERFACE method set.
typedef struct {
    ASTNode base;
    struct ASTNode* methods;
} InterfaceTypeNode;

// A single enum variant. `fields` is a next-chained list of VarDeclNode
// (same shape as struct fields), or NULL for a payloadless variant.
typedef struct {
    ASTNode base;
    char* name;
    struct ASTNode* fields;
} EnumVariantNode;

// Slice literal: `[1, 2, 3]`. Elements are a `next`-chained list of
// expression nodes. The element type is inferred from the first
// element by the type checker. Tags as AST_SLICE_EXPR — the enum
// slot was previously reserved for `arr[i:j]` slicing expressions
// which goolang doesn't actually parse today, so the slot is reused.
typedef struct {
    ASTNode base;
    struct ASTNode* elements;
    // Declared element type for a Go-standard typed literal `[]T{...}`
    // (an AST_SLICE_TYPE node). NULL for the Goo-native untyped form
    // `[1, 2, 3]`, where the element type is inferred from the elements.
    struct ASTNode* elem_type;
} SliceLitNode;

// Array composite literal `[N]T{e...}` (AST_ARRAY_LITERAL). array_type is the
// declared AST_ARRAY_TYPE (carrying the length N and element type T); elements
// is the `next`-chained value list (fewer than N is allowed — Go zero-fills).
typedef struct {
    ASTNode base;
    struct ASTNode* elements;
    struct ASTNode* array_type;  // AST_ARRAY_TYPE (length + element_type)
} ArrayLitNode;

// Keyed element `index: value` inside an array/slice composite literal, e.g.
// `[16]acceptRange{ 0: {locb, hicb}, 4: {locb, 0x8F} }` (AST_KEYED_ELEMENT).
// The node appears IN the literal's `elements` chain in place of a bare value;
// `key` is a constant integer index expression, `value` is the element (which
// may itself be an elided composite literal). Unkeyed elements remain bare
// values in the same chain and continue at previous-index + 1 (Go semantics).
typedef struct {
    ASTNode base;
    struct ASTNode* key;    // constant integer index expression
    struct ASTNode* value;  // the element value at that index
} KeyedElementNode;

// Map literal: `map[K]V{k: v, …}`. Tagged AST_PAREN_EXPR — that
// enum slot was reserved for parenthesized expressions (which Goo
// actually parses inline as identity, so the slot was unused).
// Keys and values are paired: keys[i] and values[i] are kept as
// two parallel `next`-chained lists at parse time, walked together
// at type-check / codegen.
typedef struct {
    ASTNode base;
    struct ASTNode* map_type;     // AST_MAP_TYPE — declared K/V
    struct ASTNode* keys;         // expression list (chained via next)
    struct ASTNode* values;       // expression list (chained via next)
} MapLitNode;

// Struct literal (M10): `Point{x: 3, y: 4}` or `Point{3, 4}`. Tagged
// AST_STRUCT_LITERAL. type_name is the leading identifier. Keyed form:
// is_keyed=1 and `field_names[i]` (owned strings) pairs with the i-th
// entry of the `field_values` chain. Positional form: is_keyed=0,
// field_names is NULL, field_values is in declared-field order. A NULL
// hole inside a keyed field_names array means the source mixed both
// forms — type-check rejects that. Omitted keyed fields take their
// zero value (Go semantics); positional form must cover every field.
typedef struct {
    ASTNode base;
    char* type_name;
    int is_keyed;                 // 1 if any init uses `name: value`, 0 if all positional
    struct ASTNode* field_values; // expression list, parallel with field_names if keyed
    char** field_names;           // NULL if positional; otherwise parallel array
    size_t field_count;
    char* type_package;           // Task 11: `pkg` of `pkg.T{...}`, owned; NULL for a local type (TAIL field)
    const char* package_path;     // import path of type_package, as in BasicTypeNode
} StructLiteralNode;

// Goo Extensions

// Error union type (!T)
typedef struct {
    ASTNode base;
    struct ASTNode* value_type;
    struct ASTNode* error_type; // Optional, defaults to standard error
} ErrorUnionTypeNode;

// Nullable type (?T)
typedef struct {
    ASTNode base;
    struct ASTNode* base_type;
} NullableTypeNode;

// Try expression
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
} TryExprNode;

// Catch expression
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
    char* error_var;            // Error variable name
    struct ASTNode* catch_body;
} CatchExprNode;

// Compile-time block
typedef struct {
    ASTNode base;
    struct ASTNode* body;
} ComptimeBlockNode;

// Pointer arithmetic expression
typedef struct {
    ASTNode base;
    struct ASTNode* pointer;    // Base pointer expression
    struct ASTNode* offset;     // Offset expression  
    TokenType operation;        // +, -, etc.
} PtrArithmeticNode;

// Pointer dereference (@ptr)
typedef struct {
    ASTNode base;
    struct ASTNode* pointer;    // Pointer to dereference
} PtrDerefNode;

// Address-of (&var)
typedef struct {
    ASTNode base;
    struct ASTNode* operand;    // Variable/expression to take address of
} AddrOfNode;

// Port I/O operation
typedef struct {
    ASTNode base;
    struct ASTNode* port;       // Port number
    struct ASTNode* value;      // Value to write (NULL for read)
    int is_input;               // 1 for input (read), 0 for output (write)
    int size;                   // 1, 2, 4 bytes
} PortIONode;

// Memory-mapped I/O access
typedef struct {
    ASTNode base;
    struct ASTNode* address;    // Memory address
    struct ASTNode* value;      // Value to write (NULL for read)
    int is_volatile;            // 1 if volatile access
    int size;                   // Access size in bytes
} MMIOAccessNode;

// External function declaration
typedef struct {
    ASTNode base;
    char* name;                 // Function name
    char* abi;                  // ABI specification (e.g., "C", "stdcall")
    struct ASTNode* params;     // Parameter list
    struct ASTNode* return_type; // Return type
    char* library;              // Optional library name
    // The checker sets these. C size_t is uint64 in Goo, and it has the width of a
    // pointer of the target at the call: bit i is the parameter i.
    uint64_t size_params;
    bool size_result;
} ExternDeclNode;

// Attribute node
typedef struct {
    ASTNode base;
    char* name;                 // Attribute name
    struct ASTNode* args;       // Optional attribute arguments
} AttributeNode;

// Volatile expression
typedef struct {
    ASTNode base;
    struct ASTNode* expr;       // Expression to make volatile
} VolatileExprNode;

// Parallel for loop
typedef struct {
    ASTNode base;
    struct ASTNode* init;       // Loop initialization
    struct ASTNode* condition;  // Loop condition
    struct ASTNode* increment;  // Loop increment
    struct ASTNode* body;       // Loop body
    char* schedule_type;        // "static", "dynamic", "guided", etc.
    int chunk_size;             // Work chunk size
} ParallelForNode;

// Parallel reduction
typedef struct {
    ASTNode base;
    struct ASTNode* array;      // Array to reduce
    struct ASTNode* init_value; // Initial value
    struct ASTNode* reduction_func; // Reduction function
    char* operation;            // "sum", "min", "max", "custom"
} ParallelReduceNode;

// Barrier synchronization call
typedef struct {
    ASTNode base;
    char* barrier_name;         // Optional barrier name
} BarrierCallNode;

// Atomic expression
typedef struct {
    ASTNode base;
    struct ASTNode* expr;       // Expression to make atomic
    char* operation;            // "add", "sub", "cas", "swap", etc.
    struct ASTNode* operand;    // Operand for atomic operation
} AtomicExprNode;

// Thread-local variable declaration
typedef struct {
    ASTNode base;
    char* name;                 // Variable name
    struct ASTNode* type;       // Variable type
    struct ASTNode* init_value; // Optional initial value
} ThreadLocalDeclNode;

// Match expression
typedef struct {
    ASTNode base;
    struct ASTNode* expr;       // Expression to match against
    struct ASTNode* cases;      // List of match cases
} MatchExprNode;

// Match case clause
typedef struct {
    ASTNode base;
    struct ASTNode* pattern;    // Pattern to match
    struct ASTNode* guard;      // Optional guard condition
    struct ASTNode* body;       // Case body statements
} MatchCaseNode;

// Pattern node
typedef struct {
    ASTNode base;
    PatternType pattern_type;   // Type of pattern
    union {
        struct {
            struct ASTNode* literal;    // For literal patterns
        } literal;
        struct {
            char* name;                 // For identifier patterns
            struct ASTNode* type;       // Optional type annotation
        } identifier;
        struct {
            char* type_name;            // For type patterns
            struct ASTNode* fields;     // For destructuring patterns
        } destructure;
        struct {
            struct ASTNode* patterns;   // For OR patterns (list of alternatives)
        } or_pattern;
    } data;
} PatternNode;

// Guard condition (if clause in pattern)
typedef struct {
    ASTNode base;
    struct ASTNode* condition;  // Boolean expression
} GuardConditionNode;

// GPU kernel function declaration
typedef struct {
    ASTNode base;
    char* name;                     // Kernel function name
    struct ASTNode* params;         // Parameter list
    struct ASTNode* return_type;    // Return type (usually void for kernels)
    struct ASTNode* body;           // Kernel body
    GPUTargetArch target_arch;      // Target GPU architecture
    int max_threads_per_block;      // Maximum threads per block
    int shared_memory_size;         // Shared memory requirements
    int is_inline;                  // Inline kernel flag
} KernelDeclNode;

// GPU kernel launch expression
typedef struct {
    ASTNode base;
    struct ASTNode* kernel_func;    // Kernel function to launch
    struct ASTNode* grid_dim;       // Grid dimensions (1D, 2D, or 3D)
    struct ASTNode* block_dim;      // Block dimensions (1D, 2D, or 3D)
    struct ASTNode* args;           // Kernel arguments
    struct ASTNode* shared_mem_size; // Dynamic shared memory size
    struct ASTNode* stream;         // CUDA stream (optional)
} KernelLaunchNode;

// GPU memory allocation
typedef struct {
    ASTNode base;
    struct ASTNode* size;           // Size in bytes
    struct ASTNode* element_type;   // Type of elements
    GPUMemoryType memory_type;      // Type of GPU memory
    int is_managed;                 // Unified memory flag
    int alignment;                  // Memory alignment requirements
} GPUMemoryAllocNode;

// GPU memory copy operation
typedef struct {
    ASTNode base;
    struct ASTNode* dest;           // Destination pointer
    struct ASTNode* src;            // Source pointer
    struct ASTNode* size;           // Size in bytes
    int direction;                  // 0=HostToDevice, 1=DeviceToHost, 2=DeviceToDevice
    int is_async;                   // Async copy flag
    struct ASTNode* stream;         // CUDA stream (optional)
} GPUMemoryCopyNode;

// GPU synchronization
typedef struct {
    ASTNode base;
    int sync_type;                  // 0=DeviceSync, 1=StreamSync, 2=EventSync
    struct ASTNode* stream;         // Stream to sync (optional)
    struct ASTNode* event;          // Event to sync (optional)
} GPUSyncNode;

// GPU intrinsic function call
typedef struct {
    ASTNode base;
    char* intrinsic_name;           // Name of intrinsic (e.g., "blockIdx", "threadIdx")
    struct ASTNode* args;           // Arguments to intrinsic
    GPUExecutionContext context;   // Where this intrinsic is valid
} GPUIntrinsicNode;

// WebAssembly export declaration
typedef struct {
    ASTNode base;
    char* export_name;              // Name to export
    struct ASTNode* item;           // Item to export (function, memory, etc.)
    char* export_type;              // "func", "memory", "table", "global"
} WasmExportNode;

// WebAssembly import declaration
typedef struct {
    ASTNode base;
    char* module_name;              // Module to import from
    char* import_name;              // Name of imported item
    char* local_name;               // Local name to bind to
    char* import_type;              // "func", "memory", "table", "global"
    struct ASTNode* signature;     // Type signature for imports
} WasmImportNode;

// WebAssembly linear memory declaration
typedef struct {
    ASTNode base;
    struct ASTNode* min_pages;      // Minimum number of pages
    struct ASTNode* max_pages;      // Maximum number of pages (optional)
    int is_shared;                  // Shared memory flag
    int is_exported;                // Export flag
    char* export_name;              // Export name (if exported)
} WasmMemoryNode;

// WebAssembly table declaration
typedef struct {
    ASTNode base;
    WasmValueType element_type;     // Element type (funcref, externref)
    struct ASTNode* min_size;       // Minimum size
    struct ASTNode* max_size;       // Maximum size (optional)
    int is_exported;                // Export flag
    char* export_name;              // Export name (if exported)
} WasmTableNode;

// WebAssembly global variable
typedef struct {
    ASTNode base;
    char* name;                     // Global variable name
    WasmValueType value_type;       // Value type
    int is_mutable;                 // Mutability flag
    struct ASTNode* init_value;     // Initial value
    int is_exported;                // Export flag
    char* export_name;              // Export name (if exported)
} WasmGlobalNode;

// WebAssembly type declaration
typedef struct {
    ASTNode base;
    char* name;                     // Type name
    struct ASTNode* params;         // Parameter types
    struct ASTNode* results;        // Result types
} WasmTypeNode;

// WebAssembly start function
typedef struct {
    ASTNode base;
    struct ASTNode* function;       // Function to call at start
} WasmStartNode;

// WebAssembly element segment
typedef struct {
    ASTNode base;
    struct ASTNode* table_index;    // Table index
    struct ASTNode* offset;         // Offset expression
    struct ASTNode* elements;       // List of elements
} WasmElemNode;

// WebAssembly data segment
typedef struct {
    ASTNode base;
    struct ASTNode* memory_index;   // Memory index
    struct ASTNode* offset;         // Offset expression
    struct ASTNode* data;           // Data bytes
} WasmDataNode;

// JavaScript interop call
typedef struct {
    ASTNode base;
    JSInteropType interop_type;     // Type of interop operation
    char* object_name;              // JavaScript object name
    char* property_name;            // Property/method name (optional)
    struct ASTNode* args;           // Arguments for calls
    WasmEnvironment target_env;     // Target environment
} JSInteropNode;

// DOM API access
typedef struct {
    ASTNode base;
    char* api_name;                 // DOM API name (e.g., "document", "window")
    char* method_name;              // Method or property name
    struct ASTNode* args;           // Arguments
    int is_property;                // True for property access, false for method call
} DOMAccessNode;

// =============================================================================
// Contract Programming AST Nodes
// =============================================================================

// Contract clause (generic base for all contract types)
typedef struct {
    ASTNode base;
    struct ASTNode* condition;      // Boolean expression
    struct ASTNode* message;        // Optional error message
    char* description;              // Human-readable description
} ContractClauseNode;

// Requires clause (precondition)
typedef struct {
    ASTNode base;
    struct ASTNode* condition;      // Boolean expression
    struct ASTNode* message;        // Optional error message
    char* description;              // Human-readable description
} RequiresClauseNode;

// Ensures clause (postcondition)
typedef struct {
    ASTNode base;
    struct ASTNode* condition;      // Boolean expression
    struct ASTNode* return_var;     // Variable name for return value (optional)
    struct ASTNode* message;        // Optional error message
    char* description;              // Human-readable description
} EnsuresClauseNode;

// Invariant clause (loop invariant)
typedef struct {
    ASTNode base;
    struct ASTNode* condition;      // Boolean expression
    struct ASTNode* message;        // Optional error message
    char* description;              // Human-readable description
} InvariantClauseNode;

// Assert statement
typedef struct {
    ASTNode base;
    struct ASTNode* condition;      // Boolean expression
    struct ASTNode* message;        // Optional error message
    int is_debug_only;              // Only checked in debug builds
} AssertStmtNode;

// Assume statement (for optimization)
typedef struct {
    ASTNode base;
    struct ASTNode* condition;      // Boolean expression
    char* hint;                     // Optimization hint
} AssumeStmtNode;

// Contract block (group of contract clauses)
typedef struct {
    ASTNode base;
    struct ASTNode* clauses;        // List of contract clauses
} ContractBlockNode;

// []T(expr) conversion form (v1: only []byte(string) admitted — enforced by
// the type checker, not the grammar). slice_type holds the parsed AST_SLICE_TYPE.
typedef struct {
    ASTNode base;
    struct ASTNode* slice_type;
    struct ASTNode* operand;
} SliceConvNode;

// x.(T) type assertion. asserted_type is the parsed target type node.
// The comma-ok vs single-return form is NOT stored here — it is decided by
// assignment context at typecheck/codegen (2 LHS names vs 1), exactly like
// the comma-ok map read.
typedef struct {
    ASTNode base;
    struct ASTNode* expr;
    struct ASTNode* asserted_type;
} TypeAssertNode;

// Type assertions branch, Task 3: `switch [v :=] x.(type) { case T1: … }`.
// A DISTINCT node from SwitchStmtNode (not a reuse): the tag there is an
// ordinary boolean/value expression compared with icmp/goo_string_eq; here
// `expr` is the interface-typed operand compared by vtable-pointer identity
// (codegen_interface_assert_match), and each case lists TYPES, not value
// expressions — different typecheck rules (type_interface_satisfied, not
// type_compatible) and a different codegen lowering entirely. bind_name is
// the IdentifierNode for `v` in the `identifier SHORT_ASSIGN` guard form, or
// NULL for the bind-less `switch x.(type) { … }` form.
typedef struct {
    ASTNode base;
    struct ASTNode* bind_name;   // IdentifierNode* or NULL
    struct ASTNode* expr;        // Interface-typed operand (the guard's `x`)
    struct ASTNode* cases;       // List of TypeCaseNode, linked via base.next
} TypeSwitchNode;

// Type-case clause within a type switch. `types == NULL` denotes `default`.
// Each element of `types` is either a TYPE node (stamped with its resolved
// Type* in node_type during typecheck — read back by codegen, never
// re-resolved, mirroring the "read back instead of re-checking" convention
// used elsewhere) or a `nil` sentinel: a LiteralNode with literal_type ==
// TOKEN_NIL (see the `case nil:`/`type_list` grammar alt). Multiple types
// are linked via base.next, exactly like CaseClauseNode.exprs — no separate
// `next` field on this struct either, for the same reason CaseClauseNode
// has none: the clause list itself is ALSO linked via base.next, and a
// dedicated field would be redundant with (and easy to confuse for) that
// one.
typedef struct {
    ASTNode base;
    struct ASTNode* types;   // Case type list, linked via next; NULL for default
    struct ASTNode* body;    // Statement list for this clause
} TypeCaseNode;

// gofmt-syntax-b Task 1 (P1.5): `name: stmt`. `stmt` may be any statement;
// when it is a for/switch/select/type-switch, codegen tags that construct's
// pushed break-scope frame with `name` (via CodeGenerator.pending_label) so
// a labeled break/continue elsewhere in the function can target it
// specifically. A label on any OTHER statement is legal Go (a goto target,
// not wired until Task 2) — codegen just emits `stmt` normally.
typedef struct {
    ASTNode base;
    char* name;
    struct ASTNode* stmt;
} LabelStmtNode;

// `break label` — see AST_BREAK_LABEL_STMT's enum-site comment for why this
// is a separate node type from the bare AST_BREAK_STMT, not a shared struct.
typedef struct {
    ASTNode base;
    char* label;
} BreakLabelStmtNode;

// `continue label` — sibling of BreakLabelStmtNode above.
typedef struct {
    ASTNode base;
    char* label;
} ContinueLabelStmtNode;

// gofmt-syntax-b Task 2 (P1.6): `goto label`. A separate node type from the
// break/continue-label siblings above (not a reused shape) purely because it
// has no bare/unlabeled counterpart to be confused with — `goto` always
// takes an operand — but kept structurally identical (base + label) so it
// reads as the fourth member of the same family.
typedef struct {
    ASTNode base;
    char* label;
} GotoStmtNode;

// =============================================================================
// Function declarations for AST manipulation
// =============================================================================
// ast_node_new is now static to src/ast/ast.c (#167 R3 rider, P2.9/T3): every
// caller outside ast.c has a typed constructor instead (ast_break_stmt_new /
// ast_continue_stmt_new / ast_fallthrough_stmt_new below cover the last three
// bare-ASTNode call sites, in parser.y). No public declaration remains.
void ast_node_free(ASTNode* node);

// An untyped constant expression that meets a float type, such as `7 / 2` or a
// named constant, is computed first and converted after that. The type checker
// attaches the float literal of the result to the node, and codegen emits the
// literal in place of the node. Returns the place of that literal, or NULL for a
// kind of node that is no constant expression or is a literal already.
// One node has one context: the checker refuses a constant whose context is a
// type parameter, so no two instances of a generic body share a literal. The
// first check of a node decides, and a later check in codegen adds no literal
// (TypeChecker.in_codegen).
ASTNode** ast_constant_slot(ASTNode* node);
// ast_node_copy was deleted (under-allocated derived structs — a latent
// heap overflow; see clone_const_value's doc comment in parser_actions.h
// and ast_type_clone below for the typed-constructor replacement pattern).
// Deep-clone a type-expression AST node (see ast.c). Returns NULL for type
// kinds the grouped-name expansion path does not duplicate.
ASTNode* ast_type_clone(const ASTNode* node);

// Contract constructors
ContractClauseNode* ast_contract_clause_new(ASTNode* condition, const char* description, Position pos);
RequiresClauseNode* ast_requires_clause_new(ASTNode* condition, const char* description, Position pos);
EnsuresClauseNode* ast_ensures_clause_new(ASTNode* condition, const char* return_var, const char* description, Position pos);
InvariantClauseNode* ast_invariant_clause_new(ASTNode* condition, const char* description, Position pos);
AssertStmtNode* ast_assert_stmt_new(ASTNode* condition, ASTNode* message, int is_debug_only, Position pos);
AssumeStmtNode* ast_assume_stmt_new(ASTNode* condition, const char* hint, Position pos);
ContractBlockNode* ast_contract_block_new(ASTNode* clauses, Position pos);

// Specific node constructors
ProgramNode* ast_program_new(Position pos);
PackageDeclNode* ast_package_decl_new(const char* name, Position pos);
ImportSpecNode* ast_import_spec_new(const char* path, const char* alias, Position pos);
FuncDeclNode* ast_func_decl_new(const char* name, Position pos);
// Closures Branch B, Task 1: func literal constructor. Fields default to
// NULL/NULL/NULL (no params, no declared return, no body); the parser fills
// them in from its own RHS symbols (func_params/func_result/block) — see
// FuncLitNode's doc comment above.
FuncLitNode* ast_func_lit_new(Position pos);
ConceptDeclNode* ast_concept_decl_new(const char* name, Position pos);
VarDeclNode* ast_var_decl_new(Position pos);
EnumTypeNode* ast_enum_type_new(struct ASTNode* variants, Position pos);
InterfaceTypeNode* ast_interface_type_new(struct ASTNode* methods, Position pos);
EnumVariantNode* ast_enum_variant_new(const char* name, struct ASTNode* fields, Position pos);
IdentifierNode* ast_identifier_new(const char* name, Position pos);
LiteralNode* ast_literal_new(TokenType type, const char* value, Position pos);
// String-literal constructor that preserves the exact byte length, including
// embedded NUL bytes (which ast_literal_new's str_dup would truncate). Copies
// `length` bytes from `data` and NUL-terminates for callers that still treat
// the value as a C string. literal_type is TOKEN_STRING.
LiteralNode* ast_string_literal_new(const char* data, size_t length, Position pos);
BinaryExprNode* ast_binary_expr_new(ASTNode* left, TokenType op, ASTNode* right, Position pos);
UnaryExprNode* ast_unary_expr_new(TokenType op, ASTNode* operand, Position pos);
PostfixExprNode* ast_postfix_expr_new(ASTNode* operand, TokenType op, Position pos);
BlockStmtNode* ast_block_stmt_new(Position pos);
IfLetStmtNode* ast_if_let_stmt_new(const char* var_name, ASTNode* nullable_expr, ASTNode* then_stmt, ASTNode* else_stmt, Position pos);
GoStmtNode* ast_go_stmt_new(ASTNode* call, Position pos);
SelectStmtNode* ast_select_stmt_new(Position pos);
SelectCaseNode* ast_select_case_new(ASTNode* comm, ASTNode* body, Position pos);
SwitchStmtNode* ast_switch_stmt_new(ASTNode* tag, ASTNode* cases, Position pos);
CaseClauseNode* ast_case_clause_new(ASTNode* exprs, ASTNode* body, Position pos);
TypeSwitchNode* ast_type_switch_new(ASTNode* bind_name, ASTNode* expr, ASTNode* cases, Position pos);
TypeCaseNode* ast_type_case_new(ASTNode* types, ASTNode* body, Position pos);
DeferStmtNode* ast_defer_stmt_new(ASTNode* call, Position pos);
UnsafeStmtNode* ast_unsafe_stmt_new(ASTNode* body, Position pos);
AsmStmtNode* ast_asm_stmt_new(const char* assembly_code, Position pos);
ArenaBlockNode* ast_arena_block_new(ASTNode* body, Position pos);
// gofmt-syntax-b Task 1 (P1.5): label statement + labeled break/continue
// constructors. `name`/`label` are copied (str_dup'd internally); callers
// keep ownership of their own copy.
LabelStmtNode* ast_label_stmt_new(const char* name, ASTNode* stmt, Position pos);
BreakLabelStmtNode* ast_break_label_stmt_new(const char* label, Position pos);
ContinueLabelStmtNode* ast_continue_label_stmt_new(const char* label, Position pos);
// gofmt-syntax-b Task 2 (P1.6): goto statement constructor. `label` is
// copied (str_dup'd internally); caller keeps ownership of its own copy.
GotoStmtNode* ast_goto_stmt_new(const char* label, Position pos);
// #167 R3 rider (P2.9/T3): typed constructors for the three bare-marker
// node types (no derived struct, no extra fields beyond the base ASTNode —
// see AST_FALLTHROUGH_STMT's doc comment above) that were still built via
// the now-private ast_node_new directly in parser.y. One constructor per
// type so each parser.y call site names the node it builds, matching every
// other statement constructor in this header.
ASTNode* ast_break_stmt_new(Position pos);
ASTNode* ast_continue_stmt_new(Position pos);
ASTNode* ast_fallthrough_stmt_new(Position pos);

// Goo extension constructors
ErrorUnionTypeNode* ast_error_union_type_new(ASTNode* value_type, Position pos);
NullableTypeNode* ast_nullable_type_new(ASTNode* base_type, Position pos);
TryExprNode* ast_try_expr_new(ASTNode* expr, Position pos);
CatchExprNode* ast_catch_expr_new(ASTNode* expr, const char* error_var, ASTNode* catch_body, Position pos);
ComptimeBlockNode* ast_comptime_block_new(ASTNode* body, Position pos);
ChanTypeNode* ast_chan_type_new(ASTNode* element_type, ChannelPattern pattern, Position pos);
ChanTypeNode* ast_directed_chan_type_new(ASTNode* element_type, ChannelDirection direction, Position pos);
ReferenceTypeNode* ast_reference_type_new(ASTNode* element_type, int is_mutable, Position pos);
UnsafePtrTypeNode* ast_unsafe_ptr_type_new(ASTNode* element_type, Position pos);
PtrArithmeticNode* ast_ptr_arithmetic_new(ASTNode* pointer, TokenType operation, ASTNode* offset, Position pos);
PtrDerefNode* ast_ptr_deref_new(ASTNode* pointer, Position pos);
AddrOfNode* ast_addr_of_new(ASTNode* operand, Position pos);
PortIONode* ast_port_io_new(ASTNode* port, ASTNode* value, int is_input, int size, Position pos);
MMIOAccessNode* ast_mmio_access_new(ASTNode* address, ASTNode* value, int is_volatile, int size, Position pos);
ExternDeclNode* ast_extern_decl_new(const char* name, const char* abi, ASTNode* params, ASTNode* return_type, const char* library, Position pos);
AttributeNode* ast_attribute_new(const char* name, ASTNode* args, Position pos);
VolatileExprNode* ast_volatile_expr_new(ASTNode* expr, Position pos);
ParallelForNode* ast_parallel_for_new(ASTNode* init, ASTNode* condition, ASTNode* increment, ASTNode* body, const char* schedule_type, int chunk_size, Position pos);
ParallelReduceNode* ast_parallel_reduce_new(ASTNode* array, ASTNode* init_value, ASTNode* reduction_func, const char* operation, Position pos);
BarrierCallNode* ast_barrier_call_new(const char* barrier_name, Position pos);
AtomicExprNode* ast_atomic_expr_new(ASTNode* expr, const char* operation, ASTNode* operand, Position pos);
ThreadLocalDeclNode* ast_thread_local_decl_new(const char* name, ASTNode* type, ASTNode* init_value, Position pos);
MatchExprNode* ast_match_expr_new(ASTNode* expr, ASTNode* cases, Position pos);
MatchCaseNode* ast_match_case_new(ASTNode* pattern, ASTNode* guard, ASTNode* body, Position pos);
PatternNode* ast_pattern_new(PatternType pattern_type, Position pos);
GuardConditionNode* ast_guard_condition_new(ASTNode* condition, Position pos);
KernelDeclNode* ast_kernel_decl_new(const char* name, ASTNode* params, ASTNode* return_type, ASTNode* body, GPUTargetArch target_arch, Position pos);
KernelLaunchNode* ast_kernel_launch_new(ASTNode* kernel_func, ASTNode* grid_dim, ASTNode* block_dim, ASTNode* args, Position pos);
GPUMemoryAllocNode* ast_gpu_memory_alloc_new(ASTNode* size, ASTNode* element_type, GPUMemoryType memory_type, Position pos);
GPUMemoryCopyNode* ast_gpu_memory_copy_new(ASTNode* dest, ASTNode* src, ASTNode* size, int direction, Position pos);
GPUSyncNode* ast_gpu_sync_new(int sync_type, ASTNode* stream, ASTNode* event, Position pos);
GPUIntrinsicNode* ast_gpu_intrinsic_new(const char* intrinsic_name, ASTNode* args, GPUExecutionContext context, Position pos);

// WebAssembly constructors
WasmExportNode* ast_wasm_export_new(const char* export_name, ASTNode* item, const char* export_type, Position pos);
WasmImportNode* ast_wasm_import_new(const char* module_name, const char* import_name, const char* local_name, const char* import_type, ASTNode* signature, Position pos);
WasmMemoryNode* ast_wasm_memory_new(ASTNode* min_pages, ASTNode* max_pages, int is_shared, Position pos);
WasmTableNode* ast_wasm_table_new(WasmValueType element_type, ASTNode* min_size, ASTNode* max_size, Position pos);
WasmGlobalNode* ast_wasm_global_new(const char* name, WasmValueType value_type, int is_mutable, ASTNode* init_value, Position pos);
WasmTypeNode* ast_wasm_type_new(const char* name, ASTNode* params, ASTNode* results, Position pos);
WasmStartNode* ast_wasm_start_new(ASTNode* function, Position pos);
WasmElemNode* ast_wasm_elem_new(ASTNode* table_index, ASTNode* offset, ASTNode* elements, Position pos);
WasmDataNode* ast_wasm_data_new(ASTNode* memory_index, ASTNode* offset, ASTNode* data, Position pos);
JSInteropNode* ast_js_interop_new(JSInteropType interop_type, const char* object_name, const char* property_name, ASTNode* args, WasmEnvironment target_env, Position pos);
DOMAccessNode* ast_dom_access_new(const char* api_name, const char* method_name, ASTNode* args, int is_property, Position pos);

// Utility functions
void ast_add_child(ASTNode* parent, ASTNode* child);
const char* ast_node_type_string(ASTNodeType type);
void ast_print(const ASTNode* node, int indent);

// Render a CONSTANT expression back to compact source-like text, for
// diagnostics that would otherwise name only the value it folded to
// ("constant 200 overflows int8" — a number appearing nowhere in the user's
// source). Go does the same thing, via its printer over the AST rather than
// by slicing the source buffer, which is why this needs no byte spans.
//
// Handles exactly the shapes goo_fold_const_int can fold (int literals,
// identifiers, and the unary/binary arithmetic-bitwise-shift operators),
// and returns NULL for anything else so callers degrade to the value-only
// message instead of printing something misleading. Returns a malloc'd
// string the caller frees.
//
// This renders the expression AS PARSED, which is close to but not exactly
// the user's source text. Two known divergences, both acceptable for a
// diagnostic and neither worth new AST state on its own:
//   - a nested binary operand is parenthesised rather than
//     precedence-modelled: `(2 * 3) + 4`, not gofmt's `2*3 + 4`;
//   - integer literals print in DECIMAL, because the parser normalises them
//     (`snprintf("%lld")`) and the original spelling is not retained — so
//     `0xFF + 1` renders as `255 + 1`. Preserving spellings would mean
//     carrying the raw lexeme on LiteralNode.
char* ast_expr_to_source(const ASTNode* node);

// Return the inner expression of a block's final statement when that statement
// is an expression statement; otherwise NULL. Used to give a block a "result
// value" (e.g. the catch handler's recovery value). The argument must be an
// AST_BLOCK_STMT; any other node (or an empty/non-expression-terminated block)
// yields NULL. Shared by the type checker and codegen so both phases agree on
// what counts as a value-producing block.
ASTNode* ast_block_trailing_expr(const ASTNode* block);

#endif // AST_H
