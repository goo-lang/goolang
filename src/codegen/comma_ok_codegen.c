// Go's comma-ok forms with two targets: `m[k]` of a map, `x.(T)` and `<-c`. Each one
// gives a pair {V, i1}, which the caller stores as it stores the results of a call.
// `v, ok := form` and `v, ok = form` both come here.

#include "codegen.h"
#include "types.h"

#if LLVM_AVAILABLE

typedef struct {
    LLVMValueRef value;
    LLVMValueRef ok;   // an i1
} CommaOk;

// Loads `operand` when it is the address of its value, for example a field.
static LLVMValueRef loaded_operand(CodeGenerator* codegen, const ValueInfo* operand,
                                   const char* name) {
    if (!operand->is_lvalue || !operand->goo_type) {
        return operand->llvm_value;
    }
    LLVMTypeRef type = codegen_type_to_llvm(codegen, operand->goo_type);
    return type ? LLVMBuildLoad2(codegen->builder, type, operand->llvm_value, name)
                : operand->llvm_value;
}

// goo_map_get_sv_ok writes the slot of the value and a flag. The slot is zero when the
// map does not have the key.
static bool emit_map_read(CodeGenerator* codegen, TypeChecker* checker, ValueInfo* map,
                          ValueInfo* key, const Type* map_type, Position pos, CommaOk* out) {
    LLVMValueRef read = LLVMGetNamedFunction(codegen->module, "goo_map_get_sv_ok");
    if (!read) {
        codegen_error(codegen, pos, "goo_map_get_sv_ok missing from module");
        return false;
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef slot = codegen_create_entry_alloca(codegen, i64, "commaok_out");
    LLVMValueRef found = codegen_create_entry_alloca(codegen, i32, "commaok_found");

    Type* key_type = map_type->data.map.key_type;
    if (!codegen_box_map_key_if_needed(codegen, checker, key, key_type, pos)) {
        return false;
    }
    LLVMValueRef key_slot = codegen_map_key_to_slot(codegen, checker, key, key_type);
    LLVMValueRef args[4] = {codegen_map_handle(codegen, map), key_slot, slot, found};
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(read), read, args, 4U, "");

    LLVMValueRef raw = LLVMBuildLoad2(codegen->builder, i64, slot, "commaok_slot");
    out->value = codegen_map_slot_to_value(codegen, raw, map_type->data.map.value_type);
    LLVMValueRef flag = LLVMBuildLoad2(codegen->builder, i32, found, "commaok_fi");
    out->ok = LLVMBuildTrunc(codegen->builder, flag, LLVMInt1TypeInContext(codegen->context),
                             "commaok_ok");
    return true;
}

static bool map_read(CodeGenerator* codegen, TypeChecker* checker, const IndexExprNode* read,
                     CommaOk* out) {
    ValueInfo* map = codegen_generate_expression(codegen, checker, read->expr);
    ValueInfo* key = codegen_generate_expression(codegen, checker, read->index);
    bool done = false;
    if (!map || !key) {
        codegen_error(codegen, read->base.pos, "Failed to evaluate comma-ok map operands");
    } else {
        done = emit_map_read(codegen, checker, map, key, read->expr->node_type, read->base.pos,
                             out);
    }
    value_info_free(map);
    value_info_free(key);
    return done;
}

// A concrete target: the value is read from the interface only on a match, and it is the
// zero value on a miss.
static bool assert_concrete(CodeGenerator* codegen, TypeChecker* checker, LLVMValueRef iface,
                            Type* iface_type, Type* target, Position pos, CommaOk* out) {
    LLVMTypeRef target_llvm = codegen_type_to_llvm(codegen, target);
    if (!target_llvm) {
        codegen_error(codegen, pos, "Failed to lower comma-ok type assertion target type");
        return false;
    }
    LLVMValueRef data = NULL;
    out->ok = codegen_interface_assert_match(codegen, checker, iface, iface_type, target, &data,
                                             pos);
    if (!out->ok) {
        codegen_error(codegen, pos, "Failed to build comma-ok type assertion compare");
        return false;
    }

    LLVMBasicBlockRef entry = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef function = LLVMGetBasicBlockParent(entry);
    LLVMBasicBlockRef load =
        LLVMAppendBasicBlockInContext(codegen->context, function, "ta.load");
    LLVMBasicBlockRef done =
        LLVMAppendBasicBlockInContext(codegen->context, function, "ta.done");
    LLVMBuildCondBr(codegen->builder, out->ok, load, done);

    codegen_set_insert_point(codegen, load);
    LLVMValueRef loaded = codegen_interface_assert_unbox(codegen, target, data);
    if (!loaded) {
        codegen_error(codegen, pos, "Failed to unbox comma-ok type assertion value");
        return false;
    }
    LLVMBuildBr(codegen->builder, done);
    LLVMBasicBlockRef load_exit = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, done);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, target_llvm, "ta.v");
    LLVMValueRef values[2] = {LLVMConstNull(target_llvm), loaded};
    LLVMBasicBlockRef blocks[2] = {entry, load_exit};
    LLVMAddIncoming(phi, values, blocks, 2U);
    out->value = phi;
    return true;
}

static bool type_assertion(CodeGenerator* codegen, TypeChecker* checker,
                           const TypeAssertNode* assertion, CommaOk* out) {
    const Position pos = assertion->base.pos;
    Type* iface_type = assertion->expr->node_type;
    Type* target = codegen_instance_type(codegen, assertion->base.node_type);
    ValueInfo* operand = codegen_generate_expression(codegen, checker, assertion->expr);
    if (!operand || !iface_type || !target) {
        codegen_error(codegen, pos, "Failed to evaluate comma-ok type assertion operand");
        value_info_free(operand);
        return false;
    }
    LLVMValueRef iface = loaded_operand(codegen, operand, "ta.operand");
    value_info_free(operand);

    if (target->kind != TYPE_INTERFACE) {
        return assert_concrete(codegen, checker, iface, iface_type, target, pos, out);
    }
    // The match also builds the new interface value, which is zero on a miss.
    out->ok = codegen_interface_target_match(codegen, iface, target, &out->value);
    if (!out->ok || !out->value) {
        codegen_error(codegen, pos, "Failed to build comma-ok interface-target assertion");
        return false;
    }
    return true;
}

// One call of goo_chan_recv gives both results: its status is `ok`, and it writes the
// value, which is zero for a closed channel. codegen_generate_channel_recv is for the form
// with one target and drops the status.
static bool receive(CodeGenerator* codegen, TypeChecker* checker, const UnaryExprNode* arrow,
                    CommaOk* out) {
    ValueInfo* channel = codegen_generate_expression(codegen, checker, arrow->operand);
    const Type* type = channel ? channel->goo_type : NULL;
    if (!type || (type->kind != TYPE_CHANNEL)) {
        codegen_error(codegen, arrow->base.pos,
                      "Failed to evaluate comma-ok channel receive operand");
        value_info_free(channel);
        return false;
    }
    LLVMValueRef handle = loaded_operand(codegen, channel, "commaok_chan_load");
    LLVMTypeRef element = codegen_type_to_llvm(codegen, type->data.channel.element_type);
    value_info_free(channel);

    LLVMTypeRef pointer = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0U);
    LLVMTypeRef params[2] = {pointer, pointer};
    LLVMTypeRef signature =
        LLVMFunctionType(LLVMInt32TypeInContext(codegen->context), params, 2U, 0);
    LLVMValueRef recv = LLVMGetNamedFunction(codegen->module, "goo_chan_recv");
    if (!recv) {
        recv = LLVMAddFunction(codegen->module, "goo_chan_recv", signature);
    }
    LLVMValueRef result = codegen_create_entry_alloca(codegen, element, "recv_result");
    LLVMValueRef args[2] = {handle, result};
    LLVMValueRef status =
        LLVMBuildCall2(codegen->builder, signature, recv, args, 2U, "commaok_recv_status");
    out->value = LLVMBuildLoad2(codegen->builder, element, result, "commaok_received_value");
    out->ok = LLVMBuildTrunc(codegen->builder, status, LLVMInt1TypeInContext(codegen->context),
                             "commaok_recv_ok");
    return true;
}

// Go runs the calls in the operands first, and then it reads the variables: in
// `m[key()]`, key can put another map in m.
static bool hold_operand_calls(CodeGenerator* codegen, TypeChecker* checker, ASTNode* form) {
    if (form->type == AST_TYPE_ASSERT) {
        return codegen_hold_calls(codegen, checker, ((const TypeAssertNode*)form)->expr);
    }
    if (form->type == AST_UNARY_EXPR) {
        return codegen_hold_calls(codegen, checker, ((const UnaryExprNode*)form)->operand);
    }
    return codegen_hold_calls(codegen, checker, form);
}

static bool generate_parts(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* form,
                           CommaOk* out) {
    if (form->type == AST_INDEX_EXPR) {
        return map_read(codegen, checker, (const IndexExprNode*)form, out);
    }
    if (form->type == AST_TYPE_ASSERT) {
        return type_assertion(codegen, checker, (const TypeAssertNode*)form, out);
    }
    return receive(codegen, checker, (const UnaryExprNode*)form, out);
}

ValueInfo* codegen_generate_comma_ok(CodeGenerator* codegen, TypeChecker* checker,
                                     ASTNode* form, Type* pair) {
    CommaOk parts = {NULL, NULL};
    const struct HeldValue* outer = codegen->held;
    const bool done = hold_operand_calls(codegen, checker, form) &&
                      generate_parts(codegen, checker, form, &parts);
    codegen_drop_held(codegen, outer);
    if (!done || !pair) {
        return NULL;
    }
    LLVMTypeRef fields[2] = {LLVMTypeOf(parts.value), LLVMTypeOf(parts.ok)};
    LLVMTypeRef type = LLVMStructTypeInContext(codegen->context, fields, 2U, 0);
    LLVMValueRef both =
        LLVMBuildInsertValue(codegen->builder, LLVMGetUndef(type), parts.value, 0U, "commaok_v");
    both = LLVMBuildInsertValue(codegen->builder, both, parts.ok, 1U, "commaok_agg");
    return value_info_new(NULL, both, pair);
}

#endif
