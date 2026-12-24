#include "codegen.h"
#include <stdlib.h>
#include <string.h>

#if LLVM_AVAILABLE

// Type mapping from Goo types to LLVM types

// Function-generics Task 8: resolve a TYPE_PARAM through the codegen's
// active substitution environment (Task 9/10 populate active_subst /
// active_subst_n around a monomorphized instantiation's codegen). Identity
// for any non-TYPE_PARAM type, and identity for a TYPE_PARAM when there is
// no active env, the index is out of range, or that slot is unbound
// (NULL) — callers detect "unbound" by comparing the result against `t`.
static Type* active_binding(const CodeGenerator* codegen, const Type* t) {
    if (t && t->kind == TYPE_PARAM && codegen->active_subst) {
        const int i = t->data.type_param.index;
        if (i >= 0 && (size_t)i < codegen->active_subst_n) {
            return codegen->active_subst[i];
        }
    }
    return NULL;
}

const Type* codegen_resolve_type(CodeGenerator* codegen, const Type* t) {
    const Type* bound = active_binding(codegen, t);
    return bound ? bound : t;
}

Type* codegen_instance_type(const CodeGenerator* codegen, Type* t) {
    return codegen->active_subst ? type_substitute(t, codegen->active_subst, codegen->active_subst_n)
                                 : t;
}

LLVMTypeRef codegen_type_to_llvm(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type) return NULL;

    switch (type->kind) {
        case TYPE_PARAM: {
            // Never occurs on the non-generic path (active_subst == NULL
            // there), so this branch is exercised starting with Task 9's
            // monomorphization worklist. Recursing on the resolved concrete
            // type lets it be anything codegen_type_to_llvm otherwise
            // handles, including another (bound) TYPE_PARAM one level in.
            const Type* r = codegen_resolve_type(codegen, type);
            if (r == type) return NULL; // unbound TYPE_PARAM at lowering = internal error
            return codegen_type_to_llvm(codegen, r);
        }

        case TYPE_VOID:
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_FLOAT32:
        case TYPE_FLOAT64:
        case TYPE_CHAR:
            return codegen_get_basic_type(codegen, type->kind);
            
        case TYPE_STRING:
            // String is represented as { i8*, i64 } (pointer + length)
            return LLVMStructTypeInContext(codegen->context, 
                (LLVMTypeRef[]){
                    LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                    LLVMInt64TypeInContext(codegen->context)
                }, 2, 0);
            
        case TYPE_ARRAY:
            return codegen_get_array_type(codegen, type);
            
        case TYPE_SLICE:
            // Slice is represented as { T*, i64, i64 } (pointer + length +
            // capacity) to match the runtime goo_slice_t (include/runtime.h).
            // The capacity field lets append() grow in place; field order is
            // load-bearing: ptr=0, len=1, cap=2.
            // The element is not lowered, for the reason in codegen_get_pointer_type.
            return LLVMStructTypeInContext(codegen->context,
                (LLVMTypeRef[]){
                    LLVMPointerTypeInContext(codegen->context, 0),
                    LLVMInt64TypeInContext(codegen->context),
                    LLVMInt64TypeInContext(codegen->context)
                }, 3, 0);
            
        case TYPE_MAP:
            // Map is represented as an opaque pointer for now
            return LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
            
        case TYPE_CHANNEL:
            return codegen_get_channel_type(codegen, type);
            
        case TYPE_FUNCTION:
            // Universal fat-pointer VALUE representation (Branch A of the
            // closures design — docs/superpowers/specs/2026-07-03-closures-
            // design.md "Representation"). This dispatcher case fires for
            // every VALUE use of a function type reached generically:
            // parameter, local, struct field, slice element, return type.
            // It is DELIBERATELY DISTINCT from codegen_get_function_type
            // (below), which stays the raw LLVM function type for SIGNATURE
            // uses — a function's own declaration, and the callee of a
            // direct call / go statement, both of which resolve their
            // callee's Goo type via codegen_resolve_callee /
            // codegen_lookup_global_function (call_codegen.c) and therefore
            // never reach this dispatcher case for the callee itself.
            return codegen_get_funcval_pair_type(codegen);
            
        case TYPE_POINTER:
            return codegen_get_pointer_type(codegen, type);
            
        case TYPE_STRUCT:
            return codegen_get_struct_type(codegen, type);

        case TYPE_ENUM:
            return codegen_get_enum_type(codegen, type);
            
        case TYPE_INTERFACE:
            // Interface is represented as { vtable*, data* }
            return LLVMStructTypeInContext(codegen->context,
                (LLVMTypeRef[]){
                    LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),  // vtable
                    LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0)   // data
                }, 2, 0);
            
        case TYPE_ERROR_UNION:
            return codegen_get_error_union_type(codegen, type);
            
        case TYPE_NULLABLE:
            return codegen_get_nullable_type(codegen, type);
            
        case TYPE_QUALIFIED:
            // For qualified types, just use the base type
            return codegen_type_to_llvm(codegen, type->data.qualified.base_type);
            
        default:
            return NULL;
    }
}

LLVMTypeRef codegen_get_basic_type(CodeGenerator* codegen, TypeKind kind) {
    if (!codegen) return NULL;
    
    switch (kind) {
        case TYPE_VOID:
            return LLVMVoidTypeInContext(codegen->context);
        case TYPE_BOOL:
            return LLVMInt1TypeInContext(codegen->context);
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_CHAR:
            return LLVMInt8TypeInContext(codegen->context);
        case TYPE_INT16:
        case TYPE_UINT16:
            return LLVMInt16TypeInContext(codegen->context);
        case TYPE_INT32:
        case TYPE_UINT32:
            return LLVMInt32TypeInContext(codegen->context);
        case TYPE_INT64:
        case TYPE_UINT64:
            return LLVMInt64TypeInContext(codegen->context);
        case TYPE_FLOAT32:
            return LLVMFloatTypeInContext(codegen->context);
        case TYPE_FLOAT64:
            return LLVMDoubleTypeInContext(codegen->context);
        case TYPE_STRING:
            // String is { i8*, i64 } — must match codegen_type_to_llvm.
            // codegen_get_basic_type used to return NULL here, causing
            // a SIGSEGV in string-literal codegen via LLVMGetUndef(NULL).
            return LLVMStructTypeInContext(codegen->context,
                (LLVMTypeRef[]){
                    LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                    LLVMInt64TypeInContext(codegen->context)
                }, 2, 0);
        default:
            return NULL;
    }
}

LLVMTypeRef codegen_get_array_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_ARRAY) return NULL;
    
    LLVMTypeRef element_type = codegen_type_to_llvm(codegen, type->data.array.element_type);
    if (!element_type) return NULL;
    
    return LLVMArrayType(element_type, (unsigned)type->data.array.length);
}

static LLVMTypeRef struct_cache_find(const CodeGenerator* codegen, const Type* type) {
    for (size_t i = 0; i < codegen->struct_cache_size; i++) {
        if (codegen->struct_cache_keys[i] == type) {
            return codegen->struct_cache_vals[i];
        }
    }
    return NULL;
}

static bool struct_cache_add(CodeGenerator* codegen, const Type* type, LLVMTypeRef llvm_type) {
    if (codegen->struct_cache_size == codegen->struct_cache_cap) {
        size_t new_cap = codegen->struct_cache_cap ? codegen->struct_cache_cap * 2 : 8;
        const Type** new_keys = realloc(codegen->struct_cache_keys, new_cap * sizeof(const Type*));
        if (!new_keys) {
            return false;
        }
        codegen->struct_cache_keys = new_keys;
        LLVMTypeRef* new_vals = realloc(codegen->struct_cache_vals, new_cap * sizeof(LLVMTypeRef));
        if (!new_vals) {
            return false;
        }
        codegen->struct_cache_vals = new_vals;
        codegen->struct_cache_cap = new_cap;
    }
    codegen->struct_cache_keys[codegen->struct_cache_size] = type;
    codegen->struct_cache_vals[codegen->struct_cache_size] = llvm_type;
    codegen->struct_cache_size++;
    return true;
}

LLVMTypeRef codegen_get_struct_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_STRUCT) return NULL;

    // Anonymous structs (multi-return tuples and named-return result structs
    // have no user name) lower to a LITERAL struct type, which LLVM uniques by
    // structure: two independent type_from_ast() results with identical fields
    // yield the SAME LLVMTypeRef. This is what lets a forward-reference
    // prototype and the function body agree on a tuple return type — a named
    // struct would mint distinct `anon`/`anon.1` types keyed on the (differing)
    // Type* pointer and fail the verifier. Anonymous structs cannot be recursive
    // (no name to refer back to), so the opaque-cache cycle break is unneeded.
    // This includes the EMPTY anonymous struct `struct{}`: it was once left to
    // the named path as `anon`/`anon.N`, one per Type*, which failed the
    // verifier whenever a prototype and a body (or two locals) built it twice.
    // A USER-named struct is different: the type checker registers one Type*
    // for it, and type_from_ast returns that same pointer on every lookup, so
    // the pointer-keyed cache below already gives it one LLVM type.
    if (!type->data.struct_type.name) {
        size_t fc = type->data.struct_type.field_count;
        if (fc == 0) return LLVMStructTypeInContext(codegen->context, NULL, 0, 0);
        LLVMTypeRef* fts = malloc(sizeof(LLVMTypeRef) * fc);
        if (!fts) return NULL;
        for (size_t i = 0; i < fc; i++) {
            fts[i] = codegen_type_to_llvm(codegen, type->data.struct_type.fields[i].type);
            if (!fts[i]) { free(fts); return NULL; }
        }
        LLVMTypeRef lit = LLVMStructTypeInContext(codegen->context, fts, (unsigned)fc, 0);
        free(fts);
        return lit;
    }

    // One Type* gives one LLVM struct, from the struct cache.
    LLVMTypeRef cached = struct_cache_find(codegen, type);
    if (cached) {
        return cached;
    }

    // An unnamed struct returned above as a literal, so the name is set here.
    const char* name = type->data.struct_type.name;
    LLVMTypeRef opaque = LLVMStructCreateNamed(codegen->context, name);
    if (!opaque) return NULL;
    if (!struct_cache_add(codegen, type, opaque)) {
        return NULL;
    }

    if (type->data.struct_type.field_count == 0) {
        // Empty struct: leave the named struct body-less (zero fields).
        LLVMStructSetBody(opaque, NULL, 0, 0);
        return opaque;
    }

    LLVMTypeRef* field_types = malloc(sizeof(LLVMTypeRef) * type->data.struct_type.field_count);
    if (!field_types) return NULL;

    for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
        StructField* field = &type->data.struct_type.fields[i];
        field_types[i] = codegen_type_to_llvm(codegen, field->type);
        if (!field_types[i]) {
            free(field_types);
            return NULL;
        }
    }

    // Populate the opaque struct body.
    LLVMStructSetBody(opaque, field_types, (unsigned)type->data.struct_type.field_count, 0);
    free(field_types);
    return opaque;
}

// The body of an enum is { i32 tag, [n x iA] payload }. The integer iA has the
// largest alignment of the variants, so a payload starts at an offset that each
// variant permits, and n of them hold the largest variant.
static bool enum_body(CodeGenerator* codegen, const Type* type, const char* name, LLVMTypeRef body[2]) {
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(codegen->module);
    unsigned long long size = 0;
    unsigned align = 1;
    for (size_t i = 0; i < type->data.enum_type.variant_count; i++) {
        LLVMTypeRef payload = codegen_type_to_llvm(codegen, type->data.enum_type.variants[i].payload);
        if (!payload) {
            return false;
        }
        const unsigned long long payload_size = LLVMABISizeOfType(layout, payload);
        const unsigned payload_align = LLVMABIAlignmentOfType(layout, payload);
        if (payload_size > size) {
            size = payload_size;
        }
        if (payload_align > align) {
            align = payload_align;
        }
    }
    LLVMTypeRef unit = LLVMIntTypeInContext(codegen->context, align * 8U);
    if (LLVMABIAlignmentOfType(layout, unit) != align) {
        codegen_error(codegen, (Position){0}, "enum '%s': no integer has the alignment %u of its payload", name, align);
        return false;
    }
    body[0] = LLVMInt32TypeInContext(codegen->context);
    body[1] = LLVMArrayType2(unit, (size + align - 1U) / align);
    return true;
}

// As for a struct, an enum with no name is a literal type, and an enum with a name is
// a named struct in the struct cache. The checker refuses an enum that holds itself by
// value, and pointers and slices do not lower their elements, so each payload has a
// size and the lowering of an enum never meets the same enum again.
LLVMTypeRef codegen_get_enum_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_ENUM) {
        return NULL;
    }
    LLVMTypeRef enum_type = struct_cache_find(codegen, type);
    if (enum_type) {
        return enum_type;
    }

    const char* name = type->data.enum_type.name;
    LLVMTypeRef body[2] = {NULL, NULL};
    if (!enum_body(codegen, type, name ? name : "enum", body)) {
        return NULL;
    }
    if (!name) {
        return LLVMStructTypeInContext(codegen->context, body, 2, 0);
    }

    enum_type = LLVMStructCreateNamed(codegen->context, name);
    if (!enum_type || !struct_cache_add(codegen, type, enum_type)) {
        return NULL;
    }
    LLVMStructSetBody(enum_type, body, 2, 0);
    return enum_type;
}

LLVMTypeRef codegen_get_function_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_FUNCTION) return NULL;
    
    // Convert return type
    LLVMTypeRef return_type = codegen_type_to_llvm(codegen, type->data.function.return_type);
    if (!return_type) return NULL;
    
    // Convert parameter types
    LLVMTypeRef* param_types = NULL;
    if (type->data.function.param_count > 0) {
        param_types = malloc(sizeof(LLVMTypeRef) * type->data.function.param_count);
        if (!param_types) return NULL;
        
        for (size_t i = 0; i < type->data.function.param_count; i++) {
            param_types[i] = codegen_type_to_llvm(codegen, type->data.function.param_types[i]);
            if (!param_types[i]) {
                free(param_types);
                return NULL;
            }
        }
    }
    
    LLVMTypeRef func_type = LLVMFunctionType(return_type, param_types,
                                           (unsigned)type->data.function.param_count,
                                           type->data.function.is_variadic);

    free(param_types);
    return func_type;
}

// The universal function-VALUE representation: an anonymous (literal)
// `{ ptr fn, ptr env }` struct — 16 bytes, two SysV INTEGER-class eightbytes,
// passed BY VALUE (does not trigger the >16-byte by-pointer ABI rule the
// runtime slice/string structs follow — verified against goo_string_t, the
// existing {ptr,i64} 16-byte precedent passed by value throughout this
// codebase and across the C runtime boundary). env is FIRST in the pair AND
// first in every indirect call's argument list (`fn_ptr(env_ptr, args...)`,
// call_codegen.c) — this is a change-together contract Branch B (closures)
// builds on unseen: reordering either position breaks every closure
// literal's calling convention. See docs/superpowers/specs/
// 2026-07-03-closures-design.md "Representation".
//
// LITERAL (unnamed) struct types with identical field lists are
// automatically uniqued by LLVM within a context — every call site that
// builds this type (here; codegen_get_func_thunk, function_codegen.c; the
// indirect-call site in call_codegen.c, via codegen_get_funcval_call_type
// below) gets the SAME LLVMTypeRef with no caching of our own, exactly like
// TYPE_STRING's `{ptr,i64}` struct above.
LLVMTypeRef codegen_get_funcval_pair_type(CodeGenerator* codegen) {
    if (!codegen) return NULL;
    LLVMTypeRef ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef fields[] = { ptr, ptr };
    return LLVMStructTypeInContext(codegen->context, fields, 2, 0);
}

// The LLVM function type for CALLING THROUGH a function value: `fn_type`'s
// signature with an i8* env parameter PREPENDED (env FIRST — see
// codegen_get_funcval_pair_type above). Shared by codegen_get_func_thunk
// (function_codegen.c, which uses it as the thunk's OWN definition type) and
// the indirect-call site in codegen_generate_call_expr (call_codegen.c,
// which uses it as the LLVMBuildCall2 call-through type for `fn_ptr`) — the
// two must agree byte-for-byte or an indirect call through a thunk-wrapped
// named function builds mismatched IR.
LLVMTypeRef codegen_get_funcval_call_type(CodeGenerator* codegen, const Type* fn_type) {
    if (!codegen || !fn_type || fn_type->kind != TYPE_FUNCTION) return NULL;

    LLVMTypeRef return_type = codegen_type_to_llvm(codegen, fn_type->data.function.return_type);
    if (!return_type) return NULL;

    size_t param_count = fn_type->data.function.param_count;
    LLVMTypeRef* param_types = malloc(sizeof(LLVMTypeRef) * (param_count + 1));
    if (!param_types) return NULL;
    param_types[0] = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);  // env — FIRST
    for (size_t i = 0; i < param_count; i++) {
        param_types[i + 1] = codegen_type_to_llvm(codegen, fn_type->data.function.param_types[i]);
        if (!param_types[i + 1]) {
            free(param_types);
            return NULL;
        }
    }

    LLVMTypeRef call_type = LLVMFunctionType(return_type, param_types,
                                             (unsigned)(param_count + 1),
                                             fn_type->data.function.is_variadic);
    free(param_types);
    return call_type;
}

LLVMTypeRef codegen_get_pointer_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_POINTER) return NULL;
    
    // An LLVM pointer has no pointee, and this must not lower the Goo one: for
    // `Link{next *Chain}` and `Chain{Item{link Link}}` it would lower Chain while Link
    // is still opaque, and the enum could not compute its size.
    return LLVMPointerTypeInContext(codegen->context, 0);
}

// Special Goo type mappings

LLVMTypeRef codegen_get_error_union_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_ERROR_UNION) return NULL;
    
    // Error union is represented as { i1, value_type } where i1 indicates if it's an error
    LLVMTypeRef value_type = codegen_type_to_llvm(codegen, type->data.error_union.value_type);
    if (!value_type) return NULL;

    // We need to handle both the value and error cases
    // For simplicity, we'll use a tagged union: { i1 is_error, union { value, error } }

    // Default error type is goo_string_t {i8*, i64} so the error message carries
    // both pointer and length. This allows the catch error-var binding to use the
    // value directly without an extra strlen call. Explicit error types override.
    LLVMTypeRef error_type = codegen_get_basic_type(codegen, TYPE_STRING);
    if (type->data.error_union.error_type) {
        LLVMTypeRef explicit_type = codegen_type_to_llvm(codegen, type->data.error_union.error_type);
        if (explicit_type) {
            error_type = explicit_type;
        }
    }
    
    // Create union of value and error types
    LLVMTypeRef union_types[] = { value_type, error_type };
    LLVMTypeRef union_type = LLVMStructTypeInContext(codegen->context, union_types, 2, 0);
    
    // Create error union struct: { i1 is_error, union data }
    LLVMTypeRef error_union_types[] = {
        LLVMInt1TypeInContext(codegen->context),  // is_error flag
        union_type                                // data union
    };
    
    return LLVMStructTypeInContext(codegen->context, error_union_types, 2, 0);
}

LLVMTypeRef codegen_get_nullable_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_NULLABLE) return NULL;
    
    // Nullable type is represented as { i1 has_value, value_type }. The flag
    // is 1 when a value is present and 0 for nil, so memory that holds only
    // zero bytes (zeroinitializer, calloc, the runtime's memset on a map
    // miss or a make()) is nil with no explicit store, which is Go's zero
    // value for `error`. Read and write the flag only through
    // codegen_nullable_flag_const / codegen_nullable_has_value /
    // codegen_check_nullable_null, so the encoding lives in one place.
    LLVMTypeRef base_type = codegen_type_to_llvm(codegen, type->data.nullable.base_type);
    if (!base_type) return NULL;
    
    LLVMTypeRef nullable_types[] = {
        LLVMInt1TypeInContext(codegen->context),  // has_value flag (0 = nil)
        base_type                                 // actual value
    };
    
    return LLVMStructTypeInContext(codegen->context, nullable_types, 2, 0);
}

LLVMTypeRef codegen_get_channel_type(CodeGenerator* codegen, const Type* type) {
    if (!codegen || !type || type->kind != TYPE_CHANNEL) return NULL;
    
    // Channel is represented as an opaque pointer to runtime channel structure
    // The runtime will handle the actual channel implementation
    return LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
}

// Helper functions for error unions

LLVMValueRef codegen_create_error_union_value(CodeGenerator* codegen, LLVMTypeRef union_type,
                                            LLVMValueRef value, int is_error) {
    if (!codegen || !union_type || !value) return NULL;
    
    // Create an undef value of the union type
    LLVMValueRef union_val = LLVMGetUndef(union_type);
    
    // Set the is_error flag
    LLVMValueRef is_error_val = LLVMConstInt(LLVMInt1TypeInContext(codegen->context), is_error ? 1 : 0, 0);
    union_val = LLVMBuildInsertValue(codegen->builder, union_val, is_error_val, 0, "");
    
    // Set the data value
    LLVMValueRef data_union = LLVMGetUndef(LLVMStructGetTypeAtIndex(union_type, 1));
    if (is_error) {
        data_union = LLVMBuildInsertValue(codegen->builder, data_union, value, 1, ""); // error in slot 1
    } else {
        data_union = LLVMBuildInsertValue(codegen->builder, data_union, value, 0, ""); // value in slot 0
    }
    union_val = LLVMBuildInsertValue(codegen->builder, union_val, data_union, 1, "");
    
    return union_val;
}

LLVMValueRef codegen_extract_error_union_value(CodeGenerator* codegen, LLVMValueRef union_value, int get_error) {
    if (!codegen || !union_value) return NULL;
    
    // Extract the data union
    LLVMValueRef data_union = LLVMBuildExtractValue(codegen->builder, union_value, 1, "");
    
    // Extract either the value (index 0) or error (index 1)
    return LLVMBuildExtractValue(codegen->builder, data_union, get_error ? 1 : 0, "");
}

LLVMValueRef codegen_check_error_union(CodeGenerator* codegen, LLVMValueRef union_value) {
    if (!codegen || !union_value) return NULL;
    
    // Extract the is_error flag
    return LLVMBuildExtractValue(codegen->builder, union_value, 0, "is_error");
}

// Helper functions for nullable types

LLVMValueRef codegen_create_nullable_value(CodeGenerator* codegen, LLVMTypeRef nullable_type, 
                                         LLVMValueRef value, int is_null) {
    if (!codegen || !nullable_type) return NULL;
    
    // Create an undef value of the nullable type
    LLVMValueRef nullable_val = LLVMGetUndef(nullable_type);
    
    LLVMValueRef flag = codegen_nullable_flag_const(codegen, is_null);
    nullable_val = LLVMBuildInsertValue(codegen->builder, nullable_val, flag, 0, "");
    
    // Set the value (even if null, we still store something for memory layout consistency)
    if (value) {
        nullable_val = LLVMBuildInsertValue(codegen->builder, nullable_val, value, 1, "");
    }
    
    return nullable_val;
}

LLVMValueRef codegen_extract_nullable_value(CodeGenerator* codegen, LLVMValueRef nullable_value) {
    if (!codegen || !nullable_value) return NULL;
    
    // Extract the actual value (index 1)
    return LLVMBuildExtractValue(codegen->builder, nullable_value, 1, "value");
}

LLVMValueRef codegen_nullable_flag_const(CodeGenerator* codegen, int is_nil) {
    if (!codegen) {
        return NULL;
    }
    return LLVMConstInt(LLVMInt1TypeInContext(codegen->context), is_nil ? 0 : 1, 0);
}

LLVMValueRef codegen_nullable_has_value(CodeGenerator* codegen, LLVMValueRef nullable_value) {
    if (!codegen || !nullable_value) {
        return NULL;
    }
    // Field 0 is the flag only in a loaded { i1, T } aggregate. A pointer or a
    // non-nullable value here would read some other field as the flag and
    // invert a nil test with no diagnostic, so stop at the anomaly.
    GOO_ASSERT((LLVMGetTypeKind(LLVMTypeOf(nullable_value)) == LLVMStructTypeKind) &&
               (LLVMCountStructElementTypes(LLVMTypeOf(nullable_value)) == 2u) &&
               (LLVMGetTypeKind(LLVMStructGetTypeAtIndex(LLVMTypeOf(nullable_value), 0)) ==
                LLVMIntegerTypeKind) &&
               (LLVMGetIntTypeWidth(LLVMStructGetTypeAtIndex(LLVMTypeOf(nullable_value), 0)) == 1u));
    return LLVMBuildExtractValue(codegen->builder, nullable_value, 0, "has_value");
}

LLVMValueRef codegen_check_nullable_null(CodeGenerator* codegen, LLVMValueRef nullable_value) {
    LLVMValueRef has_value = codegen_nullable_has_value(codegen, nullable_value);
    if (!has_value) {
        return NULL;
    }
    return LLVMBuildNot(codegen->builder, has_value, "is_null");
}

// Conversion and casting
LLVMValueRef codegen_convert_value(CodeGenerator* codegen, LLVMValueRef value, 
                                 LLVMTypeRef from_type, LLVMTypeRef to_type) {
    if (!codegen || !value || !from_type || !to_type) return NULL;
    
    // If types are the same, no conversion needed
    if (from_type == to_type) return value;
    
    LLVMTypeKind from_kind = LLVMGetTypeKind(from_type);
    LLVMTypeKind to_kind = LLVMGetTypeKind(to_type);
    
    // Integer conversions
    if (from_kind == LLVMIntegerTypeKind && to_kind == LLVMIntegerTypeKind) {
        unsigned from_bits = LLVMGetIntTypeWidth(from_type);
        unsigned to_bits = LLVMGetIntTypeWidth(to_type);
        
        if (from_bits < to_bits) {
            // Sign-extend on widening: signed-bias convention, consistent with
            // this function's float branches (SIToFP/FPToSI) and every other
            // integer-widening site in codegen (erru_sext, ret_sext). Zero-
            // extending would turn a narrow negative (e.g. int32 -1) into a
            // large positive on widening to int64.
            return LLVMBuildSExt(codegen->builder, value, to_type, "sext");
        } else if (from_bits > to_bits) {
            // Truncate
            return LLVMBuildTrunc(codegen->builder, value, to_type, "trunc");
        }
        return value;
    }
    
    // Integer to float
    if (from_kind == LLVMIntegerTypeKind && (to_kind == LLVMFloatTypeKind || to_kind == LLVMDoubleTypeKind)) {
        // Assume signed conversion for now
        return LLVMBuildSIToFP(codegen->builder, value, to_type, "sitofp");
    }
    
    // Float to integer  
    if ((from_kind == LLVMFloatTypeKind || from_kind == LLVMDoubleTypeKind) && to_kind == LLVMIntegerTypeKind) {
        // Assume signed conversion for now
        return LLVMBuildFPToSI(codegen->builder, value, to_type, "fptosi");
    }
    
    // Float conversions
    if ((from_kind == LLVMFloatTypeKind || from_kind == LLVMDoubleTypeKind) && 
        (to_kind == LLVMFloatTypeKind || to_kind == LLVMDoubleTypeKind)) {
        if (from_kind == LLVMFloatTypeKind && to_kind == LLVMDoubleTypeKind) {
            return LLVMBuildFPExt(codegen->builder, value, to_type, "fpext");
        } else if (from_kind == LLVMDoubleTypeKind && to_kind == LLVMFloatTypeKind) {
            return LLVMBuildFPTrunc(codegen->builder, value, to_type, "fptrunc");
        }
        return value;
    }
    
    // TODO: Add more conversion cases as needed
    return value;
}

int codegen_types_compatible(LLVMTypeRef from, LLVMTypeRef to) {
    if (!from || !to) return 0;
    
    // Same type
    if (from == to) return 1;
    
    LLVMTypeKind from_kind = LLVMGetTypeKind(from);
    LLVMTypeKind to_kind = LLVMGetTypeKind(to);
    
    // Numeric types are generally compatible
    if ((from_kind == LLVMIntegerTypeKind || from_kind == LLVMFloatTypeKind || from_kind == LLVMDoubleTypeKind) &&
        (to_kind == LLVMIntegerTypeKind || to_kind == LLVMFloatTypeKind || to_kind == LLVMDoubleTypeKind)) {
        return 1;
    }
    
    // Pointers to compatible types
    if (from_kind == LLVMPointerTypeKind && to_kind == LLVMPointerTypeKind) {
        // For now, assume all pointers are compatible
        return 1;
    }
    
    return 0;
}

#endif
