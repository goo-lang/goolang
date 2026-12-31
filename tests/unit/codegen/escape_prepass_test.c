// The escape pre-pass: which locals of a function get a slot on the heap.
//
// A wrong "stack" leaves a pointer into a dead frame. A wrong "heap" leaks one slot. The rows
// come in pairs where that is possible, so that neither "always" nor "never" passes the table.
// The test links no code generator: each row parses a program, runs the type checker and the
// analyses, and asks for one decision.

#include "ast.h"
#include "codegen.h"
#include "local_escape.h"
#include "param_escape.h"
#include "parser.h"
#include "types.h"
#include "goo_check.h"
#include "src/codegen/escape_prepass.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    TypeChecker* checker;
    CodeGenerator* cg;  // no LLVM: the pre-pass reads only the results of the analyses
} Program;

static bool program_open(Program* p, const char* src) {
    *p = (Program){0};
    if (parse_input(src, "test.goo") != 0 || !ast_root) { return false; }
    p->checker = type_checker_new();
    p->cg = calloc(1, sizeof(CodeGenerator));
    if (!p->checker || !p->cg || !type_check_program(p->checker, ast_root)) { return false; }
    p->cg->param_escape = param_escape_analyze(ast_root);
    p->cg->local_escape = local_escape_analyze(ast_root, p->cg->param_escape);
    return p->cg->param_escape && p->cg->local_escape;
}

static void program_close(Program* p) {
    if (p->cg) {
        local_escape_result_free(p->cg->local_escape);
        param_escape_result_free(p->cg->param_escape);
        free(p->cg);
    }
    if (p->checker) { type_checker_free(p->checker); }
    if (ast_root) { ast_node_free(ast_root); }
    ast_root = NULL;
}

// The pre-pass of `f`, as codegen runs it before the body.
static bool compute_f(const Program* p) {
    for (ASTNode* d = ((ProgramNode*)ast_root)->decls; d; d = d->next) {
        if (d->type != AST_FUNC_DECL || strcmp(((FuncDeclNode*)d)->name, "f") != 0) { continue; }
        FuncDeclNode* fd = (FuncDeclNode*)d;
        escape_prepass_compute(p->cg, p->checker, fd->body, fd);
        return true;
    }
    return false;
}

typedef bool Question(const CodeGenerator* codegen, const char* name);

typedef struct {
    const char* description;
    const char* src;
    Question* question;
    const char* name;
    bool expected;
} Row;

#define PROMOTED escape_prepass_promotes
#define OBJECT_KEPT codegen_object_address_lives_on
#define NEW_SLOT codegen_loop_var_needs_new_slot

#define COUNTER                                      \
    "package main\n"                                 \
    "type T struct { n int }\n"                      \
    "var g *T\n"                                     \
    "func (t *T) keep() { g = t }\n"                 \
    "func (t *T) inc() { t.n = t.n + 1 }\n"

static const Row rows[] = {
    // The address of a local.
    {"no address: stack",
     "package main\nfunc f() int { x := 1; return x }\n", PROMOTED, "x", false},
    {"the address dies in the function: stack",
     "package main\nfunc f() int { x := 1; p := &x; return *p }\n", PROMOTED, "x", false},
    {"return &x: heap",
     "package main\nfunc f() *int { x := 1; return &x }\n", PROMOTED, "x", true},
    {"the address goes to a global through a second local: heap",
     "package main\nvar g *int\nfunc f() { x := 1; p := &x; g = p }\n", PROMOTED, "x", true},
    {"&a[i] of an array is in the slot: heap",
     "package main\nfunc f() *int { a := [2]int{1, 2}; return &a[1] }\n", PROMOTED, "a", true},
    {"an address in a composite literal: heap",
     "package main\ntype B struct { p *int }\nfunc f() B { x := 1; return B{p: &x} }\n",
     PROMOTED, "x", true},
    {"a parameter has no verdict of local_escape: heap",
     "package main\nfunc f(x int) int { p := &x; return *p }\n", PROMOTED, "x", true},
    {"a parameter does not get the verdict of a local with its name: heap",
     "package main\nfunc f(x int) int { if x > 0 { x := 1; _ = x }; p := &x; return *p }\n",
     PROMOTED, "x", true},
    {"a goroutine can read each root: heap",
     "package main\nfunc h() {}\nfunc f() int { x := 1; p := &x; go h(); return *p }\n",
     PROMOTED, "x", true},
    {"a goroutine, and no address of the local: stack",
     "package main\nfunc h() {}\nfunc f() int { x := 1; go h(); return x }\n",
     PROMOTED, "x", false},

    // A receiver is an address with no `&`.
    {"a call of a method that keeps its receiver: heap",
     COUNTER "func f() { t := T{n: 1}; t.keep() }\n", PROMOTED, "t", true},
    {"a call of a method that does not keep it: stack",
     COUNTER "func f() int { t := T{n: 1}; t.inc(); return t.n }\n", PROMOTED, "t", false},
    {"a value receiver is a copy: stack",
     "package main\ntype V struct { p *int }\nfunc (v V) out() *int { return v.p }\n"
     "func f() int { x := 1; v := V{p: &x}; return *v.out() }\n", PROMOTED, "v", false},
    {"a method value of a method that keeps its receiver: heap",
     COUNTER "func f() { t := T{n: 1}; k := t.keep; k() }\n", PROMOTED, "t", true},
    {"go t.inc() runs after the statement: heap",
     COUNTER "func f() { t := T{n: 1}; go t.inc() }\n", PROMOTED, "t", true},

    // One variable for each iteration.
    {"the address dies with the iteration: stack",
     "package main\nfunc f() int { s := 0; for i := 0; i < 3; i++ { x := i; p := &x; s = s + *p }; "
     "return s }\n", PROMOTED, "x", false},
    {"an older local holds the address after the iteration: heap",
     "package main\nfunc f() int { a := 0; q := &a; for i := 0; i < 3; i++ { x := i; q = &x }; "
     "return *q }\n", PROMOTED, "x", true},

    // The object behind a pointer.
    {"&p.n is not in the slot of p: stack",
     COUNTER "func f() *int { p := &T{n: 1}; return &p.n }\n", PROMOTED, "p", false},
    {"&p.n leaves the function: the object stays",
     COUNTER "func f() *int { p := &T{n: 1}; return &p.n }\n", OBJECT_KEPT, "p", true},
    {"&p.n dies in the function: the object can go",
     COUNTER "func f() int { p := &T{n: 1}; q := &p.n; return *q }\n", OBJECT_KEPT, "p", false},

    // A loop variable that is on the heap.
    {"a name with no address is on the heap for a closure: new slot",
     "package main\nfunc f() { for i := 0; i < 3; i++ { x := i; _ = x } }\n", NEW_SLOT, "x", true},
    {"an address that dies with the iteration: one slot is sufficient",
     "package main\nfunc h() {}\nfunc f() int { s := 0; go h(); "
     "for i := 0; i < 3; i++ { x := i; p := &x; s = s + *p }; return s }\n", NEW_SLOT, "x", false},
    {"an address that lives longer than the iteration: new slot",
     "package main\nfunc f() int { a := 0; q := &a; for i := 0; i < 3; i++ { x := i; q = &x }; "
     "return *q }\n", NEW_SLOT, "x", true},
};

static void check_row(int number, const Row* row) {
    goo_check_row(number, row->description);
    Program p;
    const bool ready = program_open(&p, row->src) && compute_f(&p);
    goo_check(ready, "the program compiles and has a function f");
    if (ready) { goo_check(row->question(p.cg, row->name) == row->expected, row->name); }
    program_close(&p);
}

// The table of roots has a fixed length. A root that does not fit must not go to the stack.
static void check_full_table(int number) {
    enum { LOCALS = 300 };
    goo_check_row(number, "more addresses than the table holds: heap");
    char* src = malloc(LOCALS * 64U);
    if (!src) { return; }
    int at = sprintf(src, "package main\nfunc h(p *int) {}\nfunc f() *int {\n");
    for (int i = 0; i < LOCALS; i++) {
        at += sprintf(src + at, "    x%d := %d\n    h(&x%d)\n", i, i, i);
    }
    (void)sprintf(src + at, "    return &x%d\n}\n", LOCALS - 1);
    Program p;
    const bool ready = program_open(&p, src) && compute_f(&p);
    goo_check(ready, "the program compiles and has a function f");
    if (ready) { goo_check(escape_prepass_promotes(p.cg, "x299"), "x299"); }
    program_close(&p);
    free(src);
}

// A function literal comes in the middle of the outer function, with its own pre-pass. The
// outer function must read its own answers after it.
static void check_nested(int number) {
    goo_check_row(number, "save and restore around a function literal");
    Program p;
    const bool ready = program_open(&p, "package main\n"
                                        "func f() *int { x := 1; return &x }\n"
                                        "func inner() int { y := 1; q := &y; return *q }\n") &&
                       compute_f(&p);
    goo_check(ready, "the program compiles and has a function f");
    if (ready) {
        const ASTNode* inner = ((ProgramNode*)ast_root)->decls->next;
        EscapePrepass* outer = escape_prepass_save();
        escape_prepass_compute(p.cg, p.checker, ((const FuncDeclNode*)inner)->body, NULL);
        goo_check(!escape_prepass_promotes(p.cg, "x"), "x is not a name of the literal");
        // No declaration: local_escape has no verdict for a literal.
        goo_check(escape_prepass_promotes(p.cg, "y"), "each root of a literal goes to the heap");
        escape_prepass_restore(outer);
        goo_check(escape_prepass_promotes(p.cg, "x"), "x after the literal");
        goo_check(!escape_prepass_promotes(p.cg, "y"), "y after the literal");
    }
    program_close(&p);
}

// The function comes from another package than the analysis, for example an instance of a
// generic function. Nothing is known about its locals then.
static void check_no_summary(int number) {
    goo_check_row(number, "a function with no summary: heap");
    Program p;
    const bool open = program_open(&p, "package main\n"
                                       "func f() int { x := 1; p := &x; return *p }\n");
    goo_check(open, "the program compiles");
    if (open) {
        local_escape_result_free(p.cg->local_escape);
        p.cg->local_escape = local_escape_analyze(NULL, p.cg->param_escape);
        goo_check(p.cg->local_escape && p.cg->local_escape->count == 0U, "an analysis without f");
        goo_check(compute_f(&p) && escape_prepass_promotes(p.cg, "x"), "x");
    }
    program_close(&p);
}

int main(void) {
    const int count = (int)(sizeof(rows) / sizeof(rows[0]));
    goo_check_expect(count + 3);
    for (int i = 0; i < count; i++) { check_row(i + 1, &rows[i]); }
    check_full_table(count + 1);
    check_nested(count + 2);
    check_no_summary(count + 3);
    return goo_check_done("the escape pre-pass");
}
