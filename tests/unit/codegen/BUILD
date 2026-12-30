load("//tools:defs.bzl", "goo_cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")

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
        "//include:types_h",
        "//src/codegen:generator",
        "//src/codegen:symbols",
        "//src/types:frontend",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# Two instances must give two symbols, and a call must name its function.
goo_cc_test(
    name = "instance_names_test",
    size = "small",
    srcs = ["instance_names_test.c"],
    deps = [
        "//include:ast_h",
        "//include:types_h",
        "//src/codegen:instance_names",
        "//src/types:frontend",
        "//tests/unit:goo_check",
    ],
)

# What one function leaves for the next one: values, goto labels and release slots.
goo_cc_test(
    name = "function_frame_test",
    size = "small",
    srcs = ["function_frame_test.c"],
    deps = [
        "//include:codegen_h",
        "//src/codegen:function_frame",
        "//src/codegen:values",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# Which locals of a function get a slot on the heap. No LLVM and no generator.
goo_cc_test(
    name = "escape_prepass_test",
    size = "small",
    srcs = ["escape_prepass_test.c"],
    deps = [
        "//include:ast_h",
        "//include:codegen_h",
        "//include:local_escape_h",
        "//include:param_escape_h",
        "//include:parser_h",
        "//include:types_h",
        "//src/codegen:escape_prepass",
        "//src/parser",
        "//src/types:frontend",
        "//src/types:local_escape",
        "//src/types:param_escape",
        "//tests/unit:goo_check",
    ],
)

# A stack slot is in the entry block, and a heap slot is at the declaration.
goo_cc_test(
    name = "local_slots_test",
    size = "small",
    srcs = ["local_slots_test.c"],
    deps = [
        "//include:ast_h",
        "//include:codegen_h",
        "//include:parser_h",
        "//src/codegen:escape_prepass",
        "//src/codegen:function_frame",
        "//src/codegen:generator",
        "//src/codegen:local_slots",
        "//src/parser",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# A `defer` that can run twice gets no inline env.
goo_cc_test(
    name = "defer_frame_test",
    size = "small",
    srcs = ["defer_frame_test.c"],
    deps = [
        "//include:ast_h",
        "//include:codegen_h",
        "//include:parser_h",
        "//src/codegen:defer_frame",
        "//src/codegen:function_frame",
        "//src/codegen:generator",
        "//src/parser",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# Two functions must give two thunks.
goo_cc_test(
    name = "function_values_test",
    size = "small",
    srcs = ["function_values_test.c"],
    deps = [
        "//include:codegen_h",
        "//include:types_h",
        "//src/codegen:function_values",
        "//src/codegen:generator",
        "//src/types:frontend",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# A new generator is empty, and two do not share a module.
goo_cc_test(
    name = "generator_test",
    size = "small",
    srcs = ["generator_test.c"],
    deps = [
        "//include:codegen_h",
        "//src/codegen:escape_prepass",
        "//src/codegen:generator",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# A program that the type checker accepts, for a test that asks about one part of it.
cc_library(
    name = "checked_program",
    testonly = True,
    hdrs = ["checked_program.h"],
    includes = ["."],
    deps = [
        "//include:ast_h",
        "//include:parser_h",
        "//include:types_h",
        "//src/parser",
        "//src/types:frontend",
    ],
)

# Which calls are a conversion, the value of T(x), and the value that a parameter gets.
goo_cc_test(
    name = "call_arguments_test",
    size = "small",
    srcs = ["call_arguments_test.c"],
    deps = [
        ":checked_program",
        "//include:ast_h",
        "//include:codegen_h",
        "//include:types_h",
        "//src/codegen:call_arguments",
        "//src/codegen:generator",
        "//src/codegen:values",
        "//src/types:frontend",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# What Go evaluates before it reads the variables (#686).
goo_cc_test(
    name = "evaluation_order_test",
    size = "small",
    srcs = ["evaluation_order_test.c"],
    deps = [
        ":checked_program",
        "//include:ast_h",
        "//include:codegen_h",
        "//include:types_h",
        "//src/codegen:evaluation_order",
        "//src/codegen:generator",
        "//tests/unit:goo_check",
    ],
)

# The types that C gets, and the symbol of a C function.
goo_cc_test(
    name = "extern_decl_test",
    size = "small",
    srcs = ["extern_decl_test.c"],
    deps = [
        ":checked_program",
        "//include:ast_h",
        "//include:codegen_h",
        "//include:freestanding_h",
        "//include:types_h",
        "//src/codegen:extern_decl",
        "//src/codegen:generator",
        "//src/types:frontend",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# The header before the bytes of a string.
goo_cc_test(
    name = "constant_strings_test",
    size = "small",
    srcs = ["constant_strings_test.c"],
    deps = [
        "//include:codegen_h",
        "//include:runtime_h",
        "//src/codegen:constant_strings",
        "//src/codegen:generator",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# The flag, the value and the error of a !T.
goo_cc_test(
    name = "error_unions_test",
    size = "small",
    srcs = ["error_unions_test.c"],
    deps = [
        "//include:codegen_h",
        "//include:types_h",
        "//src/codegen:error_unions",
        "//src/codegen:generator",
        "//src/types:frontend",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# No bad index passes the check.
goo_cc_test(
    name = "element_access_test",
    size = "small",
    srcs = ["element_access_test.c"],
    deps = [
        "//include:ast_h",
        "//include:codegen_h",
        "//include:types_h",
        "//src/codegen:element_access",
        "//src/codegen:generator",
        "//src/types:frontend",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)

# function_info_new() must define every field even when the allocator returns
# a dirty block: the ARC release fields were set only by
# codegen_enter_function() (the 2026-12-11 xmalloc audit). linkstatic puts
# function_frame.c's malloc calls through the 0xbe wrapper, as in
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
        "//src/codegen:function_frame",
        "//tests/unit:dirty_malloc",
        "//tests/unit:goo_check",
        "//third_party/llvm:llvm_c",
    ],
)
