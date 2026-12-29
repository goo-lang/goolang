load("//tools:defs.bzl", "goo_cc_test")

# Makefile arena-routing-test. The Make rule links $(SRC_OBJS), the whole
# compiler. Here the test links the module of the predicate under test
# (codegen_arena_eligible), //src/codegen:alloc. The test also parses and type-checks source, so it takes the same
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
        "//src/codegen:alloc",
        "//tests/unit:goo_check",
    ],
)

# Two (import path, name) pairs must give two symbols (#654).
goo_cc_test(
    name = "package_symbol_test",
    size = "small",
    srcs = ["package_symbol_test.c"],
    deps = [
        "//include:codegen_h",
        "//src/codegen",
        "//src/codegen:symbols",
        "//tests/unit:goo_check",
    ],
)

# function_info_new() must define every field even when the allocator returns
# a dirty block: the ARC release fields were set only by
# codegen_enter_function() (the 2026-12-11 xmalloc audit). linkstatic puts
# codegen.c's malloc calls through the 0xbe wrapper, as in
# //tests/unit/types:variable_new_test. The test builds an LLVM function
# itself, so it names llvm_c directly.
goo_cc_test(
    name = "function_info_new_test",
    size = "small",
    srcs = ["function_info_new_test.c"],
    linkopts = ["-Wl,--wrap=malloc"],
    linkstatic = True,
    deps = [
        "//include:codegen_h",
        "//src/codegen",
        "//tests/unit:dirty_malloc",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)
