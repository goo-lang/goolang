load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:defs.bzl", "goo_cc_library")
load("//tools/san:goo_san.bzl", "RUNTIME_COPTS")

# EVERY TARGET HERE TAKES RUNTIME_COPTS. It optimises the code. It leaves the sanitizer code
# in under --config=asan and --config=ubsan, and takes it out (with
# -fno-sanitize=all) under every other config, tsan included. A target without
# it would be instrumented under tsan, and each compiled Goo program would then
# fail to link: the host gcc brings no tsan runtime. tools/san/goo_san.bzl has
# the link side.

# src/runtime is 12 files and 21 inter-file edges. Measured with nm on the built
# objects, 2026-08-30: only FIVE of them are in a cycle. The other seven were
# acyclic all along, and the two coarse targets below were the only thing
# hiding it. Nothing in this commit changes a line of C.
#
#   cycle    concurrency, deadlock, platform, runtime, sync
#   acyclic  arena, channels, io, sync_shim, testing, time_shim
#   defer.c  is in core since #528: goo_panic runs the defer chain, and defer.c
#            calls goo_free, so the two files are one cycle
#
# The edges, so the deps below are checkable rather than trusted:
#
#   arena      -> core                goo_panic, goo_zerobase
#   channels   -> core                the sync, concurrency, runtime and
#                                     platform families
#   sync_shim  -> core                the goo_mutex and goo_waitgroup families
#   confirmed  -> core                goo_mutex_once
#   testing    -> confirmed, core     goo_exit
#   time_shim  -> channels, core      goo_chan_*, goo_platform_*, goo_go
#   io         -> nothing at all      a true leaf
#
# ONE LIST, used by both the aggregate target and the archive genrule below.
# Two lists would drift, and a runtime archive missing an object fails at the
# link of every compiled Goo program rather than here.
RUNTIME_UNITS = [
    ":arena",
    ":channels",
    ":confirmed",
    ":core",
    ":qir_sim",
    ":qsim",
    ":sync_shim",
    ":testing",
    ":time_shim",
]

# The files of a program. :runtime does not have them, because only an archive names
# the body of goo_file.h.
FILE_UNITS = [
    ":file_posix",
    ":file_table",
    ":file_wait",
    ":io",
    ":os_error",
    ":os_file",
]

# The files that //tests/unit/runtime plants defects in (tools/goo_defect.bzl).
exports_files(
    [
        "concurrency.c",
        "confirmed.c",
        "file_posix.c",
        "file_table.c",
        "file_wait.c",
        "io.c",
        "os_error.c",
        "os_file.c",
    ],
    visibility = ["//tests/unit/runtime:__pkg__"],
)

# Private sibling header. In Make this is invisible: #include "platform.h"
# resolves relative to the including file, so it is never declared anywhere.
# Bazel stages only declared inputs, so it is a target -- six files include it.
cc_library(
    name = "platform_h",
    hdrs = ["platform.h"],
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = ["//include:goo_os_h"],
)

# The five files that genuinely call each other. runtime -> deadlock ->
# concurrency -> runtime is the loop, with sync and platform joined to it.
#
# I MEASURED THE CUT AND DID NOT TAKE IT. Exactly six symbols from runtime.c
# are reached by the rest of the package -- goo_alloc, goo_free, goo_realloc,
# goo_panic, goo_zerobase and goo_exit. Extracting them would cut
# concurrency -> runtime, sync -> runtime and platform -> runtime, leaving a
# three-file cycle and freeing runtime.c and platform.c.
#
# It is not clean. goo_alloc and goo_free are written against the ARC object
# header, whose two static inline helpers -- goo_obj_headerless and
# goo_obj_header -- are used at more sites in runtime.c by goo_retain and
# goo_release, which would stay. Extracting the allocator therefore means
# extracting reference counting with it: about 320 lines, and the most
# safety-critical code in the project.
#
# That is a defensible refactor -- "the ARC core" is a real unit -- but it is
# not a build-graph change, and it needs the ARC measurement harness
# (docs/adr/0005-measurements) rather than the golden suite alone. Do not
# start it as a side effect of tidying targets.
goo_cc_library(
    name = "core",
    visibility = ["//tests/unit/runtime:__pkg__"],
    # goo_os_posix.c is the seam's production side (deterministic-simulation
    # task 1): the mutex, condvar, thread and clock functions that moved out
    # of sync.c and platform.c, which is why it joins the cycle with them.
    srcs = [
        "concurrency.c",
        "deadlock.c",
        "defer.c",
        "float_format.c",
        "goo_os_posix.c",
        "platform.c",
        "runtime.c",
        "sync.c",
    ],
    copts = RUNTIME_COPTS,
    linkopts = [
        "-lm",
        "-pthread",
    ],
    deps = [
        ":platform_h",
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "arena",
    srcs = ["arena.c"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "channels",
    srcs = ["channels.c"],
    copts = RUNTIME_COPTS,
    deps = [
        ":core",
        ":platform_h",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "sync_shim",
    srcs = ["sync_shim.c"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        ":platform_h",
        "//include:runtime_h",
    ],
)

cc_library(
    name = "confirmed_h",
    hdrs = ["confirmed.h"],
    visibility = [
        "//src/runtime/sim:__pkg__",
        "//tests/unit/runtime:__pkg__",
    ],
    deps = ["//include:runtime_h"],
)

goo_cc_library(
    name = "confirmed",
    srcs = ["confirmed.c"],
    copts = RUNTIME_COPTS,
    visibility = [
        "//src/runtime/sim:__pkg__",
        "//tests/unit/runtime:__pkg__",
    ],
    deps = [
        ":confirmed_h",
        ":core",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "testing",
    srcs = ["testing.c"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":confirmed",
        ":confirmed_h",
        ":core",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "time_shim",
    srcs = ["time_shim.c"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":channels",
        ":core",
        ":platform_h",
        "//include:runtime_h",
    ],
)

# The state-vector kernel of the Goo package qsim. ONE object serves both
# archives: it draws only through goo_os_random_u64() and reports through
# goo_os_trace_note(), and the seam supplies each in the production and the
# simulator build. So it is in RUNTIME_UNITS and needs no GOO_SIM_BUILD copy.
goo_cc_library(
    name = "qsim",
    srcs = ["qsim.c"],
    copts = RUNTIME_COPTS,
    linkopts = ["-lm"],
    visibility = ["//tests/unit:__pkg__"],
    deps = [
        ":core",
        "//include:goo_os_h",
        "//include:qsim_h",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "qir_sim",
    srcs = ["qir_sim.c"],
    copts = RUNTIME_COPTS,
    deps = [
        ":core",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
    linkopts = ["-lm"],
    visibility = ["//tests/unit/runtime:__pkg__"],
)

# The same file for the simulator's archive: its measurement draws go through
# goo_os_random_u64() (GOO_SIM_BUILD), so the run's seed fixes them. Only
# :goo_runtime_sim_archive names it, in place of :qir_sim.
goo_cc_library(
    name = "qir_sim_sim",
    srcs = ["qir_sim.c"],
    local_defines = ["GOO_SIM_BUILD"],
    copts = RUNTIME_COPTS,
    deps = [
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
    linkopts = ["-lm"],
)

# far_transport.c is the one runtime file that needs NNG. It stays out of
# RUNTIME_UNITS (and so out of :runtime) because RUNTIME_SRCS excludes it and
# //tests/unit/runtime:obj_header_test must not need NNG. The archive genrule
# below names it, and names @nng//:nng, so the archive carries NNG's objects the
# way the Makefile's `addlib` does.
goo_cc_library(
    name = "far_transport",
    srcs = ["far_transport.c"],
    copts = RUNTIME_COPTS,
    visibility = [
        "//tests/runtime:__pkg__",
        "//tests/unit/runtime:__pkg__",
    ],
    deps = [
        ":core",
        "//include:runtime_h",
        "@nng//:nng",
    ],
)

# io.c is in the archive and NOT in the Makefile's RUNTIME_SRCS, which is why
# it sits outside RUNTIME_UNITS and is named separately by the genrule.
#
# IT STOPPED BEING A LEAF on 2026-08-30. io.c used to allocate every returned
# string with plain malloc, which reached nothing in this package. It now uses
# goo_alloc, because a string handed to Goo code must carry an ARC object
# header or goo_free will release a pointer 16 bytes before the block. That
# edge to :core is real, and the link named it the moment the change landed.
goo_cc_library(
    name = "io",
    srcs = ["io.c"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        ":file_posix",
        "//include:goo_file_h",
        "//include:runtime_h",
    ],
)

# The handles of open files, above goo_file.h. It names no body: the archive brings
# one, and the unit test is one.
goo_cc_library(
    name = "file_table",
    srcs = ["file_table.c"],
    hdrs = ["file_table.h"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        ":file_posix",
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

# The same file for file_generation_test: a slot has 4 generations, so the test can
# reach the last one.
goo_cc_library(
    name = "file_table_4_generations",
    testonly = True,
    srcs = ["file_table.c"],
    hdrs = ["file_table.h"],
    copts = RUNTIME_COPTS,
    local_defines = ["GENERATION_MAX=3U"],
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "os_error",
    srcs = ["os_error.c"],
    hdrs = ["os_error.h"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        "//include:runtime_h",
    ],
)

goo_cc_library(
    name = "os_file",
    srcs = ["os_file.c"],
    copts = RUNTIME_COPTS,
    visibility = ["//tests/unit/runtime:__pkg__"],
    deps = [
        ":core",
        ":file_posix",
        ":file_table",
        ":os_error",
        "//include:goo_file_h",
        "//include:runtime_h",
    ],
)

# The files of the real computer, behind goo_file.h. A test that defines the functions of
# goo_file.h itself gets its own ones: the linker then takes nothing from here.
goo_cc_library(
    name = "file_posix",
    srcs = ["file_posix.c"],
    copts = RUNTIME_COPTS,
    deps = [
        ":core",
        ":file_wait",
        ":file_wait_h",
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

# Apart from the code, for a test that compiles its own copy of file_wait.c.
cc_library(
    name = "file_wait_h",
    hdrs = ["file_wait.h"],
    visibility = [
        "//src/runtime/sim:__pkg__",
        "//tests/unit/runtime:__pkg__",
    ],
)

# The wait of a call on a file, for file_posix and for the simulated disk.
goo_cc_library(
    name = "file_wait",
    srcs = ["file_wait.c"],
    copts = RUNTIME_COPTS,
    visibility = [
        "//src/runtime/sim:__pkg__",
        "//tests/unit/runtime:__pkg__",
    ],
    deps = [
        ":core",
        ":file_wait_h",
        "//include:goo_file_h",
        "//include:goo_os_h",
        "//include:runtime_h",
    ],
)

# The files of the Makefile's RUNTIME_SRCS, as an aggregate. FILE_UNITS and
# far_transport.c are not in it, because RUNTIME_SRCS excludes them and this
# target must match what $(RUNTIME_LIB) contains. Consumers: obj_header_test,
# default_thread_count_test (goo_default_thread_count lives in concurrency.c)
# and the simulator targets of //tests/sim, which link these same eight
# libraries instead of a second copy of the runtime sources.
cc_library(
    name = "runtime",
    visibility = [
        "//tests/concurrency:__pkg__",
        "//tests/sim:__pkg__",
        "//tests/unit/runtime:__pkg__",
    ],
    deps = RUNTIME_UNITS,
)


# The runtime archive under the name the compiler expects, so it can be handed
# over with GOO_RUNTIME.
#
# A COPY, not a rebuild. The plan called for an explicit `ar -D rcs` to
# guarantee determinism, and that was wrong on both counts. Bazel's own archive
# is already deterministic -- it links with ZERO_AR_DATE=1, and every member
# reads uid 0, gid 0, epoch 0, which is exactly what archive-determinism-probe
# asserts. And `ar rcs out.a in.a` would have added the input archive as a
# MEMBER rather than extracting its objects, producing a nested archive that
# links nothing.
#
# The Makefile's recipe additionally does `addlib` on libnng.a, and so does the
# genrule below, with @nng//:nng in place of libnng.a. far_transport.c is OUT of
# RUNTIME_UNITS (it needs NNG) and is named by the genrule next to it, so the
# archive holds the runtime objects of RUNTIME_OBJS plus NNG's 89.
#
# Measured 2026-11-28: the global symbol set (nm --defined-only, LC_ALL=C) of
# this archive equals the Makefile's, and the golden suite passes in full,
# including far_shim_probe and the eight lanes_* fixtures that reach NNG.
#
# :runtime_full is GONE. It was an aggregate with no consumers once the genrule
# started naming RUNTIME_UNITS directly -- `bazel query rdeps(//..., it)`
# returned nothing, against a positive control on :runtime that returned
# obj_header_test.
genrule(
    name = "goo_runtime_archive",
    srcs = RUNTIME_UNITS + FILE_UNITS + [":far_transport", "@nng//:nng"],
    outs = ["libgoo_runtime.a"],
    # A MERGE, not a copy. It used to copy one 12-object archive, which stopped
    # working the moment the package was split: an aggregate cc_library has no
    # srcs of its own, so its own .a is empty and the copy would have produced
    # an archive that links nothing.
    #
    # `ar rcs out.a in.a` is still wrong for the reason the old comment gave --
    # it adds the input archive as a MEMBER and nests it. So each input is
    # MERGED with addlib, which keeps same-named members.
    #
    # -D is deterministic mode: zero uid, gid and mtime on every member. Bazel's
    # own archives already have that, and archive-determinism-probe asserts it,
    # so stating it here keeps the property true of the merge as well as of the
    # inputs. Member ORDER is the order of srcs, so it is deterministic too.
    cmd = """
root=$$PWD
# addlib, not `ar x`: libnng.a holds SIX pairs of members with the same name
# (idhash, options, pair, sockfd, tcp, websocket), and `ar x` extracts the
# second of a pair over the first, silently dropping a translation unit. The
# Makefile's recipe uses addlib for the same reason, and addlib keeps both.
{
  echo "create $$root/$@"
  for f in $(SRCS); do
    case $$f in *.a) echo "addlib $$root/$$f" ;; esac
  done
  echo "save"
  echo "end"
} | ar -D -M
""",
    visibility = ["//visibility:public"],
)

# The simulator's runtime archive, for `goo --sim`: the production runtime
# objects minus goo_os_posix, far_transport and file_posix, plus the units of
# //src/runtime/sim. The same object set as the Makefile's SIM_RUNTIME_OBJS plus
# sim_main.o. sim_far, a model of the network, takes the place of far_transport,
# so NNG is not here. sim_disk, a simulated disk, takes the place of file_posix. goo_os_posix.o is deleted from :core's archive because sim_os.o
# defines every symbol it defines, and keeping both would be a duplicate.
# Members keep the order of srcs, and -D zeroes uid, gid and mtime, as above.
genrule(
    name = "goo_runtime_sim_archive",
    srcs = [u for u in RUNTIME_UNITS if u != ":qir_sim"] + [u for u in FILE_UNITS if u != ":file_posix"] + [
        ":qir_sim_sim",
        "//src/runtime/sim:sim_sched",
        "//src/runtime/sim:sim_os",
        "//src/runtime/sim:sim_far",
        "//src/runtime/sim:sim_disk",
        "//src/runtime/sim:disk_data",
        "//src/runtime/sim:disk_names",
        "//src/runtime/sim:disk_stop",
        "//src/runtime/sim:sim_main",
    ],
    outs = ["libgoo_runtime_sim.a"],
    cmd = """
root=$$PWD
{
  echo "create $$root/$@"
  for f in $(SRCS); do
    case $$f in *.a) echo "addlib $$root/$$f" ;; esac
  done
  echo "delete goo_os_posix.pic.o"
  echo "save"
  echo "end"
} | ar -D -M
""",
    visibility = ["//visibility:public"],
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
