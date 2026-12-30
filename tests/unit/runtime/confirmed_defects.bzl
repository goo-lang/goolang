"""The planted defects of the values of crash.Confirm, which confirmed_test.c must find."""

load("//tools:goo_defect.bzl", "defect")

CONFIRMED_DEFECTS = {
    "a_later_value_is_lost": defect(
        "each name has its last value",
        ("        g_values[at].value = value;\n    } else {", "    } else {"),
    ),
    "a_longer_name_is_the_same": defect(
        "a longer name is another name",
        ("return (a.length > size) - (a.length < size);", "return (a.length > size);"),
    ),
    "a_name_ends_at_a_zero_byte": defect(
        "a difference after a zero byte",
        ("if (i < common) { return", "if ((strnlen(name, common) > i) && (i < common)) { return"),
    ),
    "an_insert_replaces_the_next_name": defect(
        "each name has its last value",
        ("    memmove(&g_values[at + 1U], &g_values[at], (g_count - at) * sizeof *g_values);\n", ""),
    ),
}
