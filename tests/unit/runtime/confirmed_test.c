// The values of crash.Confirm (src/runtime/confirmed.c). The simulator reads them with
// goo_crash_at when it stops a test, so the order of the names is a part of the contract.

#include "../goo_check.h"
#include "runtime.h"
#include "src/runtime/confirmed.h"

#include <stdio.h>
#include <string.h>

enum { NAMES = 1000, STEP = 387 };   // the step has no common factor with 1000

static bool has(const char* name, size_t size, int64_t value) {
    return goo_crash_is_confirmed(name, (int64_t)size) == 1 && goo_crash_confirmed(name, (int64_t)size) == value;
}

static bool lacks(const char* name, size_t size) {
    return goo_crash_is_confirmed(name, (int64_t)size) == 0 && goo_crash_confirmed(name, (int64_t)size) == 0;
}

static void names(void) {
    goo_check_row(1, "a name is its bytes and its length");
    goo_crash_confirm("a\0b", 3, 1);
    goo_check(has("a\0b", 3, 1), "a name with a zero byte");
    goo_check(lacks("a", 1), "the start of a name is another name");
    goo_check(lacks("a\0c", 3), "a difference after a zero byte");
    goo_check(lacks("a\0bc", 4), "a longer name is another name");
    goo_check(lacks("", 0), "the empty name has no value yet");
    goo_crash_confirm("", 0, 2);
    goo_check(has("", 0, 2), "the empty name has a value");

    char name[] = "key";
    goo_crash_confirm(name, 3, 3);
    name[0] = 'x';
    goo_check(has("key", 3, 3) && lacks("xey", 3), "the caller can change its bytes");
}

static void many(void) {
    goo_check_row(2, "a later value replaces the earlier one, and the names are in order");
    goo_crash_forget();
    char name[16];
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < NAMES; i++) {
            const int number = (i * STEP) % NAMES;
            const int size = snprintf(name, sizeof name, "n%d", number);
            goo_crash_confirm(name, size, number + round);
        }
    }
    goo_check(goo_crash_count() == NAMES, "one value for each name");
    bool are_right = true;
    for (int i = 0; i < NAMES; i++) {
        const int size = snprintf(name, sizeof name, "n%d", i);
        are_right = are_right && has(name, (size_t)size, i + 1);
    }
    goo_check(are_right, "each name has its last value");
    bool are_in_order = true;
    int64_t value = 0;
    for (size_t i = 1; i < goo_crash_count(); i++) {
        are_in_order = are_in_order && strcmp(goo_crash_at(i - 1, &value).data, goo_crash_at(i, &value).data) < 0;
    }
    goo_check(are_in_order, "the names are in order");
}

static void next_test(void) {
    goo_check_row(3, "a new test has no value, and a new start gets the old ones");
    goo_crash_forget();
    goo_check(goo_crash_count() == 0 && lacks("n1", 2), "no value after goo_crash_forget");
    goo_crash_restore("n1", 2, -5);
    goo_check(goo_crash_count() == 1 && has("n1", 2, -5), "goo_crash_restore gives a value back");
}

int main(void) {
    goo_check_expect(3);
    names();
    many();
    next_test();
    return goo_check_done("confirmed_test");
}
