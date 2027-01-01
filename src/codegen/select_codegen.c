// Lowers the select statement.
#include "codegen.h"
#include "types.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/codegen/statement_codegen_internal.h"

#if LLVM_AVAILABLE

// The LLVM values of one select statement, one slot per case.
typedef struct {
    size_t case_count;
    LLVMValueRef cases_array;       // the goo_select_case_t table
    LLVMBasicBlockRef* case_blocks;
    // gofmt-syntax-b Task 4 (P1.10): the receive `recv_space` alloca
    // codegen_setup_select_case builds for each receive case (calloc'd to
    // all-NULL so send cases and the default's unused slot stay NULL — a
    // binding can only exist on a receive case, enforced in the type
    // checker). The dispatch loop reads back through this array to
    // copy the ALREADY-RECEIVED value into the bound name/lvalue — goo_select
    // has already performed the one and only receive by the time any case
    // block runs, so this is a plain load, never a second goo_chan_recv.
    LLVMValueRef* recv_spaces;
    LLVMBasicBlockRef default_block; // NULL when there is no default case
    LLVMBasicBlockRef end_block;
    int has_default;
} SelectTable;

// `goo_select(cases, case_count, timeout_ns)`.
static LLVMValueRef emit_goo_select(CodeGenerator* codegen, LLVMValueRef cases,
                                    unsigned long long case_count, unsigned long long timeout_ns,
                                    const char* result_name) {
    LLVMContextRef ctx = codegen->context;
    LLVMValueRef select_func = codegen_get_select_function(codegen);
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef param_types[] = {
        void_ptr_type,   // goo_select_case_t* cases
        i64_ty,          // size_t num_cases
        i64_ty           // int64_t timeout_ns
    };
    LLVMTypeRef func_type = LLVMFunctionType(LLVMInt32TypeInContext(ctx), param_types, 3, 0);
    LLVMValueRef args[] = { cases, LLVMConstInt(i64_ty, case_count, 0),
                            LLVMConstInt(i64_ty, timeout_ns, 0) };
    return LLVMBuildCall2(codegen->builder, func_type, select_func, args, 3, result_name);
}

// The block of the default case, and its inactive slot.
static void select_default_case(CodeGenerator* codegen, SelectTable* table, size_t case_index) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    table->has_default = 1;
    table->default_block =
        LLVMAppendBasicBlockInContext(ctx, codegen->current_function, "select_default");
    table->case_blocks[case_index] = table->default_block;

    // Mark this slot inactive: goo_select skips cases whose channel is
    // NULL, so the default never counts as "ready" during polling.
    LLVMValueRef d_idx = LLVMConstInt(LLVMInt64TypeInContext(ctx), case_index, 0);
    LLVMValueRef d_slot = LLVMBuildGEP2(codegen->builder, select_case_type, table->cases_array,
                                        &d_idx, 1, "default_slot");
    LLVMValueRef d_chan = LLVMBuildStructGEP2(codegen->builder, select_case_type, d_slot, 0,
                                              "default_chan_field");
    LLVMBuildStore(codegen->builder,
                   LLVMConstNull(LLVMPointerType(LLVMInt8TypeInContext(ctx), 0)), d_chan);
}

// Make the block of each case, and fill its slot of the table.
static bool select_prepare_cases(CodeGenerator* codegen, TypeChecker* checker, ASTNode* cases,
                                 SelectTable* table) {
    ASTNode* case_node = cases;
    size_t case_index = 0;
    while (case_node && case_index < table->case_count) {
        SelectCaseNode* select_case = (SelectCaseNode*)case_node;

        if (select_case->comm == NULL) {
            if (table->has_default) {
                codegen_error(codegen, case_node->pos,
                              "Select statement can only have one default case");
                return false;
            }
            select_default_case(codegen, table, case_index);
        } else {
            // Regular case
            char case_name[40];  // "select_case_" plus a 20-digit size_t plus NUL
            snprintf(case_name, sizeof(case_name), "select_case_%zu", case_index);
            table->case_blocks[case_index] = LLVMAppendBasicBlockInContext(
                codegen->context, codegen->current_function, case_name);

            // Setup select case data
            if (!codegen_setup_select_case(codegen, checker, table->cases_array, case_index,
                                           select_case, &table->recv_spaces[case_index])) {
                return false;
            }
        }

        case_node = case_node->next;
        case_index++;
    }
    return true;
}

// Call goo_select to determine which case is ready, and switch on the result.
static void select_dispatch(CodeGenerator* codegen, const ASTNode* cases,
                            const SelectTable* table) {
    // We pass the FULL case count (the default's slot is skipped at runtime via
    // its NULL channel) so the returned index lines up with case_blocks[].
    // timeout encodes blocking
    // policy: 0 => non-blocking because a default is present (fire it if nothing
    // is ready); -1 => block until a case becomes ready.
    LLVMValueRef selected_case = emit_goo_select(
        codegen, table->cases_array, table->case_count,
        table->has_default ? 0ULL : (unsigned long long)(-1LL), "selected_case");

    // Create switch based on the result. -1 (nothing ready, default present) and
    // any unmatched value fall through to the default (or end) block.
    LLVMValueRef switch_inst = LLVMBuildSwitch(
        codegen->builder, selected_case,
        table->has_default ? table->default_block : table->end_block,
        (unsigned)table->case_count);

    size_t case_index = 0;
    const ASTNode* case_node = cases;
    while (case_node && case_index < table->case_count) {
        const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;

        if (select_case->comm != NULL) {
            // Regular case - add to switch (full-list index matches the runtime).
            LLVMValueRef case_val =
                LLVMConstInt(LLVMInt32TypeInContext(codegen->context), case_index, 0);
            LLVMAddCase(switch_inst, case_val, table->case_blocks[case_index]);
        }

        case_node = case_node->next;
        case_index++;
    }
}

// `case name := <-ch`: a fresh alloca, scoped to this case body (mirrors
// the if-let / multi-assign short-decl binding pattern of statement_codegen.c
// and multi_assign_codegen.c). The value table is truncated back after the body, so this binding
// does not leak into a later case or past the select.
static void select_declare_binding(CodeGenerator* codegen, TypeChecker* checker,
                                   const ASTNode* case_node, LLVMValueRef loaded,
                                   Type* elem_type) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    LLVMValueRef slot = codegen_alloc_local(codegen, LLVMTypeOf(loaded), select_case->bind_name);
    LLVMBuildStore(codegen->builder, loaded, slot);
    ValueInfo* vi = value_info_new(select_case->bind_name, slot, elem_type);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add(codegen, vi);
    // Keep the checker scope equal, as every other binding
    // does. Without it, a later re-check of the name finds an
    // outer variable or nothing.
    Variable* cv = variable_new(select_case->bind_name, elem_type, case_node->pos);
    if (cv) {
        cv->is_initialized = 1;
        scope_add_variable(checker->current_scope, cv);
    }
}

// `case name = <-ch`: store into the existing variable's alloca. The
// type checker already proved bind_name is a declared,
// type-compatible variable in an enclosing scope.
static bool select_assign_binding(CodeGenerator* codegen, TypeChecker* checker,
                                  const ASTNode* case_node, LLVMValueRef loaded,
                                  Type* elem_type) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    ValueInfo* existing = codegen_lookup_value(codegen, select_case->bind_name);
    if (!existing || !existing->is_lvalue) {
        codegen_error(codegen, case_node->pos,
                      "select case: '%s' is not an assignable variable",
                      select_case->bind_name);
        return false;
    }
    ValueInfo received = {.llvm_value = loaded, .goo_type = elem_type};
    if (!codegen_fit_value_to_slot(codegen, checker, existing->goo_type, NULL, &received,
                                   case_node->pos)) {
        return false;
    }
    LLVMBuildStore(codegen->builder, received.llvm_value, existing->llvm_value);
    return true;
}

// gofmt-syntax-b Task 4 (P1.10): copy the already-received value into
// the bound name/lvalue BEFORE the body runs. goo_select has already
// performed the ONE AND ONLY receive for this case (`recv_space` is the
// buffer codegen_setup_select_case wrote it into) — this
// is a plain load + store/alloca, never a second goo_chan_recv (the
// P0.1 miscompile class). `recv_space` is NULL for every
// case that arc's pre-existing fixtures exercised (no bind_name), so
// this is a no-op for them.
static bool select_bind_received(CodeGenerator* codegen, TypeChecker* checker,
                                 const ASTNode* case_node, LLVMValueRef recv_space) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    if (!select_case->bind_name || !recv_space) {
        return true;
    }
    // `_` is a discard, like every other short-decl form (mirrors
    // the type checker's skip-declare-for-`_`) — the receive
    // already happened via goo_select; nothing further to bind.
    if (select_case->is_declare && strcmp(select_case->bind_name, "_") == 0) {
        return true;
    }
    Type* elem_type = select_case->comm->node_type;
    LLVMTypeRef elem_llvm = elem_type
        ? codegen_type_to_llvm(codegen, elem_type)
        // mirrors select_recv_operand's own i32 fallback
        : LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef loaded =
        LLVMBuildLoad2(codegen->builder, elem_llvm, recv_space, "select_bind_load");
    if (select_case->is_declare) {
        select_declare_binding(codegen, checker, case_node, loaded, elem_type);
        return true;
    }
    return select_assign_binding(codegen, checker, case_node, loaded, elem_type);
}

// Generate one case block. After a failure the value table keeps its entries.
static bool select_case_body(CodeGenerator* codegen, TypeChecker* checker,
                             const ASTNode* case_node, const SelectTable* table,
                             size_t case_index) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    LLVMPositionBuilderAtEnd(codegen->builder, table->case_blocks[case_index]);

    // Case scope: a `:=` bind must not outlive this case's body —
    // neither past the select (if it shadows an outer variable) nor into
    // a later case's body of the same select (codegen emits every case
    // block regardless of which one runs at runtime, so an untruncated
    // value table lets a later case's lookup see an earlier case's
    // never-stored alloca). Snapshot the high-water mark now and
    // truncate back after the body, same mechanism as the match-arm
    // teardown in composite_codegen.c and the block-stmt teardown
    // in statement_codegen.c — the type checker already guarantees no legal
    // cross-case reference to this binding exists, so truncation alone
    // (no explicit lookup needed) is safe.
    size_t pre_case_vt_size = vscope_enter(codegen);

    scope_push(checker);
    if (!select_bind_received(codegen, checker, case_node, table->recv_spaces[case_index])) {
        scope_pop(checker);
        return false;
    }
    const int body_ok = codegen_generate_scoped_statements(codegen, checker, select_case->body);
    scope_pop(checker);
    if (!body_ok) {
        return false;
    }

    // Branch to end, unless the body already terminated (e.g. return/break).
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, table->end_block);
    }

    // Restore the value table: this case's `:=` bind (if any) must not
    // be visible to the next case's bind/body codegen, nor after the
    // select once the last case is done.
    vscope_exit(codegen, pre_case_vt_size);
    return true;
}

static bool select_case_bodies(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                               const SelectTable* table) {
    // `break` inside a select case must terminate the SELECT (Go semantics),
    // not the enclosing loop. Push a break-only scope targeting end_block;
    // `continue` still threads through to the enclosing loop (or errors if none).
    if (!cfctx_push_break_scope(&codegen->cfctx, table->end_block)) {
        codegen_error(codegen, stmt->pos, "select nested too deeply for break handling");
        return false;
    }

    size_t case_index = 0;
    const ASTNode* case_node = ((const SelectStmtNode*)stmt)->cases;
    while (case_node && case_index < table->case_count) {
        if (!select_case_body(codegen, checker, case_node, table, case_index)) {
            cfctx_pop(&codegen->cfctx);
            return false;
        }
        case_node = case_node->next;
        case_index++;
    }
    cfctx_pop(&codegen->cfctx);
    return true;
}

// A select with at least one case.
static int select_with_cases(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                             size_t case_count) {
    ASTNode* cases = ((const SelectStmtNode*)stmt)->cases;
    // Create array of select cases (one slot per case; the default case's slot
    // is marked inactive with a NULL channel so the runtime skips it). All types
    // are built in codegen->context — the same fix M7 applied to channels.
    SelectTable table = {.case_count = case_count};
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    table.cases_array = codegen_create_entry_alloca(
        codegen, LLVMArrayType(select_case_type, (unsigned)case_count), "select_cases");

    // Create basic blocks for each case and the end
    table.case_blocks = xcalloc(case_count, sizeof(LLVMBasicBlockRef));
    table.recv_spaces = calloc(case_count, sizeof(LLVMValueRef));
    table.end_block = LLVMAppendBasicBlockInContext(codegen->context, codegen->current_function,
                                                    "select_end");

    int ok = 0;
    if (select_prepare_cases(codegen, checker, cases, &table)) {
        select_dispatch(codegen, cases, &table);
        if (select_case_bodies(codegen, checker, stmt, &table)) {
            // Position builder at end block
            LLVMPositionBuilderAtEnd(codegen->builder, table.end_block);
            ok = 1;
        }
    }
    free(table.case_blocks);
    free(table.recv_spaces);
    return ok;
}
#endif

int codegen_generate_select_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available for select statements");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_SELECT_STMT) {
        return 0;
    }

    // Count the number of cases
    SelectStmtNode* select_stmt = (SelectStmtNode*)stmt;
    size_t case_count = 0;
    const ASTNode* case_node = select_stmt->cases;
    while (case_node) {
        case_count++;
        case_node = case_node->next;
    }

    if (case_count == 0) {
        // Go: `select {}` blocks forever. goo_select with zero cases and a
        // negative timeout parks the caller and never returns, so no select
        // table or case block is built. A default-only select has one slot
        // (case_count == 1), so it never reaches this branch.
        LLVMTypeRef bp = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        emit_goo_select(codegen, LLVMConstNull(bp), 0, (unsigned long long)(-1LL),
                        "select_block_forever");
        return 1;
    }

    // The empty-select branch above returned, so every path here has a case slot.
    GOO_ASSERT(case_count > 0);
    return select_with_cases(codegen, checker, stmt, case_count);
#endif
}
#if LLVM_AVAILABLE

// Helper function to get select case type. Layout must match goo_select_case_t
// in runtime.h exactly: { goo_channel_t*, void*, int is_send, int ready }.
LLVMTypeRef codegen_get_select_case_type(CodeGenerator* codegen) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef field_types[] = {
        void_ptr_type,  // goo_channel_t* channel
        void_ptr_type,  // void* data
        i32,            // int is_send
        i32             // int ready
    };
    return LLVMStructTypeInContext(ctx, field_types, 4, 0);
}

// Helper function to get goo_select function
LLVMValueRef codegen_get_select_function(CodeGenerator* codegen) {
    LLVMValueRef select_func = LLVMGetNamedFunction(codegen->module, "goo_select");
    if (!select_func) {
        // Declare goo_select if not already declared
        LLVMContextRef ctx = codegen->context;
        LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
        LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef param_types[] = {
            void_ptr_type,   // goo_select_case_t* cases
            i64,             // size_t num_cases
            i64              // int64_t timeout_ns
        };
        LLVMTypeRef func_type = LLVMFunctionType(LLVMInt32TypeInContext(ctx), param_types, 3, 0);
        select_func = LLVMAddFunction(codegen->module, "goo_select", func_type);
    }
    return select_func;
}

// The channel operand of a select case, as the channel pointer. NULL on failure.
static ValueInfo* select_channel_operand(CodeGenerator* codegen, TypeChecker* checker,
                                         ASTNode* operand, const char* load_name) {
    ValueInfo* channel_val = codegen_generate_expression(codegen, checker, operand);
    if (!channel_val) {
        return NULL;
    }
    // Task #9: auto-load an lvalue channel operand — a struct-field
    // or index selector (`case b.ch <- v:`, `case v := <-b.ch:`) returns the
    // channel's storage ADDRESS, not the pointer value goo_select expects.
    // Same guard as the plain paths (codegen_generate_channel_send and
    // codegen_generate_channel_recv, lowlevel_codegen.c).
    codegen_load_lvalue_in_place(codegen, channel_val, load_name);
    return channel_val;
}

// A send value that has no address: store it in a slot of the element type.
static bool select_send_temp(CodeGenerator* codegen, TypeChecker* checker,
                             Position pos, const ValueInfo* channel_val,
                             ValueInfo* value_val, LLVMValueRef* data_ptr) {
    // Determine the alloca type from the channel's declared
    // element type — same as the plain-send path
    // (codegen_generate_channel_send in lowlevel_codegen.c).
    // Using LLVMTypeOf(value_val->llvm_value) is wrong: a loaded
    // int32 field (or a literal 42) may arrive as i32 while the
    // channel's element type is i64. goo_select memcpys elem_size
    // bytes from the pointer; if the alloca is narrower, that is
    // a stack-overread (UB). Use the channel's element LLVM type
    // instead and widen/truncate integer values to match.
    Type* chan_goo_s = channel_val->goo_type;
    Type* elem_goo_s = (chan_goo_s && chan_goo_s->kind == TYPE_CHANNEL)
                       ? chan_goo_s->data.channel.element_type : NULL;
    if (!codegen_coerce_arg_to_param(codegen, checker, elem_goo_s, value_val, pos)) {
        return false;
    }
    LLVMTypeRef elem_llvm_s = elem_goo_s
        ? codegen_type_to_llvm(codegen, elem_goo_s)
        : LLVMTypeOf(value_val->llvm_value);  // fallback: keep value's own type

    // Coerce the value to match the channel's element width —
    // int<->int (SExt/ZExt/Trunc), int->float, and float<->float
    // (FPExt/FPTrunc) — via the shared width-coercion helper
    // (codegen_coerce_to_type). Signedness signal (matters for
    // the int<->int arm only): the Goo type of the value being
    // sent; fall back to the channel's element type when none is
    // attached — same as the plain-send path
    // (codegen_generate_channel_send in lowlevel_codegen.c).
    Type* widen_ty = value_val->goo_type ? value_val->goo_type : elem_goo_s;
    int use_sext = widen_ty ? type_is_signed(widen_ty) : 1;
    LLVMValueRef send_value =
        codegen_coerce_to_type(codegen, value_val->llvm_value, use_sext, elem_llvm_s);

    // Store value temporarily
    LLVMValueRef temp_alloca =
        codegen_create_entry_alloca(codegen, elem_llvm_s, "temp_send_value");
    LLVMBuildStore(codegen->builder, send_value, temp_alloca);
    *data_ptr = temp_alloca;
    return true;
}

// Channel send: ch <- value. False when an operand fails.
static bool select_send_operand(CodeGenerator* codegen, TypeChecker* checker,
                                ASTNode* comm, LLVMValueRef* channel, LLVMValueRef* data_ptr) {
    BinaryExprNode* binary = (BinaryExprNode*)comm;
    if (binary->operator != TOKEN_ARROW) {
        return true;
    }

    // Generate channel and value
    ValueInfo* channel_val =
        select_channel_operand(codegen, checker, binary->left, "select_send_chan_load");
    if (!channel_val) {
        return false;
    }
    *channel = channel_val->llvm_value;

    ValueInfo* value_val = codegen_generate_expression(codegen, checker, binary->right);
    if (!value_val) {
        return false;
    }

    // Auto-load lvalue send values (a field selector returns the
    // field's ADDRESS) — same as the plain-send path
    // (codegen_generate_channel_send in lowlevel_codegen.c):
    // loading here snapshots the value at evaluation time and
    // avoids memcpy'ing extra bytes from adjacent memory when the
    // field is narrower than the channel element.
    codegen_load_lvalue_in_place(codegen, value_val, "send_load");

    // Get pointer to the value
    bool ok = true;
    if (value_val->is_lvalue) {
        *data_ptr = value_val->llvm_value;
    } else {
        ok = select_send_temp(codegen, checker, comm->pos, channel_val, value_val, data_ptr);
    }

    value_info_free(channel_val);
    value_info_free(value_val);
    return ok;
}

// Channel receive: <-ch. False when the channel operand fails.
static bool select_recv_operand(CodeGenerator* codegen, TypeChecker* checker,
                                ASTNode* comm, LLVMValueRef* channel, LLVMValueRef* data_ptr) {
    UnaryExprNode* unary = (UnaryExprNode*)comm;
    if (unary->operator != TOKEN_ARROW) {
        return true;
    }

    ValueInfo* channel_val =
        select_channel_operand(codegen, checker, unary->operand, "select_recv_chan_load");
    if (!channel_val) {
        return false;
    }
    *channel = channel_val->llvm_value;

    // Allocate space for the received value sized to the channel's
    // element type (not a hardcoded i32, which truncates int64/structs).
    LLVMTypeRef recv_ty = LLVMInt32TypeInContext(codegen->context);  // fallback
    const Type* chan_goo = channel_val->goo_type;
    if (chan_goo && chan_goo->kind == TYPE_CHANNEL && chan_goo->data.channel.element_type) {
        LLVMTypeRef et = codegen_type_to_llvm(codegen, chan_goo->data.channel.element_type);
        if (et) {
            recv_ty = et;
        }
    }
    *data_ptr = codegen_create_entry_alloca(codegen, recv_ty, "recv_space");

    value_info_free(channel_val);
    return true;
}

// Set the three fields of the goo_select_case_t at `case_ptr`.
static void select_fill_slot(CodeGenerator* codegen, LLVMValueRef case_ptr, LLVMValueRef channel,
                             LLVMValueRef data_ptr, int is_send) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    // Cast pointers to void*
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    channel = LLVMBuildBitCast(codegen->builder, channel, void_ptr_type, "channel_void_ptr");
    data_ptr = LLVMBuildBitCast(codegen->builder, data_ptr, void_ptr_type, "data_void_ptr");

    // case_ptr->channel = channel
    LLVMValueRef channel_field_ptr = LLVMBuildStructGEP2(
        codegen->builder, select_case_type, case_ptr, 0, "channel_field");
    LLVMBuildStore(codegen->builder, channel, channel_field_ptr);

    // case_ptr->data = data_ptr
    LLVMValueRef data_field_ptr =
        LLVMBuildStructGEP2(codegen->builder, select_case_type, case_ptr, 1, "data_field");
    LLVMBuildStore(codegen->builder, data_ptr, data_field_ptr);

    // case_ptr->is_send = is_send. The struct field is i32 (matching C `int`),
    // so the constant must be i32 — storing an i1 here would write only one byte
    // and leave the upper three bytes as uninitialized garbage, which the
    // runtime would read as a nonzero (and wrong) is_send.
    LLVMValueRef is_send_field_ptr = LLVMBuildStructGEP2(
        codegen->builder, select_case_type, case_ptr, 2, "is_send_field");
    LLVMValueRef is_send_val = LLVMConstInt(LLVMInt32TypeInContext(ctx), is_send, 0);
    LLVMBuildStore(codegen->builder, is_send_val, is_send_field_ptr);
}

// Helper function to setup select case data
//
// gofmt-syntax-b Task 4 (P1.10): out_recv_space, when non-NULL, receives the
// `recv_space` alloca of a RECEIVE case (untouched for a send
// case or the default's inactive slot) — select_bind_received
// reads it back to copy the already-received
// value into a select-case value binding, without ever calling
// goo_chan_recv a second time.
int codegen_setup_select_case(CodeGenerator* codegen, TypeChecker* checker,
                              LLVMValueRef cases_array, size_t case_index,
                              SelectCaseNode* select_case,
                              LLVMValueRef* out_recv_space) {
    // Get pointer to the case struct in the array. cases_array is a pointer to
    // the first select_case_type element (from codegen_create_entry_alloca), so the
    // i-th case is a single-index GEP — NOT a two-index [0, i] which would
    // wrongly select field i of element 0.
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    LLVMValueRef elem_index =
        LLVMConstInt(LLVMInt64TypeInContext(codegen->context), case_index, 0);
    LLVMValueRef case_ptr = LLVMBuildGEP2(codegen->builder, select_case_type, cases_array,
                                          &elem_index, 1, "case_ptr");

    // Parse the communication operation
    if (!select_case->comm) {
        return 0;
    }

    LLVMValueRef channel = NULL;
    LLVMValueRef data_ptr = NULL;
    int is_send = 0;

    // Determine if this is a send or receive operation
    if (select_case->comm->type == AST_BINARY_EXPR) {
        is_send = 1;
        if (!select_send_operand(codegen, checker, select_case->comm, &channel, &data_ptr)) {
            return 0;
        }
    } else if (select_case->comm->type == AST_UNARY_EXPR) {
        if (!select_recv_operand(codegen, checker, select_case->comm, &channel, &data_ptr)) {
            return 0;
        }
        if (data_ptr && out_recv_space) {
            *out_recv_space = data_ptr;
        }
    }

    if (!channel || !data_ptr) {
        codegen_error(codegen, select_case->comm->pos, "Invalid channel operation in select case");
        return 0;
    }

    select_fill_slot(codegen, case_ptr, channel, data_ptr, is_send);
    return 1;
}
#endif
