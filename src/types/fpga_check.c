// Checks that a function keeps to the FPGA synthesis subset.
#include "src/types/fpga_check.h"
#include <string.h>

// ===========================================================================
// Phase 8 M1 — FPGA Synthesis Subset Checker (`fpga_check_program`)
// ===========================================================================
// Verifies that functions prefixed with `fpga_` (or all functions when the
// compiler is invoked with `--check-fpga`) obey the deterministic RTL/HLS
// hardware-synthesis subset:
//   1. Zero heap allocations (`new`, `make`, `append`, slice/map/closure literals).
//   2. Fixed-width value types only (no slices, maps, channels, or interfaces).
//   3. No runtime scheduler or unwinding constructs (`go`, `defer`, `select`, `panic`).
//   4. Statically bounded `for` loops (unbounded `for {}` loops are rejected).

static int type_is_fpga_forbidden(Type* t) {
    if (!t) return 0;
    switch (t->kind) {
        case TYPE_SLICE:
        case TYPE_MAP:
        case TYPE_CHANNEL:
        case TYPE_INTERFACE:
        case TYPE_FUNCTION:
            return 1;
        case TYPE_ARRAY:
            return type_is_fpga_forbidden(t->data.array.element_type);
        case TYPE_STRUCT:
            for (size_t i = 0; i < t->data.struct_type.field_count; i++) {
                if (type_is_fpga_forbidden(t->data.struct_type.fields[i].type)) {
                    return 1;
                }
            }
            return 0;
        default:
            return 0;
    }
}

static void fpga_walk_stmt(TypeChecker* checker, const char* fn_name, ASTNode* stmt);

static void fpga_walk_expr(TypeChecker* checker, const char* fn_name, ASTNode* expr) {
    if (!expr) return;
    switch (expr->type) {
        case AST_SLICE_EXPR:
        case AST_PAREN_EXPR:
        case AST_FUNC_LIT:
            type_error(checker, expr->pos,
                "FPGA synthesis subset forbids heap-allocated literal in '%s'; use fixed-size arrays or value structs",
                fn_name);
            return;
        case AST_CALL_EXPR: {
            CallExprNode* c = (CallExprNode*)expr;
            if (c->function && c->function->type == AST_IDENTIFIER) {
                const char* callee = ((IdentifierNode*)c->function)->name;
                if (callee && (strcmp(callee, "new") == 0 ||
                               strcmp(callee, "make") == 0 ||
                               strcmp(callee, "append") == 0 ||
                               strcmp(callee, "delete") == 0 ||
                               strcmp(callee, "panic") == 0)) {
                    type_error(checker, expr->pos,
                        "FPGA synthesis subset forbids heap allocation or dynamic builtin '%s' in '%s'",
                        callee, fn_name);
                }
            }
            for (ASTNode* a = c->args; a; a = a->next) {
                fpga_walk_expr(checker, fn_name, a);
            }
            return;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            fpga_walk_expr(checker, fn_name, b->left);
            fpga_walk_expr(checker, fn_name, b->right);
            return;
        }
        case AST_UNARY_EXPR:
            fpga_walk_expr(checker, fn_name, ((UnaryExprNode*)expr)->operand);
            return;
        case AST_POSTFIX_EXPR:
            fpga_walk_expr(checker, fn_name, ((PostfixExprNode*)expr)->operand);
            return;
        case AST_SLICE_INDEX_EXPR: {
            SliceIndexExprNode* slice = (SliceIndexExprNode*)expr;
            if (type_is_fpga_forbidden(expr->node_type)) {
                type_error(checker, expr->pos,
                    "FPGA synthesis subset forbids a slice expression in '%s'; use an index",
                    fn_name);
                return;
            }
            fpga_walk_expr(checker, fn_name, slice->expr);
            fpga_walk_expr(checker, fn_name, slice->low);
            fpga_walk_expr(checker, fn_name, slice->high);
            return;
        }
        case AST_INDEX_EXPR: {
            IndexExprNode* idx = (IndexExprNode*)expr;
            fpga_walk_expr(checker, fn_name, idx->expr);
            fpga_walk_expr(checker, fn_name, idx->index);
            return;
        }
        case AST_ARRAY_LITERAL: {
            ArrayLitNode* lit = (ArrayLitNode*)expr;
            for (ASTNode* e = lit->elements; e; e = e->next) {
                fpga_walk_expr(checker, fn_name, e);
            }
            return;
        }
        case AST_STRUCT_LITERAL: {
            StructLiteralNode* sl = (StructLiteralNode*)expr;
            for (ASTNode* f = sl->field_values; f; f = f->next) {
                fpga_walk_expr(checker, fn_name, f);
            }
            return;
        }
        case AST_KEYED_ELEMENT: {
            KeyedElementNode* ke = (KeyedElementNode*)expr;
            fpga_walk_expr(checker, fn_name, ke->key);
            fpga_walk_expr(checker, fn_name, ke->value);
            return;
        }
        default:
            return;
    }
}

static void fpga_walk_stmt(TypeChecker* checker, const char* fn_name, ASTNode* stmt) {
    if (!stmt) return;
    switch (stmt->type) {
        case AST_BLOCK_STMT: {
            BlockStmtNode* b = (BlockStmtNode*)stmt;
            for (ASTNode* s = b->statements; s; s = s->next) {
                fpga_walk_stmt(checker, fn_name, s);
            }
            return;
        }
        case AST_VAR_DECL: {
            VarDeclNode* vd = (VarDeclNode*)stmt;
            Type* t = vd->base.node_type;
            if (!t && vd->type) t = vd->type->node_type;
            if (!t && vd->values) t = vd->values->node_type;
            if (type_is_fpga_forbidden(t)) {
                type_error(checker, stmt->pos,
                    "FPGA synthesis subset forbids dynamic type in '%s'; use fixed-size arrays or value structs",
                    fn_name);
            }
            for (ASTNode* v = vd->values; v; v = v->next) {
                fpga_walk_expr(checker, fn_name, v);
            }
            return;
        }
        case AST_EXPR_STMT:
            fpga_walk_expr(checker, fn_name, ((ExprStmtNode*)stmt)->expr);
            return;
        case AST_RETURN_STMT: {
            ReturnStmtNode* r = (ReturnStmtNode*)stmt;
            for (ASTNode* v = r->values; v; v = v->next) {
                fpga_walk_expr(checker, fn_name, v);
            }
            return;
        }
        case AST_IF_STMT: {
            IfStmtNode* ifs = (IfStmtNode*)stmt;
            fpga_walk_expr(checker, fn_name, ifs->condition);
            fpga_walk_stmt(checker, fn_name, ifs->then_stmt);
            fpga_walk_stmt(checker, fn_name, ifs->else_stmt);
            return;
        }
        case AST_FOR_STMT: {
            ForStmtNode* f = (ForStmtNode*)stmt;
            if (!f->condition && !f->range_expr) {
                type_error(checker, stmt->pos,
                    "FPGA synthesis subset requires statically bounded 'for' loop in '%s' (unbounded 'for' cannot be unrolled for RTL pipeline synthesis)",
                    fn_name);
            }
            if (f->range_expr && f->range_expr->node_type &&
                f->range_expr->node_type->kind != TYPE_ARRAY) {
                type_error(checker, stmt->pos,
                    "FPGA synthesis subset requires fixed-size array in 'for range' loop in '%s'",
                    fn_name);
            }
            fpga_walk_stmt(checker, fn_name, f->init);
            fpga_walk_expr(checker, fn_name, f->condition);
            fpga_walk_expr(checker, fn_name, f->range_expr);
            fpga_walk_stmt(checker, fn_name, f->body);
            fpga_walk_stmt(checker, fn_name, f->post);
            return;
        }
        case AST_GO_STMT:
        case AST_DEFER_STMT:
        case AST_SELECT_STMT:
            type_error(checker, stmt->pos,
                "FPGA synthesis subset forbids runtime scheduler or concurrency construct in '%s'",
                fn_name);
            return;
        default:
            return;
    }
}

int fpga_check_program(TypeChecker* checker, ASTNode* program, int check_all_funcs) {
    GOO_ASSERT(checker != NULL);
    GOO_ASSERT(program != NULL);
    if (!checker || !program || program->type != AST_PROGRAM) return 0;
    int errors_before = checker->error_count;
    ProgramNode* prog = (ProgramNode*)program;

    for (ASTNode* decl = prog->decls; decl; decl = decl->next) {
        if (decl->type != AST_FUNC_DECL) continue;
        FuncDeclNode* func = (FuncDeclNode*)decl;
        if (!func->name) continue;
        int is_fpga_fn = check_all_funcs || (strncmp(func->name, "fpga_", 5) == 0);
        if (!is_fpga_fn) continue;

        Type* ret_type = func->return_type ? type_from_ast(checker, func->return_type) : NULL;
        if (type_is_fpga_forbidden(ret_type)) {
            type_error(checker, func->base.pos,
                "FPGA synthesis subset forbids dynamic return type in '%s'; use fixed-size arrays or value structs",
                func->name);
        }
        for (ASTNode* p = func->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pvd = (VarDeclNode*)p;
            Type* pt = pvd->type ? type_from_ast(checker, pvd->type) : pvd->base.node_type;
            if (type_is_fpga_forbidden(pt)) {
                type_error(checker, p->pos,
                    "FPGA synthesis subset forbids dynamic parameter type in '%s'; use fixed-size arrays or value structs",
                    func->name);
            }
        }
        fpga_walk_stmt(checker, func->name, func->body);
    }

    return checker->error_count == errors_before;
}
