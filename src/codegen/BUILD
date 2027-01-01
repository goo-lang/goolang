load("//tools:defs.bzl", "goo_cc_library")

# tools:no_heap_list_test reads the list in this file.
exports_files(["no_heap.c"])

# Makefile CODEGEN_SRCS. This package is the whole LLVM surface of the compiler apart from
# the compiler driver in src/compiler/.
#
# THE MODULES, from the bottom. Each target is one module: hdrs is its interface, a header in
# srcs is private to it, and deps names the modules that it calls. Bazel refuses a cycle in deps,
# and layering_check refuses the header of a target that deps does not name. Neither sees a call
# to a function that codegen.h declares: nm on the archives shows those.
#
#   :codegen_context, :extern_symbols, :coerce, :wasm, :runtime_functions,
#   :alloc, :symbols, :values, :nil_check,
#   :instance_names, :constant_strings,
#   :element_access                                    the leaves
#   :type_mapping, :cfctx                              on :codegen_context
#   :no_heap                                           the proof of //goo:noheap, on :extern_symbols
#   :equality                                          on :type_mapping
#   :map_key                                           on :equality
#   :package_values                                    the value table of each package, on :values
#   :binary_ops                                        the parts of a binary operation, on :equality
#   :interfaces                                        interface values, and the %v format
#   :nullable                                          the value of a ?T, on :interfaces
#   :map_slots                                         a key or a value of a map, on :nullable
#   :release_calls                                     each call that releases an object
#   :arc_locals                                        the release of the objects of locals
#   :value_scope                                       the scope of a local, on :arc_locals
#   :scope_exit                                        the cleanup before a jump, on :arc_locals
#   :function_frame                                    the state of one function, on :value_scope
#   :escape_prepass                                    which locals go to the heap, on :type_mapping
#   :local_slots                                       the slot of a local, on :escape_prepass
#   :defer_frame                                       the deferred calls of a function: a leaf
#   :function_values                                   a function as a value, on :type_mapping
#   :extern_decl                                       a C function in the module, on :type_mapping
#   :error_unions                                      the value of a !T, on :interfaces
#   :call_arguments                                    what a call does with an argument, on :nullable
#   :evaluation_order                                  what Go evaluates first, on :call_arguments
#   :generator                                         a CodeGenerator, on :escape_prepass
#   :backend                                           module -> IR, object, executable
#   :freestanding                                      --target
#   :qasm3                                             --emit-qasm3
#   :fpga_codegen                                      --emit-mlir, --emit-sv
#   :codegen                                           the lowering, 12 files
#
# C has no namespaces, so a function that a module exports has the prefix of the module.
#
# Helpers on CodeGenerator that decide nothing: diagnostics, blocks and stack slots.
goo_cc_library(
    name = "codegen_context",
    srcs = ["codegen_context.c"],
    deps = [
        "//include:codegen_h",
        "//include:diagnostic_h",
        "//src/errors:diagnostic",
        "//third_party/llvm:llvm_c",
    ],
)

# The LLVM type of each Goo type.
goo_cc_library(
    name = "type_mapping",
    srcs = ["type_mapping.c"],
    deps = [
        ":codegen_context",
        "//include:codegen_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "cfctx",
    srcs = ["cfctx.c"],
    deps = [
        ":codegen_context",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# A leaf: the names and the types of the runtime library. runtime_functions.def is the table, and
# the C compiler compares each row with the headers of the runtime.
goo_cc_library(
    name = "runtime_functions",
    srcs = ["runtime_functions.c"],
    hdrs = ["runtime_functions.h"],
    textual_hdrs = ["runtime_functions.def"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//include:qsim_h",
        "//include:runtime_h",
        "//third_party/llvm:llvm_c",
    ],
)

# A leaf: the table of the extern "C" names. Its header is beside the code, so one label
# gives the interface and the implementation.
goo_cc_library(
    name = "extern_symbols",
    srcs = ["extern_symbols.c"],
    hdrs = ["extern_symbols.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# The proof behind //goo:noheap: from a marked function, no call reaches the heap. The notes are
# written by the lowering, and the driver asks for the verdict.
goo_cc_library(
    name = "no_heap",
    srcs = ["no_heap.c"],
    hdrs = ["no_heap.h"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":codegen_context",
        ":extern_symbols",
        "//include:ast_h",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# From a finished LLVM module to LLVM IR, an object file or an executable. backend.h is its
# interface. backend_internal.h is in srcs, so layering_check refuses it in any other target.
goo_cc_library(
    name = "backend",
    srcs = [
        "backend_emit.c",
        "backend_freestanding.c",
        "backend_internal.h",
        "backend_link.c",
        "backend_target.c",
    ],
    hdrs = ["backend.h"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":codegen_context",
        ":extern_symbols",
        "//include:codegen_h",
        "//include:diagnostic_h",
        "//include:freestanding_h",
        "//src/errors:diagnostic",
        "//third_party/llvm:llvm_c",
    ],
)

# The target table of --target and the passes that make a module freestanding.
goo_cc_library(
    name = "freestanding",
    srcs = ["freestanding.c"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":backend",
        ":codegen_context",
        ":extern_symbols",
        "//include:c_abi_h",
        "//include:codegen_h",
        "//include:freestanding_h",
        "//src/types:c_abi",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# Writes text from the syntax tree. It makes no LLVM value and calls no lowering code.
goo_cc_library(
    name = "qasm3",
    srcs = ["qasm3_codegen.c"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//include:comptime_h",
        "//include:diagnostic_h",
        "//src/comptime",
        "//src/errors:diagnostic",
        "//src/types:const_fold",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The hardware text of the fpga_ functions. It calls no other code of the lowering.
goo_cc_library(
    name = "fpga_codegen",
    srcs = ["fpga_codegen.c"],
    hdrs = ["fpga_codegen.h"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# Leaves of the lowering code. They call nothing that is recursive.
goo_cc_library(
    name = "coerce",
    srcs = ["coerce.c"],
    hdrs = ["coerce.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "wasm",
    srcs = ["wasm.c"],
    hdrs = ["wasm.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "alloc",
    srcs = ["alloc.c"],
    hdrs = ["alloc.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//include:block_escape_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "equality",
    srcs = ["equality.c"],
    hdrs = ["equality.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":type_mapping",
        "//include:codegen_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# Leaves too: the small helpers that other modules of the lowering code share.
goo_cc_library(
    name = "symbols",
    srcs = ["symbols.c"],
    hdrs = ["symbols.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# A leaf without LLVM: the function that a call names, and the symbol of a generic or comptime
# instance.
goo_cc_library(
    name = "instance_names",
    srcs = ["instance_names.c"],
    hdrs = ["instance_names.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:ast_h",
        "//include:types_h",
        "//src/types:frontend",
    ],
)

goo_cc_library(
    name = "values",
    srcs = ["values.c"],
    hdrs = ["values.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# The instance of a generic function that a call names, in this package or an imported one.
goo_cc_library(
    name = "generic_instance",
    srcs = ["generic_instance.c"],
    hdrs = ["generic_instance.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":instance_names",
        ":symbols",
        ":values",
        "//include:ast_h",
        "//include:codegen_h",
        "//include:types_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The value table of each package, and the change from one package to another.
goo_cc_library(
    name = "package_values",
    srcs = ["package_values.c"],
    hdrs = ["package_values.h"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":values",
        "//include:codegen_h",
        "//src/types:package_scope",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "nil_check",
    srcs = ["nil_check.c"],
    hdrs = ["nil_check.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# How a map treats its key type. It hashes a struct key and calls :equality to compare one.
goo_cc_library(
    name = "map_key",
    srcs = ["map_key.c"],
    hdrs = ["map_key.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":codegen_context",
        ":equality",
        ":type_mapping",
        "//include:codegen_h",
        "//include:object_layout_h",
        "//third_party/llvm:llvm_c",
    ],
)

# Interface values and the %v format of a value. The two need each other: the format of a
# value calls its String method, and the descriptor of a type holds its format.
goo_cc_library(
    name = "interfaces",
    srcs = [
        "interface_codegen.c",
        "interface_convert.c",
        "interfaces_internal.h",
        "value_format.c",
    ],
    hdrs = ["interfaces.h"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":alloc",
        ":codegen_context",
        ":constant_strings",
        ":equality",
        ":nil_check",
        ":symbols",
        ":type_mapping",
        ":values",
        "//include:codegen_h",
        "//include:embedding_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The value of a nullable type. A value of one interface type that goes into a ?I for another
# interface I is converted first, so it needs :interfaces.
goo_cc_library(
    name = "nullable",
    srcs = ["nullable_codegen.c"],
    hdrs = ["nullable.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":codegen_context",
        ":coerce",
        ":interfaces",
        ":type_mapping",
        ":values",
        "//include:codegen_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# How a key and a value of a map go into the i64 slot of the runtime, and back.
goo_cc_library(
    name = "map_slots",
    srcs = ["map_slots.c"],
    hdrs = ["map_slots.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":alloc",
        ":codegen_context",
        ":coerce",
        ":interfaces",
        ":nullable",
        ":type_mapping",
        "//include:codegen_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The one place that builds a call which releases a heap object (ARC).
goo_cc_library(
    name = "release_calls",
    srcs = ["release_calls.c"],
    hdrs = ["release_calls.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# The release of the heap objects that the locals of a function own (ARC). It asks
# :escape_prepass one question, through a pointer in CodeGenerator.
goo_cc_library(
    name = "arc_locals",
    srcs = ["arc_locals.c"],
    hdrs = ["arc_locals.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":codegen_context",
        ":release_calls",
        ":type_mapping",
        "//include:codegen_h",
        "//include:escape_core_h",
        "//include:release_decision_h",
        "//include:types_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The cleanup when control leaves a scope: arenas, map iterators, deferred calls and releases.
goo_cc_library(
    name = "scope_exit",
    srcs = ["scope_exit.c"],
    hdrs = ["scope_exit.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":arc_locals",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# The operands of a binary operation, and the operations that need more than one instruction.
goo_cc_library(
    name = "binary_ops",
    srcs = ["binary_ops.c"],
    hdrs = ["binary_ops.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":codegen_context",
        ":coerce",
        ":equality",
        ":type_mapping",
        "//include:codegen_h",
        "//include:types_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The scope of a local: the mark in the value table, and the note for its release.
goo_cc_library(
    name = "value_scope",
    srcs = ["value_scope.c"],
    visibility = ["//visibility:private"],
    deps = [
        ":arc_locals",
        ":values",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# What starts and ends with one function: its FunctionInfo, its values, goto labels and release
# slots.
goo_cc_library(
    name = "function_frame",
    srcs = ["function_frame.c"],
    hdrs = ["function_frame.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":cfctx",
        ":value_scope",
        ":values",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# Which locals of a function need a slot on the heap. It emits no code.
goo_cc_library(
    name = "escape_prepass",
    srcs = ["escape_prepass.c"],
    hdrs = ["escape_prepass.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":type_mapping",
        "//include:codegen_h",
        "//include:embedding_h",
        "//include:local_escape_h",
        "//include:param_escape_h",
        "//src/types:frontend",
    ],
)

# The slot of a named local, on the stack or on the heap.
goo_cc_library(
    name = "local_slots",
    srcs = ["local_slots.c"],
    hdrs = ["local_slots.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":alloc",
        ":codegen_context",
        ":escape_prepass",
        ":no_heap",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# The frame that holds the deferred calls of a function.
goo_cc_library(
    name = "defer_frame",
    srcs = ["defer_frame.c"],
    hdrs = ["defer_frame.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# A named function or a bound method as a value.
goo_cc_library(
    name = "function_values",
    srcs = ["function_values.c"],
    hdrs = ["function_values.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":type_mapping",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

# What a call does with an argument: T(x) converts it, a print boxes it, and each other call
# makes it fit the parameter.
goo_cc_library(
    name = "call_arguments",
    srcs = ["call_arguments.c"],
    hdrs = ["call_arguments.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":interfaces",
        ":nullable",
        ":type_mapping",
        "//include:codegen_h",
        "//include:types_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# Which parts of an expression Go evaluates in the order of the source. It emits no code.
goo_cc_library(
    name = "evaluation_order",
    srcs = ["evaluation_order.c"],
    hdrs = ["evaluation_order.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":call_arguments",
        ":type_mapping",
        "//include:codegen_h",
        "//include:types_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The declaration of an extern "C" function in the LLVM module.
goo_cc_library(
    name = "extern_decl",
    srcs = ["extern_decl.c"],
    hdrs = ["extern_decl.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":codegen_context",
        ":extern_symbols",
        ":type_mapping",
        "//include:c_abi_h",
        "//include:codegen_h",
        "//include:freestanding_h",
        "//include:types_h",
        "//src/types:c_abi",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# A leaf: a string that is known when the program is compiled.
goo_cc_library(
    name = "constant_strings",
    srcs = ["constant_strings.c"],
    hdrs = ["constant_strings.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//include:object_layout_h",
        "//third_party/llvm:llvm_c",
    ],
)

# The value of a !T.
goo_cc_library(
    name = "error_unions",
    srcs = ["error_unions.c"],
    hdrs = ["error_unions.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        ":interfaces",
        ":type_mapping",
        "//include:codegen_h",
        "//include:types_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The index of an element, its bounds check, and the store of a whole array.
goo_cc_library(
    name = "element_access",
    srcs = ["element_access.c"],
    hdrs = ["element_access.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# The life of a CodeGenerator: its LLVM module, its tables and the results that it owns.
goo_cc_library(
    name = "generator",
    srcs = ["generator.c"],
    hdrs = ["generator.h"],
    visibility = [
        "//src/compiler:__pkg__",
        "//tests/unit/codegen:__pkg__",
    ],
    deps = [
        ":escape_prepass",
        ":extern_symbols",
        ":interfaces",
        ":no_heap",
        ":package_values",
        ":runtime_functions",
        ":values",
        "//include:block_escape_h",
        "//include:codegen_h",
        "//include:local_escape_h",
        "//include:param_escape_h",
        "//include:release_decision_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "codegen",
    srcs = [
        "assignment_codegen.c",
        "builtin_call_codegen.c",
        "call_codegen.c",
        "call_codegen_internal.h",
        "codegen.c",
        "comma_ok_codegen.c",
        "comma_ok_codegen.h",
        "composite_codegen.c",
        "constant_codegen.c",
        "defer_codegen.c",
        "error_union_codegen.c",
        "expression_codegen.c",
        "expression_codegen_internal.h",
        "extern_codegen.c",
        "fixed_values.c",
        "fixed_values.h",
        "format_codegen.c",
        "function_codegen.c",
        "go_codegen.c",
        "held_calls.c",
        "index_codegen.c",
        "library_call_codegen.c",
        "loop_codegen.c",
        "lowlevel_codegen.c",
        "match_codegen.c",
        "method_call_codegen.c",
        "monomorphize.c",
        "multi_assign_codegen.c",
        "operator_codegen.c",
        "print_codegen.c",
        "return_codegen.c",
        "runtime_call_codegen.c",
        "select_codegen.c",
        "selector_codegen.c",
        "start_codegen.c",
        "statement_codegen.c",
        "statement_codegen_internal.h",
        "static_data.c",
        "static_data.h",
        "switch_codegen.c",
        "variable_codegen.c",
    ],
    visibility = [
        "//src/compiler:__pkg__",
        "//tests/unit/codegen:__pkg__",
    ],
    deps = [
        ":alloc",
        ":arc_locals",
        ":binary_ops",
        ":call_arguments",
        ":cfctx",
        ":codegen_context",
        ":coerce",
        ":constant_strings",
        ":defer_frame",
        ":element_access",
        ":equality",
        ":error_unions",
        ":escape_prepass",
        ":evaluation_order",
        ":extern_decl",
        ":function_frame",
        ":function_values",
        ":generic_instance",
        ":instance_names",
        ":interfaces",
        ":local_slots",
        ":map_key",
        ":map_slots",
        ":nil_check",
        ":no_heap",
        ":nullable",
        ":package_values",
        ":release_calls",
        ":scope_exit",
        ":symbols",
        ":type_mapping",
        ":value_scope",
        ":values",
        ":wasm",
        "//include:block_escape_h",
        "//include:c_abi_h",
        "//include:codegen_h",
        "//include:comptime_h",
        "//include:embedding_h",
        "//include:extern_codegen_h",
        "//include:freestanding_h",
        "//include:init_functions_h",
        "//include:local_escape_h",
        "//include:object_layout_h",
        "//include:param_escape_h",
        "//include:qir_sim_limits_h",
        "//include:release_decision_h",
        "//include:shim_signatures_h",
        "//include:types_h",
        "//src/ast",
        "//src/comptime",
        "//src/errors",
        "//src/parser",
        "//src/types:c_abi",
        "//src/types:const_fold",
        "//src/types:frontend",
        "//src/types:untyped_const",
        "//third_party/llvm:llvm_c",
    ],
)

# The src-scanning probe gates (task 14) read these as FILES: alloc_doors
# greps every .c and .h for a raw strdup, doc_claims counts /proc/self/exe
# sites, and two others compile a named handful with a shell C compiler.
# A glob does not cross a package boundary, so each package names its own.
# allow_empty: most of these ten packages hold only .c files at top level --
# their headers live in include/ -- so the "*.h" half of the pattern matches
# nothing, and the default empty-glob error would otherwise block the build.
filegroup(
    name = "probe_sources",
    srcs = glob(["*.c", "*.h"], allow_empty = True),
    visibility = ["//tests/probes:__pkg__"],
)
