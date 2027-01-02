// Semantic-action helpers for parser.y's grammar rules, extracted from the
// generated parser.tab.c's former epilogue (everything after the second %%
// except yyerror, which now lives in src/parser/parser_errors.c alongside
// the rest of the parser's error-handling machinery). See
// include/parser/parser_actions.h for the rationale and the declarations
// parser.tab.c links against.
//
// This is a pure C-extraction refactor: every function body below is
// unchanged from its prior home in parser.y (only `static` was dropped,
// since these are now called from a different translation unit).

#include "parser/parser_actions.h"

#include "ast.h"
#include "lexer.h"
#include "token.h"

// Bison token macros (PLUS, MINUS, ASSIGN, ...) for bison_token_to_token_type.
#include "parser.tab.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Global AST root, set by the `program` grammar rule.
ASTNode* ast_root = NULL;

// See the header for why func_signature stashes params/result here.
ASTNode* g_func_signature_params = NULL;
ASTNode* g_func_signature_result = NULL;

// Go grouped-name shorthand `(x, y int)` == `(x int, y int)`, applied to a
// parsed parameter or result list. The func_param machinery has no comma-
// shared-type rule, so a leading `x` (no type of its own) parses as an
// ANONYMOUS entry whose `type` is the bare type-name `x`. Reinterpret each such
// entry as a NAME borrowing the type of the next explicitly-typed named entry
// to its right — matching Go's `IdentifierList Type` group. Only runs when the
// list already has a truly-named entry, so a genuinely anonymous list
// `(int, int)` is left untouched. Each borrowed type is DEEP-CLONED so every
// VarDecl owns its own node (AST teardown frees each ->type once). Action-only
// (grammar unchanged), so the parser conflict count is unaffected.
void reinterpret_grouped_names(ASTNode* list) {
    int grp_has_named = 0;
    for (ASTNode* p = list; p; p = p->next) {
        VarDeclNode* vd = (VarDeclNode*)p;
        if (vd->name_count > 0 && vd->names && vd->names[0]) { grp_has_named = 1; break; }
    }
    if (!grp_has_named) return;
    for (ASTNode* p = list; p; p = p->next) {
        VarDeclNode* vd = (VarDeclNode*)p;
        if (vd->name_count > 0) continue;              // already a name
        if (!vd->type || vd->type->type != AST_BASIC_TYPE) continue; // not a bare-name candidate
        ASTNode* shared = NULL;                        // the group's declared type
        for (ASTNode* q = p->next; q; q = q->next) {
            VarDeclNode* qd = (VarDeclNode*)q;
            if (qd->name_count > 0 && qd->type) { shared = qd->type; break; }
        }
        if (!shared) continue;                         // no group type to the right
        ASTNode* cloned = ast_type_clone(shared);
        if (!cloned) continue;                         // unclonable shared type: leave as-is
        BasicTypeNode* bt = (BasicTypeNode*)vd->type;  // misparsed type-name == the intended name
        vd->names = (char**)xmalloc(sizeof(char*));
        vd->names[0] = xstrdup(bt->name);
        vd->name_count = 1;
        ast_node_free(vd->type);                       // drop the misparsed bare type-name
        vd->type = cloned;
    }
}

// Make `func` a method: the receiver is the head of the params, so each pass
// that walks them handles it as an ordinary parameter. Many of those passes
// count a parameter by its name, so `func (T) m(a int)` gets the name that
// `func (_ T) m(a int)` has. Without a name, each later parameter would take the
// position of the one before it (issue #576).
void func_set_receiver(FuncDeclNode* func, ASTNode* receiver, ASTNode* params) {
    VarDeclNode* recv = (VarDeclNode*)receiver;
    if (recv->name_count == 0U) {
        recv->names = (char**)xmalloc(sizeof(char*));
        recv->names[0] = xstrdup("_");
        recv->name_count = 1;
    }
    receiver->next = params;
    receiver->tail = (params && params->tail) ? params->tail : params;
    func->params = receiver;
    func->receiver = receiver;
}

// F4: correct deep-copy of a constant-expression node. Deliberately NOT
// ast_node_copy(): that helper allocates only sizeof(ASTNode) and then writes
// derived-struct fields past the allocation (a latent heap overflow), so it
// cannot be used to clone Literal/Identifier/Binary/Unary nodes. Here we use
// the real constructors, which allocate the correct struct size. Covers the
// const-expr surface F4 supports; anything else (calls, selectors, indexing)
// returns NULL — a bare spec repeating such a value is left without an
// initializer and rejected downstream with the normal clean error.
ASTNode* clone_const_value(const ASTNode* n) {
    if (!n) return NULL;
    switch (n->type) {
        case AST_IDENTIFIER: {
            IdentifierNode* src = (IdentifierNode*)n;
            return (ASTNode*)ast_identifier_new(src->name, n->pos);
        }
        case AST_LITERAL: {
            LiteralNode* src = (LiteralNode*)n;
            // Preserve the exact byte length so a repeated const string spec
            // keeps embedded NULs (ast_literal_new's str_dup would truncate).
            if (src->literal_type == TOKEN_STRING)
                return (ASTNode*)ast_string_literal_new(src->value, src->length, n->pos);
            LiteralNode* copy = ast_literal_new(src->literal_type, src->value, n->pos);
            if (copy) { copy->is_rune = src->is_rune; }
            return (ASTNode*)copy;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* src = (BinaryExprNode*)n;
            ASTNode* l = clone_const_value(src->left);
            ASTNode* r = clone_const_value(src->right);
            return (ASTNode*)ast_binary_expr_new(l, src->operator, r, n->pos);
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* src = (UnaryExprNode*)n;
            ASTNode* operand = clone_const_value(src->operand);
            return (ASTNode*)ast_unary_expr_new(src->operator, operand, n->pos);
        }
        default:
            return NULL;
    }
}

// F4: replace the identifier `iota` with an integer literal equal to `idx`,
// recursively, inside a const spec's value expression. Handles the constant-
// expression surface that iota appears in — a bare `iota`, and `iota` nested
// in binary/unary expressions (e.g. `iota * 2`, `-iota`; and `1 << iota` once
// bitwise operators land — a separate gap). Parenthesised exprs need no case:
// `( e )` reduces to `e` directly (no wrapper node). `iota` buried in a
// call/index/selector is left untouched and will surface as an ordinary
// "undefined variable 'iota'" error — acceptable for v1 (those forms are
// vanishingly rare in real const blocks).
void substitute_iota(ASTNode** slot, long idx) {
    if (!slot || !*slot) return;
    ASTNode* n = *slot;

    if (n->type == AST_IDENTIFIER) {
        IdentifierNode* id = (IdentifierNode*)n;
        if (id->name && strcmp(id->name, "iota") == 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%ld", idx);
            ASTNode* lit = (ASTNode*)ast_literal_new(TOKEN_INT, buf, n->pos);
            lit->next = n->next;   // preserve sibling chain (NULL in expr context)
            lit->tail = n->tail;
            n->next = NULL;        // detach so the free below doesn't recurse
            n->tail = NULL;
            ast_node_free(n);
            *slot = lit;
        }
        return;
    }

    switch (n->type) {
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)n;
            substitute_iota(&b->left, idx);
            substitute_iota(&b->right, idx);
            break;
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* u = (UnaryExprNode*)n;
            substitute_iota(&u->operand, idx);
            break;
        }
        default:
            break;
    }
}

// F4: build one ConstDeclNode for a grouped-const spec. `value` may be NULL
// for a bare spec (filled in later by desugar_const_group). Mirrors the
// single-const construction in the const_decl rule. Arc 6 (m): `type` may
// carry the spec's declared type (`NAME TYPE = expr`; NULL for the untyped
// and bare arms) — it rides the ConstDeclNode into the same
// type_check_const_decl declared-type path (and arc-5 representability
// gate) the single typed form uses. Arc 11 (q): a bare spec inherits the
// previous valued spec's TYPE as well as its value (Go semantics) — see
// clone_const_type / desugar_const_group.
ASTNode* const_spec_new(ASTNode* name_ident, ASTNode* type, ASTNode* value) {
    ConstDeclNode* c = (ConstDeclNode*)xmalloc(sizeof(ConstDeclNode));
    c->base.type = AST_CONST_DECL;
    c->base.pos = get_current_position();
    c->base.node_type = NULL;
    c->base.next = NULL;
    c->base.tail = NULL;

    IdentifierNode* ident = (IdentifierNode*)name_ident;
    c->names = xmalloc(sizeof(char*));
    c->names[0] = xstrdup(ident->name);
    c->name_count = 1;
    c->type = type;
    c->values = value;
    c->is_comptime = 0;
    c->comptime_refusal = NULL;

    ast_node_free(name_ident);
    return (ASTNode*)c;
}

// Arc 11 (q): clone a const spec's declared type for bare-spec
// inheritance. Constants can only be declared with a (possibly
// package-qualified) named basic type — AST_BASIC_TYPE is the single
// shape the `type` grammar position produces for those — so this is the
// whole legal surface. Anything else returns NULL and the bare spec
// simply stays untyped (today's pre-fix behavior); the checker rejects
// exotic const types on the ORIGINATING spec anyway. Deliberately a
// dedicated per-shape cloner like clone_const_value above, NOT a generic
// AST copy (the ast_node_copy under-allocation hazard that kept this
// inheritance out of scope in arc 6).
static ASTNode* clone_const_type(const ASTNode* n) {
    if (!n || n->type != AST_BASIC_TYPE) return NULL;
    const BasicTypeNode* src = (const BasicTypeNode*)n;
    BasicTypeNode* basic = (BasicTypeNode*)xmalloc(sizeof(BasicTypeNode));
    basic->base.type = AST_BASIC_TYPE;
    basic->base.pos = n->pos;
    basic->base.node_type = NULL;
    basic->base.next = NULL;
    basic->base.tail = NULL;
    basic->name = xstrdup(src->name);
    basic->package = src->package ? xstrdup(src->package) : NULL;
    basic->package_path = src->package_path;
    return (ASTNode*)basic;
}

// F4: turn a chain of grouped-const specs into a chain of ordinary single
// const decls. Walks the specs in order, tracking the iota ordinal and the
// pristine (pre-substitution) value template for bare-spec repetition, then
// substitutes iota into each spec's value. A leading bare spec (no prior
// value) keeps values==NULL and is rejected downstream as a const without an
// initializer — the same clean error the single-const path already gives.
// Arc 11 (q): a bare spec repeats the previous valued spec's declared TYPE
// too (Go repeats the entire spec), so `const ( a int8 = 127 + iota; b )`
// desugars b as a TYPED int8 const and the arc-5 representability gate
// rejects 128 instead of accepting an untyped-int64 b. The type template
// is a borrowed pointer into the snapshot spec (types are never mutated
// by desugaring, unlike values, which iota-substitution rewrites in
// place — hence clone-per-bare-spec for both).
ASTNode* desugar_const_group(ASTNode* spec_chain) {
    ASTNode* template = NULL;  // owned pristine (pre-iota) clone of last value
    ASTNode* type_template = NULL;  // borrowed: last valued spec's type node
    long idx = 0;

    for (ASTNode* n = spec_chain; n; n = n->next) {
        ConstDeclNode* c = (ConstDeclNode*)n;

        if (c->values == NULL) {
            // Bare spec: repeat the previous value (and its declared type,
            // if any) with this spec's iota.
            if (template) {
                c->values = clone_const_value(template);
                if (!c->type) c->type = clone_const_type(type_template);
            }
        } else {
            // Fresh value: snapshot it (pre-iota) so following bare specs
            // repeat THIS expression with their own iota, then substitute
            // into the spec's own value in place. The type snapshot rides
            // along — an untyped spec resets it to NULL (Go: bare specs
            // after `p = 10` stay untyped).
            if (template) ast_node_free(template);
            template = clone_const_value(c->values);
            type_template = c->type;
        }

        if (c->values) {
            substitute_iota(&c->values, idx);
        }
        idx++;
    }

    if (template) ast_node_free(template);
    return spec_chain;
}

// P1.2: build one VarDeclNode for a grouped-var spec. Exactly one of `type`
// / `value` may be NULL (never both — var_spec's grammar has no bare
// `identifier`-alone arm) depending on which of the three spec forms
// matched. Mirrors const_spec_new's shape; unlike it, nothing is deferred
// for a later desugar pass to fill in.
ASTNode* var_spec_new(ASTNode* name_ident, ASTNode* type, ASTNode* value) {
    VarDeclNode* var = ast_var_decl_new(get_current_position());

    IdentifierNode* ident = (IdentifierNode*)name_ident;
    var->names = xmalloc(sizeof(char*));
    var->names[0] = xstrdup(ident->name);
    var->name_count = 1;
    var->type = type;
    var->values = value;

    ast_node_free(name_ident);
    return (ASTNode*)var;
}

// P1.2: turn a chain of grouped-var specs into a chain of ordinary single
// var decls. Unlike desugar_const_group, there is no iota ordinal and no
// value-inheritance pass to run here: every var_spec already built a
// complete, self-contained VarDeclNode (var_spec_new, above). Kept as its
// own function — mirroring desugar_const_group's shape/call site in the
// VAR LPAREN var_spec_list RPAREN arm — as the natural extension point if
// grouped var ever needs a group-wide pass (e.g. shared type inference
// across specs); today it is deliberately a pass-through.
ASTNode* desugar_var_group(ASTNode* spec_chain) {
    return spec_chain;
}

static size_t chain_length(const ASTNode* head) {
    size_t n = 0;
    for (const ASTNode* x = head; x != NULL; x = x->next) {
        n++;
    }
    return n;
}

// The `:=` destructure `a, b, c := f()` is a VarDeclNode with N names and one
// value, the shape the checker's comma-ok and multi-result arms read. The
// identifier nodes are consumed: only their names survive.
static ASTNode* short_var_decl_destructure_new(ASTNode* targets, ASTNode* value,
                                               size_t count) {
    // get_current_position(), not the rule's start: the VarDeclNode built
    // here always carried the lookahead position, and the IR differential of
    // the grammar change holds that position fixed.
    GOO_ASSERT(chain_length(targets) == count);
    char** names = xmalloc(sizeof(char*) * count);
    ASTNode* t = targets;
    for (size_t i = 0; i < count; i++) {
        GOO_ASSERT(t != NULL && t->type == AST_IDENTIFIER);
        ASTNode* next = t->next;
        names[i] = xstrdup(((IdentifierNode*)t)->name);
        // ast_node_free walks ->next, so free each node on its own.
        t->next = NULL;
        t->tail = NULL;
        ast_node_free(t);
        t = next;
    }
    VarDeclNode* var = ast_var_decl_new(get_current_position());
    var->names = names;
    var->name_count = count;
    var->values = value;
    var->is_short_decl = 1;
    return (ASTNode*)var;
}

static int all_identifiers(const ASTNode* head) {
    for (const ASTNode* x = head; x != NULL; x = x->next) {
        if (x->type != AST_IDENTIFIER) {
            return 0;
        }
    }
    return 1;
}

// One builder for every multi-name `=` and `:=`. The targets and values are
// `next` chains from expr_list2 and expression_list. The checker owns the
// count rules (assignment mismatch) and the `:=` identifier rule, so every
// shape the grammar accepts gets a node here and a diagnostic there.
ASTNode* assign_list_new(ASTNode* targets, ASTNode* values, int is_short_decl,
                         Position pos) {
    GOO_ASSERT(targets != NULL && values != NULL);
    size_t count = chain_length(targets);
    size_t vcount = chain_length(values);
    GOO_ASSERT(count >= 2U && vcount >= 1U);

    if (is_short_decl && vcount == 1U && all_identifiers(targets)) {
        return short_var_decl_destructure_new(targets, values, count);
    }

    MultiAssignNode* ma = (MultiAssignNode*)xmalloc(sizeof(MultiAssignNode));
    ma->base.type = AST_MULTI_ASSIGN;
    ma->base.pos = pos;
    ma->base.node_type = NULL;
    ma->base.next = NULL;
    ma->base.tail = NULL;
    ma->targets = targets;
    ma->values = values;
    ma->count = count;
    ma->is_short_decl = is_short_decl;
    return (ASTNode*)ma;
}

// `for k, v := range x` from the grammar's expr_list2. Builds the key+value
// ForStmtNode when the left side is exactly two identifiers. Otherwise it
// returns NULL with *why and *where set, and the action refuses the program.
ASTNode* range_short_decl_new(ASTNode* targets, ASTNode* range_expr, ASTNode* body,
                              const char** why, Position* where) {
    GOO_ASSERT(targets != NULL && why != NULL && where != NULL);
    ASTNode* key = targets;
    ASTNode* value = targets->next;
    GOO_ASSERT(value != NULL);
    if (value->next) {
        *why = "range clause permits at most two iteration variables";
        *where = value->next->pos;
        return NULL;
    }
    if (key->type != AST_IDENTIFIER || value->type != AST_IDENTIFIER) {
        *why = "non-name on left side of :=";
        *where = (key->type != AST_IDENTIFIER) ? key->pos : value->pos;
        return NULL;
    }
    // The names first and the node last, with a plain cast on return: both
    // analyser lanes then see the node handed to the caller, not leaked.
    char* key_name = xstrdup(((IdentifierNode*)key)->name);
    char* value_name = xstrdup(((IdentifierNode*)value)->name);
    key->next = NULL;
    key->tail = NULL;
    ast_node_free(key);
    ast_node_free(value);
    ForStmtNode* for_node = (ForStmtNode*)xcalloc(1, sizeof(ForStmtNode));
    for_node->base.type = AST_FOR_STMT;
    // The lookahead position, as the two-identifier arm always stamped it.
    for_node->base.pos = get_current_position();
    for_node->key_name = key_name;
    for_node->value_name = value_name;
    for_node->range_expr = range_expr;
    for_node->body = body;
    return (ASTNode*)for_node;
}

static int is_blank_ident(const ASTNode* n) {
    return n->type == AST_IDENTIFIER && strcmp(((const IdentifierNode*)n)->name, "_") == 0;
}

// A hidden iteration name of a desugared `for … = range`. A '.' cannot appear
// in a Go identifier, so no user name can collide with it. The serial keeps
// nested loops apart in a program dump; shadowing would be correct anyway.
static char* range_hidden_name(const char* prefix, unsigned serial) {
    char buf[32];
    (void)snprintf(buf, sizeof buf, "%s%u", prefix, serial);
    return xstrdup(buf);
}

// Put `stmt` first in the block's statement list.
static void block_prepend(ASTNode* body, ASTNode* stmt) {
    GOO_ASSERT(body != NULL && body->type == AST_BLOCK_STMT && stmt != NULL);
    BlockStmtNode* block = (BlockStmtNode*)body;
    ASTNode* rest = block->statements;
    ASTNode* last = NULL;
    for (ASTNode* x = rest; x != NULL; x = x->next) {
        last = x;
    }
    stmt->next = rest;
    stmt->tail = last;
    block->statements = stmt;
}

// The first body statement of a desugared range: each non-blank target
// gets its hidden name. One pair is an ordinary assignment statement; two
// pairs are a MultiAssignNode, so `for k, v = range m` assigns both after
// reading both. Returns NULL when every target is `_`.
static ASTNode* range_assign_stmt(ASTNode** targets, const char** names, size_t n) {
    GOO_ASSERT(n <= 2U);
    ASTNode* lhs_head = NULL;
    ASTNode* rhs_head = NULL;
    size_t pairs = 0;
    for (size_t i = 0; i < n; i++) {
        if (names[i] == NULL) {
            continue;
        }
        ASTNode* rhs = (ASTNode*)ast_identifier_new(names[i], targets[i]->pos);
        targets[i]->next = NULL;
        targets[i]->tail = NULL;
        if (lhs_head == NULL) {
            lhs_head = targets[i];
            rhs_head = rhs;
        } else {
            ast_add_child(lhs_head, targets[i]);
            ast_add_child(rhs_head, rhs);
        }
        pairs++;
    }
    if (pairs == 0U) {
        return NULL;
    }
    if (pairs == 1U) {
        return compound_assign_stmt(lhs_head, TOKEN_ASSIGN, rhs_head, lhs_head->pos);
    }
    return assign_list_new(lhs_head, rhs_head, 0, lhs_head->pos);
}

ASTNode* range_assign_desugar(ASTNode* targets, ASTNode* range_expr, ASTNode* body,
                              const char** why, Position* where) {
    GOO_ASSERT(targets != NULL && why != NULL && where != NULL);
    size_t n = chain_length(targets);
    if (n > 2U) {
        *why = "range clause permits at most two iteration variables";
        *where = targets->next->next->pos;
        return NULL;
    }
    static unsigned serial = 0;
    unsigned id = serial++;

    ASTNode* tv[2] = { targets, targets->next };
    // The iteration names: hidden for a real target, "_" for a blank key
    // that precedes a value (the slot still has to exist), none otherwise.
    char* key_name = NULL;
    char* value_name = NULL;
    const char* assigned[2] = { NULL, NULL };
    if (!is_blank_ident(tv[0])) {
        key_name = range_hidden_name(".rk", id);
        assigned[0] = key_name;
    } else if (n == 2U) {
        key_name = xstrdup("_");
    } else {
        // `for _ = range x` is `for range x`.
    }
    if (n == 2U && !is_blank_ident(tv[1])) {
        value_name = range_hidden_name(".rv", id);
        assigned[1] = value_name;
    }

    ASTNode* first = range_assign_stmt(tv, assigned, n);
    // A blank target is not kept: free it on its own (ast_node_free walks
    // ->next, and the kept targets are now owned by `first`).
    for (size_t i = 0; i < n; i++) {
        if (assigned[i] == NULL) {
            tv[i]->next = NULL;
            tv[i]->tail = NULL;
            ast_node_free(tv[i]);
        }
    }
    if (first != NULL) {
        block_prepend(body, first);
    }

    ForStmtNode* for_node = (ForStmtNode*)xcalloc(1, sizeof(ForStmtNode));
    for_node->base.type = AST_FOR_STMT;
    for_node->base.pos = get_current_position();
    for_node->key_name = key_name;
    for_node->value_name = value_name;
    for_node->range_expr = range_expr;
    for_node->body = body;
    for_node->key_target = (assigned[0] != NULL) ? tv[0] : NULL;
    return (ASTNode*)for_node;
}

// Build a compound-assignment statement (`x += e`, `x &= e`, ...). The compound
// operator token (TOKEN_PLUS_ASSIGN etc.) is kept on the BinaryExprNode and
// lowered in codegen to load-op-store — this avoids duplicating the LHS AST
// (there is no safe deep-copy: ast_node_copy under-allocates). Wrapped in an
// ExprStmt to match the plain-assignment shape.
ASTNode* compound_assign_stmt(ASTNode* lhs, TokenType op, ASTNode* rhs, Position pos) {
    BinaryExprNode* binary = ast_binary_expr_new(lhs, op, rhs, pos);
    ExprStmtNode* es = (ExprStmtNode*)xmalloc(sizeof(ExprStmtNode));
    es->base.type = AST_EXPR_STMT;
    es->base.pos = pos;
    es->base.node_type = NULL;
    es->base.next = NULL;
    es->base.tail = NULL;
    es->expr = (ASTNode*)binary;
    return (ASTNode*)es;
}

ASTNode* struct_literal_new(char* type_name_owned, ASTNode* inits) {
    StructLiteralNode* lit = (StructLiteralNode*)xcalloc(1, sizeof(StructLiteralNode));
    lit->base.type = AST_STRUCT_LITERAL;
    lit->base.pos = get_current_position();
    lit->type_name = type_name_owned;  /* NULL => elided (type inferred) */
    lit->field_values = inits;
    lit->field_count = 0;
    for (ASTNode* a = inits; a; a = a->next) lit->field_count++;
    /* Recover the field names struct_lit_init stashed on each init's node_type
       slot. NULL entry = positional init. is_keyed = any name present. */
    lit->is_keyed = 0;
    lit->field_names = NULL;
    if (lit->field_count > 0) {
        lit->field_names = (char**)xcalloc(lit->field_count, sizeof(char*));
        size_t i = 0;
        for (ASTNode* a = inits; a; a = a->next, i++) {
            lit->field_names[i] = (char*)a->node_type;
            a->node_type = NULL;
            if (lit->field_names[i]) lit->is_keyed = 1;
        }
        if (!lit->is_keyed) {
            free(lit->field_names);
            lit->field_names = NULL;
        }
    }
    return (ASTNode*)lit;
}

ASTNode* map_literal_new(ASTNode* map_type_node, ASTNode* entries) {
    MapLitNode* lit = (MapLitNode*)xmalloc(sizeof(MapLitNode));
    lit->base.type = AST_PAREN_EXPR;
    lit->base.pos = get_current_position();
    lit->base.node_type = NULL;
    lit->base.next = NULL;
    lit->base.tail = NULL;
    lit->map_type = map_type_node;
    if (entries) {
        lit->keys = entries;
        lit->values = (ASTNode*)((ASTNode*)entries)->node_type;
        ((ASTNode*)entries)->node_type = NULL;
    } else {
        lit->keys = NULL;
        lit->values = NULL;
    }
    return (ASTNode*)lit;
}

// Rule-action hoists (thin-fat-actions pass) ------------------------------
// See include/parser/parser_actions.h for the per-function provenance
// (which parser.y rule arm(s) each one replaces).

ASTNode* func_result_from_params(ASTNode* params_list) {
    ASTNode* list = params_list;
    // Grouped named results: Go's `(x, y int)` shorthand. Shared with the
    // parameter path via reinterpret_grouped_names (see its definition).
    reinterpret_grouped_names(list);
    size_t count = 0; int any_named = 0;
    for (ASTNode* p = list; p; p = p->next) {
        count++;
        VarDeclNode* vd = (VarDeclNode*)p;
        if (vd->name_count > 0 && vd->names && vd->names[0]) any_named = 1;
    }
    if (count == 1 && !any_named) {
        VarDeclNode* only = (VarDeclNode*)list;
        ASTNode* t = only->type;
        only->type = NULL;     // hand the type to the caller before freeing the wrapper
        ast_node_free(list);   // frees the lone wrapper VarDecl, not the type
        return t;
    } else {
        size_t idx = 0;
        for (ASTNode* p = list; p; p = p->next, idx++) {
            VarDeclNode* vd = (VarDeclNode*)p;
            if (vd->name_count == 0 || !vd->names) {
                char buf[16]; snprintf(buf, sizeof(buf), "_%zu", idx);
                vd->names = xmalloc(sizeof(char*));
                vd->names[0] = xstrdup(buf); vd->name_count = 1;
            }
        }
        StructTypeNode* st = (StructTypeNode*)xmalloc(sizeof(StructTypeNode));
        st->base.type = AST_STRUCT_TYPE;
        st->base.pos = get_current_position();
        st->base.node_type = NULL;
        st->base.next = NULL;
        st->base.tail = NULL;
        st->fields = list;
        st->is_result_tuple = 1;   // parser-synthesized result list
        return (ASTNode*)st;
    }
}

ASTNode* const_decl_new(ASTNode* name_ident, ASTNode* type, ASTNode* value, int is_comptime) {
    ConstDeclNode* const_node = (ConstDeclNode*)xmalloc(sizeof(ConstDeclNode));
    const_node->base.type = AST_CONST_DECL;
    const_node->base.pos = get_current_position();
    const_node->base.node_type = NULL;
    const_node->base.next = NULL;
    const_node->base.tail = NULL;

    IdentifierNode* ident = (IdentifierNode*)name_ident;
    const_node->names = xmalloc(sizeof(char*));
    const_node->names[0] = xstrdup(ident->name);
    const_node->name_count = 1;
    const_node->type = type;
    const_node->values = value;
    const_node->is_comptime = is_comptime;
    const_node->comptime_refusal = NULL;

    ast_node_free(name_ident);
    return (ASTNode*)const_node;
}

ASTNode* call_expr_new(ASTNode* function, ASTNode* args, int has_spread) {
    CallExprNode* call = (CallExprNode*)xmalloc(sizeof(CallExprNode));
    call->base.type = AST_CALL_EXPR;
    call->base.pos = get_current_position();
    call->base.node_type = NULL;
    call->base.next = NULL;
    call->base.tail = NULL;
    call->function = function;
    call->args = args;
    call->has_spread = has_spread;
    call->type_args = NULL;      // Function generics Task 6
    call->type_arg_count = 0;
    call->comptime_value_args = NULL;   // Comptime value params (fix round 3)
    call->comptime_value_arg_count = 0;
    call->make_len_known = false;
    call->callee_is_declared = false;
    call->converts_nil = false;
    call->is_conversion = false;
    call->constant = NULL;
    call->make_len = 0U;
    return (ASTNode*)call;
}

ASTNode* index_expr_new(ASTNode* expr, ASTNode* index) {
    IndexExprNode* node = (IndexExprNode*)xmalloc(sizeof(IndexExprNode));
    node->base.type = AST_INDEX_EXPR;
    node->base.pos = get_current_position();
    node->base.node_type = NULL;
    node->base.next = NULL;
    node->base.tail = NULL;
    node->expr = expr;
    node->index = index;
    return (ASTNode*)node;
}

ASTNode* slice_index_expr_new(ASTNode* expr, ASTNode* low, ASTNode* high) {
    SliceIndexExprNode* slice = (SliceIndexExprNode*)xmalloc(sizeof(SliceIndexExprNode));
    slice->base.type = AST_SLICE_INDEX_EXPR;
    slice->base.pos = get_current_position();
    slice->base.node_type = NULL;
    slice->base.next = NULL;
    slice->base.tail = NULL;
    slice->expr = expr;
    slice->low = low;
    slice->high = high;
    return (ASTNode*)slice;
}

ASTNode* selector_expr_new(ASTNode* expr, ASTNode* ident_node) {
    IdentifierNode* ident = (IdentifierNode*)ident_node;
    SelectorExprNode* selector = (SelectorExprNode*)xmalloc(sizeof(SelectorExprNode));
    selector->base.type = AST_SELECTOR_EXPR;
    selector->base.pos = get_current_position();
    selector->base.node_type = NULL;
    selector->base.next = NULL;
    selector->base.tail = NULL;
    selector->expr = expr;
    selector->selector = xstrdup(ident->name);
    selector->constant = NULL;
    selector->package_path = NULL;
    selector->func_decl = NULL;
    ast_node_free(ident_node);
    return (ASTNode*)selector;
}

ASTNode* type_assert_expr_new(ASTNode* expr, ASTNode* asserted_type) {
    TypeAssertNode* ta = (TypeAssertNode*)xmalloc(sizeof(TypeAssertNode));
    ta->base.type = AST_TYPE_ASSERT;
    ta->base.pos = get_current_position();
    ta->base.node_type = NULL;
    ta->base.next = NULL;
    ta->base.tail = NULL;
    ta->expr = expr;
    ta->asserted_type = asserted_type;
    return (ASTNode*)ta;
}

ASTNode* extern_c_decl_new(ASTNode* word, char* abi, size_t abi_len, ASTNode* name, ASTNode* params,
                           ASTNode* result, Position pos, const char** why) {
    const IdentifierNode* first = (const IdentifierNode*)word;
    const bool is_extern = strcmp(first->name, "extern") == 0;
    const bool is_c = (abi_len == 1U) && (abi[0] == 'C');
    ExternDeclNode* node = NULL;
    if (!is_extern) {
        *why = "a declaration cannot start with a name; a C function starts with extern \"C\" func";
    } else if (!is_c) {
        *why = "the only ABI that extern knows is \"C\"";
    } else {
        reinterpret_grouped_names(params);  // `(a, b int32)`
        node = ast_extern_decl_new(((const IdentifierNode*)name)->name, abi, params, result, NULL, pos);
        params = NULL;
        result = NULL;
    }
    free(abi);
    ast_node_free(word);
    ast_node_free(name);
    ast_node_free(params);
    ast_node_free(result);
    return (ASTNode*)node;
}

ASTNode* func_param_new(ASTNode* name_ident, ASTNode* type, int is_variadic, int is_comptime) {
    VarDeclNode* param = ast_var_decl_new(get_current_position());
    if (name_ident) {
        IdentifierNode* ident = (IdentifierNode*)name_ident;
        param->names = xmalloc(sizeof(char*));
        param->names[0] = xstrdup(ident->name);
        param->name_count = 1;
    } else {
        param->names = NULL;
        param->name_count = 0;
    }
    param->type = type;
    param->values = NULL; // Parameters don't have initial values
    param->is_variadic_param = is_variadic;
    param->is_comptime_param = is_comptime;
    if (name_ident) ast_node_free(name_ident);
    return (ASTNode*)param;
}

ASTNode* var_decl_new_1(ASTNode* name_ident, ASTNode* type, ASTNode* value) {
    VarDeclNode* var = ast_var_decl_new(get_current_position());
    IdentifierNode* ident = (IdentifierNode*)name_ident;
    var->names = xmalloc(sizeof(char*));
    var->names[0] = xstrdup(ident->name);
    var->name_count = 1;
    var->type = type;
    var->values = value;
    ast_node_free(name_ident);
    return (ASTNode*)var;
}

ASTNode* var_decl_new_2(ASTNode* name_ident1, ASTNode* name_ident2, ASTNode* type) {
    VarDeclNode* var = ast_var_decl_new(get_current_position());
    IdentifierNode* i1 = (IdentifierNode*)name_ident1;
    IdentifierNode* i2 = (IdentifierNode*)name_ident2;
    var->names = xmalloc(sizeof(char*) * 2);
    var->names[0] = xstrdup(i1->name);
    var->names[1] = xstrdup(i2->name);
    var->name_count = 2;
    var->type = type;
    ast_node_free(name_ident1);
    ast_node_free(name_ident2);
    return (ASTNode*)var;
}

ASTNode* var_decl_new_3(ASTNode* name_ident1, ASTNode* name_ident2, ASTNode* name_ident3, ASTNode* type) {
    VarDeclNode* var = ast_var_decl_new(get_current_position());
    IdentifierNode* i1 = (IdentifierNode*)name_ident1;
    IdentifierNode* i2 = (IdentifierNode*)name_ident2;
    IdentifierNode* i3 = (IdentifierNode*)name_ident3;
    var->names = xmalloc(sizeof(char*) * 3);
    var->names[0] = xstrdup(i1->name);
    var->names[1] = xstrdup(i2->name);
    var->names[2] = xstrdup(i3->name);
    var->name_count = 3;
    var->type = type;
    ast_node_free(name_ident1);
    ast_node_free(name_ident2);
    ast_node_free(name_ident3);
    return (ASTNode*)var;
}

ASTNode* short_var_decl_new_1(ASTNode* name_ident, ASTNode* value) {
    VarDeclNode* var = ast_var_decl_new(get_current_position());
    IdentifierNode* ident = (IdentifierNode*)name_ident;
    var->names = xmalloc(sizeof(char*));
    var->names[0] = xstrdup(ident->name);
    var->name_count = 1;
    var->values = value;
    var->is_short_decl = 1;
    ast_node_free(name_ident);
    return (ASTNode*)var;
}

ASTNode* struct_field_new(ASTNode* name_ident, ASTNode* type) {
    // Reuse VarDeclNode for fields — same shape as a function parameter.
    // type_from_ast for AST_STRUCT_TYPE will walk this chain and build the
    // Type's struct_type.fields[].
    IdentifierNode* ident = (IdentifierNode*)name_ident;
    VarDeclNode* field = ast_var_decl_new(get_current_position());
    field->names = xmalloc(sizeof(char*));
    field->names[0] = xstrdup(ident->name);
    field->name_count = 1;
    field->type = type;
    field->values = NULL;
    ast_node_free(name_ident);
    return (ASTNode*)field;
}

ASTNode* slice_lit_new(ASTNode* elements, ASTNode* elem_type) {
    SliceLitNode* lit = (SliceLitNode*)xmalloc(sizeof(SliceLitNode));
    lit->base.type = AST_SLICE_EXPR;
    lit->base.pos = get_current_position();
    lit->base.node_type = NULL;
    lit->base.next = NULL;
    lit->base.tail = NULL;
    lit->elements = elements;
    lit->elem_type = elem_type;
    return (ASTNode*)lit;
}

ASTNode* type_union_new(ASTNode* terms, ASTNode* term, Position pos) {
    return (ASTNode*)ast_binary_expr_new(terms, TOKEN_BIT_OR, term, pos);
}

// The type name `package.name`. The checker finds the package.
ASTNode* qualified_type_new(ASTNode* package, ASTNode* name, Position pos) {
    char* const package_name = xstrdup(((const IdentifierNode*)package)->name);
    char* const type_name = xstrdup(((const IdentifierNode*)name)->name);
    ast_node_free(package);
    ast_node_free(name);
    BasicTypeNode* type = (BasicTypeNode*)xmalloc(sizeof(BasicTypeNode));
    type->base.type = AST_BASIC_TYPE;
    type->base.pos = pos;
    type->base.node_type = NULL;
    type->base.next = NULL;
    type->base.tail = NULL;
    type->package = package_name;
    type->package_path = NULL;
    type->name = type_name;
    return (ASTNode*)type;
}

ASTNode* array_type_new(ASTNode* length, ASTNode* element_type, Position pos) {
    ArrayTypeNode* array = (ArrayTypeNode*)xmalloc(sizeof(ArrayTypeNode));
    array->base.type = AST_ARRAY_TYPE;
    array->base.pos = pos;
    array->base.node_type = NULL;
    array->base.next = NULL;
    array->base.tail = NULL;
    array->length = length;
    array->element_type = element_type;
    return (ASTNode*)array;
}

ASTNode* array_lit_new(ASTNode* elements, ASTNode* array_type) {
    ArrayLitNode* lit = (ArrayLitNode*)xmalloc(sizeof(ArrayLitNode));
    lit->base.type = AST_ARRAY_LITERAL;
    lit->base.pos = get_current_position();
    lit->base.node_type = NULL;
    lit->base.next = NULL;
    lit->base.tail = NULL;
    lit->elements = elements;
    lit->array_type = array_type;
    return (ASTNode*)lit;
}

ASTNode* struct_lit_empty_new(ASTNode* type_ident) {
    IdentifierNode* type_ident_node = (IdentifierNode*)type_ident;
    StructLiteralNode* lit = (StructLiteralNode*)xcalloc(1, sizeof(StructLiteralNode));
    lit->base.type = AST_STRUCT_LITERAL;
    lit->base.pos = get_current_position();
    lit->type_name = xstrdup(type_ident_node->name);
    ast_node_free(type_ident);
    lit->is_keyed = 0;
    lit->field_values = NULL;
    lit->field_names = NULL;
    lit->field_count = 0;
    return (ASTNode*)lit;
}

static void composite_inits_free(ASTNode* inits);

ASTNode* qualified_struct_lit_new(ASTNode* selector, ASTNode* inits, const char** error) {
    SelectorExprNode* sel = (SelectorExprNode*)selector;
    if (!selector || selector->type != AST_SELECTOR_EXPR || !sel->expr
        || sel->expr->type != AST_IDENTIFIER) {
        // Refused: release what the caller handed over.
        composite_inits_free(inits);
        ast_node_free(selector);
        *error = "invalid composite literal type";
        return NULL;
    }
    char* pkg = xstrdup(((IdentifierNode*)sel->expr)->name);
    char* name = xstrdup(sel->selector);
    ast_node_free(selector);
    return composite_lit_new(name, pkg, inits, error);
}

ASTNode* struct_lit_init_keyed(ASTNode* key, ASTNode* value) {
    if (key->type != AST_IDENTIFIER) {
        // `"k": v`, `1: v`, `a.b: v`: the key is not a field name, so the
        // literal is not a struct literal. Keep the pair together; the
        // literal's reducer (composite_lit_new) turns the list into a map
        // literal of the named type.
        KeyedElementNode* pair = (KeyedElementNode*)xcalloc(1, sizeof(KeyedElementNode));
        pair->base.type = AST_KEYED_ELEMENT;
        pair->base.pos = key->pos;
        pair->key = key;
        pair->value = value;
        return (ASTNode*)pair;
    }
    // Keyed init by a name. Stash the owned field-name string on the init's
    // node_type slot (same parse-time piggyback map_entry_list uses for its
    // values chain); struct_lit's reducer moves it into field_names[] and
    // clears the slot before type-check runs.
    IdentifierNode* ident = (IdentifierNode*)key;
    ASTNode* result = value;
    result->node_type = (Type*)xstrdup(ident->name);
    ast_node_free(key);
    return result;
}

// Release an init list that no literal took: each name that
// struct_lit_init_keyed parked on node_type, then the nodes.
static void composite_inits_free(ASTNode* inits) {
    for (ASTNode* a = inits; a; a = a->next) {
        free((char*)a->node_type);
        a->node_type = NULL;
    }
    ast_node_free(inits);
}

ASTNode* composite_lit_new(char* type_name_owned, char* type_package_owned, ASTNode* inits,
                           const char** error) {
    GOO_ASSERT(error != NULL);
    int has_pair = 0;
    for (const ASTNode* a = inits; a; a = a->next) {
        if (a->type == AST_KEYED_ELEMENT) {
            has_pair = 1;
        }
    }
    if (!has_pair) {
        ASTNode* node = struct_literal_new(type_name_owned, inits);
        ((StructLiteralNode*)node)->type_package = type_package_owned;
        return node;
    }

    // A key that is not a name: the literal is a map literal of a NAMED type
    // (`Table{"k": 3}`), and from here on it is a MapLitNode whose type node
    // is the name, so every walker of a map literal reads it unchanged.
    const char* refusal = NULL;
    if (!type_name_owned) {
        refusal = "a key in a composite literal with no type name must be a field name";
    }
    for (const ASTNode* a = inits; a && !refusal; a = a->next) {
        if (a->type != AST_KEYED_ELEMENT && a->node_type == NULL) {
            refusal = "mixture of key: value and value elements in a map literal";
        }
    }
    if (refusal) {
        composite_inits_free(inits);
        free(type_name_owned);
        free(type_package_owned);
        *error = refusal;
        return NULL;
    }

    BasicTypeNode* named = (BasicTypeNode*)xcalloc(1, sizeof(BasicTypeNode));
    named->base.type = AST_BASIC_TYPE;
    named->base.pos = inits->pos;
    named->name = type_name_owned;
    named->package = type_package_owned;

    MapLitNode* lit = (MapLitNode*)xcalloc(1, sizeof(MapLitNode));
    lit->base.type = AST_PAREN_EXPR;
    lit->base.pos = get_current_position();
    lit->map_type = (ASTNode*)named;

    ASTNode* next = NULL;
    for (ASTNode* a = inits; a; a = next) {
        next = a->next;
        a->next = NULL;
        a->tail = NULL;
        ASTNode* key = NULL;
        ASTNode* value = NULL;
        if (a->type == AST_KEYED_ELEMENT) {
            KeyedElementNode* pair = (KeyedElementNode*)a;
            key = pair->key;
            value = pair->value;
            pair->key = NULL;
            pair->value = NULL;
            ast_node_free(a);
        } else {
            // `name: v` next to a pair: in a map literal the name is a
            // variable or a constant, not a field.
            char* name = (char*)a->node_type;
            a->node_type = NULL;
            key = (ASTNode*)ast_identifier_new(name, a->pos);
            free(name);
            value = a;
        }
        if (lit->keys) {
            ast_add_child(lit->keys, key);
            ast_add_child(lit->values, value);
        } else {
            lit->keys = key;
            lit->values = value;
        }
    }
    return (ASTNode*)lit;
}

ASTNode* map_entry_new(ASTNode* key, ASTNode* value) {
    // The KEY node is returned. The matching VALUE is stashed on
    // key->node_type as a side-channel; map_entry_list extracts and
    // re-chains it into a parallel values list.
    ASTNode* k = key;
    k->node_type = (Type*)value;
    return k;
}

ASTNode* map_entry_list_append(ASTNode* keys_head, ASTNode* new_key) {
    // Append key to keys-chain; append value to values-chain (the
    // values-chain head is stashed on the keys-list-head's node_type field
    // so we can recover both from one stack value).
    ASTNode* values_head = (ASTNode*)keys_head->node_type;
    ASTNode* new_val = (ASTNode*)new_key->node_type;
    new_key->node_type = NULL;
    ast_add_child(keys_head, new_key);
    ast_add_child(values_head, new_val);
    return keys_head;
}

// catch_expr: the P2.9 value-yielding arrow arm, `expression CATCH FAT_ARROW
// expression`. `f() catch => -1` has no bound error variable — the fallback
// expression itself is the handler's recovery value. Reuses the existing
// value-producing catch machinery (type_check_catch_expr's trailing-expr
// check; generate_catch_body_value's PHI merge) by wrapping `fallback` in a
// synthetic one-statement block (an ExprStmt), the exact AST shape those two
// functions already expect from `operand catch e { fallback }` — this is
// sugar over proven machinery, not a new code path.
CatchExprNode* catch_expr_arrow_new(ASTNode* operand, ASTNode* fallback) {
    ExprStmtNode* es = (ExprStmtNode*)xmalloc(sizeof(ExprStmtNode));
    es->base.type = AST_EXPR_STMT;
    es->base.pos = get_current_position();
    es->base.node_type = NULL;
    es->base.next = NULL;
    es->base.tail = NULL;
    es->expr = fallback;

    BlockStmtNode* block = ast_block_stmt_new(get_current_position());
    block->statements = (ASTNode*)es;

    // No bound error variable (NULL) — ast_catch_expr_new's str_dup(NULL)
    // safely yields NULL, matching every `catch_expr->error_var` guard in
    // the type checker and codegen (both already skip the binding when NULL).
    return ast_catch_expr_new(operand, NULL, (ASTNode*)block, get_current_position());
}

// Helper function to get current position.
//
// DEPRECATED for new call sites — prefer pos_from_loc(@$) / pos_from_loc(@1).
// This returns current_lexer->pos, the LIVE lexer cursor, which by the time a
// bison reduction action runs holds the position of the LOOKAHEAD token bison
// has already read. Every node built through it therefore points at the NEXT
// token rather than at its own construct. Statement and declaration
// constructors have been migrated to bison's @$ locations; the remaining
// expression/literal sites are a follow-up batch.
Position get_current_position(void) {
    Position pos = {1, 1, 0, "<unknown>"};
    if (current_lexer) {
        pos = current_lexer->pos;
    }
    return pos;
}

// Bridge a bison location to a Goo Position.
//
// YYLTYPE (bison's default) carries only {first,last} line/column, so the two
// fields Position additionally needs are recovered here rather than threaded
// through every token: `filename` is constant for a whole parse and comes off
// the lexer, and `offset` is left 0 because no consumer reads it today
// (diagnostics print line:column). Giving expressions a real byte SPAN — what
// source-text-in-messages needs, so `100 + 100` can be quoted instead of only
// its folded value 200 — is the follow-up batch that will fill it in.
//
// Takes first_line/first_column, i.e. the START of the rule's span: for @$
// that is the first symbol of the whole production, which is the construct's
// own beginning.
Position pos_from_loc(int first_line, int first_column) {
    Position pos;
    pos.line = first_line;
    pos.column = first_column;
    pos.offset = 0;
    pos.filename = current_lexer ? current_lexer->filename : "<unknown>";
    return pos;
}

// Convert Bison tokens to TokenType enum values
TokenType bison_token_to_token_type(int bison_token) {
    switch (bison_token) {
        case PLUS: return TOKEN_PLUS;
        case MINUS: return TOKEN_MINUS;
        case MULTIPLY: return TOKEN_MULTIPLY;
        case DIVIDE: return TOKEN_DIVIDE;
        case MODULO: return TOKEN_MODULO;
        case ASSIGN: return TOKEN_ASSIGN;
        case SHORT_ASSIGN: return TOKEN_SHORT_ASSIGN;
        case EQ: return TOKEN_EQ;
        case NE: return TOKEN_NE;
        case LT: return TOKEN_LT;
        case LE: return TOKEN_LE;
        case GT: return TOKEN_GT;
        case GE: return TOKEN_GE;
        case AND: return TOKEN_AND;
        case OR: return TOKEN_OR;
        case NOT: return TOKEN_NOT;
        case BIT_AND: return TOKEN_BIT_AND;
        case AND_NOT: return TOKEN_AND_NOT;
        case BIT_OR: return TOKEN_BIT_OR;
        case BIT_XOR: return TOKEN_BIT_XOR;
        case BIT_NOT: return TOKEN_BIT_NOT;
        case LSHIFT: return TOKEN_LSHIFT;
        case RSHIFT: return TOKEN_RSHIFT;
        case ARROW: return TOKEN_ARROW;
        case INCREMENT: return TOKEN_INCREMENT;
        case DECREMENT: return TOKEN_DECREMENT;
        default: return TOKEN_UNKNOWN;
    }
}
