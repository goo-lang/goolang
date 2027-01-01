#include "ast.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// AST node type to string mapping
static const char* ast_node_type_strings[] = {
    [AST_PROGRAM] = "Program",
    [AST_PACKAGE_DECL] = "PackageDecl",
    [AST_IMPORT_SPEC] = "ImportSpec",
    [AST_FUNC_DECL] = "FuncDecl",
    [AST_VAR_DECL] = "VarDecl",
    [AST_CONST_DECL] = "ConstDecl",
    [AST_TYPE_DECL] = "TypeDecl",
    [AST_CONCEPT_DECL] = "ConceptDecl",
    
    [AST_BLOCK_STMT] = "BlockStmt",
    [AST_EXPR_STMT] = "ExprStmt",
    [AST_IF_STMT] = "IfStmt",
    [AST_IF_LET_STMT] = "IfLetStmt",
    [AST_FOR_STMT] = "ForStmt",
    [AST_RETURN_STMT] = "ReturnStmt",
    [AST_BREAK_STMT] = "BreakStmt",
    [AST_CONTINUE_STMT] = "ContinueStmt",
    [AST_DEFER_STMT] = "DeferStmt",
    [AST_GO_STMT] = "GoStmt",
    [AST_SELECT_STMT] = "SelectStmt",
    [AST_SELECT_CASE] = "SelectCase",
    [AST_SWITCH_STMT] = "SwitchStmt",
    [AST_CASE_CLAUSE] = "CaseClause",
    [AST_DEFAULT_CLAUSE] = "DefaultClause",
    [AST_UNSAFE_STMT] = "UnsafeStmt",
    [AST_ASM_STMT] = "AsmStmt",
    [AST_ARENA_BLOCK] = "ArenaBlock",
    [AST_LABEL_STMT] = "LabelStmt",
    [AST_BREAK_LABEL_STMT] = "BreakLabelStmt",
    [AST_CONTINUE_LABEL_STMT] = "ContinueLabelStmt",
    [AST_GOTO_STMT] = "GotoStmt",
    [AST_FALLTHROUGH_STMT] = "FallthroughStmt",

    [AST_IDENTIFIER] = "Identifier",
    [AST_LITERAL] = "Literal",
    [AST_BINARY_EXPR] = "BinaryExpr",
    [AST_UNARY_EXPR] = "UnaryExpr",
    [AST_POSTFIX_EXPR] = "PostfixExpr",
    [AST_CALL_EXPR] = "CallExpr",
    [AST_INDEX_EXPR] = "IndexExpr",
    [AST_SLICE_INDEX_EXPR] = "SliceIndexExpr",
    [AST_MULTI_ASSIGN] = "MultiAssign",
    [AST_SELECTOR_EXPR] = "SelectorExpr",
    [AST_SLICE_EXPR] = "SliceExpr",
    [AST_TYPE_ASSERT_EXPR] = "TypeAssertExpr",
    [AST_PAREN_EXPR] = "ParenExpr",
    [AST_STRUCT_LITERAL] = "StructLiteral",
    [AST_FUNC_LIT] = "FuncLit",

    [AST_BASIC_TYPE] = "BasicType",
    [AST_ARRAY_TYPE] = "ArrayType",
    [AST_SLICE_TYPE] = "SliceType",
    [AST_MAP_TYPE] = "MapType",
    [AST_CHAN_TYPE] = "ChanType",
    [AST_FUNC_TYPE] = "FuncType",
    [AST_INTERFACE_TYPE] = "InterfaceType",
    [AST_STRUCT_TYPE] = "StructType",
    [AST_POINTER_TYPE] = "PointerType",
    [AST_REFERENCE_TYPE] = "ReferenceType",
    
    [AST_ERROR_UNION_TYPE] = "ErrorUnionType",
    [AST_NULLABLE_TYPE] = "NullableType",
    [AST_TRY_EXPR] = "TryExpr",
    [AST_CATCH_EXPR] = "CatchExpr",
    [AST_COMPTIME_BLOCK] = "ComptimeBlock",
    [AST_OWNERSHIP_QUAL] = "OwnershipQual",
    [AST_UNSAFE_PTR_TYPE] = "UnsafePtrType",
    [AST_PTR_ARITHMETIC] = "PtrArithmetic",
    [AST_PTR_DEREF] = "PtrDeref",
    [AST_ADDR_OF] = "AddrOf",
    [AST_PORT_IO] = "PortIO",
    [AST_MMIO_ACCESS] = "MMIOAccess",
    [AST_EXTERN_DECL] = "ExternDecl",
    [AST_ATTRIBUTE] = "Attribute",
    [AST_VOLATILE_EXPR] = "VolatileExpr",
    [AST_PARALLEL_FOR] = "ParallelFor",
    [AST_PARALLEL_REDUCE] = "ParallelReduce",
    [AST_BARRIER_CALL] = "BarrierCall",
    [AST_ATOMIC_EXPR] = "AtomicExpr",
    [AST_THREAD_LOCAL_DECL] = "ThreadLocalDecl",
    [AST_MATCH_EXPR] = "MatchExpr",
    [AST_MATCH_CASE] = "MatchCase",
    [AST_PATTERN] = "Pattern",
    [AST_GUARD_CONDITION] = "GuardCondition",
    [AST_KERNEL_DECL] = "KernelDecl",
    [AST_KERNEL_LAUNCH] = "KernelLaunch",
    [AST_GPU_MEMORY_ALLOC] = "GPUMemoryAlloc",
    [AST_GPU_MEMORY_COPY] = "GPUMemoryCopy",
    [AST_GPU_SYNC] = "GPUSync",
    [AST_GPU_INTRINSIC] = "GPUIntrinsic",
    [AST_WASM_EXPORT] = "WasmExport",
    [AST_WASM_IMPORT] = "WasmImport",
    [AST_WASM_MEMORY] = "WasmMemory",
    [AST_WASM_TABLE] = "WasmTable",
    [AST_WASM_GLOBAL] = "WasmGlobal",
    [AST_WASM_TYPE] = "WasmType",
    [AST_WASM_START] = "WasmStart",
    [AST_WASM_ELEM] = "WasmElem",
    [AST_WASM_DATA] = "WasmData",
    [AST_JS_INTEROP] = "JSInterop",
    [AST_DOM_ACCESS] = "DOMAccess",
};

// There is no generic ASTNode constructor here (#167 R3 rider, P2.9/T3): the
// bare-marker statement types go through the typed ast_break_stmt_new,
// ast_continue_stmt_new and ast_fallthrough_stmt_new in ast_constructors.c.
// The old static ast_node_new had no caller and was deleted when -Werror
// made "defined but not used" fatal.
// Frees one node and its children, but not its siblings: ast_node_free walks
// the sibling chain in a loop, so a block of 200,000 statements costs one
// stack frame, not 200,000. Child recursion stays, because nesting depth is
// bounded where sibling count is not.
static void ast_node_free_one(ASTNode* node) {
    
    // Free type-specific data
    switch (node->type) {
        case AST_PROGRAM: {
            ProgramNode* prog = (ProgramNode*)node;
            free(prog->package_name);
            ast_node_free(prog->imports);
            ast_node_free(prog->decls);
            break;
        }
        case AST_PACKAGE_DECL: {
            PackageDeclNode* pkg = (PackageDeclNode*)node;
            free(pkg->name);
            break;
        }
        case AST_IMPORT_SPEC: {
            ImportSpecNode* imp = (ImportSpecNode*)node;
            free(imp->path);
            free(imp->alias);
            free(imp->package_path);
            break;
        }
        case AST_FUNC_DECL: {
            FuncDeclNode* func = (FuncDeclNode*)node;
            free(func->name);
            ast_node_free(func->params);
            ast_node_free(func->return_type);
            ast_node_free(func->body);
            ast_node_free(func->annotations);
            ast_node_free(func->type_params);
            break;
        }
        case AST_FUNC_LIT: {
            FuncLitNode* lit = (FuncLitNode*)node;
            ast_node_free(lit->params);
            ast_node_free(lit->return_type);
            ast_node_free(lit->body);
            break;
        }
        case AST_CONCEPT_DECL: {
            ConceptDeclNode* concept = (ConceptDeclNode*)node;
            free(concept->name);
            ast_node_free(concept->type_params);
            ast_node_free(concept->requirements);
            break;
        }
        case AST_VAR_DECL: {
            VarDeclNode* var = (VarDeclNode*)node;
            for (size_t i = 0; i < var->name_count; i++) {
                free(var->names[i]);
            }
            free(var->names);
            ast_node_free(var->type);
            ast_node_free(var->values);
            break;
        }
        case AST_CONST_DECL:
            free(((ConstDeclNode*)node)->comptime_refusal);
            break;
        case AST_IDENTIFIER: {
            IdentifierNode* ident = (IdentifierNode*)node;
            free(ident->name);
            ast_node_free(ident->constant);
            break;
        }
        case AST_LITERAL: {
            LiteralNode* lit = (LiteralNode*)node;
            free(lit->value);
            break;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* binary = (BinaryExprNode*)node;
            ast_node_free(binary->left);
            ast_node_free(binary->right);
            ast_node_free(binary->constant);
            break;
        }
        case AST_STRUCT_LITERAL: {
            StructLiteralNode* lit = (StructLiteralNode*)node;
            free(lit->type_name);
            free(lit->type_package);
            if (lit->field_names) {
                for (size_t i = 0; i < lit->field_count; i++) {
                    free(lit->field_names[i]);
                }
                free(lit->field_names);
            }
            ast_node_free(lit->field_values);
            break;
        }
        case AST_KEYED_ELEMENT: {
            KeyedElementNode* ke = (KeyedElementNode*)node;
            ast_node_free(ke->key);
            ast_node_free(ke->value);
            break;
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* unary = (UnaryExprNode*)node;
            ast_node_free(unary->operand);
            ast_node_free(unary->constant);
            break;
        }
        case AST_POSTFIX_EXPR: {
            PostfixExprNode* postfix = (PostfixExprNode*)node;
            ast_node_free(postfix->operand);
            break;
        }
        case AST_BLOCK_STMT: {
            BlockStmtNode* block = (BlockStmtNode*)node;
            ast_node_free(block->statements);
            break;
        }
        case AST_IF_LET_STMT: {
            IfLetStmtNode* if_let = (IfLetStmtNode*)node;
            free(if_let->var_name);
            ast_node_free(if_let->nullable_expr);
            ast_node_free(if_let->then_stmt);
            ast_node_free(if_let->else_stmt);
            break;
        }
        case AST_ERROR_UNION_TYPE: {
            ErrorUnionTypeNode* error_union = (ErrorUnionTypeNode*)node;
            ast_node_free(error_union->value_type);
            ast_node_free(error_union->error_type);
            break;
        }
        case AST_NULLABLE_TYPE: {
            NullableTypeNode* nullable = (NullableTypeNode*)node;
            ast_node_free(nullable->base_type);
            break;
        }
        case AST_TRY_EXPR: {
            TryExprNode* try_expr = (TryExprNode*)node;
            ast_node_free(try_expr->expr);
            break;
        }
        case AST_CATCH_EXPR: {
            CatchExprNode* catch_expr = (CatchExprNode*)node;
            ast_node_free(catch_expr->expr);
            free(catch_expr->error_var);
            ast_node_free(catch_expr->catch_body);
            break;
        }
        case AST_COMPTIME_BLOCK: {
            ComptimeBlockNode* comptime_block = (ComptimeBlockNode*)node;
            ast_node_free(comptime_block->body);
            break;
        }
        case AST_CHAN_TYPE: {
            ChanTypeNode* chan = (ChanTypeNode*)node;
            ast_node_free(chan->element_type);
            free(chan->endpoint);
            break;
        }
        case AST_REFERENCE_TYPE: {
            ReferenceTypeNode* ref = (ReferenceTypeNode*)node;
            ast_node_free(ref->element_type);
            break;
        }
        case AST_UNSAFE_STMT: {
            UnsafeStmtNode* unsafe_stmt = (UnsafeStmtNode*)node;
            ast_node_free(unsafe_stmt->body);
            break;
        }
        // Found by the parser fuzzer, 2026-08-08. Without this case the node
        // reached `default:`, which frees the ExprStmtNode itself but not the
        // expression it wraps -- 188 bytes for every assignment statement,
        // linear in the count. `_ = x` alone leaked, and the compiler never
        // noticed because it is a batch process that exits without freeing.
        //
        // Sole owner, checked before writing this: the three construction sites
        // (parser.y:1220, parser_actions.c:337 and :701) each build or receive
        // `expr` and store it nowhere else, and the only readers --
        // ast_block_trailing_expr's two callers in error_union_codegen.c and
        // expression_checker.c -- borrow the pointer to generate or type-check
        // it, and never free or re-parent it.
        case AST_EXPR_STMT: {
            ExprStmtNode* expr_stmt = (ExprStmtNode*)node;
            ast_node_free(expr_stmt->expr);
            break;
        }
        case AST_ARENA_BLOCK: {
            ArenaBlockNode* arena_blk = (ArenaBlockNode*)node;
            ast_node_free(arena_blk->body);
            break;
        }
        case AST_LABEL_STMT: {
            LabelStmtNode* label = (LabelStmtNode*)node;
            free(label->name);
            ast_node_free(label->stmt);
            break;
        }
        case AST_BREAK_LABEL_STMT: {
            BreakLabelStmtNode* brk = (BreakLabelStmtNode*)node;
            free(brk->label);
            break;
        }
        case AST_CONTINUE_LABEL_STMT: {
            ContinueLabelStmtNode* cont = (ContinueLabelStmtNode*)node;
            free(cont->label);
            break;
        }
        case AST_GOTO_STMT: {
            GotoStmtNode* got = (GotoStmtNode*)node;
            free(got->label);
            break;
        }
        case AST_SELECT_CASE: {
            // gofmt-syntax-b Task 4: only the NEW bind_name string is freed
            // here — comm/body are pre-existing fields that this switch has
            // never recursed into (AST_SELECT_STMT/AST_SELECT_CASE both fall
            // to `default:` below and leak their subtrees; a pre-existing
            // gap, not introduced or fixed by this task, left alone to avoid
            // scope creep).
            SelectCaseNode* sel_case = (SelectCaseNode*)node;
            free(sel_case->bind_name);
            break;
        }
        case AST_ASM_STMT: {
            AsmStmtNode* asm_stmt = (AsmStmtNode*)node;
            free(asm_stmt->assembly_code);
            ast_node_free(asm_stmt->outputs);
            ast_node_free(asm_stmt->inputs);
            for (size_t i = 0; i < asm_stmt->clobber_count; i++) {
                free(asm_stmt->clobbers[i]);
            }
            free(asm_stmt->clobbers);
            break;
        }
        case AST_UNSAFE_PTR_TYPE: {
            UnsafePtrTypeNode* unsafe_ptr = (UnsafePtrTypeNode*)node;
            ast_node_free(unsafe_ptr->element_type);
            break;
        }
        case AST_PTR_ARITHMETIC: {
            PtrArithmeticNode* ptr_arith = (PtrArithmeticNode*)node;
            ast_node_free(ptr_arith->pointer);
            ast_node_free(ptr_arith->offset);
            break;
        }
        case AST_PTR_DEREF: {
            PtrDerefNode* ptr_deref = (PtrDerefNode*)node;
            ast_node_free(ptr_deref->pointer);
            break;
        }
        case AST_ADDR_OF: {
            AddrOfNode* addr_of = (AddrOfNode*)node;
            ast_node_free(addr_of->operand);
            break;
        }
        case AST_PORT_IO: {
            PortIONode* port_io = (PortIONode*)node;
            ast_node_free(port_io->port);
            ast_node_free(port_io->value);
            break;
        }
        case AST_MMIO_ACCESS: {
            MMIOAccessNode* mmio = (MMIOAccessNode*)node;
            ast_node_free(mmio->address);
            ast_node_free(mmio->value);
            break;
        }
        case AST_EXTERN_DECL: {
            ExternDeclNode* extern_decl = (ExternDeclNode*)node;
            free(extern_decl->name);
            free(extern_decl->abi);
            free(extern_decl->library);
            ast_node_free(extern_decl->params);
            ast_node_free(extern_decl->return_type);
            break;
        }
        case AST_ATTRIBUTE: {
            AttributeNode* attr = (AttributeNode*)node;
            free(attr->name);
            ast_node_free(attr->args);
            break;
        }
        case AST_VOLATILE_EXPR: {
            VolatileExprNode* volatile_expr = (VolatileExprNode*)node;
            ast_node_free(volatile_expr->expr);
            break;
        }
        case AST_PARALLEL_FOR: {
            ParallelForNode* parallel_for = (ParallelForNode*)node;
            ast_node_free(parallel_for->init);
            ast_node_free(parallel_for->condition);
            ast_node_free(parallel_for->increment);
            ast_node_free(parallel_for->body);
            free(parallel_for->schedule_type);
            break;
        }
        case AST_PARALLEL_REDUCE: {
            ParallelReduceNode* parallel_reduce = (ParallelReduceNode*)node;
            ast_node_free(parallel_reduce->array);
            ast_node_free(parallel_reduce->init_value);
            ast_node_free(parallel_reduce->reduction_func);
            free(parallel_reduce->operation);
            break;
        }
        case AST_BARRIER_CALL: {
            BarrierCallNode* barrier_call = (BarrierCallNode*)node;
            free(barrier_call->barrier_name);
            break;
        }
        case AST_ATOMIC_EXPR: {
            AtomicExprNode* atomic_expr = (AtomicExprNode*)node;
            ast_node_free(atomic_expr->expr);
            ast_node_free(atomic_expr->operand);
            free(atomic_expr->operation);
            break;
        }
        case AST_THREAD_LOCAL_DECL: {
            ThreadLocalDeclNode* thread_local_node = (ThreadLocalDeclNode*)node;
            free(thread_local_node->name);
            ast_node_free(thread_local_node->type);
            ast_node_free(thread_local_node->init_value);
            break;
        }
        case AST_MATCH_EXPR: {
            MatchExprNode* match_expr = (MatchExprNode*)node;
            ast_node_free(match_expr->expr);
            ast_node_free(match_expr->cases);
            break;
        }
        case AST_MATCH_CASE: {
            MatchCaseNode* match_case = (MatchCaseNode*)node;
            ast_node_free(match_case->pattern);
            ast_node_free(match_case->guard);
            ast_node_free(match_case->body);
            break;
        }
        case AST_PATTERN: {
            PatternNode* pattern = (PatternNode*)node;
            switch (pattern->pattern_type) {
                case PATTERN_LITERAL:
                    ast_node_free(pattern->data.literal.literal);
                    break;
                case PATTERN_IDENTIFIER:
                    free(pattern->data.identifier.name);
                    ast_node_free(pattern->data.identifier.type);
                    break;
                case PATTERN_DESTRUCTURE:
                    free(pattern->data.destructure.type_name);
                    ast_node_free(pattern->data.destructure.fields);
                    break;
                case PATTERN_OR:
                    ast_node_free(pattern->data.or_pattern.patterns);
                    break;
                default:
                    break;
            }
            break;
        }
        case AST_GUARD_CONDITION: {
            GuardConditionNode* guard = (GuardConditionNode*)node;
            ast_node_free(guard->condition);
            break;
        }
        case AST_KERNEL_DECL: {
            KernelDeclNode* kernel = (KernelDeclNode*)node;
            free(kernel->name);
            ast_node_free(kernel->params);
            ast_node_free(kernel->return_type);
            ast_node_free(kernel->body);
            break;
        }
        case AST_KERNEL_LAUNCH: {
            KernelLaunchNode* launch = (KernelLaunchNode*)node;
            ast_node_free(launch->kernel_func);
            ast_node_free(launch->grid_dim);
            ast_node_free(launch->block_dim);
            ast_node_free(launch->args);
            ast_node_free(launch->shared_mem_size);
            ast_node_free(launch->stream);
            break;
        }
        case AST_GPU_MEMORY_ALLOC: {
            GPUMemoryAllocNode* alloc = (GPUMemoryAllocNode*)node;
            ast_node_free(alloc->size);
            ast_node_free(alloc->element_type);
            break;
        }
        case AST_GPU_MEMORY_COPY: {
            GPUMemoryCopyNode* copy = (GPUMemoryCopyNode*)node;
            ast_node_free(copy->dest);
            ast_node_free(copy->src);
            ast_node_free(copy->size);
            ast_node_free(copy->stream);
            break;
        }
        case AST_GPU_SYNC: {
            GPUSyncNode* sync = (GPUSyncNode*)node;
            ast_node_free(sync->stream);
            ast_node_free(sync->event);
            break;
        }
        case AST_GPU_INTRINSIC: {
            GPUIntrinsicNode* intrinsic = (GPUIntrinsicNode*)node;
            free(intrinsic->intrinsic_name);
            ast_node_free(intrinsic->args);
            break;
        }
        case AST_WASM_EXPORT: {
            WasmExportNode* wasm_export = (WasmExportNode*)node;
            free(wasm_export->export_name);
            free(wasm_export->export_type);
            ast_node_free(wasm_export->item);
            break;
        }
        case AST_WASM_IMPORT: {
            WasmImportNode* wasm_import = (WasmImportNode*)node;
            free(wasm_import->module_name);
            free(wasm_import->import_name);
            free(wasm_import->local_name);
            free(wasm_import->import_type);
            ast_node_free(wasm_import->signature);
            break;
        }
        case AST_WASM_MEMORY: {
            WasmMemoryNode* wasm_memory = (WasmMemoryNode*)node;
            ast_node_free(wasm_memory->min_pages);
            ast_node_free(wasm_memory->max_pages);
            free(wasm_memory->export_name);
            break;
        }
        case AST_WASM_TABLE: {
            WasmTableNode* wasm_table = (WasmTableNode*)node;
            ast_node_free(wasm_table->min_size);
            ast_node_free(wasm_table->max_size);
            free(wasm_table->export_name);
            break;
        }
        case AST_WASM_GLOBAL: {
            WasmGlobalNode* wasm_global = (WasmGlobalNode*)node;
            free(wasm_global->name);
            free(wasm_global->export_name);
            ast_node_free(wasm_global->init_value);
            break;
        }
        case AST_WASM_TYPE: {
            WasmTypeNode* wasm_type = (WasmTypeNode*)node;
            free(wasm_type->name);
            ast_node_free(wasm_type->params);
            ast_node_free(wasm_type->results);
            break;
        }
        case AST_WASM_START: {
            WasmStartNode* wasm_start = (WasmStartNode*)node;
            ast_node_free(wasm_start->function);
            break;
        }
        case AST_WASM_ELEM: {
            WasmElemNode* wasm_elem = (WasmElemNode*)node;
            ast_node_free(wasm_elem->table_index);
            ast_node_free(wasm_elem->offset);
            ast_node_free(wasm_elem->elements);
            break;
        }
        case AST_WASM_DATA: {
            WasmDataNode* wasm_data = (WasmDataNode*)node;
            ast_node_free(wasm_data->memory_index);
            ast_node_free(wasm_data->offset);
            ast_node_free(wasm_data->data);
            break;
        }
        case AST_JS_INTEROP: {
            JSInteropNode* js_interop = (JSInteropNode*)node;
            free(js_interop->object_name);
            free(js_interop->property_name);
            ast_node_free(js_interop->args);
            break;
        }
        case AST_DOM_ACCESS: {
            DOMAccessNode* dom_access = (DOMAccessNode*)node;
            free(dom_access->api_name);
            free(dom_access->method_name);
            ast_node_free(dom_access->args);
            break;
        }
        case AST_CALL_EXPR: {
            // Function generics Task 6: type_args is a freshly calloc'd array
            // uniquely owned by this node (unlike ->function/->args, which
            // this switch has never had a case for — those AST subtrees are
            // simply not walked here). Its ELEMENTS are Type* pointers owned
            // by the type checker/interning system, same ownership model as
            // node->node_type just below (never freed via ast_node_free) —
            // only the array itself is freed here, not the Types it points to.
            CallExprNode* call = (CallExprNode*)node;
            free(call->type_args);
            // Comptime value params Task 3: comptime_value_args is a plain
            // int64_t buffer wholly owned by this node (unlike type_args'
            // ELEMENTS, which alias the type checker's Type objects) — free
            // it outright, no ownership caveat needed.
            free(call->comptime_value_args);
            ast_node_free(call->constant);
            break;
        }
        case AST_SWITCH_STMT: {
            SwitchStmtNode* sw = (SwitchStmtNode*)node;
            ast_node_free(sw->tag);
            ast_node_free(sw->cases);
            break;
        }
        case AST_CASE_CLAUSE: {
            CaseClauseNode* clause = (CaseClauseNode*)node;
            ast_node_free(clause->exprs);
            ast_node_free(clause->body);
            break;
        }
        // P4.2/B1: previously missing entirely (a pre-existing leak of
        // ->name); added alongside the new ->package field so both strdup'd
        // strings are freed together.
        case AST_BASIC_TYPE: {
            BasicTypeNode* basic = (BasicTypeNode*)node;
            free(basic->name);
            free(basic->package);
            break;
        }
        // Add more cases as needed
        default:
            break;
    }
    
    free(node);
}

ASTNode** ast_constant_slot(ASTNode* node) {
    if (!node) { return NULL; }
    switch (node->type) {
        case AST_IDENTIFIER:    return &((IdentifierNode*)node)->constant;
        case AST_SELECTOR_EXPR: return &((SelectorExprNode*)node)->constant;
        case AST_UNARY_EXPR:    return &((UnaryExprNode*)node)->constant;
        case AST_BINARY_EXPR:   return &((BinaryExprNode*)node)->constant;
        case AST_CALL_EXPR:     return &((CallExprNode*)node)->constant;
        default:                return NULL;
    }
}

void ast_node_free(ASTNode* node) {
    while (node != NULL) {
        ASTNode* next = node->next;
        ast_node_free_one(node);
        node = next;
    }
}

// Deep-clone a *type* AST node (the type-expression node kinds only).
//
// Used by the parser to expand a grouped named result list `(x, y int)` into
// one VarDecl per name: each name needs its OWN copy of the shared type node so
// AST teardown (ast_node_free walks each VarDecl's ->type) frees it exactly
// once. Sharing a single type pointer across VarDecls would double-free.
//
// Covers the type kinds reachable as a grouped-result element type; returns
// NULL for kinds the grouped-name path does not need to duplicate (array — its
// length is an expression; struct/enum/func types), letting the caller fall
// back to the prior behavior for those rare shapes rather than mis-cloning.
ASTNode* ast_type_clone(const ASTNode* node) {
    if (!node) return NULL;
    switch (node->type) {
        case AST_BASIC_TYPE: {
            const BasicTypeNode* s = (const BasicTypeNode*)node;
            BasicTypeNode* c = (BasicTypeNode*)xcalloc(1, sizeof(BasicTypeNode));
            c->base.type = AST_BASIC_TYPE; c->base.pos = node->pos;
            c->name = s->name ? xstrdup(s->name) : NULL;
            // P4.2/B1: clone the package qualifier too, so a cloned qualified
            // type name (e.g. a grouped named result `(x, y shapes.Point)`,
            // via reinterpret_grouped_names) keeps its `pkg.Type` identity
            // instead of silently degrading to an unqualified lookup.
            c->package = s->package ? xstrdup(s->package) : NULL;
            c->package_path = s->package_path;
            return (ASTNode*)c;
        }
        case AST_SLICE_TYPE: {
            const SliceTypeNode* s = (const SliceTypeNode*)node;
            SliceTypeNode* c = (SliceTypeNode*)xcalloc(1, sizeof(SliceTypeNode));
            c->base.type = AST_SLICE_TYPE; c->base.pos = node->pos;
            c->element_type = ast_type_clone(s->element_type);
            return (ASTNode*)c;
        }
        case AST_MAP_TYPE: {
            const MapTypeNode* s = (const MapTypeNode*)node;
            MapTypeNode* c = (MapTypeNode*)xcalloc(1, sizeof(MapTypeNode));
            c->base.type = AST_MAP_TYPE; c->base.pos = node->pos;
            c->key_type = ast_type_clone(s->key_type);
            c->value_type = ast_type_clone(s->value_type);
            return (ASTNode*)c;
        }
        case AST_CHAN_TYPE: {
            const ChanTypeNode* s = (const ChanTypeNode*)node;
            ChanTypeNode* c = (ChanTypeNode*)xcalloc(1, sizeof(ChanTypeNode));
            c->base.type = AST_CHAN_TYPE; c->base.pos = node->pos;
            c->element_type = ast_type_clone(s->element_type);
            c->pattern = s->pattern;
            c->endpoint = s->endpoint ? xstrdup(s->endpoint) : NULL;
            c->direction = s->direction;
            return (ASTNode*)c;
        }
        case AST_POINTER_TYPE: {
            const PointerTypeNode* s = (const PointerTypeNode*)node;
            PointerTypeNode* c = (PointerTypeNode*)xcalloc(1, sizeof(PointerTypeNode));
            c->base.type = AST_POINTER_TYPE; c->base.pos = node->pos;
            c->element_type = ast_type_clone(s->element_type);
            return (ASTNode*)c;
        }
        case AST_REFERENCE_TYPE: {
            const ReferenceTypeNode* s = (const ReferenceTypeNode*)node;
            ReferenceTypeNode* c = (ReferenceTypeNode*)xcalloc(1, sizeof(ReferenceTypeNode));
            c->base.type = AST_REFERENCE_TYPE; c->base.pos = node->pos;
            c->element_type = ast_type_clone(s->element_type);
            c->is_mutable = s->is_mutable;
            return (ASTNode*)c;
        }
        case AST_UNSAFE_PTR_TYPE: {
            const UnsafePtrTypeNode* s = (const UnsafePtrTypeNode*)node;
            UnsafePtrTypeNode* c = (UnsafePtrTypeNode*)xcalloc(1, sizeof(UnsafePtrTypeNode));
            c->base.type = AST_UNSAFE_PTR_TYPE; c->base.pos = node->pos;
            c->element_type = ast_type_clone(s->element_type);
            return (ASTNode*)c;
        }
        case AST_NULLABLE_TYPE: {
            const NullableTypeNode* s = (const NullableTypeNode*)node;
            NullableTypeNode* c = (NullableTypeNode*)xcalloc(1, sizeof(NullableTypeNode));
            c->base.type = AST_NULLABLE_TYPE; c->base.pos = node->pos;
            c->base_type = ast_type_clone(s->base_type);
            return (ASTNode*)c;
        }
        case AST_ERROR_UNION_TYPE: {
            const ErrorUnionTypeNode* s = (const ErrorUnionTypeNode*)node;
            ErrorUnionTypeNode* c = (ErrorUnionTypeNode*)xcalloc(1, sizeof(ErrorUnionTypeNode));
            c->base.type = AST_ERROR_UNION_TYPE; c->base.pos = node->pos;
            c->value_type = ast_type_clone(s->value_type);
            c->error_type = ast_type_clone(s->error_type);
            return (ASTNode*)c;
        }
        default:
            return NULL;
    }
}

// Specific node constructors
void ast_add_child(ASTNode* parent, ASTNode* child) {
    if (!parent || !child) {
        return;
    }
    
    // Determine the tail of the child chain.
    ASTNode* child_tail = (child->tail != NULL) ? child->tail : child;
    while (child_tail->next != NULL) {
        child_tail = child_tail->next;
    }

    if (!parent->next) {
        parent->next = child;
        parent->tail = child_tail;
    } else {
        ASTNode* current = (parent->tail != NULL) ? parent->tail : parent->next;
        while (current->next != NULL) {
            current = current->next;
        }
        current->next = child;
        parent->tail = child_tail;
    }
    // The next append starts its walk at the tail, so the tail must be last.
    GOO_ASSERT(parent->tail->next == NULL);
}

const char* ast_node_type_string(ASTNodeType type) {
    if (type >= 0 && type < AST_NODE_COUNT) {
        return ast_node_type_strings[type];
    }
    return "Unknown";
}

ASTNode* ast_block_trailing_expr(const ASTNode* block) {
    if (!block || block->type != AST_BLOCK_STMT) return NULL;

    const BlockStmtNode* b = (const BlockStmtNode*)block;
    ASTNode* last = NULL;
    for (ASTNode* s = b->statements; s; s = s->next) {
        last = s;
    }
    if (last && last->type == AST_EXPR_STMT) {
        return ((ExprStmtNode*)last)->expr;
    }
    return NULL;
}

// --- Constant-expression rendering (ast_expr_to_source) -------------------
//
// Diagnostics about a CONSTANT EXPRESSION should name the expression, not
// only the value it folded to: "constant 200 overflows int8" contains no
// text the reader can find in their source. Go names both, and does it by
// running its printer over the AST rather than by slicing the source buffer
// — which is what this mirrors, and why no byte spans are needed.

// Append `s`, growing the buffer. Returns 0 on allocation failure, leaving
// *buf owned by (and freeable from) the caller.
static int src_append(char** buf, size_t* len, size_t* cap, const char* s) {
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 32;
        while (nc < *len + n + 1) nc *= 2;
        char* grown = realloc(*buf, nc);
        if (!grown) return 0;
        *buf = grown;
        *cap = nc;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 1;
}

// Operator spellings. Deliberately covers exactly the operators
// goo_fold_const_int (const_fold.c) can fold, since constant-fold
// diagnostics are the only caller — anything else returns NULL and makes the
// whole render fail, so the caller falls back to a value-only message rather
// than printing something wrong.
static const char* expr_op_text(TokenType op) {
    switch (op) {
        case TOKEN_PLUS:     return "+";
        case TOKEN_MINUS:    return "-";
        case TOKEN_MULTIPLY: return "*";
        case TOKEN_DIVIDE:   return "/";
        case TOKEN_MODULO:   return "%";
        case TOKEN_LSHIFT:   return "<<";
        case TOKEN_RSHIFT:   return ">>";
        case TOKEN_BIT_AND:  return "&";
        case TOKEN_BIT_OR:   return "|";
        case TOKEN_BIT_XOR:  return "^";
        case TOKEN_AND_NOT:  return "&^";
        case TOKEN_BIT_NOT:  return "~";
        default:             return NULL;
    }
}

// `depth` bounds recursion on a pathologically nested expression; the fold
// itself is already bounded by the same shapes, so this is belt-and-braces.
static int expr_render(const ASTNode* n, char** buf, size_t* len, size_t* cap,
                       int depth) {
    if (!n || depth > 32) return 0;
    switch (n->type) {
        case AST_LITERAL: {
            const LiteralNode* lit = (const LiteralNode*)n;
            return lit->value && src_append(buf, len, cap, lit->value);
        }
        case AST_IDENTIFIER: {
            const IdentifierNode* id = (const IdentifierNode*)n;
            return id->name && src_append(buf, len, cap, id->name);
        }
        case AST_UNARY_EXPR: {
            const UnaryExprNode* u = (const UnaryExprNode*)n;
            const char* op = expr_op_text(u->operator);
            if (!op) return 0;
            const bool paren = u->operand && u->operand->type == AST_BINARY_EXPR;
            return src_append(buf, len, cap, op) && (!paren || src_append(buf, len, cap, "(")) &&
                   expr_render(u->operand, buf, len, cap, depth + 1) && (!paren || src_append(buf, len, cap, ")"));
        }
        case AST_BINARY_EXPR: {
            const BinaryExprNode* b = (const BinaryExprNode*)n;
            const char* op = expr_op_text(b->operator);
            if (!op) return 0;
            // Parenthesise a nested binary operand instead of modelling
            // precedence. gofmt would print `2*3 + 4`; this prints
            // `(2 * 3) + 4`. Slightly more verbose, but unambiguous without
            // a precedence table, which matters more in an error message
            // than matching gofmt's spacing exactly.
            int paren_l = b->left  && b->left->type  == AST_BINARY_EXPR;
            int paren_r = b->right && b->right->type == AST_BINARY_EXPR;
            if (paren_l && !src_append(buf, len, cap, "(")) return 0;
            if (!expr_render(b->left, buf, len, cap, depth + 1)) return 0;
            if (paren_l && !src_append(buf, len, cap, ")")) return 0;
            if (!src_append(buf, len, cap, " ") ||
                !src_append(buf, len, cap, op)  ||
                !src_append(buf, len, cap, " ")) return 0;
            if (paren_r && !src_append(buf, len, cap, "(")) return 0;
            if (!expr_render(b->right, buf, len, cap, depth + 1)) return 0;
            if (paren_r && !src_append(buf, len, cap, ")")) return 0;
            return 1;
        }
        default:
            return 0;
    }
}

char* ast_expr_to_source(const ASTNode* node) {
    char* buf = NULL;
    size_t len = 0, cap = 0;
    if (!expr_render(node, &buf, &len, &cap, 0)) {
        free(buf);
        return NULL;
    }
    return buf;
}

void ast_print(const ASTNode* node, int indent) {
    if (!node) return;

    // Print indentation
    for (int i = 0; i < indent; i++) {
        printf("  ");
    }
    
    printf("%s", ast_node_type_string(node->type));
    
    // Print type-specific information
    switch (node->type) {
        case AST_IDENTIFIER: {
            const IdentifierNode* ident = (const IdentifierNode*)node;
            printf(" (%s)", ident->name ? ident->name : "NULL");
            break;
        }
        case AST_LITERAL: {
            const LiteralNode* lit = (const LiteralNode*)node;
            printf(" (%s: %s)", token_type_string(lit->literal_type), 
                   lit->value ? lit->value : "NULL");
            break;
        }
        case AST_BINARY_EXPR: {
            const BinaryExprNode* binary = (const BinaryExprNode*)node;
            printf(" (%s)", token_type_string(binary->operator));
            break;
        }
        case AST_UNARY_EXPR: {
            const UnaryExprNode* unary = (const UnaryExprNode*)node;
            printf(" (%s)", token_type_string(unary->operator));
            break;
        }
        default:
            break;
    }
    
    printf(" [%d:%d]\n", node->pos.line, node->pos.column);
    
    // Print children (this is a simplified version)
    switch (node->type) {
        case AST_BINARY_EXPR: {
            const BinaryExprNode* binary = (const BinaryExprNode*)node;
            ast_print(binary->left, indent + 1);
            ast_print(binary->right, indent + 1);
            break;
        }
        case AST_UNARY_EXPR: {
            const UnaryExprNode* unary = (const UnaryExprNode*)node;
            ast_print(unary->operand, indent + 1);
            break;
        }
        case AST_BLOCK_STMT: {
            const BlockStmtNode* block = (const BlockStmtNode*)node;
            ast_print(block->statements, indent + 1);
            break;
        }
        default:
            break;
    }
    
    // Print next node in list
    if (node->next) {
        ast_print(node->next, indent);
    }
}

// ast_node_copy was deleted: it allocated only sizeof(ASTNode) and then wrote
// derived-struct fields (e.g. BinaryExprNode::left/right) past that
// allocation — a latent heap overflow for any node kind with fields beyond
// the base. Its sole caller (src/advanced_macro_system.c, dead code — see
// that file's substitute_template_ast) has been neutralized. Real deep-copy
// needs to go through typed constructors instead (see ast_type_clone below
// and clone_const_value in parser_actions.c), which allocate the correct
// derived-struct size per node kind.

FuncCursor func_cursor(ASTNode* const* files, size_t file_count) {
    return (FuncCursor){ .files = files, .file_count = files ? file_count : 0U, .decl = NULL };
}

FuncDeclNode* func_cursor_next(FuncCursor* at) {
    while (at->decl || at->file_count > 0U) {
        if (!at->decl) {
            const ASTNode* file = at->files[0];
            at->files++;
            at->file_count--;
            at->decl = (file && file->type == AST_PROGRAM) ? ((const ProgramNode*)file)->decls : NULL;
            continue;
        }
        ASTNode* decl = at->decl;
        at->decl = decl->next;
        if (decl->type == AST_FUNC_DECL && ((FuncDeclNode*)decl)->name) { return (FuncDeclNode*)decl; }
    }
    return NULL;
}
