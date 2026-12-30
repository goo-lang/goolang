#ifndef COMPTIME_H
#define COMPTIME_H

#include "ast.h"
#include "types.h"
#include <stdbool.h>
#include <stdint.h>

// Forward declarations
typedef struct ComptimeContext ComptimeContext;
typedef struct ComptimeValue ComptimeValue;
typedef struct ComptimeError ComptimeError;

// Compile-time value types
typedef enum {
    COMPTIME_VALUE_INT,
    COMPTIME_VALUE_FLOAT, 
    COMPTIME_VALUE_BOOL,
    COMPTIME_VALUE_STRING,
    COMPTIME_VALUE_ARRAY,
    COMPTIME_VALUE_STRUCT,
    COMPTIME_VALUE_FUNCTION,
    COMPTIME_VALUE_TYPE,
    COMPTIME_VALUE_NULL,
    COMPTIME_VALUE_UNDEFINED
} ComptimeValueType;

// Compile-time value representation
typedef struct ComptimeValue {
    ComptimeValueType type;
    // The type of an INT or a FLOAT, TYPE_INT8..TYPE_FLOAT64, or TYPE_UNKNOWN
    // for an untyped constant. TYPE_UNKNOWN for every other value. The rules are
    // in src/comptime/comptime_numeric.c.
    TypeKind num_kind;
    union {
        int64_t int_value;
        double float_value;
        bool bool_value;
        char* string_value;
        struct {
            ComptimeValue** elements;
            size_t count;
            size_t capacity;
        } array_value;
        struct {
            char** field_names;
            ComptimeValue** field_values;
            size_t field_count;
        } struct_value;
        struct {
            ASTNode* function_node;
            ComptimeContext* closure;
        } function_value;
        Type* type_value;
    };
} ComptimeValue;

// Compile-time error information
typedef struct ComptimeError {
    char* message;
    Position position;
    struct ComptimeError* next;
} ComptimeError;

// Resolves a declared type (`uint8`, `T`, `pkg.T`) to its kind. The type checker
// supplies it, because this engine knows no user-defined types.
typedef TypeKind (*ComptimeTypeResolver)(void* env, ASTNode* type_node);

// The functions that one context binds, by name.
typedef struct ComptimeFuncTable {
    char** names;
    ASTNode** nodes;
    size_t count;
    size_t capacity;
} ComptimeFuncTable;

// Compile-time execution context
typedef struct ComptimeContext {
    // Variable bindings
    char** var_names;
    ComptimeValue** var_values;
    size_t var_count;
    size_t var_capacity;
    
    // Function bindings
    ComptimeFuncTable funcs;
    
    // Type bindings
    char** type_names;
    Type** type_values;
    size_t type_count;
    size_t type_capacity;
    
    // Parent context for lexical scoping
    struct ComptimeContext* parent;
    
    // Error tracking
    ComptimeError* errors;
    
    // Execution limits
    size_t max_recursion_depth;
    size_t current_recursion_depth;
    size_t max_iterations;
    size_t iteration_count;

    // Total work budget (M1). Depth and per-loop limits bound neither the
    // call count of a branching recursion nor nested loops, so every call
    // and loop iteration also charges `steps` on the ROOT context, which
    // child contexts reach through `root`.
    size_t steps;
    size_t bytes;
    struct ComptimeContext* root;

    // On the root context only. With no resolver, a typed declaration of a
    // number is refused, because its arithmetic is not known.
    ComptimeTypeResolver resolve_type;
    void* resolve_env;

    // The function whose body this context runs. A block or a loop has the
    // function of its parent. NULL outside a function.
    ASTNode* func;
    
    // Generated code buffer
    char* generated_code;
    size_t generated_code_size;
    size_t generated_code_capacity;
} ComptimeContext;

// Where control goes after a statement.
typedef enum {
    COMPTIME_FLOW_NEXT,       // to the next statement
    COMPTIME_FLOW_BREAK,      // out of the loop
    COMPTIME_FLOW_CONTINUE,   // to the next iteration of the loop
    COMPTIME_FLOW_RETURN,     // out of the function, with the value of the result
} ComptimeFlow;

// Compile-time interpreter result
typedef struct {
    ComptimeValue* value;
    ComptimeError* error;
    char* generated_code; // For @emit and code generation
    ComptimeFlow flow;
} ComptimeResult;

// Core compile-time execution functions
ComptimeContext* comptime_context_new(ComptimeContext* parent);

// Maximum calls plus loop iterations for one top-level comptime evaluation.
#define GOO_COMPTIME_STEP_BUDGET 1000000u
#define GOO_COMPTIME_BUDGET_ERROR "comptime evaluation exceeded 1000000 steps"

// Maximum iterations of one loop.
#define GOO_COMPTIME_LOOP_LIMIT 1000u
#define GOO_COMPTIME_LOOP_ERROR "a loop makes more than 1000 iterations"

#define GOO_COMPTIME_DEPTH_ERROR "Maximum recursion depth exceeded in comptime function"

// True for the three resource-limit errors (steps, bytes, depth). The type
// checker treats these as fatal, and keeps other comptime errors non-fatal.
bool comptime_error_is_limit(const ComptimeError* error);

// Maximum bytes of comptime strings and values built by one top-level
// evaluation. Steps alone cannot bound this: one nested call can double a
// string, so a few dozen steps build gigabytes.
#define GOO_COMPTIME_BYTE_BUDGET (16u * 1024u * 1024u)
#define GOO_COMPTIME_BYTE_ERROR "comptime evaluation exceeded 16777216 bytes"

// Start a fresh step budget. A caller that reuses one root context for many
// top-level evaluations must call this before each, so one evaluation does
// not spend the next one's budget.
void comptime_context_reset_steps(ComptimeContext* ctx);
void comptime_context_free(ComptimeContext* ctx);

ComptimeValue* comptime_value_new(ComptimeValueType type);
ComptimeValue* comptime_value_copy(const ComptimeValue* value);
void comptime_value_free(ComptimeValue* value);

// Variable and function binding
bool comptime_context_bind_var(ComptimeContext* ctx, const char* name, ComptimeValue* value);
bool comptime_context_bind_func(ComptimeContext* ctx, const char* name, ASTNode* func_node);
bool comptime_context_bind_type(ComptimeContext* ctx, const char* name, Type* type);

ComptimeValue* comptime_context_lookup_var(const ComptimeContext* ctx, const char* name);
// Whether `ctx` itself binds variable `name`: its parents do not count.
bool comptime_context_binds_var(const ComptimeContext* ctx, const char* name);
// The place that holds the value of the innermost variable `name`, or NULL. An
// assignment frees the value there and puts its own in that place.
ComptimeValue** comptime_context_var_slot(const ComptimeContext* ctx, const char* name);
ASTNode* comptime_context_lookup_func(ComptimeContext* ctx, const char* name);
Type* comptime_context_lookup_type(ComptimeContext* ctx, const char* name);
// The context that binds function `name`, or NULL. A call runs the body in a
// child of this context, not of its caller: a function sees the names of the
// place that declares it, never the locals of the place that calls it.
ComptimeContext* comptime_context_func_scope(ComptimeContext* ctx, const char* name);
// Drops every function that `ctx` itself binds.
void comptime_context_clear_funcs(ComptimeContext* ctx);
// Exchanges the functions that `ctx` itself binds and those of `table`.
void comptime_context_exchange_funcs(ComptimeContext* ctx, ComptimeFuncTable* table);
void comptime_func_table_free(ComptimeFuncTable* table);

// Numbers (src/comptime/comptime_numeric.c). `error` receives a message when the
// result is NULL and there is more to say than "type error".
bool comptime_value_is_numeric(const ComptimeValue* v);
// Gives `v` the type `to`, as an assignment does. False when `v` is not a number,
// has another type, or is an untyped constant that `to` cannot hold.
bool comptime_numeric_assign(ComptimeValue* v, TypeKind to);
// `x := v`: an untyped integer becomes an int, an untyped float a float64.
void comptime_numeric_default(ComptimeValue* v);
ComptimeValue* comptime_numeric_binary(TokenType op, const ComptimeValue* left, const ComptimeValue* right,
                                       const char** error);
ComptimeValue* comptime_numeric_negate(const ComptimeValue* v, const char** error);
ComptimeValue* comptime_numeric_complement(const ComptimeValue* v, const char** error);
// The zero value of a type, or NULL when `kind` is not a number.
ComptimeValue* comptime_numeric_zero(TypeKind kind);

// Compile-time evaluation
ComptimeResult* comptime_eval_block(ComptimeContext* ctx, ASTNode* block);
ComptimeResult* comptime_eval_expression(ComptimeContext* ctx, ASTNode* expr);
ComptimeResult* comptime_eval_statement(ComptimeContext* ctx, ASTNode* stmt);
ComptimeResult* comptime_eval_function_call(ComptimeContext* ctx, ASTNode* call);
// Enhanced variants (M11 recursion engine) — used by the intrinsics
// unit (comptime_eval_function_call_advanced delegates to enhanced).
ComptimeResult* comptime_eval_function_call_enhanced(ComptimeContext* ctx, ASTNode* call);

// Compile-time intrinsics
ComptimeResult* comptime_intrinsic_emit(ComptimeContext* ctx, ComptimeValue* code);
ComptimeResult* comptime_intrinsic_typeof(ComptimeContext* ctx, ComptimeValue* value);
ComptimeResult* comptime_intrinsic_sizeof(ComptimeContext* ctx, ComptimeValue* value);

// Code generation pipeline
typedef struct CodeGenPipeline {
    char** generated_functions;
    size_t function_count;
    size_t function_capacity;
    
    char** generated_types;
    size_t type_count;
    size_t type_capacity;
    
    char** generated_constants;
    size_t constant_count;
    size_t constant_capacity;
} CodeGenPipeline;

// Advanced code generation functions
ComptimeResult* comptime_intrinsic_generate_template(ComptimeContext* ctx, ComptimeValue* template, ComptimeValue** args, size_t arg_count);
ComptimeResult* comptime_intrinsic_generate_loop(ComptimeContext* ctx, ComptimeValue* count, ComptimeValue* template);
ComptimeResult* comptime_intrinsic_struct_fields(ComptimeContext* ctx, ComptimeValue* struct_type);
ComptimeResult* comptime_intrinsic_format(ComptimeContext* ctx, ComptimeValue* format_str, ComptimeValue** args, size_t arg_count);

// Code generation pipeline
CodeGenPipeline* comptime_codegen_pipeline_new(void);
void comptime_codegen_pipeline_free(CodeGenPipeline* pipeline);
bool comptime_codegen_pipeline_add_function(CodeGenPipeline* pipeline, const char* function_code);
char* comptime_codegen_pipeline_finalize(CodeGenPipeline* pipeline);

// Enhanced function evaluation
ComptimeResult* comptime_eval_function_call_advanced(ComptimeContext* ctx, ASTNode* call);

// Utility functions
ComptimeValue* comptime_value_from_literal(ASTNode* literal);
ComptimeValue* comptime_value_from_int(int64_t value);
ComptimeValue* comptime_value_from_float(double value);
ComptimeValue* comptime_value_from_bool(bool value);
ComptimeValue* comptime_value_from_string(const char* value);

bool comptime_value_is_truthy(const ComptimeValue* value);
int comptime_value_compare(const ComptimeValue* a, const ComptimeValue* b);
char* comptime_value_to_string(const ComptimeValue* value);

// Additional utility functions for macro system
ComptimeValue* create_comptime_string(const char* str);
ComptimeValue* create_comptime_void(void);
ComptimeValue* create_comptime_type(Type* type);
bool comptime_value_to_bool(const ComptimeValue* value);
ASTNode* comptime_value_to_ast(const ComptimeValue* value);
void print_comptime_value(const ComptimeValue* value);
Type* comptime_value_get_type(const ComptimeValue* value);

// Error handling
ComptimeError* comptime_error_new(const char* message, Position pos);
void comptime_error_free(ComptimeError* error);
void comptime_context_add_error(ComptimeContext* ctx, ComptimeError* error);

// Result management
ComptimeResult* comptime_result_new(ComptimeValue* value, ComptimeError* error, char* generated_code);
void comptime_result_free(ComptimeResult* result);

// Main entry point for compile-time execution
ComptimeResult* execute_comptime_block(ASTNode* comptime_block, ComptimeContext* global_ctx);

#endif // COMPTIME_H
