// Lowers the match expression.
#include "codegen.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "object_layout.h"   // GOO_RC_IMMORTAL / GOO_OBJ_HEADER_SIZE, for the headered slice backing
#include "shim_signatures.h"
#include "src/codegen/alloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/element_access.h"
#include "src/codegen/function_values.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/codegen/fixed_values.h"

// codegen_generate_match lowers a `match expr { case Variant{fields}: body }` to
// LLVM IR: load the discriminant tag, switch on it, in each arm bind the
// positional payload fields as named locals, emit the body, and branch to a
// merge block. Statement-style: no result value is returned.
//
// Scope notes:
//   - The type-checker already ran scope_push/pop per arm during type-check.
//     During codegen we replicate that so any re-entrant type-checking (e.g.
//     from binary-expr lowering) can resolve arm-local names.
//   - We also snapshot the value-table high-water mark before each arm
//     (vscope_enter) and truncate after (vscope_exit), so a binding from
//     arm N is not visible during arm N+1.
ValueInfo* codegen_generate_match(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_MATCH_EXPR) return NULL;

    MatchExprNode* m = (MatchExprNode*)expr;

    // Generate the scrutinee. `match *e` yields a loaded value (not a pointer).
    // We need the enum in memory to GEP into the tag and payload slots.
    ValueInfo* scrut = codegen_generate_expression(codegen, checker, m->expr);
    if (!scrut) return NULL;

    Type* enum_type = scrut->goo_type;
    if (!enum_type || enum_type->kind != TYPE_ENUM) {
        codegen_error(codegen, expr->pos, "match scrutinee is not an enum");
        value_info_free(scrut);
        return NULL;
    }

    LLVMTypeRef enum_ty = codegen_type_to_llvm(codegen, enum_type);
    LLVMValueRef scrut_ptr;
    if (scrut->is_lvalue) {
        // Scrutinee is already a pointer (lvalue) — use it directly.
        scrut_ptr = scrut->llvm_value;
    } else {
        // Scrutinee is a value (e.g. result of a pointer deref). Spill to
        // a temporary alloca so we can GEP into the tag and payload fields.
        scrut_ptr = codegen_create_entry_alloca(codegen, enum_ty, "match_scrut");
        LLVMBuildStore(codegen->builder, scrut->llvm_value, scrut_ptr);
    }
    value_info_free(scrut);

    // Load the tag (field 0) for the switch dispatch.
    LLVMValueRef tag_ptr = LLVMBuildStructGEP2(codegen->builder, enum_ty,
                                               scrut_ptr, 0, "tag_ptr");
    LLVMValueRef tag = LLVMBuildLoad2(codegen->builder,
                                      LLVMInt32TypeInContext(codegen->context),
                                      tag_ptr, "tag");

    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMBasicBlockRef merge = LLVMAppendBasicBlockInContext(codegen->context, fn, "match_end");

    // Pre-count non-wildcard arms and detect the wildcard arm.
    unsigned narms = 0;
    LLVMBasicBlockRef default_bb = merge;  // switch falls to merge if no wildcard
    for (ASTNode* c = m->cases; c; c = c->next) {
        PatternNode* p = (PatternNode*)((MatchCaseNode*)c)->pattern;
        if (p->pattern_type == PATTERN_WILDCARD) {
            default_bb = LLVMAppendBasicBlockInContext(codegen->context, fn, "match_default");
        } else {
            narms++;
        }
    }

    LLVMValueRef sw = LLVMBuildSwitch(codegen->builder, tag, default_bb, narms);

    // A failed guard branches here: the wildcard arm if present, else the merge
    // block (which exits the match).  Resolved once, before the per-arm loop, so
    // every arm sees the same target regardless of iteration order.
    LLVMBasicBlockRef guard_fallback_bb = default_bb;

    for (ASTNode* c = m->cases; c; c = c->next) {
        MatchCaseNode* mc = (MatchCaseNode*)c;
        PatternNode* p = (PatternNode*)mc->pattern;

        // Snapshot value-table depth so arm-local bindings don't escape.
        size_t pre_arm_vt_size = vscope_enter(codegen);
        scope_push(checker);

        LLVMBasicBlockRef arm;
        if (p->pattern_type == PATTERN_WILDCARD) {
            arm = default_bb;
        } else {
            // Resolve the variant by name and get its tag.
            const char* vn = p->data.destructure.type_name;
            EnumVariant* variant = NULL;
            for (size_t i = 0; i < enum_type->data.enum_type.variant_count; i++) {
                if (strcmp(enum_type->data.enum_type.variants[i].name, vn) == 0) {
                    variant = &enum_type->data.enum_type.variants[i];
                    break;
                }
            }
            if (!variant) {
                codegen_error(codegen, c->pos,
                    "match: variant '%s' not found in enum", vn);
                scope_pop(checker);
                return NULL;
            }

            arm = LLVMAppendBasicBlockInContext(codegen->context, fn, vn);
            LLVMAddCase(sw,
                LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                             (unsigned long long)variant->tag, 0),
                arm);
            LLVMPositionBuilderAtEnd(codegen->builder, arm);

            // Bind positional payload fields as arm locals.
            // Payload is stored in field 1 of the enum, bitcast to the
            // variant's struct type pointer so individual fields are accessible.
            if (variant->payload && p->data.destructure.fields) {
                LLVMTypeRef payload_ty = codegen_type_to_llvm(codegen, variant->payload);
                LLVMValueRef pslot = LLVMBuildStructGEP2(codegen->builder, enum_ty,
                                                          scrut_ptr, 1, "pslot");
                LLVMValueRef pptr = LLVMBuildBitCast(codegen->builder, pslot,
                                                      LLVMPointerType(payload_ty, 0), "pptr");
                size_t fi = 0;
                for (ASTNode* b = p->data.destructure.fields; b; b = b->next, fi++) {
                    if (b->type != AST_IDENTIFIER) continue;
                    IdentifierNode* bind = (IdentifierNode*)b;
                    if (strcmp(bind->name, "_") == 0) continue;

                    StructField* f = &variant->payload->data.struct_type.fields[fi];
                    LLVMTypeRef field_ty = codegen_type_to_llvm(codegen, f->type);
                    LLVMValueRef fptr = LLVMBuildStructGEP2(codegen->builder, payload_ty,
                                                             pptr, (unsigned)fi, bind->name);
                    // Load the field value and expose it as an lvalue alloca so
                    // that assignments to it in the arm body work correctly.
                    LLVMValueRef fval = LLVMBuildLoad2(codegen->builder,
                                                        field_ty, fptr, bind->name);
                    LLVMValueRef slot = codegen_alloc_local(codegen, field_ty, bind->name);
                    LLVMBuildStore(codegen->builder, fval, slot);

                    ValueInfo* vi = value_info_new(bind->name, slot, f->type);
                    vi->is_lvalue = 1;
                    vi->is_initialized = 1;
                    vscope_add(codegen, vi);

                    // Mirror into the type-checker scope so any re-entrant
                    // type_check_* calls inside the arm body can resolve the name.
                    Variable* tv = variable_new(bind->name, f->type, c->pos);
                    if (tv) {
                        tv->is_initialized = 1;
                        scope_add_variable(checker->current_scope, tv);
                    }
                }
            }
        }

        // Position the builder into the arm block (wildcard uses default_bb).
        LLVMPositionBuilderAtEnd(codegen->builder, arm);

        // M3: evaluate the guard; on false, branch to the fallback block
        // (the wildcard arm, or the merge block when there is none).
        // Payload fields are already in scope above, so the guard expression
        // can reference bound names like `n`.  Guardless arms are unchanged.
        if (mc->guard) {
            ValueInfo* g = codegen_generate_expression(
                codegen, checker, ((GuardConditionNode*)mc->guard)->condition);
            if (g && g->llvm_value) {
                // For the wildcard arm, a false guard must fall to merge (not
                // back to itself via default_bb, which would loop infinitely).
                LLVMBasicBlockRef arm_fallback =
                    (p->pattern_type == PATTERN_WILDCARD) ? merge : guard_fallback_bb;
                LLVMBasicBlockRef body_bb = LLVMAppendBasicBlockInContext(
                    codegen->context, fn, "guard_body");
                // Auto-load lvalue guard conditions (bare field selectors) —
                // same as the if/for paths.
                LLVMValueRef cond_val = g->llvm_value;
                if (g->is_lvalue && g->goo_type) {
                    LLVMTypeRef ct = codegen_type_to_llvm(codegen, g->goo_type);
                    if (ct) cond_val = LLVMBuildLoad2(codegen->builder, ct, cond_val, "cond_load");
                }
                LLVMBuildCondBr(codegen->builder, cond_val,
                                body_bb, arm_fallback);
                LLVMPositionBuilderAtEnd(codegen->builder, body_bb);
                value_info_free(g);
            } else {
                if (g) value_info_free(g);
                codegen_error(codegen, mc->guard->pos,
                    "match guard condition failed to generate");
                scope_pop(checker);
                return NULL;
            }
        }

        // Emit arm body statements.
        for (ASTNode* s = mc->body; s; s = s->next)
            codegen_generate_statement(codegen, checker, s);

        // Fall through to merge unless the arm already terminated (e.g. return).
        if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder)))
            LLVMBuildBr(codegen->builder, merge);

        // Restore type-checker scope and codegen value table.
        scope_pop(checker);
        vscope_exit(codegen, pre_arm_vt_size);
    }

    LLVMPositionBuilderAtEnd(codegen->builder, merge);
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}
