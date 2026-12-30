// The parts of an expression that Go evaluates in the order of the source, before it reads the
// variables.
//
// A wrong answer changes the output of a program with no message (#686). `f(x == 1, g())` compares
// the x before g only because Go copies the bool into an interface at that point. The rows come in
// pairs where that is possible, so that neither "always" nor "never" passes the table.

#include "ast.h"
#include "codegen.h"
#include "types.h"
#include "checked_program.h"
#include "goo_check.h"
#include "src/codegen/evaluation_order.h"
#include "src/codegen/generator.h"
#include <stdio.h>

typedef enum { RUNS_IN_ORDER, COPIES_TO_INTERFACE, COPIES_KEY } Question;

typedef struct {
    Question question;
    const char* expr;
    bool expected;
    const char* reason;
} Row;

// Each row puts its expression in the call of `h` in `f`.
static const char prelude[] =
    "package main\n"
    "type Pair struct { a int32; b int32 }\n"
    "type Gap struct { a int32; b int64 }\n"
    "type Hole struct { a int8; b int32 }\n"
    "type Name struct { s string }\n"
    "type Nest struct { n [1]Name }\n"
    "type Large struct { v [17]int64 }\n"
    "type Edge struct { v [16]int64 }\n"
    "func n() int { return 1 }\n"
    "func a() any { return 1 }\n"
    "func flags() []bool { return nil }\n"
    "type Flags struct { on bool; off bool }\n"
    "func both() Flags { return Flags{true, true} }\n"
    "func h(v any) {}\n"
    "func f(x int, small int8, b bool, str string, s []int, c chan int, i any, p *Pair, pr Pair,\n"
    "       g Gap, nm Name, mi map[int]int, mb map[int]bool, ml map[int]Large, me map[int]Edge,\n"
    "       ms map[string]int, mp map[Pair]int, mpl map[Pair]Large, mg map[Gap]int,\n"
    "       mn map[Name]int, ma map[any]int, m8 map[int8]int, hl Hole, mh map[Hole]int,\n"
    "       fl Flags) {\n"
    "    h(%s)\n"
    "}\n";

static const Row rows[] = {
    {RUNS_IN_ORDER, "n()", true, "a call"},
    {RUNS_IN_ORDER, "int64(x)", false, "a conversion is not a call"},
    {RUNS_IN_ORDER, "len(s)", true, "a builtin is a call"},
    {RUNS_IN_ORDER, "x", false, "a variable is read after the calls"},
    {RUNS_IN_ORDER, "x + n()", false, "an operator is read after the calls"},
    {RUNS_IN_ORDER, "b && b", true, "the right side runs after a test"},
    {RUNS_IN_ORDER, "b || b", true, "the right side runs after a test"},
    {RUNS_IN_ORDER, "<-c", true, "a receive"},
    {RUNS_IN_ORDER, "-x", false, "each other unary operator"},
    {RUNS_IN_ORDER, "s[x]", false, "an index"},
    {RUNS_IN_ORDER, "s[0:x]", true, "a slice expression"},
    {RUNS_IN_ORDER, "i.(int)", true, "an assertion"},
    {RUNS_IN_ORDER, "[]byte(str)", true, "a conversion to a slice is a call of the runtime"},
    {RUNS_IN_ORDER, "Pair{1, 2}", false, "a literal"},
    {RUNS_IN_ORDER, "map[string]int{str: 1}", true, "a literal of a map calls the runtime"},

    {COPIES_TO_INTERFACE, "x == 1", true, "a bool that has no address"},
    {COPIES_TO_INTERFACE, "b", false, "a variable has an address"},
    {COPIES_TO_INTERFACE, "!b", true, "a bool that has no address"},
    {COPIES_TO_INTERFACE, "x + 1", false, "an int goes in as a value"},
    {COPIES_TO_INTERFACE, "small + 1", true, "a number of one byte goes in by address"},
    {COPIES_TO_INTERFACE, "str + str", false, "a string goes in as a value"},
    {COPIES_TO_INTERFACE, "Pair{1, 2}", true, "a struct with two fields"},
    {COPIES_TO_INTERFACE, "Name{str}", false, "a struct with one string is a string"},
    {COPIES_TO_INTERFACE, "Nest{[1]Name{Name{str}}}", false, "the same at each level"},
    {COPIES_TO_INTERFACE, "*p", false, "a dereference has an address"},
    {COPIES_TO_INTERFACE, "&x", true, "a pointer that has no address"},
    {COPIES_TO_INTERFACE, "a()", false, "an interface goes in as it is"},
    {COPIES_TO_INTERFACE, "mb[x]", true, "an element of a map has no address"},
    {COPIES_TO_INTERFACE, "str[0]", true, "a byte of a string has no address"},
    {COPIES_TO_INTERFACE, "both().on", true, "a field of a struct that has no address"},
    {COPIES_TO_INTERFACE, "fl.on", false, "a field of a variable has an address"},
    {COPIES_TO_INTERFACE, "[]bool{b}[0]", false, "an element of a slice has an address"},
    {COPIES_TO_INTERFACE, "[1]bool{b}[0]", true, "an element of an array without an address"},
    {COPIES_TO_INTERFACE, "flags()[0]", false, "also if a call gives the slice"},

    {COPIES_KEY, "mi[1]", false, "a constant"},
    {COPIES_KEY, "mi[x + 1]", false, "a number of 8 bytes goes to the runtime as it is"},
    {COPIES_KEY, "ml[x + 1]", true, "but not if an element has more than 128 bytes"},
    {COPIES_KEY, "me[x + 1]", false, "128 bytes are not too many"},
    {COPIES_KEY, "ml[x]", false, "a variable has an address"},
    {COPIES_KEY, "ms[str + str]", false, "a string"},
    {COPIES_KEY, "m8[small + 1]", true, "a number of one byte goes by address"},
    {COPIES_KEY, "m8[small]", false, "a variable has an address"},
    {COPIES_KEY, "mp[pr]", true, "a struct of 8 bytes becomes a number, also from a variable"},
    {COPIES_KEY, "mpl[pr]", false, "but not if an element has more than 128 bytes"},
    {COPIES_KEY, "mh[hl]", false, "a gap in the 8 bytes: the struct goes by address"},
    {COPIES_KEY, "mg[g]", false, "a struct of more than 8 bytes goes by address"},
    {COPIES_KEY, "mg[Gap{1, 2}]", true, "and a literal has no address"},
    {COPIES_KEY, "mn[nm]", true, "a struct with one string becomes a string"},
    {COPIES_KEY, "ma[x]", true, "the interface is a new value"},
    {COPIES_KEY, "ma[1]", false, "a constant is known before the program starts"},
    {COPIES_KEY, "ma[i]", false, "an interface already"},
};

static bool ask(CodeGenerator* cg, TypeChecker* checker, Question question, const ASTNode* expr) {
    switch (question) {
        case RUNS_IN_ORDER:
            return codegen_runs_in_order(checker, expr);
        case COPIES_TO_INTERFACE:
            return evaluation_order_copies_to_interface(cg, expr);
        case COPIES_KEY:
        default: {
            const IndexExprNode* index = (const IndexExprNode*)expr;
            return evaluation_order_copies_key(cg, index->index, index->expr->node_type);
        }
    }
}

int main(void) {
    const int count = (int)(sizeof(rows) / sizeof(rows[0]));
    goo_check_expect(count);
    CodeGenerator* cg = codegen_new("evaluation_order_test");
    for (int i = 0; i < count; i++) {
        const Row* row = &rows[i];
        goo_check_row(i + 1, row->reason);
        char src[sizeof(prelude) + 64U];
        (void)snprintf(src, sizeof(src), prelude, row->expr);
        TypeChecker* checker = checked_program_open(src);
        const CallExprNode* call = checker ? checked_program_last_call() : NULL;
        const bool ready = call && call->args;
        goo_check(ready, "the program compiles");
        if (ready) { goo_check(ask(cg, checker, row->question, call->args) == row->expected, row->expr); }
        checked_program_close(checker);
    }
    codegen_free(cg);
    return goo_check_done("the order of evaluation");
}
