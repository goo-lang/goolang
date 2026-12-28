#include "codegen.h"
#include "goo_assert.h"
#include "src/codegen/coerce.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/nullable.h"
#include "src/codegen/values.h"

// Nullable type code generation implementation

#if LLVM_AVAILABLE

// Generate code for creating a nullable value with a non-null value
LLVMValueRef codegen_create_nullable_with_value(CodeGenerator* codegen, const Type* nullable,
                                               LLVMValueRef value, Type* value_type) {
    if (!codegen || !nullable || !value) {
        return NULL;
    }
    GOO_ASSERT(nullable->kind == TYPE_NULLABLE);
    LLVMTypeRef nullable_type = codegen_type_to_llvm(codegen, nullable);
    value = codegen_interface_payload(codegen, nullable->data.nullable.base_type, value_type, value);
    if (!nullable_type || !value) {
        return NULL;
    }
    
    // Nullable structure: { i1 has_value, value_type value }
    LLVMValueRef nullable_val = LLVMGetUndef(nullable_type);

    // A value is present, with one exception: a pointer, map or channel
    // VALUE that is nil at run time. `if let` is the nil check of ?*T, so a
    // nil pointer must be absent however it got here (`var p *T; return p`,
    // a `catch => nil` default). With the constant flag, `if let` entered
    // its block and the block read through nil (issue #515). A nil map and a
    // nil channel are the same case: each is one pointer whose nil means "no
    // value", and `f() == nil` must agree with `if let`. Every wrap site
    // (return, declaration, assignment, argument, field) comes through this
    // function. The test is on the SOURCE type, and a slice, a function value
    // and an interface are not in it: they are not one pointer.
    LLVMValueRef has_value = codegen_nullable_flag_const(codegen, 0);
    const bool nil_is_absent = value_type &&
        (value_type->kind == TYPE_POINTER || value_type->kind == TYPE_MAP ||
         value_type->kind == TYPE_CHANNEL);
    if (nil_is_absent && LLVMGetTypeKind(LLVMTypeOf(value)) == LLVMPointerTypeKind) {
        has_value = LLVMBuildIsNotNull(codegen->builder, value, "nullable.ptr.has_value");
    }
    nullable_val = LLVMBuildInsertValue(codegen->builder, nullable_val,
                                        has_value, 0, "nullable.has_value");
    
    // Coerce the value to match the expected element type of slot 1 before
    // inserting.  Without this, a value whose LLVM type differs from the
    // slot's yields either an "insertvalue operand type mismatch" (e.g. an
    // i32 literal wrapped into a ?int64 struct's i64 slot) or, for a
    // cross-kind mismatch (e.g. a typed int wrapped into a ?float64
    // struct's double slot), a hard LLVM verifier crash
    // ("insertvalue { i1, double } ..., i64"). Delegate to the shared
    // width/kind coercion helper (int<->int, int->float, float<->float)
    // instead of reimplementing the rule here — every wrap site that routes
    // through this function inherits the fix in one place. The helper
    // itself no-ops on kinds it doesn't handle (matching types, aggregates,
    // pointers), so it's safe to call unconditionally whenever the slot and
    // value types differ.  Signedness comes from the source Type when the
    // caller supplied one (typed values); default to signed when it
    // didn't (untyped literals), matching function_codegen.c's var-decl
    // convention.
    //
    // Invariant: a float VALUE never reaches this helper for an INT slot.
    // The checker rejects implicit float->int (36af0ca, type_compatible's
    // "Reject implicit FLOAT -> INT" arm in types.c) before codegen ever
    // gets here, so the fk==FP/tk==int combination is one
    // codegen_coerce_to_type deliberately leaves unhandled (it returns v
    // unchanged) — meant to be unreachable in practice. If that checker
    // guard were ever bypassed, the unchanged float value would fail the
    // InsertValue below with a LOUD LLVM verifier type-mismatch error
    // ("insertvalue { i1, i64 } ..., double") rather than silently
    // miscompiling — a crash here is the safe failure mode, not a bug to
    // paper over.
    {
        LLVMTypeRef elems[2];
        LLVMGetStructElementTypes(nullable_type, elems);
        LLVMTypeRef slot_type = elems[1];
        if (LLVMTypeOf(value) != slot_type) {
            int src_signed = value_type ? type_is_signed(value_type) : 1;
            value = codegen_coerce_to_type(codegen, value, src_signed, slot_type);
        }
    }

    // Insert the value into slot 1
    nullable_val = LLVMBuildInsertValue(codegen->builder, nullable_val, value, 1, "nullable.value");
    
    return nullable_val;
}

// Generate code for creating a null nullable value
LLVMValueRef codegen_create_nullable_null(CodeGenerator* codegen, LLVMTypeRef nullable_type, Type* base_type) {
    if (!codegen || !nullable_type) return NULL;
    
    // Nullable structure: { i1 has_value, value_type value }. A nil has
    // has_value = 0 and a zero value, so it is all zero bits.
    LLVMValueRef nullable_val = LLVMGetUndef(nullable_type);
    
    nullable_val = LLVMBuildInsertValue(codegen->builder, nullable_val,
                                        codegen_nullable_flag_const(codegen, 1), 0, "nullable.has_value");
    
    // Set a default value for the value field (even though it's null for memory layout consistency)
    LLVMTypeRef value_type = codegen_type_to_llvm(codegen, base_type);
    if (value_type) {
        LLVMValueRef default_value = LLVMConstNull(value_type);
        nullable_val = LLVMBuildInsertValue(codegen->builder, nullable_val, default_value, 1, "nullable.value");
    }
    
    return nullable_val;
}

// Generate code for nullable assignment
int codegen_generate_nullable_assignment(CodeGenerator* codegen, TypeChecker* checker,
                                        LLVMValueRef nullable_target, LLVMValueRef source_value,
                                        const Type* target_type, Type* source_type, Position pos) {
    if (!codegen || !nullable_target || !source_value) return 0;
    (void)checker;  // Kept for the public signature.
    
    if (!type_is_nullable(target_type)) {
        codegen_error(codegen, pos, "Cannot assign to non-nullable type");
        return 0;
    }
    
    LLVMTypeRef nullable_llvm_type = codegen_type_to_llvm(codegen, target_type);
    if (!nullable_llvm_type) return 0;
    
    LLVMValueRef nullable_value;
    
    if (type_is_nullable(source_type)) {
        // Direct assignment of nullable to nullable
        nullable_value = source_value;
    } else {
        // Wrap non-nullable value in nullable
        nullable_value = codegen_create_nullable_with_value(codegen, target_type,
                                                          source_value, source_type);
        if (!nullable_value) {
            return 0;
        }
    }
    
    // Store the nullable value
    LLVMBuildStore(codegen->builder, nullable_value, nullable_target);
    return 1;
}

// Generate code for null literal
ValueInfo* codegen_generate_null_literal(CodeGenerator* codegen, const TypeChecker* checker, Type* expected_type) {
    if (!codegen) return NULL;

    // Go-compatible bare nil (P2.2 option A): pointer/slice/map/channel/
    // function all have a natural zero/nil LLVM representation per
    // type_mapping.c's codegen_type_to_llvm — a bare null pointer for
    // pointer/map/channel, {null,0,0} for a slice (ptr/len/cap order is
    // load-bearing, matching goo_slice_t), {null,null} for a function
    // value's fat-pointer pair. LLVMConstNull of the mapped LLVM type
    // produces exactly this representation in every case, matching the
    // existing zero-value path for an uninitialized local of these kinds
    // (function_codegen.c's unconditional LLVMConstNull for a non-nullable
    // local) — so explicit `= nil` and implicit zero-value agree bit-for-
    // bit. MUST be checked before the ?T branch below: this is bare-kind
    // nil (no tag), not ?T tag-nil — conflating the two would build an
    // untagged nullable and silently break `?*T = nil`'s has_value flag (the
    // hard invariant this task must not violate).
    if (type_is_nilable_ref_kind(expected_type)) {
        LLVMTypeRef llvm_type = codegen_type_to_llvm(codegen, expected_type);
        if (!llvm_type) return NULL;
        LLVMValueRef null_value = LLVMConstNull(llvm_type);
        return value_info_new(NULL, null_value, expected_type);
    }

    if (!expected_type || !type_is_nullable(expected_type)) {
        // If no expected type or not nullable, create a generic null pointer
        LLVMValueRef null_ptr = LLVMConstNull(LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0));
        Type* void_ptr_type = type_pointer(type_checker_get_builtin(checker, TYPE_VOID));
        return value_info_new(NULL, null_ptr, void_ptr_type);
    }

    LLVMTypeRef nullable_type = codegen_type_to_llvm(codegen, expected_type);
    if (!nullable_type) return NULL;
    
    LLVMValueRef null_value = codegen_create_nullable_null(codegen, nullable_type, 
                                                         expected_type->data.nullable.base_type);
    
    return value_info_new(NULL, null_value, expected_type);
}

#endif

// Stub implementations for when LLVM is not available
#if !LLVM_AVAILABLE

int codegen_generate_nullable_assignment(CodeGenerator* codegen, TypeChecker* checker,
                                        void* nullable_target, void* source_value,
                                        const Type* target_type, Type* source_type, Position pos) {
    (void)checker; (void)nullable_target; (void)source_value; (void)target_type; (void)source_type;
    codegen_error(codegen, pos, "LLVM support not available for nullable assignment");
    return 0;
}

ValueInfo* codegen_generate_null_literal(CodeGenerator* codegen, TypeChecker* checker, Type* expected_type) {
    (void)checker; (void)expected_type;
    Position pos = {0, 0, 0, "unknown"};
    codegen_error(codegen, pos, "LLVM support not available for null literal");
    return NULL;
}

#endif
