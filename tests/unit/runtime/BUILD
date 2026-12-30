load("//tests/unit/runtime:confirmed_defects.bzl", "CONFIRMED_DEFECTS")
load("//tests/unit/runtime:file_defects.bzl", "FILE_CALL_DEFECTS", "FILE_ERROR_DEFECTS", "FILE_TABLE_DEFECTS", "FILE_WAIT_DEFECTS", "LAST_GENERATION_DEFECTS", "OLD_KERNEL_DEFECTS", "OS_ERROR_DEFECTS", "OS_FILE_DEFECTS", "READY_ORDER_DEFECTS", "SCHEDULER_DEFECTS")
load("//tools:defs.bzl", "goo_cc_test")
load("//tools:goo_defect.bzl", "goo_defect_tests")
load("//tools/san:goo_san.bzl", "PARKING_TEST_COPTS", "RUNTIME_COPTS")

# The first suite ported, because it is the only one the Makefile already links
# narrowly: obj_header_test takes $(RUNTIME_LIB), where every other suite takes
# $(SRC_OBJS), the whole tree. Its dependency set is stated, not discovered.
goo_cc_test(
    name = "obj_header_test",
    size = "small",
    srcs = ["obj_header_test.c"],
    # The race rows start threads. Measured 2026-12-07: 0.30 s of CPU in 0.05 s
    # of wall time, so 6 CPUs at peak, and 24 clone calls.
    tags = ["cpu:6"],
    deps = [
        "//include:runtime_h",
        "//src/runtime",
        "//tests/unit:goo_check",
    ],
)

# The first suite to name //src/runtime:arena. Before the runtime package was
# split, arena.c was one of twelve files in a single target and no test could
# name it, which is why 134 lines of allocator with four exported functions had
# none.
#
# The dependency list is two names plus the header. :arena pulls :core
# transitively for goo_panic and goo_zerobase, which arena.c genuinely uses.
goo_cc_test(
    name = "arena_test",
    size = "small",
    srcs = ["arena_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:arena",
        "//tests/unit:goo_check",
    ],
)

# The runtime defer chain (include/runtime.h). It is in //:verify_core.
#
# RUN THIS UNDER --config=valgrind AS WELL. goo_defer_run frees each heap env
# and the grown entries array, and nothing in-process can observe that
# without an allocation-interception harness this repo does not have. A run
# that stopped freeing shows up under valgrind as a leak and here as nothing.
# The suite allocates every heap env with goo_alloc so that check is meaningful.
goo_cc_test(
    name = "defer_test",
    size = "small",
    srcs = ["defer_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:core",
        "//tests/unit:goo_check",
    ],
)

goo_cc_test(
    name = "io_test",
    size = "small",
    srcs = ["io_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:io",
        "//src/runtime:os_file",
        "//tests/unit:goo_check",
    ],
)

_FILE_TEST_LINKOPTS = [
    "-Wl,--wrap=fsync",
    "-Wl,--wrap=open",
    "-Wl,--wrap=preadv2",
    "-Wl,--wrap=pwrite",
    "-Wl,--wrap=read",
    "-Wl,--wrap=uname",
    "-Wl,--wrap=write",
]

# The wraps rewrite the calls of io.c and file_posix.c, so the link is static. The
# rows make about 400 threads that wait.
_OLD_KERNEL_DEFINES = [
    "KERNEL_IS_OLD=true",
    "KERNEL_RELEASE=\\\"5.10.0\\\"",
]

goo_cc_test(
    name = "file_test",
    size = "small",
    srcs = ["file_test.c"],
    # Its goroutines park, as in //tests/concurrency.
    copts = ["-fno-sanitize=thread"] + PARKING_TEST_COPTS,
    linkopts = _FILE_TEST_LINKOPTS,
    linkstatic = True,
    deps = [
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
        "//src/runtime:core",
        "//src/runtime:io",
        "//src/runtime:os_file",
        "//tests/unit:goo_check",
    ],
)

goo_cc_test(
    name = "file_old_kernel_test",
    size = "small",
    srcs = ["file_test.c"],
    # Its goroutines park, as in //tests/concurrency.
    copts = ["-fno-sanitize=thread"] + PARKING_TEST_COPTS,
    linkopts = _FILE_TEST_LINKOPTS,
    linkstatic = True,
    local_defines = _OLD_KERNEL_DEFINES,
    deps = [
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
        "//src/runtime:core",
        "//src/runtime:io",
        "//src/runtime:os_file",
        "//tests/unit:goo_check",
    ],
)

_OS_FILE_DEPS = [
    "//include:goo_file_h",
    "//include:runtime_h",
    "//src/runtime:core",
    "//src/runtime:file_table",
    "//src/runtime:os_error",
    "//src/runtime:os_file",
    "//tests/unit:goo_check",
]

goo_cc_test(
    name = "os_file_test",
    size = "small",
    srcs = ["os_file_test.c"],
    copts = PARKING_TEST_COPTS,
    deps = _OS_FILE_DEPS,
)

goo_cc_test(
    name = "file_table_test",
    size = "small",
    srcs = ["file_table_test.c"],
    deps = [
        "//include:goo_file_h",
        "//src/runtime:file_table",
        "//tests/unit:goo_check",
    ],
)

goo_cc_test(
    name = "file_generation_test",
    size = "small",
    srcs = ["file_generation_test.c"],
    deps = [
        "//include:goo_file_h",
        "//src/runtime:file_table_4_generations",
        "//tests/unit:goo_check",
    ],
)

# Defects of the file calls, planted one at a time (tools/goo_defect.bzl).
_FILE_TEST_DEPS = [
    "//include:goo_file_h",
    "//include:goo_os_h",
    "//include:runtime_h",
    "//src/runtime:core",
    "//src/runtime:file_wait_h",
    "//src/runtime:io",
    "//src/runtime:os_file",
    "//src/runtime:platform_h",
    "//tests/unit:goo_check",
]

_FILE_TABLE_DEPS = [
    "//include:goo_file_h",
    "//include:goo_os_h",
    "//include:runtime_h",
    "//src/runtime:core",
    "//src/runtime:file_table",
    "//tests/unit:goo_check",
]

_READY_ORDER_DEPS = [
    "//include:goo_os_h",
    "//include:runtime_h",
    "//src/runtime:core",
    "//tests/unit:goo_check",
]

goo_cc_test(
    name = "ready_order_test",
    size = "small",
    srcs = ["ready_order_test.c"],
    # Its goroutines park, as in //tests/concurrency.
    copts = ["-fno-sanitize=thread"] + PARKING_TEST_COPTS,
    linkstatic = True,
    deps = _READY_ORDER_DEPS,
)

goo_defect_tests(
    name = "ready_order_defect",
    src = "//src/runtime:concurrency.c",
    copts = RUNTIME_COPTS,
    defects = READY_ORDER_DEFECTS,
    program = "ready_order_test.c",
    # These two are for concurrency.c, which the target compiles too.
    deps = _READY_ORDER_DEPS + [
        "//include:goo_file_h",
        "//src/runtime:platform_h",
    ],
)

[
    goo_defect_tests(
        name = name,
        src = "//src/runtime:" + src,
        copts = RUNTIME_COPTS,
        defects = defects,
        linkopts = _FILE_TEST_LINKOPTS,
        program = "file_test.c",
        deps = _FILE_TEST_DEPS,
    )
    for name, src, defects in [
        ("file_call_defect", "file_posix.c", FILE_CALL_DEFECTS),
        ("file_wait_defect", "file_wait.c", FILE_WAIT_DEFECTS),
        ("scheduler_defect", "concurrency.c", SCHEDULER_DEFECTS),
    ]
]

goo_defect_tests(
    name = "old_kernel_defect",
    src = "//src/runtime:file_posix.c",
    copts = RUNTIME_COPTS,
    defects = OLD_KERNEL_DEFECTS,
    linkopts = _FILE_TEST_LINKOPTS,
    local_defines = _OLD_KERNEL_DEFINES,
    program = "file_test.c",
    deps = _FILE_TEST_DEPS,
)

goo_defect_tests(
    name = "file_error_defect",
    src = "//src/runtime:file_posix.c",
    copts = RUNTIME_COPTS,
    defects = FILE_ERROR_DEFECTS,
    program = "io_test.c",
    deps = _FILE_TEST_DEPS,
)

[
    goo_defect_tests(
        name = name,
        src = "//src/runtime:" + src,
        copts = RUNTIME_COPTS,
        defects = defects,
        program = "os_file_test.c",
        deps = _OS_FILE_DEPS,
    )
    for name, src, defects in [
        ("os_error_defect", "os_error.c", OS_ERROR_DEFECTS),
        ("os_file_defect", "os_file.c", OS_FILE_DEFECTS),
    ]
]

goo_defect_tests(
    name = "file_table_defect",
    src = "//src/runtime:file_table.c",
    copts = RUNTIME_COPTS,
    defects = FILE_TABLE_DEFECTS,
    program = "file_table_test.c",
    deps = _FILE_TABLE_DEPS,
)

goo_defect_tests(
    name = "last_generation_defect",
    src = "//src/runtime:file_table.c",
    copts = RUNTIME_COPTS,
    defects = LAST_GENERATION_DEFECTS,
    local_defines = ["GENERATION_MAX=3U"],
    program = "file_generation_test.c",
    deps = _FILE_TABLE_DEPS,
)

goo_cc_test(
    name = "print_test",
    size = "small",
    srcs = ["print_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:core",
        "//tests/unit:goo_check",
    ],
)

# The map runtime against a plain model: random operations, the iteration order,
# and changes in a range loop. The sanitizer configs run it too.
goo_cc_test(
    name = "map_test",
    size = "small",
    srcs = ["map_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:core",
        "//tests/unit:goo_check",
    ],
)

goo_cc_test(
    name = "sync_shim_test",
    size = "small",
    srcs = ["sync_shim_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:sync_shim",
        "//tests/unit:goo_check",
    ],
)

goo_cc_test(
    name = "testing_test",
    size = "small",
    srcs = ["testing_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:testing",
        "//tests/unit:goo_check",
    ],
)

goo_cc_test(
    name = "time_shim_test",
    size = "small",
    srcs = ["time_shim_test.c"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:time_shim",
        "//tests/unit:goo_check",
    ],
)

# Proof that the use-after-free detector detects. `//examples:test_golden_poison`
# runs 495 fixtures with GOO_ARC_POISON=1, which is a statement about the
# fixtures, not about the mechanism -- a poison that never wrote a byte would
# give the same 495. This suite makes the mechanism the thing under test, by
# reading the same freed block with the poison off and on and asserting the two
# readings differ.
goo_cc_test(
    name = "poison_test",
    size = "small",
    srcs = ["poison_test.c"],
    # This suite reads freed memory deliberately, to observe what a
    # use-after-free observes. That IS the defect asan reports, so the two
    # cannot both run. The sanitizer configs filter this tag out.
    tags = ["nosan"],
    deps = [
        "//include:runtime_h",
        "//src/runtime:core",
        "//tests/unit:goo_check",
    ],
)

# The values of crash.Confirm, which a stop of a simulated test must not lose.
_CONFIRMED_TEST_DEPS = [
    "//include:goo_os_h",
    "//include:runtime_h",
    "//src/runtime:confirmed_h",
    "//src/runtime:core",
    "//tests/unit:goo_check",
]

goo_cc_test(
    name = "confirmed_test",
    size = "small",
    srcs = ["confirmed_test.c"],
    deps = _CONFIRMED_TEST_DEPS + ["//src/runtime:confirmed"],
)

goo_defect_tests(
    name = "confirmed_defect",
    src = "//src/runtime:confirmed.c",
    copts = RUNTIME_COPTS,
    defects = CONFIRMED_DEFECTS,
    program = "confirmed_test.c",
    deps = _CONFIRMED_TEST_DEPS,
)
