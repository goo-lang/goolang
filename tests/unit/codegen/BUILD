load("//tools:defs.bzl", "goo_cc_test")

# Makefile arena-routing-test. The Make rule links $(SRC_OBJS), the whole
# compiler, because the predicate under test (codegen_arena_eligible) lives in
# codegen.c. The test also parses and type-checks source, so it takes the same
# headers as block_escape_test, and takes the parser, the type checker and the
# escape passes through //src/codegen, the SAME cc_library that //:goo links.
# Nothing is compiled a second time.
goo_cc_test(
    name = "arena_routing_test",
    size = "small",
    srcs = ["arena_routing_test.c"],
    deps = [
        "//include:ast_h",
        "//include:block_escape_h",
        "//include:codegen_h",
        "//include:param_escape_h",
        "//include:parser_h",
        "//include:types_h",
        "//src/codegen",
        "//tests/unit:goo_check",
    ],
)
