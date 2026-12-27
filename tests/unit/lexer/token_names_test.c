// token_names_test: every TokenType has a name, and no value reads past the
// name table. The static_assert in token.c pins the length of the table, so it
// catches a missing name at the end. A missing name before the end leaves a
// NULL entry that the compiler accepts, and row 1 catches that for each type.
#include "../goo_check.h"
#include "token.h"
#include <stdio.h>
#include <string.h>

#define TOKEN_NAME_ROWS 3

static void check_name(TokenType type, const char* want) {
    const char* got = token_type_string(type);
    char label[128];
    snprintf(label, sizeof(label), "type %d: got \"%.40s\", want \"%s\"",
             (int)type, got ? got : "(null)", want);
    goo_check(got != NULL && strcmp(got, want) == 0, label);
}

int main(void) {
    goo_check_expect(TOKEN_NAME_ROWS);

    goo_check_row(1, "every token type has a name");
    for (int type = 0; type < TOKEN_COUNT; type++) {
        const char* name = token_type_string((TokenType)type);
        char label[64];
        snprintf(label, sizeof(label), "type %d has no name", type);
        goo_check(name != NULL && strcmp(name, "INVALID") != 0, label);
    }

    goo_check_row(2, "the operators at the tail of the enum have their own names");
    check_name(TOKEN_AND_NOT, "AND_NOT");
    check_name(TOKEN_FAT_ARROW, "FAT_ARROW");
    check_name(TOKEN_AND_NOT_ASSIGN, "AND_NOT_ASSIGN");

    goo_check_row(3, "a value that is not a token type is INVALID");
    check_name(TOKEN_COUNT, "INVALID");
    check_name((TokenType)-1, "INVALID");

    return goo_check_done("token_names_test");
}
