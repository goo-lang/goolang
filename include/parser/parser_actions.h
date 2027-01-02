#ifndef GOO_PARSER_ACTIONS_H
#define GOO_PARSER_ACTIONS_H

#include <stdbool.h>

// Semantic-action helpers and parser-owned globals for parser.y.
//
// This header is the C-extraction counterpart of parser.y's former
// prologue/epilogue: every function bison's grammar actions call — except
// yyerror, which lives in src/parser/parser_errors.c alongside the rest of
// the parser's error-handling machinery (see
// include/parser/parser_errors.h) — lives in src/parser/parser_actions.c and
// is declared here. parser.y's prologue includes this header instead of
// forward-declaring/defining these directly; parser.tab.c (generated from
// parser.y) therefore links against parser_actions.o and parser_errors.o for
// all of it.
//
// None of this is external API — it exists so parser.tab.c and
// parser_actions.c can see the same declarations, not for callers outside
// the parser subsystem.

#include "ast.h"
#include "token.h"

// Global AST root, set by the `program` grammar rule's action once parsing
// completes. Consumed by parse_input callers (see
// include/parser.h, which also declares this extern for non-parser TUs) —
// this declaration is the one parser.tab.c's own action code sees.
extern ASTNode* ast_root;

// func_signature's own $$ collapses params and result into a single
// ASTNode* that can't tell "params only" (case: `(int)`) apart from
// "result only" (case: `() int`), and its "both" case (`(int) int`)
// outright drops the result — every existing caller of func_signature only
// ever read $$ as a params chain, so fixing that would ripple into all of
// them. func_type is the one caller that genuinely needs both pieces (it
// builds a FuncTypeNode), so func_signature additionally stashes them here,
// immediately consumed and cleared by func_type's action right after — safe
// because func_signature always reduces immediately before the func_type
// rule that contains it, and nested func types fully resolve (stash set,
// then consumed) before the enclosing func_signature's own action runs.
extern ASTNode* g_func_signature_params;
extern ASTNode* g_func_signature_result;

// Position / token helpers ---------------------------------------------

// Current lexer position. DEPRECATED for new call sites — it returns the
// LIVE lexer cursor, which during a reduction action holds the LOOKAHEAD
// token's position, so nodes stamped with it point at the NEXT token rather
// than at themselves. Use pos_from_loc(@$) instead. Still used by the
// expression/literal constructors that have not yet been migrated.
Position get_current_position(void);

// Bridge a bison location to a Goo Position, taking the START of the rule's
// span. Defined in parser_actions.c; see that definition for why `offset` is
// 0 and how `filename` is recovered.
//
// Takes the two fields explicitly rather than a YYLTYPE so this header does
// not depend on parser.tab.h — parser_actions.c includes THIS header first,
// so a YYLTYPE parameter here would not yet be declared. Grammar actions
// should use the POS() macro below rather than calling this directly.
Position pos_from_loc(int first_line, int first_column);

// Stamp a node from a bison location: POS(@$) for the whole rule's span,
// POS(@1) for its first symbol. Purely textual, so it needs no YYLTYPE
// declaration here. Available because parser.y declares %locations.
#define POS(loc) pos_from_loc((loc).first_line, (loc).first_column)

// Convert a bison token macro (PLUS, MINUS, ...) to the TokenType enum used
// by the AST/type-checker/codegen layers.
TokenType bison_token_to_token_type(int bison_token);

// Grouped-name desugaring -------------------------------------------------

// Go grouped-name shorthand `(x, y int)` == `(x int, y int)` for a parsed
// parameter/result list. Shared by func params and results.
void reinterpret_grouped_names(ASTNode* list);
void func_set_receiver(FuncDeclNode* func, ASTNode* receiver, ASTNode* params);

// F4 grouped-const desugaring -----------------------------------------------
//   clone_const_value   — correct deep-copy of a const-expr node (NOT
//                         ast_node_copy, which under-allocates derived
//                         structs)
//   substitute_iota      — replace the identifier `iota` with its ordinal
//                         literal
//   const_spec_new       — build one ConstDeclNode for a grouped-const spec
//                         (arc 6 (m): `type` carries a typed spec's declared
//                         type, NULL for untyped/bare arms)
//   desugar_const_group  — turn the spec chain into ordinary single const
//                         decls
ASTNode* clone_const_value(const ASTNode* n);
void substitute_iota(ASTNode** slot, long idx);
ASTNode* const_spec_new(ASTNode* name_ident, ASTNode* type, ASTNode* value);
ASTNode* desugar_const_group(ASTNode* spec_chain);

// P1.2 grouped-var desugaring: mirrors the F4 const-group mechanism above
// (var_spec_list uses the identical newline-blind-but-unambiguous
// juxtaposition as const_spec_list/import_spec_list — no SEMICOLON token),
// but carries NONE of const's iota/value-inheritance semantics.
ASTNode* var_spec_new(ASTNode* name_ident, ASTNode* type, ASTNode* value);
ASTNode* desugar_var_group(ASTNode* spec_chain);

// Multi-name `=` and `:=` (`a, b = b, a`, `a, b, c := 1, 2, 3`,
// `x, ok, s := f()`). `targets` (two or more) and `values` (one or more) are
// `next` chains. A `:=` with one value and identifier targets builds the
// VarDeclNode destructure; every other shape builds a MultiAssignNode with
// count = number of targets. The checker enforces the counts and the `:=`
// identifier rule.
ASTNode* assign_list_new(ASTNode* targets, ASTNode* values, int is_short_decl,
                         Position pos);

// `for k, v := range x`: the key+value ForStmtNode from expr_list2. Returns
// NULL with *why/*where set unless the list is exactly two identifiers.
ASTNode* range_short_decl_new(ASTNode* targets, ASTNode* range_expr, ASTNode* body,
                              const char** why, Position* where);

// `for k, v = range x` / `for k = range x`: a range clause that assigns to
// existing lvalues. Returns the declaring ForStmtNode over hidden names
// (`.rk<N>`, `.rv<N>`, which no Go identifier can spell) whose body starts
// with `k, v = .rk<N>, .rv<N>`. A `_` target gets no hidden name and no
// store. Returns NULL with *why/*where set for three or more targets.
ASTNode* range_assign_desugar(ASTNode* targets, ASTNode* range_expr, ASTNode* body,
                              const char** why, Position* where);

// Build a compound-assignment statement (`x += e`, `x &= e`, ...). `pos` is
// the rule's own start (POS(@$)), never the lookahead token on the next line.
ASTNode* compound_assign_stmt(ASTNode* lhs, TokenType op, ASTNode* rhs, Position pos);

// Build a StructLiteralNode from an owned type-name string (or NULL for an
// elided composite literal `{...}` whose type is inferred from context) and
// a struct_lit_inits chain. Extracts the field-name piggyback each
// struct_lit_init stashed on its node_type slot. Shared by the `struct_lit`
// rule and the elided-composite element rule.
ASTNode* struct_literal_new(char* type_name_owned, ASTNode* inits);

// Shared by the map_lit arms (with and without trailing comma). Extracts
// the parallel values list that map_entry_list stashes on the keys head's
// node_type side-channel (cleared so type_check/codegen never see it).
ASTNode* map_literal_new(ASTNode* map_type_node, ASTNode* entries);

// Rule-action hoists (thin-fat-actions pass) ------------------------------
// Each function below is the former inline `{ ... }` body of one or more
// parser.y rule arms, moved verbatim (only $n -> named parameter, $$ ->
// return value). Where multiple arms shared byte-identical construction
// logic and differed only in which pieces they passed in (e.g. call_expr's
// 8 arms), one function serves all of them — a pure move, not a behavior
// change: every arm still runs exactly the code it ran before.

// func_result: the `LPAREN func_params RPAREN` arm. Builds either a bare
// type (single anonymous result — preserves the scalar-return ABI) or a
// StructTypeNode tagged is_result_tuple (>=2 results, or any named result).
// See the call site in parser.y for the full ABI-collapsing rationale.
ASTNode* func_result_from_params(ASTNode* params_list);

// const_decl: builds a single ConstDeclNode. `type` is NULL for the untyped
// arm (`const n = 64`); `is_comptime` is 1 only for `COMPTIME CONST ...`.
ASTNode* const_decl_new(ASTNode* name_ident, ASTNode* type, ASTNode* value, int is_comptime);

// call_expr: builds a CallExprNode. `args` is NULL for the no-arg arm;
// `has_spread` is 1 only for the trailing-`...` spread arm. Shared by all 8
// call_expr arms, which differ only in how `args`/`has_spread` are computed
// (two arms splice a type_call_arg head onto an expression_list tail before
// calling this, via `args->next = ...`), never in CallExprNode construction.
ASTNode* call_expr_new(ASTNode* function, ASTNode* args, int has_spread);

// index_expr: plain indexing `expr[index]`.
ASTNode* index_expr_new(ASTNode* expr, ASTNode* index);

// index_expr: slice/substring `expr[low:high]` and its open-ended forms
// (`expr[low:]`, `expr[:high]`, `expr[:]` — pass NULL for the omitted bound).
ASTNode* slice_index_expr_new(ASTNode* expr, ASTNode* low, ASTNode* high);

// selector_expr: field/method selector `expr.ident`. Consumes (frees)
// ident_node, matching the prior inline action.
ASTNode* selector_expr_new(ASTNode* expr, ASTNode* ident_node);

// selector_expr: type assertion `expr.(type)`.
ASTNode* type_assert_expr_new(ASTNode* expr, ASTNode* asserted_type);

// func_param: builds one VarDeclNode parameter. `name_ident` NULL means the
// anonymous-parameter arm; `is_variadic`/`is_comptime` mirror the `...T` /
// `comptime name T` arms. Covers all 5 func_param arms.
ASTNode* func_param_new(ASTNode* name_ident, ASTNode* type, int is_variadic, int is_comptime);

// `word abi func name(params) result`, where the grammar accepts any word and any
// string. A wrong word or ABI sets `why` and returns NULL. It owns the nodes and `abi`.
ASTNode* extern_c_decl_new(ASTNode* word, char* abi, size_t abi_len, ASTNode* name, ASTNode* params,
                           ASTNode* result, Position pos, const char** why);

// var_decl: single-name form `var x [type] [= value]`. Exactly one of
// `type`/`value` is NULL depending on which arm matched (pass NULL for the
// omitted piece). Also serves the ownership-qualifier arm (the qualifier
// itself is parsed but not yet wired to VarDeclNode.ownership — pre-existing
// TODO, unchanged by this hoist; see the call site).
ASTNode* var_decl_new_1(ASTNode* name_ident, ASTNode* type, ASTNode* value);

// var_decl: 2-name no-initializer form `var a, b type`.
ASTNode* var_decl_new_2(ASTNode* name_ident1, ASTNode* name_ident2, ASTNode* type);

// var_decl: 3-name no-initializer form `var a, b, c type`.
ASTNode* var_decl_new_3(ASTNode* name_ident1, ASTNode* name_ident2, ASTNode* name_ident3, ASTNode* type);

// short_var_decl: single-name `x := expr`.
ASTNode* short_var_decl_new_1(ASTNode* name_ident, ASTNode* value);

// struct_field: the 4 single-name field arms (`name type`, `name : type`,
// and their SEMICOLON-terminated variants) — all build the same VarDeclNode
// shape, differing only in which token position carries the type. Grouped
// (`X, Y, Z T`) and embedded (`Base`, `*Base`) fields keep using the
// existing make_grouped_field/make_embedded_field (parser.y prologue),
// unchanged by this hoist.
ASTNode* struct_field_new(ASTNode* name_ident, ASTNode* type);

// slice_lit: the 5 arms producing a SliceLitNode — untyped `[1,2,3]`, empty
// `[]`, and the typed `[]T{...}` forms (incl. trailing-comma/empty variants).
ASTNode* slice_lit_new(ASTNode* elements, ASTNode* elem_type);

// type_union: adds `term` to the terms of a constraint, `~int | ~string`.
ASTNode* type_union_new(ASTNode* terms, ASTNode* term, Position pos);

// array_type and open_array_type: `[N]T`, and `[...]T` with a NULL length.
ASTNode* qualified_type_new(ASTNode* package, ASTNode* name, Position pos);
ASTNode* array_type_new(ASTNode* length, ASTNode* element_type, Position pos);

// slice_lit: the 6 arms producing an ArrayLitNode — `[N]T{...}` and
// `[...]T{...}` (incl. trailing-comma/empty variants).
ASTNode* array_lit_new(ASTNode* elements, ASTNode* array_type);

// struct_lit: the empty-body arm `Ident{}`. No struct_lit_inits to extract
// field names from, so it builds the StructLiteralNode directly rather than
// through struct_literal_new above.
ASTNode* struct_lit_empty_new(ASTNode* type_ident);
// Task 11: build `pkg.T{inits}` from a parsed selector_expr. Returns NULL
// when the operand is not exactly `identifier.identifier`, or when
// composite_lit_new refuses the inits, after it frees both arguments; *error
// is then the parse error for the grammar to report.
ASTNode* qualified_struct_lit_new(ASTNode* selector, ASTNode* inits, const char** error);

// The literal `T{inits}` (type_package_owned NULL), `pkg.T{inits}`, or the
// elided `{inits}` (type_name_owned NULL). A struct literal when every key is
// a name or there is none. A MAP literal of the named type when a key is any
// other expression (`Table{"k": 3}`, #518): its type node is an
// AST_BASIC_TYPE with the name. Takes all three arguments. Returns NULL and
// sets *error when a pair has no type name to belong to, or when the list
// mixes pairs and bare values.
ASTNode* composite_lit_new(char* type_name_owned, char* type_package_owned, ASTNode* inits,
                           const char** error);

// struct_lit_init: keyed form `key: value`. For a NAME key it stashes the
// owned name on the value's node_type slot (struct_lit's reducer moves it
// into field_names[] and clears the slot). For any other key it returns an
// AST_KEYED_ELEMENT pair, which composite_lit_new consumes. The positional
// arm is a 2-line passthrough and is not hoisted.
ASTNode* struct_lit_init_keyed(ASTNode* key, ASTNode* value);

// map_entry: `key: value`. Stashes value on key->node_type; map_entry_list
// extracts and re-chains it into a parallel values list.
ASTNode* map_entry_new(ASTNode* key, ASTNode* value);

// map_entry_list: the COMMA-chaining arm — appends one more key/value pair
// onto the parallel keys/values chains map_entry_new started.
ASTNode* map_entry_list_append(ASTNode* keys_head, ASTNode* new_key);

// catch_expr: the P2.9 value-yielding arrow arm, `expression CATCH FAT_ARROW
// expression`. Wraps `fallback` in a synthetic one-statement block (an
// ExprStmt) and builds the ordinary CatchExprNode with no bound error
// variable, so it flows through the exact same value-producing catch path
// (type_check_catch_expr / generate_catch_body_value) as the block form
// `operand catch e { fallback }` — see the call site in parser.y for why no
// new type-check/codegen logic is needed.
CatchExprNode* catch_expr_arrow_new(ASTNode* operand, ASTNode* fallback);

// Did the INT_LITERAL token that starts at (line, column) have a source value
// above UINT64_MAX? The lexer bridge clamps such a value to UINT64_MAX, so the
// literal's decimal text ("-1") cannot say so. The INT_LITERAL action records
// the answer in LiteralNode.int_overflow, and the type checker refuses it.
bool bridge_int_literal_overflowed(int line, int column);

#endif // GOO_PARSER_ACTIONS_H
