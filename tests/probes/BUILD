load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_corpus_results", "goo_expect_probe", "goo_reject_probe", "goo_script_probe")
load("//tools:goo_valgrind.bzl", "goo_valgrind_probe")

# The probe census must stay current: it decides which macro each of the 186
# probe gates gets, so a stale copy silently mis-routes probes.
#
# The census reads the Makefile through awk (tools/parity.sh --list-make-gates
# and tools/probe_census.sh), with no nested bazel: the bazel query in parity.sh
# is `list_bazel_tests`, which the census does not call. So this target runs in
# the sandbox. (It was tagged manual and no-sandbox on the belief that it did.)
# The name is the gate's name, so that parity.sh maps it.
sh_test(
    name = "census_current_probe",
    size = "small",
    srcs = ["census_current.sh"],
    # examples: the census calls a gate "golden" when examples/<name>.expected.txt exists.
    data = [
        "census.txt",
        "//:Makefile",
        "//examples:all_fixtures",
        "//tools:parity.sh",
        "//tools:probe_census.sh",
    ],
)


# generated.bzl must stay current. It holds the probe targets DERIVED from the
# Makefile's own probe recipes, and its header says "do not edit" -- nothing
# enforced that, so a hand edit would have survived and the derivation would
# have become a snapshot in silence.
#
# The generator reads Makefile and census.txt through awk, with no nested bazel
# to deadlock on the output-base lock. tests/probes/targets_current_selftest
# proves it can go red. The name is the gate's name (targets-current-probe), so
# that parity.sh maps it.
sh_test(
    name = "targets_current_probe",
    size = "small",
    srcs = ["targets_current.sh"],
    data = [
        "census.txt",
        "generated.bzl",
        "//:Makefile",
        "//tools:gen_probe_targets.py",
    ],
)

load(":generated.bzl", "generated_probes")

# The fixture-shaped probes that the generator can read, emitted by
# tools/gen_probe_targets.py. It omits the others with a printed reason (see
# its header), and those are written by hand below. A count here goes stale.
generated_probes()


# Task 14, the script-backed gates. The EXEMPLAR: every other one copies this
# shape. The script is the assertion, so there is nothing to generate -- only
# the COMPILER contract to satisfy.
goo_script_probe(
    name = "exit_code_probe",
    script = "//:scripts/exit_code_probe.sh",
)

# Task 14: the script-backed gates that a sandbox can run.
goo_script_probe(
    name = "lexer_keyword_probe",
    script = "//:scripts/lexer_keyword_probe.sh",
)
goo_script_probe(
    name = "link_flags_probe",
    # It tests the default linker, gcc.
    plain_runtime = True,
    script = "//:scripts/link_flags_probe.sh",
)

# The hermetic link recipe: the pinned clang, lld and glibc 2.39 sysroot link a
# Goo program through --linker/--link-flag, and the linker's --trace proves
# every C start file and shared library came from the sysroot.
goo_script_probe(
    name = "hermetic_link_probe",
    script = "//:scripts/hermetic_link_probe.sh",
    data = [
        "@llvm_sysroot//sysroot",
        "@llvm_toolchain_llvm//:bin/clang",
        "@llvm_toolchain_llvm//:bin/ld.lld",
        "@llvm_toolchain_llvm//:bin/lld",
        "//goostd:files",
    ],
    env = {
        "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
        "HERMETIC_SYSROOT": "$(rootpath @llvm_sysroot//sysroot)",
    },
)

# Goo-0 (ADR 0008): the subset checker accepts the conformance program and the
# walking skeleton and refuses each reject fixture for its named reason; the
# skeleton's IR, through the pinned clang, links against the runtime and runs;
# and the same IR calling a missing runtime symbol fails to link.
goo_script_probe(
    name = "goo0_probe",
    # The script links the archive with gcc.
    plain_runtime = True,
    script = "//:scripts/goo0_probe.sh",
    data = [
        "//:goo0_sources",
        "//goostd:files",
        "//tools:goo0_subset.py",
        "@llvm_toolchain_llvm//:bin/clang",
    ],
    env = {
        "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
    },
)

goo_script_probe(
    name = "goo0_selftest",
    size = "small",
    script = "//:scripts/goo0_probe.sh",
    args = ["--self-test"],
    data = [
        "//:goo0_sources",
        "//tools:goo0_subset.py",
        "@llvm_toolchain_llvm//:bin/clang",
    ],
    env = {
        "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
    },
)

# The stage-1 compiler, written in Goo-0 and built by the C compiler, one
# stage at a time. The lexer: its token stream equals go/scanner's goldens, and
# every lexer reject is refused.
#
# Each of the four stage gates is a family of its own in tools/families.tsv
# ("goo0 stage 1 (lexer)" and so on). family_parity refuses a control that
# turns another target of the SAME family red, and no control of a stage can
# be that specific: every stage1/*.goo is in the corpus of every stage, so an
# edit to one changes a golden of all three dumps, and a defect in one stage
# reaches each later stage. A new stage gate needs its own family as well.
goo_script_probe(
    name = "goo0_lexer_probe",
    script = "//:scripts/goo0_stage1_probe.sh",
    args = ["--stage", "tokens"],
    data = [
        "//:goo0_sources",
        "//:goo0_stage1_files",
        "//goostd:files",
        "//tools:goo0_subset.py",
    ],
)

# The parser: its syntax tree equals go/parser's goldens, node for node with
# go/ast's positions, and every parse reject is refused.
goo_script_probe(
    name = "goo0_parser_probe",
    script = "//:scripts/goo0_stage1_probe.sh",
    args = ["--stage", "ast"],
    data = [
        "//:goo0_sources",
        "//:goo0_stage1_files",
        "//goostd:files",
        "//tools:goo0_subset.py",
    ],
)

# The checker: what it decides about each package (every name's object, every
# expression's type, mode and constant value) equals go/types' goldens, and
# every type reject is refused.
goo_script_probe(
    name = "goo0_checker_probe",
    script = "//:scripts/goo0_stage1_probe.sh",
    args = ["--stage", "types"],
    data = [
        "//:goo0_sources",
        "//:goo0_stage1_files",
        "//goostd:files",
        "//tools:goo0_subset.py",
    ],
)

# The emitter: each program in tests/goo0/run/, built by stage 1 (its IR
# through the pinned clang) at -O0 and -O2, gives its committed result and
# bin/goo's build's result.
goo_script_probe(
    name = "goo0_emitter_probe",
    # The script links the archive with gcc.
    plain_runtime = True,
    script = "//:scripts/goo0_emit_probe.sh",
    data = [
        "//:goo0_stage1_files",
        "//goostd:files",
        "@llvm_toolchain_llvm//:bin/clang",
    ],
    env = {
        "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
    },
)

goo_script_probe(
    name = "goo0_emitter_selftest",
    size = "small",
    script = "//:scripts/goo0_emit_probe.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# ADR 0008's memory bound: every stage of stage 1, run over stage 1's own
# source, peaks at or under 200 MB.
goo_script_probe(
    name = "goo0_rss_probe",
    script = "//:scripts/goo0_rss_probe.sh",
    data = [
        "//:goo0_stage1_files",
        "//goostd:files",
    ],
)

goo_script_probe(
    name = "goo0_rss_selftest",
    script = "//:scripts/goo0_rss_probe.sh",
    args = ["--self-test"],
)

# One self-test serves all three: the stages share every check.
goo_script_probe(
    name = "goo0_lexer_selftest",
    size = "small",
    script = "//:scripts/goo0_stage1_probe.sh",
    args = ["--self-test"],
    # The self-test drives a fake stage 1 over canned files: no compiler.
    needs_compiler = False,
)

# Canned --trace logs against a temporary sysroot: a host crt1.o, an empty
# trace, and a directory and a file symlink out of the sysroot must each turn
# check_trace red. No toolchain, so the verdict reads no machine state.
goo_script_probe(
    name = "hermetic_link_selftest",
    size = "small",
    script = "//:scripts/hermetic_link_probe.sh",
    args = ["--self-test"],
)
goo_script_probe(
    name = "nil_deref_probe",
    script = "//:scripts/nil_deref_probe.sh",
)

# --target-cpu reaches the backend: the haswell build of axpy uses ymm
# registers, the default and x86-64 builds do not, and a CPU LLVM cannot use
# is one diagnostic, never an LLVM fatal error. The disassembler is the PINNED
# llvm-objdump of the downloaded LLVM, so the verdict does not depend on a
# host binutils.
_TARGET_CPU_DATA = [
    "//tests/target_cpu:axpy.goo",
    "@llvm_toolchain_llvm//:bin/llvm-objdump",
]

_TARGET_CPU_ENV = {
    "OBJDUMP": "$(rootpath @llvm_toolchain_llvm//:bin/llvm-objdump)",
    "TARGET_CPU_FIXTURE": "$(rootpath //tests/target_cpu:axpy.goo)",
}

goo_script_probe(
    name = "target_cpu_probe",
    script = "//:scripts/target_cpu_probe.sh",
    data = _TARGET_CPU_DATA,
    env = _TARGET_CPU_ENV,
)

goo_script_probe(
    name = "target_cpu_selftest",
    script = "//:scripts/target_cpu_probe.sh",
    args = ["--self-test"],
    data = _TARGET_CPU_DATA,
    env = _TARGET_CPU_ENV,
)

# --arc-releases: each release has one number, and a range selects the ones that the compiler
# emits. The program has each of the nine kinds of release.
_RELEASE_RANGE_DATA = [
    "//goostd:files",
    "//tests/release_range:all_kinds.goo",
    "//tests/release_range:all_kinds.list",
]

_RELEASE_RANGE_ENV = {
    "RELEASE_RANGE_FIXTURE": "$(rootpath //tests/release_range:all_kinds.goo)",
    "RELEASE_RANGE_LIST": "$(rootpath //tests/release_range:all_kinds.list)",
}

goo_script_probe(
    name = "release_range_probe",
    script = "//:scripts/release_range_probe.sh",
    data = _RELEASE_RANGE_DATA,
    env = _RELEASE_RANGE_ENV,
)

goo_script_probe(
    name = "release_range_selftest",
    script = "//:scripts/release_range_probe.sh",
    args = ["--self-test"],
    data = _RELEASE_RANGE_DATA,
    env = _RELEASE_RANGE_ENV,
)

_RELEASE_SEARCH_DATA = [
    "//goostd:files",
    "//src/compiler:goo_wrong_release",
    "//src/runtime:goo_runtime_sim_archive",
    "//tests/release_range:all_kinds.goo",
    "//tests/release_range:in_package.goo",
    "//tests/release_range:large_array.goo",
    "//tests/release_range:one_release.goo",
    "//tests/release_range:sizes/size.go",
    "//tests/release_range:two_releases.goo",
    "//tools:go_compare.py",
    "//tools:go_compare_releases.py",
    "//tools:go_compare_shrink.py",
    "//tools:go_compare_slices.py",
]

_RELEASE_SEARCH_ENV = {
    "GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)",
    "RELEASE_SEARCH_DIR": "tests/release_range",
    "RELEASE_SEARCH_TOOL": "$(rootpath //tools:go_compare.py)",
    "WRONG_COMPILER": "$(rootpath //src/compiler:goo_wrong_release)",
}

# `go_compare.py releases` names the release, or the pair of releases, that makes a program
# fail. The second compiler has one wrong rule. Eleven searches run at the same time.
goo_script_probe(
    name = "release_search_probe",
    script = "//:scripts/release_search_probe.sh",
    data = _RELEASE_SEARCH_DATA,
    env = _RELEASE_SEARCH_ENV,
    # nosan: a sanitizer lane has no valgrind, and the search says nothing about the runtime.
    tags = ["nosan", "cpu:4", "requires-valgrind"],
)

goo_script_probe(
    name = "release_search_selftest",
    script = "//:scripts/release_search_probe.sh",
    args = ["--self-test"],
    data = _RELEASE_SEARCH_DATA,
    env = _RELEASE_SEARCH_ENV,
    tags = ["nosan", "cpu:4", "requires-valgrind"],
)

# `goo build --target`: the object links with a C program that has no libc, the program runs,
# and each program that needs a runtime is refused. The pinned clang and LLVM tools do
# the C part. The ARM and riscv64 programs run in qemu-arm and qemu-riscv64 (package
# qemu-user).
_FREESTANDING_DATA = [
    "//include:goo_freestanding.h",
    "//tests/freestanding:fixtures",
    "//tests/freestanding:frames.goo",
    # clang reads stddef.h and stdint.h from its own directory.
    "@llvm_toolchain_llvm//:include",
    "@llvm_toolchain_llvm//:bin/clang",
    "@llvm_toolchain_llvm//:bin/ld.lld",
    "@llvm_toolchain_llvm//:bin/lld",
    "@llvm_toolchain_llvm//:bin/llvm-nm",
    "@llvm_toolchain_llvm//:bin/llvm-readelf",
]

[goo_script_probe(
    name = "freestanding_" + name,
    size = "small",
    script = "//:scripts/freestanding_probe.sh",
    args = args,
    data = _FREESTANDING_DATA,
    # The object has no runtime and the compiler links nothing, so the wrapper that adds
    # --linker for a sanitizer does not fit. The compiler itself stays instrumented.
    plain_runtime = True,
    env = {
        "FREESTANDING_FIXTURE": "$(rootpath //tests/freestanding:frames.goo)",
        "FREESTANDING_HEADER": "$(rootpath //include:goo_freestanding.h)",
        "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
        "HERMETIC_LLD": "$(rootpath @llvm_toolchain_llvm//:bin/ld.lld)",
        "HERMETIC_NM": "$(rootpath @llvm_toolchain_llvm//:bin/llvm-nm)",
        "HERMETIC_READELF": "$(rootpath @llvm_toolchain_llvm//:bin/llvm-readelf)",
    },
) for name, args in [
    ("run_arm", ["run", "armv5te-none-eabi"]),
    ("run_i386", ["run", "i386-unknown-none-elf"]),
    ("run_riscv64", ["run", "riscv64-unknown-none-elf"]),
    ("refuse", ["refuse"]),
    ("selftest", ["--self-test"]),
]]

test_suite(
    name = "freestanding_probe",
    tests = [
        ":freestanding_refuse",
        ":freestanding_run_arm",
        ":freestanding_run_i386",
        ":freestanding_run_riscv64",
        ":freestanding_selftest",
    ],
)

# float32 and float64 cross extern "C" by value. CC_PROBE builds the C file: GCC, or the
# pinned clang under a sanitizer.
[goo_script_probe(
    name = "extern_c_float_" + name,
    size = "small",
    script = "//:scripts/extern_c_float_probe.sh",
    args = args,
    data = [
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/extern_c_float:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    needs_cc = True,
) for name, args in [
    ("run", ["run"]),
    ("sim", ["sim"]),
    ("selftest", ["--self-test"]),
]]

test_suite(
    name = "extern_c_float_probe",
    tests = [
        ":extern_c_float_run",
        ":extern_c_float_selftest",
        ":extern_c_float_sim",
    ],
)

# Every top-level examples/*.goo parses, except the deliberate rejects listed
# with a reason in tests/examples_parse/reject-allowlist.txt. 22 sketches that
# did not parse sat in examples/ unread by any gate until 2026-12-12.
goo_script_probe(
    name = "examples_parse_probe",
    script = "//:scripts/examples_parse_probe.sh",
    data = ["//tests/examples_parse:reject-allowlist.txt"],
)

goo_script_probe(
    name = "examples_parse_selftest",
    size = "small",
    script = "//:scripts/examples_parse_probe.sh",
    args = ["--self-test"],
    data = ["//tests/examples_parse:reject-allowlist.txt"],
)

# Task 8 batch 5: eight generated-source gates whose recipes are whole shell
# scripts (Makefile recipes deleted in the C2 commit). Each script holds every
# assertion of its recipe, and writes only under TEST_TMPDIR.
goo_script_probe(
    name = "emit_llvm_probe",
    script = "//:scripts/emit_llvm_probe.sh",
)
goo_script_probe(
    name = "emit_llvm_selftest",
    script = "//:scripts/emit_llvm_probe.sh",
    args = ["--self-test"],
)
goo_script_probe(
    name = "link_libs_probe",
    script = "//:scripts/link_libs_probe.sh",
)
goo_script_probe(
    name = "link_libs_selftest",
    script = "//:scripts/link_libs_probe.sh",
    args = ["--self-test"],
)
goo_script_probe(
    name = "link_spaces_probe",
    script = "//:scripts/link_spaces_probe.sh",
)
goo_script_probe(
    name = "link_spaces_selftest",
    script = "//:scripts/link_spaces_probe.sh",
    args = ["--self-test"],
)
goo_script_probe(
    name = "link_cleanup_probe",
    script = "//:scripts/link_cleanup_probe.sh",
)
goo_script_probe(
    name = "link_cleanup_selftest",
    script = "//:scripts/link_cleanup_probe.sh",
    args = ["--self-test"],
)
goo_script_probe(
    name = "opt_differs_probe",
    script = "//:scripts/opt_differs_probe.sh",
)
goo_script_probe(
    name = "opt_differs_selftest",
    script = "//:scripts/opt_differs_probe.sh",
    args = ["--self-test"],
)
goo_script_probe(
    name = "run_exit_probe",
    script = "//:scripts/run_exit_probe.sh",
    data = ["//goostd:files"],
)
goo_script_probe(
    name = "run_exit_selftest",
    script = "//:scripts/run_exit_probe.sh",
    args = ["--self-test"],
    data = ["//goostd:files"],
)
goo_script_probe(
    name = "subcommand_probe",
    script = "//:scripts/subcommand_probe.sh",
    data = ["//goostd:files"],
)
goo_script_probe(
    name = "subcommand_selftest",
    script = "//:scripts/subcommand_probe.sh",
    args = ["--self-test"],
    data = ["//goostd:files"],
)
goo_script_probe(
    name = "gpu_kernel_reject_probe",
    script = "//:scripts/gpu_kernel_reject_probe.sh",
)
goo_script_probe(
    name = "gpu_kernel_reject_selftest",
    script = "//:scripts/gpu_kernel_reject_probe.sh",
    args = ["--self-test"],
)

# The two script gates from the no-compiler survey whose reads DO resolve from
# the root package: scripts/ and .github/workflows/ have no BUILD of their own.
goo_script_probe(
    name = "probe_teeth_probe",
    script = "//:scripts/probe_teeth_probe.sh",
    needs_compiler = False,
    data = ["//:probe_scripts"],
)

goo_script_probe(
    name = "workflow_targets_probe",
    script = "//:scripts/workflow_targets_probe.sh",
    needs_compiler = False,
    data = [
        "//:Makefile",
        "//:workflow_files",
    ],
)

# THE VALGRIND FAMILY (Task 7) on the compile/run split. Each gate measures a
# COMPILED PROGRAM under valgrind, so the compile is a build action and the
# test lists no compiler: a compiler change that leaves each binary
# byte-identical leaves these verdicts cached (tools/goo_valgrind.bzl).
#
# A gate that ran `goo` itself under valgrind would stay a goo_script_probe with
# the compiler in data (ruling R38). None does: the nine gates run a compiled
# fixture (eight) or a C driver that the host cc builds (ast_free_leak_probe).
#
# The control build of each probe is a second build of the SAME source with
# GOO_ARC_RELEASE=0 ("off"). Each build action gets that variable in its own
# environment and nothing else from the caller.
# The text below came from the Make recipe of this gate, deleted in Task 7.
# A concat operand that nothing else names is garbage the instant the concat
# copies it. Six of the seven records in bench/daemon/daemon.goo's return line
# are exactly that, and the fixture carries four operand shapes that must be
# REFUSED — a wrong release there is a double free, not a leak.
goo_valgrind_probe(
    name = "arc_concat_operand_probe",
    script = "//:scripts/arc_concat_operand_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "co_off": ("//examples:arc_concat_operand_probe.goo", "off", []),
        "co_on": ("//examples:arc_concat_operand_probe.goo", "on", []),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# A local that is a map key gets the ordinary release, because the map copies the
# bytes (issue #602). The script has the history.
goo_valgrind_probe(
    name = "arc_map_key_local_probe",
    script = "//:scripts/arc_map_key_local_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "mk_off": ("//examples:arc_map_key_local_probe.goo", "off", []),
        "mk_on": ("//examples:arc_map_key_local_probe.goo", "on", []),
    },
)

# The work of a map operation does not grow with the size of the map. The probe
# counts instructions, and a slice search in the same program is its control.
goo_valgrind_probe(
    name = "map_work_probe",
    script = "//:scripts/map_work_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "mw": ("map_work.goo", "on", []),
    },
)

# math.Float64bits and its companions allocate nothing. The copy of a package of
# Go's library gets a target like this one, with its own program.
goo_valgrind_probe(
    name = "math_float_bits_heap_probe",
    script = "//:scripts/heap_growth_probe.sh",
    args = ["tests/probes/math_float_bits_heap.goo", "round64", "round32"],
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "heap": ("math_float_bits_heap.goo", "on", []),
    },
)

# The functions of goostd/math, copied from Go's library, allocate nothing.
goo_valgrind_probe(
    name = "math_exact_heap_probe",
    script = "//:scripts/heap_growth_probe.sh",
    args = ["tests/probes/math_exact_heap.goo", "round", "parts", "two", "special"],
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "heap": ("math_exact_heap.goo", "on", []),
    },
)

# container/list leaks, and this gate holds the number of blocks that stay for one call
# of each operation. The program says where each block comes from. A number that becomes
# smaller is a repair: write the new number here.
goo_valgrind_probe(
    name = "container_list_heap_probe",
    script = "//:scripts/heap_growth_probe.sh",
    args = [
        "tests/probes/container_list_heap.goo",
        "freed=0",
        "new=1",
        "push_back=2",
        "push_front=2",
        "push_pointer=1",
        "insert=1",
        "queue=1",
        "next=0",
        "prev=0",
        "move_to_front=0",
        "move_to_back=0",
    ],
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "heap": ("container_list_heap.goo", "on", []),
    },
)

# A function of an imported package frees the locals that it owns. It does not see a helper
# in another file of its package, and the caller does not own its result. These gates hold the number of blocks that stay for one call of each form, in three
# layouts of one source (tests/package_release). In main the rows of the first group are 0,
# and a package should give the same numbers. The second group are limits of main too. A
# smaller number is a repair of the compiler: write the new number here.
_PACKAGE_RELEASE_ROWS = {
    # form: (main, package of one file, package of two files)
    "local_slice": (0, 0, 0),
    "local_string": (0, 0, 0),
    "helper_string": (0, 0, 0),
    "helper_reads": (0, 0, 0),
    "argument": (0, 0, 0),
    "new_string": (0, 1, 1),
    "new_slice": (0, 1, 1),
    "new_pointer": (0, 1, 1),
    "string_or_error": (0, 1, 1),
    "string_of_helper": (0, 1, 1),
    "append_then_string": (0, 1, 1),
    "local_in_helper_file": (0, 0, 0),
    "arena_in_helper_file": (0, 0, 0),
    # Limits of main too.
    "string_or_error_catch": (1, 1, 1),
    "not_bound": (1, 1, 1),
    "appended_slice": (1, 1, 1),
    "parameter": (1, 1, 1),
    "string_and_length": (1, 1, 1),
    "string_and_nil": (1, 1, 1),
    "struct_with_string": (1, 1, 1),
    "slice_of_new": (2, 2, 2),
    "pointer_calls_method": (1, 1, 1),
    "string_in_method": (1, 1, 1),
    "stored_in_global": (1, 1, 1),
}

[goo_valgrind_probe(
    name = "package_release_%s_probe" % layout,
    script = "//:scripts/heap_growth_probe.sh",
    args = ["tests/package_release/driver.goo"] + [
        "%s=%d" % (form, blocks[column])
        for form, blocks in _PACKAGE_RELEASE_ROWS.items()
    ],
    data = ["//:scripts/prebuilt_fixture.sh"],
    prebuilt = {"heap": "//tests/package_release:" + layout},
) for column, layout in enumerate([
    "main",
    "one_file",
    "two_files",
])]

test_suite(
    name = "package_release_probe",
    tests = [
        ":package_release_main_probe",
        ":package_release_one_file_probe",
        ":package_release_two_files_probe",
    ],
)

# io, copied from Go. A buffer that goes to a Read or a Write through an interface stays,
# because the compiler does not see if the callee keeps it. So Copy leaves its 32 KB, and
# CopyBuffer with a buffer of the caller leaves nothing. A smaller number is a repair of the
# compiler: write the new number here.
goo_valgrind_probe(
    name = "io_heap_probe",
    script = "//:scripts/heap_growth_probe.sh",
    args = [
        "tests/probes/io_heap.goo",
        "read_full=0",
        "copy_buffer=0",
        "section=0",
        "tee=0",
        "multi_writer=0",
        "write_string=1",
        "copy=1",
        "copy_n=2",
        "discard=1",
        "read_all=2",
        "limit=1",
        "new_section=1",
        "new_tee=1",
        "nop_closer=1",
        "new_multi_writer=3",
        "new_multi_reader=3",
    ],
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "heap": ("io_heap.goo", "on", []),
    },
)

# A program that reads and writes a file all day must not grow. Open leaves the File,
# because ARC does not free a local whose type has methods.
goo_valgrind_probe(
    name = "os_file_heap_probe",
    script = "//:scripts/heap_growth_probe.sh",
    args = [
        "tests/probes/os_file_heap.goo",
        "read_at=0",
        "read_end=0",
        "write_at=0",
        "write=0",
        "open_close=1",
    ],
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "heap": ("os_file_heap.goo", "on", []),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# A MULTI-ASSIGN TARGET GETS NO STORE RELEASE — closed 2026-08-02.
#
# codegen_arc_release_before_store had ONE caller, the single-assign arm, so
# `a, b = x, y` wrote into two slots and freed neither previous value. Carried
# across three handoffs as "untested rather than proven absent". Measured:
# 44,999 bytes in 2,000 blocks leaked with release ON, which is what release
# OFF leaks.
#
# TWO MUTATIONS, BOTH PROVEN TO GO RED:
#   disable the pass-2 release  -> 2 blocks reclaimed, not 1,501
#   remove the self-append guard -> 5 invalid reads, WITH IDENTICAL OUTPUT and
#                                   an identical block count. Only the
#                                   memory-error check sees that one.
goo_valgrind_probe(
    name = "arc_multi_assign_probe",
    script = "//:scripts/arc_multi_assign_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "ma_off": ("//examples:arc_multi_assign_probe.goo", "off", ["-O2"]),
        "ma_on": ("//examples:arc_multi_assign_probe.goo", "on", ["-O2"]),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# The recipe once called this gate KNOWN-RED and in no gate. That was stale:
# the gate passed, was in VERIFY_ALL_DEPS, and is now in //:verify_core.
#
# A reassigned local drops its previous value and nothing frees it — 80,000
# bytes of bench/daemon/daemon.goo. The script's header carries the five-step
# plan, including the alias condition that no existing rule provides.
goo_valgrind_probe(
    name = "arc_reassign_probe",
    script = "//:scripts/arc_reassign_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "ra_off": ("//examples:arc_reassign_probe.goo", "off", []),
        "ra_on": ("//examples:arc_reassign_probe.goo", "on", []),
    },
)

# The text below came from the Make recipe of this gate, deleted in Task 7.
# The loop-scoped release, and the loop-carried store that must stop it.
#
# THREE ASSERTIONS, and the first exists because a probe that measures nothing
# also reports green:
#
#   1. RELEASE OFF MUST LEAK. If it does not, the fixture stopped allocating and
#      every later assertion is vacuous.
#   2. RELEASE ON MUST RECLAIM STRICTLY MORE THAN NOTHING. Not "zero leaked":
#      the fixture also allocates values it legitimately keeps, so a zero target
#      would be a false expectation the next change would have to weaken.
#   3. RELEASE ON MUST BE VALGRIND-CLEAN. This is the soundness half, and it is
#      the ONLY one that can see the hazard.
#
# --errors-for-leak-kinds=none IS LOAD-BEARING. valgrind counts a definite leak
# as an error by default, so --error-exitcode fires on the bytes this fixture
# legitimately keeps and the gate reports the SOUNDNESS failure for a leak. It
# did exactly that when first written. rc must mean "memory error", never
# "leaked something", because assertion 2 already owns the leak question.
#
# WHY 3 CANNOT BE DROPPED FOR A CHEAPER CHECK. With condition 6 removed, this
# probe prints BYTE-IDENTICAL output and exits 0. The defect is a read of freed
# memory whose bytes have not yet been reused, so a golden test, an exit status
# and a diff of stdout are all blind to it. Measured, not assumed: the mutation
# produced 3 "Invalid read" reports through carried() -> ToUpper -> strlen with
# stdout unchanged.
goo_valgrind_probe(
    name = "arc_loop_carried_probe",
    script = "//:scripts/arc_loop_carried_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "arc_lc_off": ("//examples:arc_loop_carried_probe.goo", "off", []),
        "arc_lc_on": ("//examples:arc_loop_carried_probe.goo", "on", []),
    },
)

# arc_release_probe: one row for each build. The key is the name that
# scripts/arc_release_probe.sh passes to get_fixture_bin. "gaddr" and "lvslot" are
# IR checks (--emit-llvm), not programs: their "binary" is the .ll text.
_ARC_RELEASE_BUILDS = {
    "arc_off": ("arc_release_probe", "off", []),
    "arc_on": ("arc_release_probe", "on", []),
    "arc_esc": ("arc_release_escape_probe", "on", []),
    "arc_sl_off": ("arc_release_slice_probe", "off", []),
    "arc_sl_on": ("arc_release_slice_probe", "on", []),
    "arc_sub": ("arc_release_subslice_probe", "on", []),
    "arc_ap_off": ("arc_release_append_probe", "off", []),
    "arc_ap_on": ("arc_release_append_probe", "on", []),
    "arc_str_off": ("arc_release_string_probe", "off", []),
    "arc_str_on": ("arc_release_string_probe", "on", []),
    "arc_mv_off": ("arc_release_method_value_probe", "off", []),
    "arc_mv_on": ("arc_release_method_value_probe", "on", []),
    "arc_mr_off": ("arc_release_multi_result_probe", "off", []),
    "arc_mr_on": ("arc_release_multi_result_probe", "on", []),
    "arc_substr_off": ("arc_release_substring_probe", "off", []),
    "arc_substr_on": ("arc_release_substring_probe", "on", []),
    "arc_cond_off": ("arc_release_cond_probe", "off", []),
    "arc_cond_on": ("arc_release_cond_probe", "on", []),
    "arc_sw_off": ("arc_release_switch_probe", "off", []),
    "arc_sw_on": ("arc_release_switch_probe", "on", []),
    "arc_map_off": ("arc_release_map_probe", "off", []),
    "arc_map_on": ("arc_release_map_probe", "on", []),
    "arc_mapkey": ("arc_release_mapkey_probe", "on", []),
    "arc_mko_off": ("arc_release_map_key_probe", "off", []),
    "arc_mko_on": ("arc_release_map_key_probe", "on", []),
    "arc_se_off": ("arc_release_slice_elem_probe", "off", []),
    "arc_se_on": ("arc_release_slice_elem_probe", "on", []),
    "arc_be": ("arc_release_borrowed_elem_probe", "on", []),
    "arc_spl_off": ("arc_release_split_elems_probe", "off", []),
    "arc_spl_on": ("arc_release_split_elems_probe", "on", []),
    "arc_splb": ("arc_release_split_borrowed_probe", "on", []),
    "arc_sple": ("arc_release_split_escape_probe", "on", []),
    "arc_err_off": ("arc_release_error_probe", "off", []),
    "arc_err_on": ("arc_release_error_probe", "on", []),
    "arc_unw": ("arc_release_unwrap_probe", "on", []),
    "arc_glob": ("arc_release_global_probe", "on", []),
    "arc_np_off": ("arc_release_nullable_ptr_probe", "off", []),
    "arc_np_on": ("arc_release_nullable_ptr_probe", "on", []),
    "arc_gaddr": ("arc_global_addressof_probe", "on", ["--emit-llvm"]),
    "arc_lvslot": ("arc_loop_var_slot_probe", "on", ["--emit-llvm"]),
    "arc_mres": ("arc_release_method_result_probe", "on", []),
    "arc_tup_off": ("arc_release_tuple_probe", "off", []),
    "arc_tup_on": ("arc_release_tuple_probe", "on", []),
    "arc_rf_off": ("arc_release_readfile_probe", "off", []),
    "arc_rf_on": ("arc_release_readfile_probe", "on", []),
    "arc_bc_off": ("arc_release_bytesconv_probe", "off", []),
    "arc_bc_on": ("arc_release_bytesconv_probe", "on", []),
}

# The text below came from the Make recipe of this gate, deleted in Task 7.
# T4 capstone: the first memory this compiler ever reclaims, proven differentially.
#
# THREE CHECKS, and the first exists so the other two mean something:
#   1. With GOO_ARC_RELEASE=0 the probe MUST LEAK. A gate that cannot report the
#      unreclaimed state cannot prove reclamation.
#   2. With the release on, the same program must free every block and be
#      valgrind-clean.
#   3. The ESCAPE probe returns its local, so the plan must refuse it and the
#      program must stay clean. Verified to have teeth: with decide() forced to
#      return RELEASE_OK, it reports `Invalid read of size 8` and exits 99.
goo_valgrind_probe(
    name = "arc_release_probe",
    script = "//:scripts/arc_release_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        key: ("//examples:%s.goo" % spec[0], spec[1], spec[2])
        for key, spec in _ARC_RELEASE_BUILDS.items()
    },
    size = "medium",
)

# One build for each use-after-free fixture (tests/arc_uaf/BUILD): the script
# reads uaf_<stem>.bin, .compile_exit and .compile_stderr (the verdict lines)
# from the directory.
goo_valgrind_probe(
    name = "arc_uaf_probe",
    script = "//:scripts/arc_uaf_probe.sh",
    data = [
        "//:scripts/prebuilt_fixture.sh",
        "//tests/arc_uaf:builds",
        "//tests/arc_uaf:fixtures",
    ],
    prebuilt_dir = "tests/arc_uaf",
    size = "large",
)

# The arena golden matrix: the ONE list of its fixtures. The Makefile variable
# ARENA_FREE_PROBE_NAMES is gone with the recipes, and a name that has no golden
# build fails the analysis of this file.
# The text below came from the Make recipe of this gate, deleted in Task 7.
# Arena leg Task 6: golden + valgrind probe matrix for `arena {}` actually
# freeing memory at block exit (see docs/superpowers/specs/2026-07-07-
# arena-6-arena-free-at-block-exit-design.md). Five examples/*.goo probes,
# each a distinct escape shape: reclaim (non-escaping, freed on
# fall-through), escape-via-return, escape-via-store-to-an-outer-local,
# escape-via-embedding-in-a-returned-composite (7b's field-taint union),
# and a 100000-iteration loop capstone (per-iteration arena reclaimed, no
# unbounded growth). Every one of these already has a sibling
# examples/*.expected.txt, so //examples:test_golden also covers them — this
# target exists as the named, scoped-to-Task-6 entry point the design doc
# asks for.
#
# arena-goto fix (2026-07-09): arena_goto_probe added to this list purely
# for arena-valgrind-probe's UAF/double-free gate below — a regression
# fence for "goto backward into an arena{} block double-frees" (a fixed
# arena depth off-by-one in scope_exit_free_arenas_to_depth,
# scope_exit.c, would show up here as an invalid free/UAF even
# though the probe's own output would still happen to look right). NOT a
# meaningful addition to arena-rss-probe's PROBES list (scripts/
# arena_rss_probe.sh) — see the probe file's own header comment: any
# function containing a goto currently defeats block_escape.c's arena-
# eligibility classification (no AST_GOTO_STMT/AST_LABEL_STMT case there),
# so an RSS-delta assertion on a goto-containing arena probe would measure
# that unrelated, pre-existing gap instead of this fix.
# ADR 0002 phase 1a (closure environments as an allocation site) adds two:
# arena_closure_reclaim_probe   — the PRECISION direction. A block-local
#                                 environment is reclaimed. Also carries the
#                                 RSS assertion in scripts/arena_rss_probe.sh
#                                 (4.5MB with the arena against 36.3MB without).
# arena_closure_escape_probe    — the SOUNDNESS direction, one case per escape
#                                 sink, each READING the closure after its arena
#                                 closes. This is the one that matters here: a
#                                 wrong `false` frees an environment something
#                                 still reads, and a golden diff does not always
#                                 catch that. The valgrind gate below is why both
#                                 probes are on this list rather than relying on
#                                 test-golden alone.
_ARENA_FREE_PROBE_NAMES = [
    "arena_reclaim_probe",
    "arena_escape_return_probe",
    "arena_escape_store_probe",
    "arena_embedded_escape_probe",
    "arena_loop_reclaim_probe",
    "arena_defer_escape_probe",
    "arena_chan_send_probe",
    "arena_return_probe",
    "arena_loopexit_probe",
    "arena_fmt_println_probe",
    "arena_goto_probe",
    "arena_closure_reclaim_probe",
    "arena_closure_escape_probe",
    "arena_method_recv_probe",
    "arena_named_result_probe",
    "arena_map_store_probe",
    "arena_go_method_probe",
    "arena_go_args_probe",
    "arena_shadowed_probe",
    "arena_hidden_address_probe",
    "arena_callee_is_variable",
]

# They run on the -O0 builds of the golden corpus (//examples:golden_build__*):
# the same compile as the Make recipe (no flags, no environment).
# The text below came from the Make recipe of this gate, deleted in Task 7.
# Same 5 binaries, run under the UAF/double-free gate:
#   valgrind --leak-check=no --error-exitcode=99 ./probe
# Leaks are IGNORED (--leak-check=no; the prototype's goo_alloc never
# frees, so every heap allocation is a "leak" — expected, not a bug). Only
# a genuine memory-access error trips this: exit 99 (from --error-exitcode)
# or the literal "Invalid read"/"Invalid write"/"Invalid free"/"double
# free" text in valgrind's own diagnostic is what would indicate the arena
# free-at-block-exit design has a use-after-free or double-free. If
# valgrind isn't installed, SKIP loudly rather than silently passing.
goo_valgrind_probe(
    name = "arena_valgrind_probe",
    script = "//:scripts/arena_valgrind_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    prebuilt = {
        n: "//examples:golden_build__" + n
        for n in _ARENA_FREE_PROBE_NAMES
    },
    env = {"ARENA_FREE_PROBE_NAMES": " ".join(_ARENA_FREE_PROBE_NAMES)},
)

# The #528 matrix: each program is a golden fixture whose -O0 build comes from
# //examples. The row is NAME:EXIT, the exit code the program has by design (a
# panic program exits 2). One list, shared by the target and the script.
_DEFER_PANIC_ROWS = [
    "defer_panic_explicit_probe:2",
    "defer_panic_index_array_probe:2",
    "defer_panic_index_slice_probe:2",
    "defer_panic_nilmap_probe:2",
    "defer_panic_nilptr_probe:2",
    "defer_panic_divzero_probe:2",
    "defer_panic_nested_probe:2",
    "defer_panic_loop_probe:2",
    "defer_panic_goroutine_probe:2",
    "defer_panic_wg_done_probe:2",
    "defer_panic_errorunion_probe:2",
    "defer_inline_env_recursion_probe:0",
    "defer_loop_closure_probe:0",
    "defer_panic_in_defer_probe:2",
    "defer_panic_waitgroup_probe:2",
]

# #528: a panic runs the deferred calls. Valgrind must see no memory error in
# any of them: an inline env that is freed, a frame read after it went, or a
# deferred call that runs twice.
goo_valgrind_probe(
    name = "defer_panic_valgrind_probe",
    script = "//:scripts/defer_panic_valgrind_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    prebuilt = {
        row.split(":")[0]: "//examples:golden_build__" + row.split(":")[0]
        for row in _DEFER_PANIC_ROWS
    },
    env = {"DEFER_PANIC_PROBE_ROWS": " ".join(_DEFER_PANIC_ROWS)},
)

# The --self-test of the three scripts that 7A moved out of the Makefile. Each
# runs the script on C programs with a known result (a clean one, a leaking
# one, a use-after-free one), so the gate runs themselves carry no self-test
# (ruling R45). They build C with the host CC_PROBE and run valgrind, never the
# Goo compiler.
[
    goo_script_probe(
        name = "%s_selftest" % gate,
        # arc_release builds and runs 6 children: 40 s, over the 60 s of small
        # when the machine is busy.
        size = "medium",
        script = "//:scripts/%s_probe.sh" % gate,
        args = ["--self-test"],
        data = ["//:scripts/prebuilt_fixture.sh"],
        needs_compiler = False,
        needs_cc = True,
        tags = ["nosan", "cpu:2", "requires-valgrind"],
    )
    for gate in [
        "arc_loop_carried",
        "arc_release",
        "arena_valgrind",
        "defer_panic_valgrind",
        "heap_growth",
        "map_work",
    ]
]

# arena-free-probe: the same 17 binaries, run plainly and diffed against
# examples/<name>.expected.txt. That IS a golden test, so the gate is the
# members of test_golden that carry these names. The Make recipe ignored the
# exit status of the program and the golden test requires exit 0 (or the
# .exit sidecar): the suite is the stricter check.
test_suite(
    name = "arena_free_probe",
    tests = ["//examples:golden__" + n for n in _ARENA_FREE_PROBE_NAMES],
)

# The generated fixture imports "strings", and the compiler's last resolver
# tier is ./goostd relative to the working directory -- the runfiles root --
# so the stdlib is DATA here, the same shape as the four arc_* gates above.
goo_script_probe(
    name = "dead_package_code_probe",
    script = "//:scripts/dead_package_code_probe.sh",
    data = ["//goostd:files"],
)

# No extra data: the four arena_*_reclaim_probe.goo fixtures this script
# reads by name are top-level examples/*.goo, so the macro's own
# //examples:all_fixtures already covers them.
# The gate compares the peak RSS of an arena build and a plain-block build of
# each fixture, and needs a ratio above 1.5. It reads the peak with
# /usr/bin/time -v (a host tool, GOO_TIME_BIN overrides the path). The hermetic
# sandbox mounts /usr, so the tool is there, and tools/host_fingerprint.sh
# lists its version. A missing tool is a FAIL, because the macro sets
# GOO_PROBE_NO_SKIP. The Make recipe was deleted in Task 9 group B1.
# Measured 2026-12-10, 3 runs plain and 3 runs under `stress-ng --cpu 32`, with
# --local_test_jobs=32: the smallest ratio no-arena/arena is 4.42 (plain) and
# 4.46 (load), both far above 1.5, and a run takes 1.4 s and 3.7 s. Each
# program is single threaded, so the target needs no cpu tag, no `exclusive`
# and `small` (60 s) holds it with a wide margin.
goo_script_probe(
    name = "arena_rss_probe",
    # ASan keeps freed blocks in its quarantine, so its RSS says nothing.
    plain_runtime = True,
    script = "//:scripts/arena_rss_probe.sh",
    size = "small",
)

# Makefile recipe `arc-daemon-blocks-probe` (deleted in Task 9 group B1). The
# gate runs bench/daemon/daemon.goo under valgrind and bounds the heap blocks
# in use at exit (BUDGET_BLOCKS in the script). The script measures a COMPILED
# program and does not run the compiler under valgrind, so the compile is a
# build action (key dm_on, mode "on") and the shape of goo_valgrind_probe
# fits. The release-off build of the self-test stays in
# arc_daemon_blocks_selftest, which compiles by itself.
goo_valgrind_probe(
    name = "arc_daemon_blocks_probe",
    script = "//:scripts/arc_daemon_blocks_probe.sh",
    data = ["//:scripts/prebuilt_fixture.sh"],
    fixtures = {
        "dm_on": ("//bench/daemon:daemon.goo", "on", []),
    },
    # Measured 2026-12-10: 0.6 s plain and 1.7 s under `stress-ng --cpu 32`.
    size = "small",
)

# Makefile recipe `fpga-equiv-probe` (deleted in Task 9 group B1). The compiler
# emits SystemVerilog and MLIR of examples/fpga_qec_decoder_probe.goo, and a
# python3 model of the SystemVerilog `assign` lines is compared with the -O2
# binary. The script uses COMPILER and the relative path examples/..., and a
# Bazel test starts in the runfiles root, so no path change is needed. The
# fixture is in //examples:all_fixtures, which the macro adds. Measured
# 2026-12-10: 0.1 s plain and 0.3 s under `stress-ng --cpu 32`.
goo_script_probe(
    name = "fpga_equiv_probe",
    script = "//:scripts/fpga_equiv_probe.sh",
    size = "small",
)

goo_script_probe(
    name = "goo_test_probe",
    script = "//:scripts/goo_test_probe.sh",
    # The --sim run of testdeferpkg links the simulator runtime archive.
    data = [
        "//:scripts/strip_asan_notice.sh",
        "//examples:test_packages",
        "//src/runtime:goo_runtime_sim_archive",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# Its generated source imports only fmt, a C shim, and it never changes
# directory, so the macro's contract is all it needs.
goo_script_probe(
    name = "string_literal_header_probe",
    script = "//:scripts/string_literal_header_probe.sh",
)

# The three C-fixture gates. None invokes the Goo compiler: each compiles
# small C programs against one header with the C compiler the Makefile
# would use, the host gcc that .bazelrc names in --test_env=CC_PROBE (not
# Bazel's own clang toolchain; tools/goo_probe.bzl says why). tags =
# ["nosan"]: a sanitizer build of the Goo compiler changes nothing these
# gates test. The two _selftest targets are the
# second command each make gate runs, and they are the teeth.
goo_script_probe(
    name = "goo_assert_probe",
    script = "//:scripts/goo_assert_probe.sh",
    data = ["//include:goo_assert.h"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_check_run",
    script = "//:scripts/goo_check_probe.sh",
    data = ["//tests/unit:goo_check.h"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_check_selftest",
    script = "//:scripts/goo_check_probe.sh",
    args = ["--self-test"],
    data = ["//tests/unit:goo_check.h"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# A function with 400 locals compiles in a short time (#694). The limit is CPU
# time, so the probe needs no quiet computer.
goo_script_probe(
    name = "release_plan_scaling_probe",
    script = "//:scripts/release_plan_scaling_probe.sh",
)

goo_script_probe(
    name = "release_plan_scaling_selftest",
    size = "small",
    script = "//:scripts/release_plan_scaling_probe.sh",
    args = ["--self-test"],
)

# The Make gate runs the script twice: the main path (the _run target) and
# `--self-test` (the _selftest target). The suite is the gate's Bazel target.
test_suite(
    name = "goo_check_probe",
    tests = [
        ":goo_check_run",
        ":goo_check_selftest",
    ],
)
goo_script_probe(
    name = "goo_testcase_run",
    script = "//:scripts/goo_testcase_probe.sh",
    data = ["//include:goo_assert.h", "//:scripts/testcase_report.sh"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)
goo_script_probe(
    name = "goo_testcase_selftest",
    script = "//:scripts/goo_testcase_probe.sh",
    args = ["--self-test"],
    data = ["//include:goo_assert.h", "//:scripts/testcase_report.sh"],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# The Make gate runs the script twice: the main path (the _run target) and
# `--self-test` (the _selftest target). The suite is the gate's Bazel target.
test_suite(
    name = "goo_testcase_probe",
    tests = [
        ":goo_testcase_run",
        ":goo_testcase_selftest",
    ],
)

# Task 14, the five gates that read or compile src/**. Each of the ten
# src/*:probe_sources filegroups exports one package's own .c/.h files, since
# a glob does not cross a package boundary and there is no single //:c_sources
# the way //goostd:files covers the stdlib.
#
# tags = ["nosan"] on ast_free_leak_probe and proof_cache_shell_probe: both
# compile C with the host CC_PROBE, so a sanitizer build of the Goo compiler
# changes nothing they test. The other three either never touch a C compiler, or package
# the Goo compiler Bazel already built -- which the sanitizer legs exist to
# exercise, not to re-package.
SRC_PROBE_SOURCES = [
    "//src/ast:probe_sources", "//src/codegen:probe_sources",
    "//src/compiler:probe_sources", "//src/comptime:probe_sources",
    "//src/errors:probe_sources", "//src/lexer:probe_sources",
    "//src/package:probe_sources", "//src/parser:probe_sources",
    "//src/runtime:probe_sources", "//src/types:probe_sources",
    # A package of its own, so the glob of //src/runtime does not reach it.
    # Without this row, each gate that scans src/ ran blind to the simulator.
    "//src/runtime/sim:sources",
    "//:src_orphan_sources",
]

# The same files for //tools:function_length_test.
filegroup(
    name = "src_probe_sources",
    srcs = SRC_PROBE_SOURCES,
    visibility = ["//tools:__pkg__"],
)

# ARC header-feasibility audit rider: only goo_alloc/goo_realloc/goo_free may
# name a libc allocator, and no bare strdup may appear anywhere in src/. Pure
# source scan, no compiler needed.
goo_script_probe(
    name = "alloc_doors_probe",
    script = "//:scripts/alloc_doors_probe.sh",
    data = SRC_PROBE_SOURCES,
    needs_compiler = False,
)
goo_script_probe(
    name = "alloc_doors_selftest",
    size = "small",
    script = "//:scripts/alloc_doors_probe.sh",
    args = ["--self-test"],
    data = SRC_PROBE_SOURCES,
    needs_compiler = False,
)

# fixed-tmp-lint: no gate source may name a literal /tmp/<name> path. The lint
# scans the Makefile and the .sh files under scripts/, tools/ and tests/probes/
# from the runfiles tree, so each of those must be in `data`. The script skips
# any directory that is absent, so a missing entry here would shrink the scan
# without a failure.
goo_script_probe(
    name = "fixed_tmp_lint",
    size = "small",
    script = "//:scripts/fixed_tmp_lint.sh",
    data = [
        "//:Makefile",
        "//:probe_scripts",
        "//tools:shell_scripts",
        "//tools/analysis:shell_scripts",
    ] + glob(["*.sh"]),
    needs_compiler = False,
)

# The lint must be able to go red. The self-test reads fixtures only.
goo_script_probe(
    name = "fixed_tmp_lint_selftest",
    size = "small",
    script = "//:scripts/fixed_tmp_lint.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# Family 7 (analyser/lint). Each whole-tree scan reads the SAME file set under
# Bazel as under Make: the ten src/*:probe_sources, the orphan sources and the
# headers are its data, and the script prints the file count on its PASS line
# and FAILS on an empty set (R121). The scripts take the runfiles root first and
# never ask git for it. The self-test half of each gate is its own target; the
# gate's name is a test_suite over both, as for goo_check_probe.

# MISRA C:2012 Rule 3.2: no line-splice in a // comment, over src/ and include/.
goo_script_probe(
    name = "misra_r3_2_run",
    size = "small",
    script = "//:scripts/misra_r3_2_probe.sh",
    data = SRC_PROBE_SOURCES + ["//include:probe_headers"],
    needs_compiler = False,
)
goo_script_probe(
    name = "misra_r3_2_selftest",
    size = "small",
    script = "//:scripts/misra_r3_2_probe.sh",
    args = ["--self-test"],
    data = SRC_PROBE_SOURCES + ["//include:probe_headers"],
    needs_compiler = False,
)
test_suite(
    name = "misra_r3_2_probe",
    tests = [
        ":misra_r3_2_run",
        ":misra_r3_2_selftest",
    ],
)

# Assertion density (Holzmann, Power of Ten rule 5) against
# scripts/assertion-density-baseline.txt.
goo_script_probe(
    name = "assertion_density_run",
    size = "small",
    script = "//:scripts/assertion_density_probe.sh",
    data = SRC_PROBE_SOURCES + ["//:probe_scripts"],
    needs_compiler = False,
)
goo_script_probe(
    name = "assertion_density_selftest",
    size = "small",
    script = "//:scripts/assertion_density_probe.sh",
    args = ["--self-test"],
    data = SRC_PROBE_SOURCES + ["//:probe_scripts"],
    needs_compiler = False,
)
test_suite(
    name = "assertion_density_probe",
    tests = [
        ":assertion_density_run",
        ":assertion_density_selftest",
    ],
)

# The pthread return value discard count (shrink-only, MISRA Rule 17.7 slice).
# python3 counts; no cppcheck runs here (findings_probe reads the same baseline).
goo_script_probe(
    name = "pthread_return_run",
    size = "small",
    script = "//:scripts/pthread_return_probe.sh",
    data = SRC_PROBE_SOURCES + [
        "//:probe_scripts",
        "//tools:pthread_return_count.py",
    ],
    needs_compiler = False,
)
goo_script_probe(
    name = "pthread_return_selftest",
    size = "small",
    script = "//:scripts/pthread_return_probe.sh",
    args = ["--self-test"],
    data = SRC_PROBE_SOURCES + [
        "//:probe_scripts",
        "//tools:pthread_return_count.py",
    ],
    needs_compiler = False,
)
test_suite(
    name = "pthread_return_probe",
    tests = [
        ":pthread_return_run",
        ":pthread_return_selftest",
    ],
)

# Every path in scripts/safety-baseline.txt must still exist. The baseline
# paths are in data, so a baseline entry for a file that is not staged is red.
goo_script_probe(
    name = "safety_baseline_check",
    size = "small",
    script = "//:scripts/safety-scan.sh",
    args = ["--check-baseline"],
    data = SRC_PROBE_SOURCES + [
        "//include:probe_headers",
        "//:probe_scripts",
    ],
    needs_compiler = False,
)

# The factual claims our documents make about this codebase, re-checked
# against the tree: goostd package classification, the shim set in goo.c, the
# /proc/self/exe site count, and that `make install` still packages rather
# than a bare cp. Its --self-test runs as doc_claims_selftest.
goo_script_probe(
    name = "doc_claims_probe",
    script = "//:scripts/doc_claims_probe.sh",
    data = SRC_PROBE_SOURCES + [
        "//:Makefile",
        "//:probe_scripts",
        "//goostd:files",
        "//tests/stdlib:tables",
    ],
    needs_compiler = False,
)

# proof_cache_create() must not hand its argument to a shell. No self-test:
# proof_cache_shell_probe.sh has no --self-test mode at all. The scratch
# directory is under TEST_TMPDIR (R123); the C driver is built with the host
# CC_PROBE like the other needs_cc probes, from the listed src/types sources.
goo_script_probe(
    name = "proof_cache_shell_probe",
    script = "//:scripts/proof_cache_shell_probe.sh",
    data = [
        "//src/types:probe_sources",
        "//include:probe_headers",
    ],
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# ast_node_free() must free the whole tree, not only the spine. Compiles a
# small parse-and-free driver and runs it under valgrind.
_AST_FREE_LEAK_DATA = SRC_PROBE_SOURCES + [
    "//include:probe_headers",
    # parser.tab.c is named twice on purpose: parser_tab_files stages BOTH
    # generated files (the .c the script compiles and the .h it #includes),
    # while the single-file parser.tab.c label is what $(rootpath) below
    # actually expands -- a two-file filegroup cannot be that label's
    # target (measured: "not a declared prerequisite of this rule").
    "//src/parser/gen:parser_tab_files",
    "//src/parser/gen:parser.tab.c",
    "//tests/unit/ast:ast_free_leak_test.c",
]
_AST_FREE_LEAK_ENV = {"PARSER_TAB_C": "$(rootpath //src/parser/gen:parser.tab.c)"}

# Runs a C driver under valgrind. The host cc builds the driver from src/ast
# and the parser, so there is no goo fixture to split out and no goo in data
# (see tools/goo_valgrind.bzl). It carries the family tags.
# The text below came from the Make recipe of this gate, deleted in Task 7.
# ast_node_free() must free the WHOLE tree, not only the spine. The parser
# fuzzer found on 2026-08-08 that every assignment statement leaked 188 bytes
# because there was no `case AST_EXPR_STMT`, so the node reached `default:` and
# nothing freed its `expr` child.
#
# No existing gate could see it. The compiler is a batch process: it exits
# without freeing, so a leak in ast_node_free costs it nothing and no probe on
# bin/goo can detect one. This links a driver that parses AND frees in one
# process and runs it under valgrind. Skips (loudly) when valgrind is absent.
# Teeth: delete the AST_EXPR_STMT case from a SCRATCH copy of src/ast/ast.c and
# require the probe to report the leak again. A leak probe that has only ever
# passed has not shown it can report a leak.
goo_script_probe(
    name = "ast_free_leak_probe",
    script = "//:scripts/ast_free_leak_probe.sh",
    data = _AST_FREE_LEAK_DATA,
    env = _AST_FREE_LEAK_ENV,
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan", "cpu:2", "requires-valgrind"],
)
goo_script_probe(
    name = "ast_free_leak_selftest",
    size = "small",
    script = "//:scripts/ast_free_leak_probe.sh",
    args = ["--self-test"],
    data = _AST_FREE_LEAK_DATA,
    env = _AST_FREE_LEAK_ENV,
    needs_compiler = False,
    needs_cc = True,
    tags = ["nosan"],
)

# The FIRST automated execution of resolver tier 2: an extracted, packaged
# toolchain must compile and run a program that imports a vendored package,
# with no environment variable set and from an unrelated directory. Needs
# the compiler and the runtime archive (needs_compiler defaults True),
# scripts/package_toolchain.sh and scripts/check_stdlib_coverage.sh, and the
# stdlib it packages. No self-test target: release-package-probe has no
# make gate that passes --self-test.
#
# package_toolchain.sh stages goostd with `cp -rL`, not `cp -r`: under Bazel
# this probe's goostd data arrives as symlinks into the source tree, and
# plain -r would have packaged the symlinks rather than their content, so
# the tarball would not survive being moved off this machine. Measured
# after the fix: the extracted tarball holds 0 symlinks
# (`find <extracted> -type l | wc -l`).
goo_script_probe(
    name = "release_package_probe",
    # The script packages the compiler and runs it from the package.
    plain_runtime = True,
    script = "//:scripts/release_package_probe.sh",
    data = [
        "//:probe_scripts",
        "//:release_docs",
        "//tools/san:plain_runtime_sim_archive",
        "//goostd:files",
        "//tests/stdlib:tables",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //tools/san:plain_runtime_sim_archive)"},
)

# NOT DECLARED HERE. 7 of the 29 script gates are not one of the targets
# above, each for a measured reason rather than an assumption, held in
# docs/superpowers/plans/2026-08-25-bazel-phase4-probes.md, task 14. All
# seven cannot run in a sandbox at all: podman_image_probe.sh exits 0 with
# no podman, so a sandboxed target would be green while asserting nothing;
# repro_build_probe.sh and archive_determinism_probe.sh each rebuild
# `git archive HEAD`, and a sandbox has no .git; far-collective, far-halo,
# far-jacobi and far-stencil-r2 share a helper that takes arguments and
# need NNG (phase 3c).
#
# Declaring these without their data would give red targets, and tagging
# them manual would give targets that never run -- both worse than
# recording the gap here.

# ---------------------------------------------------------------------------
# The self-test family (Task 3, part B1). Each target runs the gate's script
# with the same arguments as its Make recipe. A red control for each lives in
# tools/teeth/self-test/ and turns only that gate red.
# ---------------------------------------------------------------------------

# Synthetic producers only; reads no repository file but itself.
goo_script_probe(
    name = "frontend_diff_selftest",
    size = "small",
    script = "//:scripts/frontend_diff.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# The runtime-seam gate itself: concurrency.c, channels.c and sync.c reach the
# OS through include/goo_os.h only. The self-test below is its own gate.
goo_script_probe(
    name = "runtime_seam_probe",
    size = "small",
    script = "//:scripts/runtime_seam_probe.sh",
    data = ["//src/runtime:probe_sources"],
    needs_compiler = False,
)

# Copies three runtime files into a scratch tree and mutates the copies.
goo_script_probe(
    name = "runtime_seam_selftest",
    size = "small",
    script = "//:scripts/runtime_seam_probe.sh",
    args = ["--self-test"],
    data = ["//src/runtime:probe_sources"],
    env = {"RUNTIME_SEAM_ROOT": "."},
    needs_compiler = False,
)

# Appends a fake row to a scratch copy of the extractor's output.
goo_script_probe(
    name = "diagnostics_drift_selftest",
    size = "small",
    script = "//:scripts/diagnostics_drift_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/extract_diagnostics.py",
        "//src/types:probe_sources",
    ],
    needs_compiler = False,
)

# A stub compiler on a scratch directory: the real compiler is never run.
goo_script_probe(
    name = "assert_corpus_selftest",
    size = "small",
    script = "//:scripts/assert_corpus.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# Builds a synthetic vendored tree. The real tree is not read, but the probe
# still reads the lexer's reserved words from src/lexer/token.c.
goo_script_probe(
    name = "vendor_drift_selftest",
    size = "small",
    script = "//:scripts/vendor_drift_probe.sh",
    args = ["--self-test"],
    data = [
        "//goostd:files",
        "//third_party:go_pristine",
        "//tools:goo_reserved.py",
        "//src/lexer:probe_sources",
    ],
    needs_compiler = False,
)

# Same data as targets_current, which it mirrors: the self-test copies those
# files into scratch trees and runs the generator on each.
goo_script_probe(
    name = "targets_current_selftest",
    size = "small",
    script = "targets_current.sh",
    args = ["--self-test"],
    data = [
        "census.txt",
        "generated.bzl",
        "//:Makefile",
        "//tools:gen_probe_targets.py",
    ],
    needs_compiler = False,
)

# Stub compilers around the real one: each injection must turn the probe red.
goo_script_probe(
    name = "link_flags_selftest",
    # It tests the default linker, gcc.
    plain_runtime = True,
    size = "small",
    script = "//:scripts/link_flags_probe.sh",
    args = ["--self-test"],
)

goo_script_probe(
    name = "program_dump_selftest",
    size = "small",
    script = "//:scripts/program_dump_probe.sh",
    args = ["--self-test"],
    data = ["//:scripts/program_dump_check.py"],
)

goo_script_probe(
    name = "fpga_equiv_selftest",
    size = "small",
    script = "//:scripts/fpga_equiv_probe.sh",
    args = ["--self-test"],
)

goo_script_probe(
    name = "golden_selftest",
    size = "small",
    script = "//:scripts/run_golden.sh",
    args = ["--self-test"],
)

goo_script_probe(
    name = "diag_format_selftest",
    size = "small",
    script = "//:scripts/diag_format_probe.sh",
    args = ["--self-test"],
    data = ["//tests/diag_format:fixtures"],
)

# The OpenQASM 3 and QIR text that bin/goo writes: the quantum examples are
# pinned byte for byte, a refusal fixture must fail with its text and write no
# file, and each QIR file must carry the adaptive_profile attribute. The script
# defaults to bin/goo, which only the Make build produces, so GOO_BIN names the
# Bazel compiler. It writes only below mktemp -d.
goo_script_probe(
    name = "quantum_emit_selftest",
    size = "small",
    script = "//:scripts/quantum_emit_probe.sh",
    args = ["--self-test"],
    data = ["//tests/quantum_emit:fixtures"],
    env = {"GOO_BIN": "$(rootpath //tools/san:goo)"},
)

goo_script_probe(
    name = "superset_selftest",
    size = "small",
    script = "//:scripts/superset_probe.sh",
    args = ["--self-test"],
    # The script defaults to bin/goo, which only the Make build produces.
    env = {"GOO_BIN": "$(rootpath //tools/san:goo)"},
)

# These measure the COMPILED PROGRAM under valgrind, so a sanitizer leg learns
# nothing from them (see arc_concat_operand_probe above).
goo_script_probe(
    name = "arc_daemon_blocks_selftest",
    size = "small",
    script = "//:scripts/arc_daemon_blocks_probe.sh",
    args = ["--self-test"],
    data = [
        "//bench/daemon:daemon.goo",
        "//goostd:files",
    ],
    tags = ["nosan"],
)

goo_script_probe(
    name = "arc_uaf_selftest",
    size = "small",
    script = "//:scripts/arc_uaf_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/prebuilt_fixture.sh",
        "//goostd:files",
        "//tests/arc_uaf:fixtures",
    ],
    needs_compiler = True,
    needs_cc = True,
    tags = ["nosan"],
)

# The two scheduler self-tests link a mutated copy of one runtime unit ahead of
# the runtime archive, with the host compiler (CC_PROBE).
_RUNTIME_SELFTEST_DATA = [
    # park_mutant.sh builds a runtime archive with one mutated unit.
    "//:scripts/park_mutant.sh",
    "//:scripts/strip_asan_notice.sh",
    "//include:probe_headers",
    "//src/runtime:goo_runtime_archive",
    "//src/runtime:probe_sources",
]

goo_script_probe(
    name = "deadlock_poll_selftest",
    size = "small",
    script = "//:scripts/deadlock_poll_probe.sh",
    args = ["--self-test"],
    data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:deadlock_poll_test.c"],
    env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
    needs_compiler = False,
    needs_cc = True,
    tags = ["notsan"],
)

goo_script_probe(
    name = "false_deadlock_selftest",
    size = "small",
    script = "//:scripts/false_deadlock_probe.sh",
    args = ["--self-test"],
    data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:false_deadlock_test.c"],
    env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
    needs_compiler = False,
    needs_cc = True,
    tags = ["notsan"],
)

# ---------------------------------------------------------------------------
# The goroutine parking gates (#542, design section 6 of
# docs/superpowers/specs/2026-11-25-goroutine-parking-design.md). A goroutine
# that blocks must not hold its worker. Each gate is a suite of the run and the
# --self-test of one script, which turns the script red with runtime mutants.
# The programs are built in the test, because the self-tests link them against
# the mutant archives. The simulator half is //tests/sim:sim_park_probe.
#
#   park_starvation  more waiting goroutines than workers still finish
#   park_scale       10,000 parked goroutines need GOMAXPROCS + 2 threads
#   park_lost_wake   no wake is lost, with the park window held open
#   park_handoff     a goroutine in a foreign call gives its token away
#   far_world        a rank that waits for a peer does not hold a worker
# ---------------------------------------------------------------------------
_PARK_ENV = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"}

# (gate, extra data, needs the compiler, CPUs at the peak)
_PARK_GATES = [
    ("park_starvation", [], True, 8),
    ("park_scale", ["//tests/concurrency:park_scale_stress.c"], False, 2),
    ("park_lost_wake", [
        "//tests/concurrency:park_lost_wake_stress.c",
        "//tests/concurrency:park_timer_test.c",
    ], False, 4),
    ("park_handoff", [
        "//:scripts/park_readline_sticky_eof.py",
        "//goostd:files",
        "//tests/concurrency:park_handoff_stress.c",
    ], True, 2),
    ("far_world", [
        "//:scripts/far-probe.sh",
        "//goostd:files",
    ], True, 8),
]

[
    goo_script_probe(
        name = "%s_%s" % (gate, half),
        args = args,
        # needs_compiler adds the runtime archive itself, and Bazel refuses a
        # label that a list names twice.
        data = [
            d
            for d in _RUNTIME_SELFTEST_DATA
            if not (compiler and d == "//src/runtime:goo_runtime_archive")
        ] + extra,
        env = _PARK_ENV,
        needs_cc = True,
        needs_compiler = compiler,
        script = "//:scripts/%s_probe.sh" % gate,
        size = "medium",
        # notsan: the host gcc links the runtime archive (the "link" category
        # of examples/BUILD).
        tags = [
            "cpu:%d" % cpus,
            "notsan",
        ],
    )
    for gate, extra, compiler, cpus in _PARK_GATES
    for half, args in [
        ("run", []),
        ("selftest", ["--self-test"]),
    ]
]

[
    test_suite(
        name = "%s_probe" % gate,
        tests = [
            ":%s_run" % gate,
            ":%s_selftest" % gate,
        ],
    )
    for gate, _, _, _ in _PARK_GATES
]

goo_script_probe(
    name = "sim_park_selftest",
    size = "small",
    script = "//:scripts/sim_park_probe.sh",
    args = ["--self-test"],
    data = _RUNTIME_SELFTEST_DATA + [
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/concurrency:park_lost_wake_stress.c",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    needs_compiler = False,
    needs_cc = True,
    tags = [
        "cpu:1",
        "notsan",
    ],
)

# The mutant builder that every parking self-test trusts.
goo_script_probe(
    name = "park_mutant_selftest",
    size = "small",
    script = "//:scripts/park_mutant.sh",
    args = ["--self-test"],
    data = _RUNTIME_SELFTEST_DATA + ["//tests/concurrency:fanin_stress.c"],
    env = _PARK_ENV,
    needs_compiler = False,
    needs_cc = True,
    tags = [
        "cpu:5",
        "notsan",
    ],
)

# The filter that the stderr gates trust under --config=asan.
goo_script_probe(
    name = "strip_asan_notice_selftest",
    size = "small",
    script = "//:scripts/strip_asan_notice.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# Builds the simulator runtime with a nested `make build/sim/...`, so it reads
# the Makefile and every runtime source it lists, and writes build/ inside the
# runfiles tree of this one test.
goo_script_probe(
    name = "sim_false_deadlock_selftest",
    size = "small",
    script = "//:scripts/sim_probe.sh",
    args = ["--self-test"],
    data = [
        "//:Makefile",
        "//include:probe_headers",
        "//src/parser:parser.y",
        "//src/runtime:probe_sources",
        "//tests/concurrency:sim_drivers",
        "//third_party:nng-1.12.0.tar.gz",
        "//tools:families.tsv",
        "//src/runtime/sim:sources",
        "//tests/sim:sources",
    ],
    needs_compiler = False,
    needs_cc = True,
    tags = ["notsan"],
)

# The analyser lanes as Bazel actions (Task 4 of the stage 2 plan). The lanes
# are build actions of //tools/analysis (tools/analysis.bzl): one gcc
# -fanalyzer and one clang-tidy action per C file, and one cppcheck action.
# These two gates read the lane outputs from `data` and run no lane, so a
# change to one file re-runs one action per per-file lane, the cppcheck
# action, and these two tests.
#
# The two gates that read the lane outputs are tagged "analysis". The Bazel CI
# job that builds the lanes has cppcheck, gcc-14 and the tool identity. The
# sanitizer and layering jobs build //... under another config and pass
# --build_tag_filters=-analysis. The self-test of the checks (synthetic files)
# needs no lane, so it has no such tag.
_ANALYSIS_DATA = [
    "//tools/analysis:all_sarif",
    "//tools/analysis:cppcheck_aux",
    "//:scripts/analyzer_lanes_probe.sh",
]

_ANALYSIS_ENV = {
    "ANALYSIS_GCC_SARIF": "$(rootpaths //tools/analysis:gcc_analyzer_sarif)",
    "ANALYSIS_TIDY_SARIF": "$(rootpaths //tools/analysis:clang_tidy_sarif)",
    "ANALYSIS_CPPCHECK_FILES": "$(rootpaths //tools/analysis:cppcheck_aux)",
}

goo_script_probe(
    name = "analyzer_lanes_probe",
    script = "//:scripts/analyzer_lanes_probe.sh",
    args = ["--from-data"],
    data = _ANALYSIS_DATA + [
        "//tools/analysis:clang_tidy_sarif",
        "//tools/analysis:gcc_analyzer_sarif",
    ],
    env = _ANALYSIS_ENV,
    needs_compiler = False,
    size = "small",
    tags = ["analysis"],
)

# The checks of --from-data on synthetic files: no lane, no tool but python3.
goo_script_probe(
    name = "analyzer_lanes_from_data_selftest",
    script = "//:scripts/analyzer_lanes_probe.sh",
    args = ["--self-test-from-data"],
    data = ["//tools:cppcheck_xml_to_sarif.py"],
    needs_compiler = False,
    size = "small",
)

# The --self-test half of analyzer-lanes-selftest (the --self-test-from-data
# half is analyzer_lanes_from_data_selftest above). The self-test runs the real
# gcc -fanalyzer, clang-tidy and cppcheck lanes on synthetic C files, so it
# needs the three tools on PATH. analyzer_lanes_selftest.sh puts the PINNED
# clang-tidy (@llvm_toolchain_llvm, the one of tools/analysis) on PATH, and
# `gcc` is the host compiler that CC_PROBE names: .bazelrc sets /usr/bin/gcc
# and CI sets /usr/bin/gcc-14, as for the other needs_cc probes. cppcheck is
# the host tool, from the test PATH. A missing tool is a FAIL (the script
# exits 2), never a skip.
goo_script_probe(
    name = "analyzer_lanes_run_selftest",
    script = "analyzer_lanes_selftest.sh",
    data = [
        "//:cppcheck_lane_docs",
        "//:scripts/analyzer_lanes_probe.sh",
        # include/xalloc.h and include/goo_assert.h: scan.sh passes them as
        # --include, and a missing one is a missingIncludeExplicit result that
        # replaces the MISRA results.
        "//include:probe_headers",
        "//tools:cppcheck_lane_check.py",
        "//tools:cppcheck_parts.py",
        "//tools:cppcheck_xml_to_sarif.py",
        "@llvm_toolchain_llvm//:bin/clang-tidy",
    ],
    env = {"PINNED_CLANG_TIDY": "$(rootpath @llvm_toolchain_llvm//:bin/clang-tidy)"},
    needs_compiler = False,
    size = "small",
    # cppcheck: the sanitizer and layering jobs filter "analysis" (.bazelrc).
    tags = ["analysis"],
)
test_suite(
    name = "analyzer_lanes_selftest",
    tests = [
        ":analyzer_lanes_from_data_selftest",
        ":analyzer_lanes_run_selftest",
    ],
)

# The self-test of findings_probe.sh: synthetic SARIF cases, plus case (g), which
# runs the cppcheck lane on the runtime units, twice, and needs cppcheck from
# the host PATH. Case (g) derives the compile database with
# tools/gen_compile_commands.sh, which runs `make -Bn` (a dry run that runs no
# recipe), so the Makefile is data.
goo_script_probe(
    name = "findings_probe_selftest",
    script = "//:scripts/findings_probe.sh",
    args = ["--self-test"],
    data = SRC_PROBE_SOURCES + [
        "//:Makefile",
        "//:cppcheck_lane_docs",
        "//:findings_probe_files",
        "//:probe_scripts",
        "//include:probe_headers",
        # make -Bn reads tools/families.tsv, the grammar and the NNG tarball (a
        # prerequisite of the archive that the dry run plans).
        "//src/parser:parser.y",
        "//tools:cppcheck_lane_check.py",
        "//tools:cppcheck_parts.py",
        "//tools:cppcheck_xml_to_sarif.py",
        "//third_party:nng-1.12.0.tar.gz",
        "//tools:families.tsv",
        "//tools:findings_gate.py",
        "//tools:gen_compile_commands.sh",
        "//tools:lanes_stamp.py",
        "//tools:sarif_merge.py",
    ],
    # Without it the Makefile runs tools/hermetic_llvm_config.sh while it
    # parses, and that script runs a nested `bazel cquery` (the reason in the
    # comment above _COMPILE_COMMANDS_DATA). Case (g) compares two cppcheck runs
    # over the same database, so the LLVM flags do not change its verdict.
    env = {"LLVM_CONFIG": "/nonexistent"},
    needs_compiler = False,
    size = "small",
    # cppcheck: the sanitizer and layering jobs filter "analysis" (.bazelrc).
    tags = ["analysis"],
)

# tools/run_fixture_test.sh --self-test: fake binaries and hand-written build
# outputs, so no compiler runs. Each check of the runner is shown to fail.
goo_script_probe(
    name = "run_fixture_test_selftest",
    script = "//tools:run_fixture_test.sh",
    args = ["--self-test"],
    needs_compiler = False,
    size = "small",
)

# spin-bootstrap-probe: scripts/spin_bootstrap.sh builds SPIN from the vendored
# tarball. This probe tests that script (the PATH step, the build step, the
# sha256 mismatch), so it runs the script itself and builds spin in the test's
# own temp directory: no spin comes from a build rule here (spin_bootstrap.sh
# sets the build dir and IGNORE_PATH, see there). The script runs `make`, bison
# and the host cc, and no nested bazel. Two targets, as the Make recipe ran the
# script twice, the second time with --self-test; the self-test builds spin
# twice more.
goo_script_probe(
    name = "spin_bootstrap_run",
    script = "spin_bootstrap.sh",
    data = [
        "//:scripts/spin_bootstrap.sh",
        "//third_party:spin-6.5.2.tar.gz",
    ],
    needs_compiler = False,
    size = "small",
)
goo_script_probe(
    name = "spin_bootstrap_selftest",
    script = "spin_bootstrap.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/spin_bootstrap.sh",
        "//third_party:spin-6.5.2.tar.gz",
    ],
    needs_compiler = False,
    size = "small",
)
test_suite(
    name = "spin_bootstrap_probe",
    tests = [
        ":spin_bootstrap_run",
        ":spin_bootstrap_selftest",
    ],
)

# spin-deadlock-model-probe: the model checker run on
# tests/models/deadlock_detector.pml. The spin binary is //third_party:spin,
# built from the vendored tarball by a build action, so CI needs no install and
# the host spin is never read (spin_deadlock_model.sh puts it first on PATH and
# checks that). Each row runs `spin -a` and a host cc build of pan.c, so the
# test needs `cc` on PATH, as the needs_cc probes do. The gate and its
# --self-test are two targets, as the Make recipe ran the script twice.
# The parking rows (FIX=2) take the run to about 55 s on a 4-core CI runner, so
# the 60 s limit of a small test is too close, and the size is medium.
goo_script_probe(
    name = "spin_deadlock_model_run",
    script = "spin_deadlock_model.sh",
    data = [
        "//:scripts/spin_bootstrap.sh",
        "//:scripts/spin_deadlock_model_probe.sh",
        "//tests/models:deadlock_detector.pml",
        "//tests/models:run_deadlock_model.sh",
        "//third_party:spin",
    ],
    env = {"SPIN_BUILT": "$(rootpath //third_party:spin)"},
    needs_compiler = False,
    size = "medium",
)
goo_script_probe(
    name = "spin_deadlock_model_selftest",
    script = "spin_deadlock_model.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/spin_bootstrap.sh",
        "//:scripts/spin_deadlock_model_probe.sh",
        "//tests/models:deadlock_detector.pml",
        "//tests/models:run_deadlock_model.sh",
        "//third_party:spin",
    ],
    env = {"SPIN_BUILT": "$(rootpath //third_party:spin)"},
    needs_compiler = False,
    size = "medium",
)
test_suite(
    name = "spin_deadlock_model_probe",
    tests = [
        ":spin_deadlock_model_run",
        ":spin_deadlock_model_selftest",
    ],
)

# SARIF_SOURCE_MAP (tools/sarif_merge.py, mapped_source): an external
# repository's file is at ../<repo>/ in the runfiles, and the generated
# parser, which the lanes name by its Make path, is the staged copy that the
# cppcheck action wrote.
goo_script_probe(
    name = "findings_probe",
    script = "//:scripts/findings_probe.sh",
    args = ["--from-data"],
    data = _ANALYSIS_DATA + SRC_PROBE_SOURCES + [
        "//tools/analysis:analysed_inputs",
        # The bison #line directives send findings in the generated parser
        # to the grammar.
        "//src/parser:parser.y",
        "//tools/analysis:clang_tidy_sarif",
        "//tools/analysis:gcc_analyzer_sarif",
        "//include:probe_headers",
        "//:findings_probe_files",
        "//:scripts/pthread_return_probe.sh",
        "//tools:findings_gate.py",
        "//tools:probe_verdicts_to_sarif.py",
        "//tools:pthread_return_count.py",
        "//tools:sarif_merge.py",
    ],
    env = dict(_ANALYSIS_ENV, SARIF_SOURCE_MAP = "external/=../:src/parser/parser.tab=tools/analysis/cppcheck/make_paths/src/parser/parser.tab"),
    needs_compiler = False,
    size = "medium",
    tags = ["analysis"],
)


# ---------------------------------------------------------------------------
# Whole-corpus runs (Task 5). Each fixture is one build action, so Bazel runs
# them in parallel and caches each by its own inputs. The gate's test takes
# every result file as data and makes every check of the Make loop.
# ---------------------------------------------------------------------------

# program-dump-probe. The parse stage covers the golden examples and every
# reject fixture; a reject fixture may be refused by its golden message, which
# the action records as REJECTED.
goo_corpus_results(
    name = "dump_parse_results",
    srcs = [
        "//examples:all_fixtures",
        "//tests/golden/reject:files",
    ],
    always_prefixes = ["tests/golden/reject/"],
    extra_inputs = [
        "//:scripts/program_dump_check.py",
        "//examples:subpackages",
        "//tests/golden/reject:subpackages",
    ],
    out_suffixes = [".res"],
    sibling = ".expected.txt",
    script = "//:scripts/program_dump_probe.sh",
    sidecars = [".err.txt"],
    suffix = ".goo",
    tool_args = [
        "--build-one",
        "parse",
    ],
)

goo_corpus_results(
    name = "dump_typed_results",
    srcs = ["//examples:all_fixtures"],
    extra_inputs = [
        "//:scripts/program_dump_check.py",
        "//examples:subpackages",
    ],
    out_suffixes = [".res"],
    sibling = ".expected.txt",
    script = "//:scripts/program_dump_probe.sh",
    suffix = ".goo",
    tool_args = [
        "--build-one",
        "typed",
    ],
)

goo_script_probe(
    name = "program_dump_probe",
    size = "small",
    script = "//:scripts/program_dump_probe.sh",
    args = [
        "--aggregate",
        "tests/probes/dump_parse_results",
        "tests/probes/dump_typed_results",
    ],
    data = [
        ":dump_parse_results",
        ":dump_typed_results",
        "//:scripts/program_dump_check.py",
        "//tests/golden/reject:goo",
    ],
)

# superset-probe. L1 and L2 (a parse and a compile) are the actions. L3 RUNS
# the program, and a run depends on timing, so it stays in the test below.
goo_corpus_results(
    name = "superset_results",
    srcs = ["//third_party/go-test-corpus:programs"],
    # The known-hang list changes the limit of a listed program (ruling R19).
    extra_inputs = ["//:tests/superset/known-hang.txt"],
    out_suffixes = [
        ".res",
        ".bin",
    ],
    script = "//:scripts/superset_probe.sh",
    strip_prefix = "third_party/go-test-corpus/go1.27.4/",
    suffix = ".go",
    tool_args = ["--build-one"],
)

goo_script_probe(
    name = "superset_probe",
    size = "small",
    script = "//:scripts/superset_probe.sh",
    args = [
        "--aggregate",
        "tests/probes/superset_results",
    ],
    data = [
        ":superset_results",
        "//:tests/superset/pass-L1.txt",
        "//:tests/superset/pass-L2.txt",
        "//:tests/superset/pass-L3.txt",
        "//:tests/superset/known-hang.txt",
        "//third_party/go-test-corpus:files",
    ],
    needs_compiler = False,
    # Not `nosan`: measured 2026-12-01, the slowest compile of the corpus
    # (turing.go, 31 s plain) takes 33 s with the ASan compiler, under the
    # 60 s bar and the 120 s action limit (SUPERSET_BUILD_TIMEOUT).
    # The L3 phase runs 10 s-limited programs on every core (xargs -P nproc),
    # so a second test in parallel could push one over its limit.
    tags = ["exclusive"],
)

# spec-conformance. The compile of each run and reject row is an action. The
# program RUNS, and the `goo test` row, stay in the test: a run depends on
# timing (the TSV marks it "timeout 10 s per fixture").
goo_corpus_results(
    name = "spec_results",
    srcs = ["//tests/spec:goo"],
    extra_inputs = ["//tests/spec:dirs"],
    out_suffixes = [
        ".res",
        ".bin",
    ],
    script = "//:scripts/run_spec_conformance.sh",
    strip_prefix = "tests/spec/",
    suffix = ".goo",
    tool_args = ["--build-one"],
)

goo_script_probe(
    name = "spec_conformance",
    size = "small",
    script = "//:scripts/run_spec_conformance.sh",
    args = [
        "--aggregate",
        "tests/probes/spec_results",
    ],
    data = [
        ":spec_results",
        "//:docs/GO_SPEC_CONFORMANCE.md",
        "//tests/spec:all",
    ],
)

# The self-test of the aggregating script. It is not a row of the table, so
# it runs under `bazel test //...` and not in //:verify_core.
goo_script_probe(
    name = "spec_conformance_selftest",
    size = "small",
    script = "//:scripts/run_spec_conformance.sh",
    args = ["--self-test"],
    data = [
        "//:docs/GO_SPEC_CONFORMANCE.md",
        "//tests/spec:all",
    ],
    needs_compiler = False,
)

# smoke-stdlib. The compile is the action. The run stays in the test.
goo_corpus_results(
    name = "smoke_stdlib_results",
    srcs = ["//examples:stdlib_smoke.goo"],
    out_suffixes = [
        ".res",
        ".bin",
    ],
    script = "//:scripts/smoke_stdlib.sh",
    strip_prefix = "examples/",
    suffix = ".goo",
    tool_args = ["--build-one"],
)

goo_script_probe(
    name = "smoke_stdlib",
    size = "small",
    script = "//:scripts/smoke_stdlib.sh",
    args = [
        "--aggregate",
        "tests/probes/smoke_stdlib_results",
    ],
    data = [":smoke_stdlib_results"],
    needs_compiler = False,
)

goo_script_probe(
    name = "smoke_stdlib_selftest",
    size = "small",
    script = "//:scripts/smoke_stdlib.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# The 45 single-fixture golden gates (family 'fixture probe (golden)', Task 6).
# They were generated from the Makefile recipes by tools/gen_probe_targets.py.
# The recipes are deleted, so these declarations are the only source, written
# by hand: the generator no longer emits them. The sources are the examples/
# programs and their .expected.txt files.
goo_fixture(
    name = "append_probe",
    src = "//examples:append_probe.goo",
    expected = "//examples:append_probe.expected.txt",
)

goo_fixture(
    name = "baseline_probe",
    src = "//examples:baseline_probe.goo",
    expected = "//examples:baseline_probe.expected.txt",
)

goo_fixture(
    name = "block_scope_probe",
    src = "//examples:block_scope_probe.goo",
    expected = "//examples:block_scope_probe.expected.txt",
)

goo_fixture(
    name = "break_nested_probe",
    src = "//examples:break_nested.goo",
    expected = "//examples:break_nested.expected.txt",
)

goo_fixture(
    name = "break_probe",
    src = "//examples:break_probe.goo",
    expected = "//examples:break_probe.expected.txt",
)

goo_fixture(
    name = "cap_probe",
    src = "//examples:cap_probe.goo",
    expected = "//examples:cap_probe.expected.txt",
)

goo_fixture(
    name = "chan_elem_probe",
    src = "//examples:chan_elem_probe.goo",
    expected = "//examples:chan_elem_probe.expected.txt",
)

goo_fixture(
    name = "chan_padded_probe",
    src = "//examples:chan_padded_probe.goo",
    expected = "//examples:chan_padded_probe.expected.txt",
)

goo_fixture(
    name = "chan_probe",
    src = "//examples:chan_probe.goo",
    expected = "//examples:chan_probe.expected.txt",
)

goo_fixture(
    name = "chan_uint_probe",
    src = "//examples:chan_uint_probe.goo",
    expected = "//examples:chan_uint_probe.expected.txt",
)

goo_fixture(
    name = "charlit_probe",
    src = "//examples:charlit_probe.goo",
    expected = "//examples:charlit_probe.expected.txt",
)

goo_fixture(
    name = "commaok_probe",
    src = "//examples:commaok_probe.goo",
    expected = "//examples:commaok_probe.expected.txt",
)

goo_fixture(
    name = "conststr_nul_probe",
    src = "//examples:conststr_nul_probe.goo",
    expected = "//examples:conststr_nul_probe.expected.txt",
)

goo_fixture(
    name = "conststr_probe",
    src = "//examples:conststr_probe.goo",
    expected = "//examples:conststr_probe.expected.txt",
)

goo_fixture(
    name = "continue_probe",
    src = "//examples:continue_probe.goo",
    expected = "//examples:continue_probe.expected.txt",
)

goo_fixture(
    name = "conv_probe",
    src = "//examples:conv_probe.goo",
    expected = "//examples:conv_probe.expected.txt",
)

goo_fixture(
    name = "enum_probe",
    src = "//examples:enum_ctor_probe.goo",
    expected = "//examples:enum_ctor_probe.expected.txt",
)

goo_fixture(
    name = "erru_abi_probe",
    src = "//examples:erru_abi_probe.goo",
    expected = "//examples:erru_abi_probe.expected.txt",
)

goo_fixture(
    name = "erru_catch_probe",
    src = "//examples:erru_catch_probe.goo",
    expected = "//examples:erru_catch_probe.expected.txt",
)

goo_fixture(
    name = "erru_error_probe",
    src = "//examples:erru_error_probe.goo",
    expected = "//examples:erru_error_probe.expected.txt",
)

goo_fixture(
    name = "escape_probe",
    src = "//examples:escape_probe.goo",
    expected = "//examples:escape_probe.expected.txt",
    # The Make recipe had a 10 s limit (the others had none).
    timeout_s = 10,
)

goo_fixture(
    name = "escape_range_probe",
    src = "//examples:escape_range_probe.goo",
    expected = "//examples:escape_range_probe.expected.txt",
    # The Make recipe had a 10 s limit (the others had none).
    timeout_s = 10,
)

goo_fixture(
    name = "file_io_probe",
    src = "//examples:file_io_probe.goo",
    expected = "//examples:file_io_probe.expected.txt",
)

goo_fixture(
    name = "go_probe",
    src = "//examples:go_probe.goo",
    expected = "//examples:go_probe.expected.txt",
)

goo_fixture(
    name = "guard_probe",
    src = "//examples:guard_probe.goo",
    expected = "//examples:guard_probe.expected.txt",
)

goo_fixture(
    name = "hexesc_probe",
    src = "//examples:hexesc_probe.goo",
    expected = "//examples:hexesc_probe.expected.txt",
)

goo_fixture(
    name = "int64_probe",
    src = "//examples:int64_probe.goo",
    expected = "//examples:int64_probe.expected.txt",
)

goo_fixture(
    name = "lvalue_probe",
    src = "//examples:lvalue_probe.goo",
    expected = "//examples:lvalue_probe.expected.txt",
)

goo_fixture(
    name = "m10_probe",
    src = "//examples:m10_probe.goo",
    expected = "//examples:m10_probe.expected.txt",
)

goo_fixture(
    name = "map_probe",
    src = "//examples:map_probe.goo",
    expected = "//examples:map_probe.expected.txt",
)

goo_fixture(
    name = "match_probe",
    src = "//examples:match_probe.goo",
    expected = "//examples:match_probe.expected.txt",
)

goo_fixture(
    name = "methods_probe",
    src = "//examples:methods_probe.goo",
    expected = "//examples:methods_probe.expected.txt",
)

goo_fixture(
    name = "new_probe",
    src = "//examples:new_probe.goo",
    expected = "//examples:new_probe.expected.txt",
)

goo_fixture(
    name = "nullable_abi_probe",
    src = "//examples:nullable_abi_probe.goo",
    expected = "//examples:nullable_abi_probe.expected.txt",
)

goo_fixture(
    name = "nullable_assign_probe",
    src = "//examples:nullable_assign_probe.goo",
    expected = "//examples:nullable_assign_probe.expected.txt",
)

goo_fixture(
    name = "nullable_iflet_probe",
    src = "//examples:nullable_iflet_probe.goo",
    expected = "//examples:nullable_iflet_probe.expected.txt",
)

goo_fixture(
    name = "nullable_intret_probe",
    src = "//examples:nullable_intret_probe.goo",
    expected = "//examples:nullable_intret_probe.expected.txt",
)

goo_fixture(
    name = "nullable_nilcmp_probe",
    src = "//examples:nullable_nilcmp_probe.goo",
    expected = "//examples:nullable_nilcmp_probe.expected.txt",
)

goo_fixture(
    name = "nullable_width_probe",
    src = "//examples:nullable_width_probe.goo",
    expected = "//examples:nullable_width_probe.expected.txt",
)

goo_fixture(
    name = "pointer_probe",
    src = "//examples:pointer_probe.goo",
    expected = "//examples:pointer_probe.expected.txt",
)

goo_fixture(
    name = "pointer_write_probe",
    src = "//examples:pointer_write_probe.goo",
    expected = "//examples:pointer_write_probe.expected.txt",
)

goo_fixture(
    name = "select_probe",
    src = "//examples:select_probe.goo",
    expected = "//examples:select_probe.expected.txt",
)

goo_fixture(
    name = "strindex_probe",
    src = "//examples:strindex_probe.goo",
    expected = "//examples:strindex_probe.expected.txt",
)

goo_fixture(
    name = "switch_probe",
    src = "//examples:switch_probe.goo",
    expected = "//examples:switch_probe.expected.txt",
)

goo_fixture(
    name = "unbuffered_probe",
    src = "//examples:unbuffered_probe.goo",
    expected = "//examples:unbuffered_probe.expected.txt",
)

# ---------------------------------------------------------------------------
# The two golden-family gates that tools/gen_probe_targets.py refuses (it
# refuses a recipe that generates its source or passes arguments), on the
# compile/run split (tools/goo_fixture.bzl).
# ---------------------------------------------------------------------------

# osargs-probe: the Make recipe runs the binary with two arguments and compares
# the output with printf 'true\n3\nalpha'. The expected file is that value.
# Make compares through a command substitution, which drops trailing newlines;
# this test compares byte for byte, so it is the stricter of the two.
goo_fixture(
    name = "osargs_probe",
    src = "//examples:osargs_probe.goo",
    expected = "osargs_probe_args.expected.txt",
    run_args = "alpha beta",
)

# asi-gocompat-probe: one case for each committed source
# asi_gocompat/gc_<case>.goo, with its expected output in
# asi_gocompat/gc_<case>.expected.txt (the sources were extracted from the
# printf lines of the deleted Make recipe). The case list is the glob, so
# removing a source shrinks the suite only through a visible diff of that
# source, never through a forgotten line in this file. A source with no
# expected file, or an expected file with no source, stops the analysis. Each
# case is its own fixture, so a compiler edit re-runs only the cases whose
# binary changed. The suite is the gate.
_ASI_PREFIX = "asi_gocompat/gc_"
_ASI_SRCS = glob([_ASI_PREFIX + "*.goo"])
_ASI_EXPECTED = glob([_ASI_PREFIX + "*.expected.txt"])
_ASI_GOCOMPAT = sorted([s[len(_ASI_PREFIX):-len(".goo")] for s in _ASI_SRCS])
_ASI_EXPECTED_STEMS = sorted([e[len(_ASI_PREFIX):-len(".expected.txt")] for e in _ASI_EXPECTED])

[
    fail("asi_gocompat: the source gc_%s.goo has no gc_%s.expected.txt" % (stem, stem))
    for stem in _ASI_GOCOMPAT
    if stem not in _ASI_EXPECTED_STEMS
]

[
    fail("asi_gocompat: gc_%s.expected.txt has no gc_%s.goo" % (stem, stem))
    for stem in _ASI_EXPECTED_STEMS
    if stem not in _ASI_GOCOMPAT
]

[
    fail("asi_gocompat: no case source found under tests/probes/asi_gocompat")
    for _ in [0]
    if not _ASI_GOCOMPAT
]

[goo_fixture(
    name = "asi_gocompat_probe__" + stem,
    src = "asi_gocompat/gc_" + stem + ".goo",
    expected = "asi_gocompat/gc_" + stem + ".expected.txt",
) for stem in _ASI_GOCOMPAT]

test_suite(
    name = "asi_gocompat_probe",
    tests = [":asi_gocompat_probe__" + stem for stem in _ASI_GOCOMPAT],
)

# The trimmed LLVM archive tool. --gate runs the self-test, which builds a tiny
# fake upstream archive and fake pins (no LLVM, no download), and then
# --check-pins, which reads the REAL MODULE.bazel, upstream.txt and
# expected.sha256 and fails when the pins disagree.
goo_script_probe(
    name = "llvm_repack_selftest",
    size = "small",
    script = "//tools:llvm/repack.sh",
    args = [
        "--gate",
        "--pin", "$(rootpath //tools:llvm/upstream.txt)",
        "--module", "$(rootpath //:MODULE.bazel)",
        "--expected", "$(rootpath //tools:llvm/expected.sha256)",
    ],
    data = [
        "//:MODULE.bazel",
        "//tools:llvm/expected.sha256",
        "//tools:llvm/upstream.txt",
    ],
    needs_compiler = False,
)


# The 25 printf fixture gates (family 'fixture probe (generated source:
# reject/abort/behaviour)', Task 8). They were generated from the Makefile
# recipes by tools/gen_probe_targets.py; the recipes are deleted, so the
# targets live here and the sources under fixtures/ are the only copy.
# Each gate's comment is its Makefile recipe's, kept with it.

# Index-bounds-checking Task 2: array-index READ and WRITE (arr[i], arr[i]=x)
# out of range must abort (non-zero exit + "bounds check failed"), not access
# past the fixed array. Uses a VARIABLE index — a constant OOB array index is
# a Go compile error and would not exercise the runtime check.
goo_expect_probe(
    name = "array_bounds_probe__arb_oob",
    src = "//tests/probes/fixtures:array-bounds-probe/arb_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "array_bounds_probe__awb_oob",
    src = "//tests/probes/fixtures:array-bounds-probe/awb_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
test_suite(
    name = "array_bounds_probe",
    tests = [
        ":array_bounds_probe__arb_oob",
        ":array_bounds_probe__awb_oob",
    ],
)

# math/bits Div panics on divide-by-zero (y==0) and overflow (y<=hi). Guards
# that both taken panics exit 2 (Go-conformant per Task 6; GOO_PANIC_ABORT=1
# restores the old abort()/134 for debugging) with the runtime-error message
# (the non-panic paths are in bits_div_probe).
goo_expect_probe(
    name = "bits_div_abort_probe__div_dz",
    src = "//tests/probes/fixtures:bits-div-abort-probe/div_dz.goo",
    exit_code = 2,
    stderr_contains = "integer divide by zero",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "bits_div_abort_probe__div_of",
    src = "//tests/probes/fixtures:bits-div-abort-probe/div_of.goo",
    exit_code = 2,
    stderr_contains = "integer overflow",
    stderr_ignorecase = True,
)
test_suite(
    name = "bits_div_abort_probe",
    tests = [
        ":bits_div_abort_probe__div_dz",
        ":bits_div_abort_probe__div_of",
    ],
)

# Task 2 (stdlib unblocker): `[]T(expr)` is only supported for []byte(string)
# in v1 (expression_checker.c's AST_SLICE_CONVERSION case) — any other
# element type (`[]int("x")`) must reject with the v1-scoped diagnostic,
# not reach codegen with no lowering.
goo_reject_probe(
    name = "bytesconv_reject_probe__bytesconv_reject",
    src = "//tests/probes/fixtures:bytesconv-reject-probe/bytesconv_reject.goo",
    stderr_contains = "only supported for",
)
test_suite(
    name = "bytesconv_reject_probe",
    tests = [
        ":bytesconv_reject_probe__bytesconv_reject",
    ],
)

# extern "C": each form that cannot cross a C call is refused with its reason.
goo_reject_probe(
    name = "extern_c_reject_probe__argument_count",
    src = "//tests/probes/fixtures:extern-c-reject-probe/argument_count.goo",
    stderr_contains = "wrong number of arguments to 'f': want 1, got 2",
)
goo_reject_probe(
    name = "extern_c_reject_probe__argument_int",
    src = "//tests/probes/fixtures:extern-c-reject-probe/argument_int.goo",
    stderr_contains = "argument 1 has type int64, and the parameter has type int32",
)
goo_reject_probe(
    name = "extern_c_reject_probe__argument_overflow",
    src = "//tests/probes/fixtures:extern-c-reject-probe/argument_overflow.goo",
    stderr_contains = "overflows int8",
)
goo_reject_probe(
    name = "extern_c_reject_probe__argument_pointer",
    src = "//tests/probes/fixtures:extern-c-reject-probe/argument_pointer.goo",
    stderr_contains = "argument 1 has type *int32, and the parameter has type *uint8",
)
goo_reject_probe(
    name = "extern_c_reject_probe__builtin_name",
    src = "//tests/probes/fixtures:extern-c-reject-probe/builtin_name.goo",
    stderr_contains = "cannot have the name 'println'",
)
goo_reject_probe(
    name = "extern_c_reject_probe__declared_twice",
    src = "//tests/probes/fixtures:extern-c-reject-probe/declared_twice.goo",
    stderr_contains = "'f' already declared",
)
goo_reject_probe(
    name = "extern_c_reject_probe__defer_statement",
    src = "//tests/probes/fixtures:extern-c-reject-probe/defer_statement.goo",
    stderr_contains = "defer cannot run 'f'",
)
goo_reject_probe(
    name = "extern_c_reject_probe__float_argument",
    src = "//tests/probes/fixtures:extern-c-reject-probe/float_argument.goo",
    stderr_contains = "argument 1 has type float32, and the parameter has type float64",
)
goo_reject_probe(
    name = "extern_c_reject_probe__float_int_argument",
    src = "//tests/probes/fixtures:extern-c-reject-probe/float_int_argument.goo",
    stderr_contains = "argument 1 has type int64, and the parameter has type float64",
)
goo_reject_probe(
    name = "extern_c_reject_probe__float_overflow",
    src = "//tests/probes/fixtures:extern-c-reject-probe/float_overflow.goo",
    stderr_contains = "constant 1e+300 overflows float32",
)
goo_reject_probe(
    name = "extern_c_reject_probe__float_to_integer",
    src = "//tests/probes/fixtures:extern-c-reject-probe/float_to_integer.goo",
    stderr_contains = "argument 1 has type float64, and the parameter has type int32",
)
goo_reject_probe(
    name = "extern_c_reject_probe__func_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/func_param.goo",
    stderr_contains = "cannot cross a C call",
)
goo_reject_probe(
    name = "extern_c_reject_probe__function_value",
    src = "//tests/probes/fixtures:extern-c-reject-probe/function_value.goo",
    stderr_contains = "'f' can only be called",
)
goo_reject_probe(
    name = "extern_c_reject_probe__go_statement",
    src = "//tests/probes/fixtures:extern-c-reject-probe/go_statement.goo",
    stderr_contains = "go cannot run 'f'",
)
goo_reject_probe(
    name = "extern_c_reject_probe__int_named",
    src = "//tests/probes/fixtures:extern-c-reject-probe/int_named.goo",
    stderr_contains = "parameter 'n' has type int, and C int has 32 bits",
)
goo_reject_probe(
    name = "extern_c_reject_probe__int_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/int_param.goo",
    stderr_contains = "extern \"C\": parameter 'n' has type int, and C int has 32 bits. Use int32 or int64.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__int_pointer",
    src = "//tests/probes/fixtures:extern-c-reject-probe/int_pointer.goo",
    stderr_contains = "parameter 'fds' points to int, and C int has 32 bits. Use *int32 or *int64.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__int_pointer_named",
    src = "//tests/probes/fixtures:extern-c-reject-probe/int_pointer_named.goo",
    stderr_contains = "parameter 'argv' points to uint, and C unsigned int has 32 bits. Use *uint32 or *uint64.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__int_pointer_result",
    src = "//tests/probes/fixtures:extern-c-reject-probe/int_pointer_result.goo",
    stderr_contains = "the result points to int, and C int has 32 bits. Use *int32 or *int64.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__int_result",
    src = "//tests/probes/fixtures:extern-c-reject-probe/int_result.goo",
    stderr_contains = "the result has type int, and C int has 32 bits",
)
goo_reject_probe(
    name = "extern_c_reject_probe__interface_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/interface_param.goo",
    stderr_contains = "cannot cross a C call",
)
goo_reject_probe(
    name = "extern_c_reject_probe__main_name",
    src = "//tests/probes/fixtures:extern-c-reject-probe/main_name.goo",
    stderr_contains = "cannot have the name 'init'",
)
goo_reject_probe(
    name = "extern_c_reject_probe__map_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/map_param.goo",
    stderr_contains = "parameter 'm' has type map",
)
goo_reject_probe(
    name = "extern_c_reject_probe__other_abi",
    src = "//tests/probes/fixtures:extern-c-reject-probe/other_abi.goo",
    stderr_contains = "the only ABI that extern knows is \"C\"",
)
goo_reject_probe(
    name = "extern_c_reject_probe__other_word",
    src = "//tests/probes/fixtures:extern-c-reject-probe/other_word.goo",
    stderr_contains = "a declaration cannot start with a name",
)
goo_reject_probe(
    name = "extern_c_reject_probe__reserved_name",
    src = "//tests/probes/fixtures:extern-c-reject-probe/reserved_name.goo",
    stderr_contains = "the name 'goo_alloc' is reserved",
)
goo_reject_probe(
    name = "extern_c_reject_probe__slice_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/slice_param.goo",
    stderr_contains = "parameter 's' has type []uint8, which cannot cross a C call",
)
goo_reject_probe(
    name = "extern_c_reject_probe__spread",
    src = "//tests/probes/fixtures:extern-c-reject-probe/spread.goo",
    stderr_contains = "a C function cannot take a spread slice",
)
goo_reject_probe(
    name = "extern_c_reject_probe__string_nul",
    src = "//tests/probes/fixtures:extern-c-reject-probe/string_nul.goo",
    stderr_contains = "argument 1 contains a NUL byte",
)
goo_reject_probe(
    name = "extern_c_reject_probe__string_result",
    src = "//tests/probes/fixtures:extern-c-reject-probe/string_result.goo",
    stderr_contains = "the result has type string, which cannot cross a C call",
)
goo_reject_probe(
    name = "extern_c_reject_probe__string_variable",
    src = "//tests/probes/fixtures:extern-c-reject-probe/string_variable.goo",
    stderr_contains = "argument 1 must be a constant string, because C needs a NUL at the end. Use *uint8 for a buffer.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__struct_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/struct_param.goo",
    stderr_contains = "parameter 'p' has type P, which cannot cross a C call",
)
goo_reject_probe(
    name = "extern_c_reject_probe__two_results",
    src = "//tests/probes/fixtures:extern-c-reject-probe/two_results.goo",
    stderr_contains = "a C function has one result or none",
)
goo_reject_probe(
    name = "extern_c_reject_probe__uint_param",
    src = "//tests/probes/fixtures:extern-c-reject-probe/uint_param.goo",
    stderr_contains = "parameter 'n' has type uint, and C unsigned int has 32 bits. Use uint32 or uint64.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_alone",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_alone.goo",
    stderr_contains = "a variadic C function needs a parameter before ...any",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_huge_part",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_huge_part.goo",
    stderr_contains = "a constant in the variable part has 32 bits",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_int",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_int.goo",
    stderr_contains = "argument 2 has type int or int64, which are one type. Write int32(x) for 32 bits or int64(x) for 64 bits.",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_large_constant",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_large_constant.goo",
    stderr_contains = "a constant in the variable part has 32 bits",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_other_type",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_other_type.goo",
    stderr_contains = "a variadic C function has ...any, and no other ...T",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_slice",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_slice.goo",
    stderr_contains = "argument 2 has type []int32, which cannot cross a C call",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_string_variable",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_string_variable.goo",
    stderr_contains = "argument 2 must be a constant string",
)
goo_reject_probe(
    name = "extern_c_reject_probe__variadic_uint",
    src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_uint.goo",
    stderr_contains = "argument 2 has type uint or uint64",
)
test_suite(
    name = "extern_c_reject_probe",
    tests = [
        ":extern_c_reject_probe__argument_count",
        ":extern_c_reject_probe__argument_int",
        ":extern_c_reject_probe__argument_overflow",
        ":extern_c_reject_probe__argument_pointer",
        ":extern_c_reject_probe__builtin_name",
        ":extern_c_reject_probe__declared_twice",
        ":extern_c_reject_probe__defer_statement",
        ":extern_c_reject_probe__float_argument",
        ":extern_c_reject_probe__float_int_argument",
        ":extern_c_reject_probe__float_overflow",
        ":extern_c_reject_probe__float_to_integer",
        ":extern_c_reject_probe__func_param",
        ":extern_c_reject_probe__function_value",
        ":extern_c_reject_probe__go_statement",
        ":extern_c_reject_probe__int_named",
        ":extern_c_reject_probe__int_param",
        ":extern_c_reject_probe__int_pointer",
        ":extern_c_reject_probe__int_pointer_named",
        ":extern_c_reject_probe__int_pointer_result",
        ":extern_c_reject_probe__int_result",
        ":extern_c_reject_probe__interface_param",
        ":extern_c_reject_probe__main_name",
        ":extern_c_reject_probe__map_param",
        ":extern_c_reject_probe__other_abi",
        ":extern_c_reject_probe__other_word",
        ":extern_c_reject_probe__reserved_name",
        ":extern_c_reject_probe__slice_param",
        ":extern_c_reject_probe__spread",
        ":extern_c_reject_probe__string_nul",
        ":extern_c_reject_probe__string_result",
        ":extern_c_reject_probe__string_variable",
        ":extern_c_reject_probe__struct_param",
        ":extern_c_reject_probe__two_results",
        ":extern_c_reject_probe__uint_param",
        ":extern_c_reject_probe__variadic_alone",
        ":extern_c_reject_probe__variadic_huge_part",
        ":extern_c_reject_probe__variadic_int",
        ":extern_c_reject_probe__variadic_large_constant",
        ":extern_c_reject_probe__variadic_other_type",
        ":extern_c_reject_probe__variadic_slice",
        ":extern_c_reject_probe__variadic_string_variable",
        ":extern_c_reject_probe__variadic_uint",
    ],
)

# P2-2: a user-function call with the wrong number of arguments must be
# rejected at type-check with a clean source-located diagnostic, NOT reach
# the LLVM verifier ("Incorrect number of arguments passed to called
# function!"). Covers too-few and too-many; the OK fixture (correct arity,
# a method call, and variadic builtins) must still compile so we don't
# over-reject.
goo_reject_probe(
    name = "call_arity_probe__ca_few",
    src = "//tests/probes/fixtures:call-arity-probe/ca_few.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "call_arity_probe__ca_many",
    src = "//tests/probes/fixtures:call-arity-probe/ca_many.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "call_arity_probe__ca_method",
    src = "//tests/probes/fixtures:call-arity-probe/ca_method.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "call_arity_probe__ca_ok",
    src = "//tests/probes/fixtures:call-arity-probe/ca_ok.goo",
    accept = True,
)
test_suite(
    name = "call_arity_probe",
    tests = [
        ":call_arity_probe__ca_few",
        ":call_arity_probe__ca_many",
        ":call_arity_probe__ca_method",
        ":call_arity_probe__ca_ok",
    ],
)

# Embedding: duplicate member names (Base twice, or Base + field Base) reject.
goo_reject_probe(
    name = "embed_dup_reject_probe__embed_dup_reject",
    src = "//tests/probes/fixtures:embed-dup-reject-probe/embed_dup_reject.goo",
    stderr_contains = "duplicate field name 'Base'",
)
test_suite(
    name = "embed_dup_reject_probe",
    tests = [
        ":embed_dup_reject_probe__embed_dup_reject",
    ],
)

# Embedding: enum variant bodies share struct_field_list; embedding there is out of scope.
goo_reject_probe(
    name = "embed_enum_reject_probe__embed_enum_reject",
    src = "//tests/probes/fixtures:embed-enum-reject-probe/embed_enum_reject.goo",
    stderr_contains = "embedded fields are not supported in enum variants",
)
test_suite(
    name = "embed_enum_reject_probe",
    tests = [
        ":embed_enum_reject_probe__embed_enum_reject",
    ],
)

# P1-1: error(msg) builtin — recognition + string-arg type-check. The bad forms
# error() (wrong arity) and error(5) (non-string arg) must each be rejected by
# the type checker's `error` special-case with its OWN diagnostic, and must NOT
# reach the LLVM verifier (no invalid-IR crash).
#
# The assertions key on the special-case's specific messages ("expects exactly
# one string argument" / "argument must be a string"), not just the substring
# "error". This is deliberate: that special-case only fires when the predeclared
# `error` builtin resolves in scope (registered in type_checker.c). If the
# registration is removed, `error(...)` instead falls through to ordinary
# identifier resolution and fails with "Undefined variable 'error'" — which would
# NOT match these patterns, turning this probe RED. So the probe genuinely
# exercises the builtin registration, not just the pre-existing name match.
goo_reject_probe(
    name = "error_arity_probe__error_arity_intarg",
    src = "//tests/probes/fixtures:error-arity-probe/error_arity_intarg.goo",
    stderr_contains = "argument must be a string",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "error_arity_probe__error_arity_noargs",
    src = "//tests/probes/fixtures:error-arity-probe/error_arity_noargs.goo",
    stderr_contains = "error expects exactly one string argument",
    stderr_ignorecase = True,
)
test_suite(
    name = "error_arity_probe",
    tests = [
        ":error_arity_probe__error_arity_intarg",
        ":error_arity_probe__error_arity_noargs",
    ],
)

# Receiver-kind soundness (Go method-set rule): a pointer-receiver method is in
# the method set of *T only, not value T. So a VALUE concrete must NOT satisfy an
# interface whose method has a pointer receiver — reject it here (not an
# LLVM-verifier crash). Embedding composes: a value outer embedding a VALUE field
# whose method has a pointer receiver is likewise rejected (the promoted method
# needs an addressable owner). Over-rejection guards: a POINTER concrete, and a
# value outer embedding a value field with a VALUE-receiver method, must compile.
goo_reject_probe(
    name = "iface_recv_kind_probe__recvkind_direct",
    src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_direct.goo",
    stderr_contains = "does not implement",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "iface_recv_kind_probe__recvkind_embed",
    src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_embed.goo",
    stderr_contains = "does not implement",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "iface_recv_kind_probe__recvkind_ptr_ok",
    src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_ptr_ok.goo",
    accept = True,
)
test_suite(
    name = "iface_recv_kind_probe",
    tests = [
        ":iface_recv_kind_probe__recvkind_direct",
        ":iface_recv_kind_probe__recvkind_embed",
        ":iface_recv_kind_probe__recvkind_ptr_ok",
    ],
)

# Generic map values: Go's map values are NOT addressable. &m[k] and partial
# writes through a STRUCT or ARRAY map value (m[k].F = v, m[k][i] = v) must
# reject at compile time — without the guard the lvalue path would silently
# mutate a private box nobody reads back. Sibling of map_value_write_probe
# (examples/), which pins the two partial-write forms that ARE legal Go and
# must NOT reject: m[k][i] = v on a SLICE-valued map (the slice header aliases
# its backing array) and m[k].F = v on a POINTER-valued map (auto-deref).
goo_reject_probe(
    name = "map_addr_reject_probe__map_addr_reject",
    src = "//tests/probes/fixtures:map-addr-reject-probe/map_addr_reject.goo",
    stderr_contains = "cannot take the address of a map value",
)
goo_reject_probe(
    name = "map_addr_reject_probe__map_array_reject",
    src = "//tests/probes/fixtures:map-addr-reject-probe/map_array_reject.goo",
    stderr_contains = "cannot assign through a map value",
)
goo_reject_probe(
    name = "map_addr_reject_probe__map_field_reject",
    src = "//tests/probes/fixtures:map-addr-reject-probe/map_field_reject.goo",
    stderr_contains = "cannot assign through a map value",
)
test_suite(
    name = "map_addr_reject_probe",
    tests = [
        ":map_addr_reject_probe__map_addr_reject",
        ":map_addr_reject_probe__map_array_reject",
        ":map_addr_reject_probe__map_field_reject",
    ],
)

# Task 2 (generic map values): calling a MISSING dispatch-table entry must
# hit the existing nil-func panic (zero-guard unbox yields the {NULL,NULL}
# fat pointer), not segfault. Mirrors funcnil-abort-probe's structure — same
# panic mechanism (call_codegen.c's indirect-call guard), same assertions
# (exit 2, Go-conformant per Task 6, GOO_PANIC_ABORT=1 restores the old
# abort()/134 for debugging + "nil function" on stderr) — with the func
# value read out of a map lookup instead of a bare zero-valued var.
goo_expect_probe(
    name = "map_nilfunc_abort_probe__map_nilfunc_abort",
    src = "//tests/probes/fixtures:map-nilfunc-abort-probe/map_nilfunc_abort.goo",
    exit_code = 2,
    stderr_contains = "nil function",
)
test_suite(
    name = "map_nilfunc_abort_probe",
    tests = [
        ":map_nilfunc_abort_probe__map_nilfunc_abort",
    ],
)

# Non-string map keys (Task 3, AST_MAP_TYPE comparability gate in
# type_checker.c): a key type is admitted if it's string, an integer/uint
# width, bool, rune/byte (both integer kinds), or a pointer — anything else
# rejects with one of two distinct messages. (a) a key type that's
# comparable in Go but not yet wired into the v1 slot runtime (float, struct,
# interface, array) gets the "not yet supported in v1" deferred message.
# (b) a key type that's never comparable in Go (slice, map, func) gets the
# "not comparable" message. (c) once a map's key type is fixed, indexing it
# with a mismatched key type (a string literal against map[int]int) must
# still reject — the type_check_index_expr TYPE_MAP case, exercised
# separately from the type-declaration gate above.
goo_reject_probe(
    name = "mapkey_reject_probe__mapkey_float",
    src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_float.goo",
    stderr_contains = "not yet supported in v1",
)
goo_reject_probe(
    name = "mapkey_reject_probe__mapkey_slice",
    src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_slice.goo",
    stderr_contains = "not comparable",
)
goo_reject_probe(
    name = "mapkey_reject_probe__mapkey_wrongindex",
    src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_wrongindex.goo",
    stderr_contains = "Map key type mismatch",
)
test_suite(
    name = "mapkey_reject_probe",
    tests = [
        ":mapkey_reject_probe__mapkey_float",
        ":mapkey_reject_probe__mapkey_slice",
        ":mapkey_reject_probe__mapkey_wrongindex",
    ],
)

# P3-5: a bare `return` from an UNNAMED multi-result function `func f()
# (int, int)` is invalid in Go and MUST be rejected at type-check with a
# clean diagnostic — NOT silently miscompiled to a zeroed (0,0) aggregate.
# This is the negative guard for the P3-5 type-checker rule; the positive
# named-result behavior (incl. the aggregate single-result ABI) is covered
# by examples/named_return_probe.goo under test-golden. Two positive cases
# here also assert NO over-rejection: a NAMED multi-result and an aggregate
# single named result (`(s string)`) must still compile.
goo_fixture(
    name = "named_return_reject_probe__nrr_aggr_ok",
    src = "//tests/probes/fixtures:named-return-reject-probe/nrr_aggr_ok.goo",
    accept = True,
)
goo_fixture(
    name = "named_return_reject_probe__nrr_named_ok",
    src = "//tests/probes/fixtures:named-return-reject-probe/nrr_named_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "named_return_reject_probe__nrr_unnamed",
    src = "//tests/probes/fixtures:named-return-reject-probe/nrr_unnamed.goo",
    stderr_contains = "bare return is only allowed when the function has named results",
    stderr_ignorecase = True,
)
test_suite(
    name = "named_return_reject_probe",
    tests = [
        ":named_return_reject_probe__nrr_aggr_ok",
        ":named_return_reject_probe__nrr_named_ok",
        ":named_return_reject_probe__nrr_unnamed",
    ],
)

# panic(v) builtin: a taken panic must exit 2 (Go-conformant per Task 6;
# GOO_PANIC_ABORT=1 restores the old abort()/134 for debugging) and print
# "panic: <msg>" to stderr. Guards the runtime behavior that panic_probe
# (untaken branch) cannot.
goo_expect_probe(
    name = "panic_abort_probe__panic_abort",
    src = "//tests/probes/fixtures:panic-abort-probe/panic_abort.goo",
    exit_code = 2,
    stderr_contains = "panic: boom",
    stderr_ignorecase = True,
)
test_suite(
    name = "panic_abort_probe",
    tests = [
        ":panic_abort_probe__panic_abort",
    ],
)

# P2-4: printing an AGGREGATE nullable (?T) or error-union (!T) value must be a
# clean, source-located compile error, NOT invalid IR that crashes the LLVM
# verifier. P0-3 already rejects these at the fmt.Println unsupported-argument
# check (only string/integer/bool/float print in v1); this probe is a permanent
# regression gate so a future change can't silently start lowering an aggregate
# ?T/!T into a print and emit invalid IR. Covers both kinds; asserts non-zero
# exit, the clean diagnostic, and the ABSENCE of "Module verification failed".
#
# P2.8 T4.3: the !int case used to go through an intermediate `x := f()`
# binding, which this task now rejects EARLIER, at the binding itself
# ("error union must be handled: use try, catch, or v, err := destructuring")
# — a strictly better diagnostic (source of the mistake, not just its first
# symptom), but no longer this probe's target print-time message. Call
# fmt.Println(f()) directly (no intermediate binding) so this probe keeps
# exercising the print-time "unsupported argument type" path it was written
# for; the var-decl path has its own dedicated golden
# (erru_unhandled_bind_reject).
goo_reject_probe(
    name = "print_aggregate_probe__print_agg_erru",
    src = "//tests/probes/fixtures:print-aggregate-probe/print_agg_erru.goo",
    stderr_contains = "unsupported argument type",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "print_aggregate_probe__print_agg_null",
    src = "//tests/probes/fixtures:print-aggregate-probe/print_agg_null.goo",
    stderr_contains = "unsupported argument type",
    stderr_ignorecase = True,
)
test_suite(
    name = "print_aggregate_probe",
    tests = [
        ":print_aggregate_probe__print_agg_erru",
        ":print_aggregate_probe__print_agg_null",
    ],
)

# P2-3 (follow-up): a pointer-receiver method called on a NON-addressable
# value (e.g. a composite literal `Counter{...}.inc()`) has no storage to take
# the address of. The method-dispatch auto-address-of branch must reject this
# cleanly in codegen — a source-located diagnostic, non-zero exit — and must
# NOT degrade to a struct-value-into-pointer-param LLVM verifier crash.
#
# This is the negative counterpart to the ptr_recv_probe golden (which gates
# the four *valid* receiver/value dispatch branches). Together they regression-
# gate the whole method-dispatch path added in call_codegen.c.
goo_reject_probe(
    name = "ptr_recv_nonaddr_probe__ptr_recv_nonaddr",
    src = "//tests/probes/fixtures:ptr-recv-nonaddr-probe/ptr_recv_nonaddr.goo",
    stderr_contains = "non-addressable",
    stderr_ignorecase = True,
)
test_suite(
    name = "ptr_recv_nonaddr_probe",
    tests = [
        ":ptr_recv_nonaddr_probe__ptr_recv_nonaddr",
    ],
)

# P2-1: a `return <value>` is type-checked against a NON-error-union function
# signature. Before Phase 2 the return stub only validated the `!T` case, so
# `func f() int { return "str" }` was silently accepted and then crashed the
# LLVM verifier ("Function return type does not match operand type of return
# inst!"). Now it is a clean type error here, before codegen. The probe also
# rejects returning a value from a void function, and guards against
# over-rejection: scalar, string, nullable, and multi-return functions must all
# still compile.
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_float",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_float.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_narrow",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_narrow.goo",
    stderr_contains = "overflows",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "return_mismatch_probe__rt_mm_ok",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_str",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_str.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_void",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_void.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_mismatch_probe__rt_mm_width",
    src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_width.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
test_suite(
    name = "return_mismatch_probe",
    tests = [
        ":return_mismatch_probe__rt_mm_float",
        ":return_mismatch_probe__rt_mm_narrow",
        ":return_mismatch_probe__rt_mm_ok",
        ":return_mismatch_probe__rt_mm_str",
        ":return_mismatch_probe__rt_mm_void",
        ":return_mismatch_probe__rt_mm_width",
    ],
)

# P1-3: type-check `return` against the declared !T value type. Inside a function
# returning !T, a `return <expr>` is valid iff <expr> is an error(...) construction
# (or the SAME !T forwarded whole) OR its type is compatible with T. A plain value
# of an incompatible type — e.g. `return "str"` from an !int function — must be a
# clean type error, NOT silently accepted (today the return stub accepts anything)
# and NOT an LLVM-verifier crash. A MISMATCHED error union forwarded whole — e.g.
# `return s()` where s() is !string inside an !int function — must likewise be a
# clean type error, not an "any error union accepted" pass that crashes the
# verifier with a return-operand type mismatch. The probe also guards against
# over-rejection: `return 42` and `return error("x")` from an !int function, and a
# matching !int forwarded whole, must all still compile.
goo_reject_probe(
    name = "return_type_erru_probe__rt_erru_bad",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_bad.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "return_type_erru_probe__rt_erru_bare",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_bare.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "return_type_erru_probe__rt_erru_ok",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "return_type_erru_probe__rt_erru_xfwd",
    src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_xfwd.goo",
    stderr_contains = "return type mismatch",
    stderr_ignorecase = True,
)
test_suite(
    name = "return_type_erru_probe",
    tests = [
        ":return_type_erru_probe__rt_erru_bad",
        ":return_type_erru_probe__rt_erru_bare",
        ":return_type_erru_probe__rt_erru_ok",
        ":return_type_erru_probe__rt_erru_xfwd",
    ],
)

# Select comms are now type-checked — sending the wrong element type must be
# a clean compile error, not silent slot-machinery corruption at runtime.
goo_reject_probe(
    name = "selectsend_reject_probe__selectsend_reject",
    src = "//tests/probes/fixtures:selectsend-reject-probe/selectsend_reject.goo",
    stderr_contains = "select send",
)
test_suite(
    name = "selectsend_reject_probe",
    tests = [
        ":selectsend_reject_probe__selectsend_reject",
    ],
)

# F5 follow-up: slice/substring EXPRESSIONS `base[low:high]` out of range must
# abort (non-zero exit + "slice bounds out of range"), not silently alias
# memory past the backing buffer/capacity. Sibling of bounds-probe (which
# covers single-element index reads) and slice-write-bounds-probe (single-
# element writes) — this one covers the two-bound slice-expression form.
# Covers: high>cap, low>high, negative low, and a string (no cap, so max=len).
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_highcap",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_highcap.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_lowhigh",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_lowhigh.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_neg",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_neg.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_expr_bounds_probe__sebp_str",
    src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_str.goo",
    exit_code = 2,
    stderr_contains = "slice bounds out of range",
    stderr_ignorecase = True,
)
test_suite(
    name = "slice_expr_bounds_probe",
    tests = [
        ":slice_expr_bounds_probe__sebp_highcap",
        ":slice_expr_bounds_probe__sebp_lowhigh",
        ":slice_expr_bounds_probe__sebp_neg",
        ":slice_expr_bounds_probe__sebp_str",
    ],
)

# Index-bounds-checking Task 1: a slice-index WRITE (s[i]=x) out of range must
# abort (non-zero exit + "bounds check failed"), not write past the backing
# buffer. Covers both the too-large index and the negative-index case.
goo_expect_probe(
    name = "slice_write_bounds_probe__swb_neg",
    src = "//tests/probes/fixtures:slice-write-bounds-probe/swb_neg.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
goo_expect_probe(
    name = "slice_write_bounds_probe__swb_oob",
    src = "//tests/probes/fixtures:slice-write-bounds-probe/swb_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
test_suite(
    name = "slice_write_bounds_probe",
    tests = [
        ":slice_write_bounds_probe__swb_neg",
        ":slice_write_bounds_probe__swb_oob",
    ],
)

# Stdlib table enabler A, negative gate: strings are immutable, so `s[i] = x`
# must be REJECTED (rc != 0, no binary), not silently write into the string's
# backing bytes. Guards that adding the read-side TYPE_STRING index case did
# not open a write hole (codegen_emit_lvalue_address has no string case).
goo_reject_probe(
    name = "strindex_reject_probe__strindex_reject",
    src = "//tests/probes/fixtures:strindex-reject-probe/strindex_reject.goo",
    stderr_contains = "error",
    stderr_ignorecase = True,
)
test_suite(
    name = "strindex_reject_probe",
    tests = [
        ":strindex_reject_probe__strindex_reject",
    ],
)

# arc-17 soundness fix: the TYPE_STRING single-byte-read arm in
# codegen_generate_index_expr had NO bounds check at all (unlike its
# TYPE_ARRAY/TYPE_SLICE siblings, both of which called
# codegen_emit_bounds_check before their GEP) — an out-of-range `s[i]`
# silently read past the string's backing buffer instead of aborting.
# Sibling of array-bounds-probe/slice-write-bounds-probe (variable index,
# printf-generated program, same rc==2 + "bounds check failed" contract).
goo_expect_probe(
    name = "string_bounds_probe__sbp_oob",
    src = "//tests/probes/fixtures:string-bounds-probe/sbp_oob.goo",
    exit_code = 2,
    stderr_contains = "bounds check failed",
    stderr_ignorecase = True,
)
test_suite(
    name = "string_bounds_probe",
    tests = [
        ":string_bounds_probe__sbp_oob",
    ],
)

# P1-5: `try` propagates the real error in an !T function; reject `try` whose
# enclosing function does NOT return an error union. Before Phase 1 a `try` in a
# non-!T function silently emitted `unreachable` (no diagnostic, garbage IR);
# now the type checker rejects it with a clean diagnostic, NOT an LLVM-verifier
# crash. The probe also guards against over-rejection: a `try` inside an !T
# function (the legitimate propagation form) must still compile.
goo_fixture(
    name = "try_nonerru_probe__try_crossval",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_crossval.goo",
    accept = True,
)
goo_fixture(
    name = "try_nonerru_probe__try_erru_ok",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_erru_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "try_nonerru_probe__try_nonerru_int",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_nonerru_int.goo",
    stderr_contains = "try requires the enclosing function to return an error union",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "try_nonerru_probe__try_nonerru_void",
    src = "//tests/probes/fixtures:try-nonerru-probe/try_nonerru_void.goo",
    stderr_contains = "try requires the enclosing function to return an error union",
    stderr_ignorecase = True,
)
test_suite(
    name = "try_nonerru_probe",
    tests = [
        ":try_nonerru_probe__try_crossval",
        ":try_nonerru_probe__try_erru_ok",
        ":try_nonerru_probe__try_nonerru_int",
        ":try_nonerru_probe__try_nonerru_void",
    ],
)

# Task 4 (type assertions/switches — reject-probe sweep): two static
# `x.(T)` rejections bundled into one probe (mirrors floatint-reject-probe's
# multi-sub-check-per-target shape): (a) operand isn't an interface at all;
# (b) target concrete type doesn't implement the operand's interface
# (type_interface_satisfied miss). Both diagnostics live in
# expression_checker.c / type_checker.c.
#
# A third sub-check used to live here: COMMA-OK assert-to-an-interface-
# target, narrowed by the interface-target RTTI plan's Task 1 (which lifted
# the rejection for the SINGLE-return form only — `_ = a.(Named)`, see
# examples/iface_target_assert.goo). Task 2 wired the comma-ok codegen
# primitive too (`n, ok := a.(Named)` now compiles and runs — see
# examples/iface_target_commaok.goo), so that sub-check no longer describes
# a rejection and was removed; the positive case is covered by the golden
# above instead.
goo_reject_probe(
    name = "typeassert_reject_probe__ta_impossible",
    src = "//tests/probes/fixtures:typeassert-reject-probe/ta_impossible.goo",
    stderr_contains = "impossible type assertion",
)
goo_reject_probe(
    name = "typeassert_reject_probe__ta_noniface",
    src = "//tests/probes/fixtures:typeassert-reject-probe/ta_noniface.goo",
    stderr_contains = "not an interface type",
)
test_suite(
    name = "typeassert_reject_probe",
    tests = [
        ":typeassert_reject_probe__ta_impossible",
        ":typeassert_reject_probe__ta_noniface",
    ],
)

# Task 4 (type assertions/switches — reject-probe sweep): two static
# `switch x.(type)` rejections bundled into one probe: (a) the same case
# type appearing twice across the whole switch (not just one clause); (b)
# more than one `default` clause. Both diagnostics live in
# type_check_type_switch_stmt (type_checker.c).
goo_reject_probe(
    name = "typeswitch_reject_probe__ts_dupcase",
    src = "//tests/probes/fixtures:typeswitch-reject-probe/ts_dupcase.goo",
    stderr_contains = "duplicate case type",
)
goo_reject_probe(
    name = "typeswitch_reject_probe__ts_multidefault",
    src = "//tests/probes/fixtures:typeswitch-reject-probe/ts_multidefault.goo",
    stderr_contains = "multiple defaults",
)
test_suite(
    name = "typeswitch_reject_probe",
    tests = [
        ":typeswitch_reject_probe__ts_dupcase",
        ":typeswitch_reject_probe__ts_multidefault",
    ],
)

# THE EXAMPLE FIXTURE FAMILY (family 'fixture probe (example)', Task 9, 9-1A) on
# the compile/run split. Each source is the ONLY copy in examples/. The Make
# recipes are deleted, so these targets are the only form of the 24 gates.
#
# Five gates (cascade-binop-reject-probe, cascade-reject-probe,
# multivar-reject-probe, variadic-range-reject-probe, variadic-reject-probe)
# are at the end of the family. The reject mode gives them the two checks that
# their recipes had: a compile that dies from a signal (exit 128 or more) fails
# every reject target, and max_error_lines bounds the stderr lines that hold
# "error".
#
# Each comment is the recipe's echo line. A reject target checks: the compile
# fails, no binary, no LLVM verifier noise, no <poisoned> marker, and the
# named diagnostic.

# Rationale, moved from the deleted Make recipe:
# Final-sweep negative gate: a bare int literal meeting a float operand
# across `%` (`1 % g`, g float32) must be REJECTED, not silently adapted.
# Go itself also rejects `1 % g` (mismatched types) — this rejection is
# Go-conformant. See examples/baremod_reject.goo and the TOKEN_MODULO gate
# on expression_checker.c's cross-kind adaptation block.
#
# baremod-reject-probe: 1 % g bare-literal cross-kind modulo must reject
goo_fixture(
    name = "baremod_reject_probe",
    src = "//examples:baremod_reject.goo",
    reject = True,
    stderr_contains = "no implicit int/float conversion",
)

# Rationale, moved from the deleted Make recipe:
# Task 3b negative gate: a CONSTANT conversion whose operand overflows the
# target must be REJECTED (`b := int8(300)` compiled and printed 44 before
# this fix) while a runtime-value conversion (`int8(x)`) stays legal
# truncation — that asymmetry is Go's, and conv_probe.goo's runtime-variable
# SExt/Trunc lines lock the legal side. Go-conformant (go run rejects with
# "constant 300 overflows int8"). See examples/constconv_reject.goo and
# const_range_check_conversion in const_range.c.
#
# constconv-reject-probe: b := int8(300) constant conversion must reject (Go-conformant)
goo_fixture(
    name = "constconv_reject_probe",
    src = "//examples:constconv_reject.goo",
    reject = True,
    stderr_contains = "overflows int8",
)

# Rationale, moved from the deleted Make recipe:
# Task 3b negative gate: a slice-literal element constant overflowing the
# declared element type must be REJECTED (`t := []int8{300}` compiled and
# printed 44 before this fix — check_slice_elements never adapted elements,
# so the task-3 range check never saw them; array and map-value sinks are
# hooked by the same fix). Go-conformant (go run rejects with "cannot use
# 300 ... as int8 value in array or slice literal (overflows)"). See
# examples/constelem_reject.goo. The boundary ACCEPT side ([]int8{127,-128})
# lives in const_range_probe.goo.
#
# constelem-reject-probe: t := []int8{300} element constant must reject (Go-conformant)
goo_fixture(
    name = "constelem_reject_probe",
    src = "//examples:constelem_reject.goo",
    reject = True,
    stderr_contains = "overflows int8",
)

# Rationale, moved from the deleted Make recipe:
# Task 3 negative gate: a float constant that overflows float32's finite
# range must be REJECTED, not silently rounded to +/-inf (`var f float32 =
# 1e40` printed +Inf before this fix). Go-conformant (go run rejects with
# "... overflows float32" too). See examples/constf32_reject.goo and
# literal_fits_type's float32 arm (float32_is_finite((float)v) after strtod
# — a raw IEEE-754 bit test, not the <math.h> isfinite macro, which pulls in
# a `long double` declaration CompCert's ccomp build cannot compile).
#
# constf32-reject-probe: var f float32 = 1e40 must reject (Go-conformant)
goo_fixture(
    name = "constf32_reject_probe",
    src = "//examples:constf32_reject.goo",
    reject = True,
    stderr_contains = "overflows float32",
)

# Rationale, moved from the deleted Make recipe:
# Task 3 review-fix negative gate: a float constant overflowing float64's
# finite range must be REJECTED, not silently saturated to +/-inf (`var f
# float64 = 1e309` compiled and printed inf — the first task-3 commit's
# errno-based float64 check was dead because the lexer/parser pipeline
# hands the checker the TEXT "inf", which strtod parses without ERANGE; see
# examples/constf64_reject.goo and const_range_is_finite's doc comment in
# const_range.c). Go-conformant (go run rejects with "... overflows
# float64" too).
# Since audit item M7 the lexer refuses 1e309 itself ("floating-point constant
# overflow"), before the checker can print "overflows float64". Go accepts
# 1e309 as an untyped constant; main printed inf for `const big = 1e309`, so
# the refusal replaces a wrong value (audit ledger ruling R31).
#
# constf64-reject-probe: var f float64 = 1e309 must reject (Go-conformant)
goo_fixture(
    name = "constf64_reject_probe",
    src = "//examples:constf64_reject.goo",
    reject = True,
    stderr_contains = "floating-point constant overflow",
)

# Rationale, moved from the deleted Make recipe:
# Task 3 negative gate: a constant that overflows its declared int8 width
# must be REJECTED, not silently truncated (`var b int8 = 300` printed 44
# before this fix). Unlike constdiv/constmod/baremod above (deliberately
# STRICTER than Go), this rejection is Go-CONFORMANT — go run rejects the
# same program with "... overflows int8" too. See examples/constint8_reject.goo
# and literal_fits_type's doc comment in const_range.c.
#
# constint8-reject-probe: var b int8 = 300 must reject (Go-conformant)
goo_fixture(
    name = "constint8_reject_probe",
    src = "//examples:constint8_reject.goo",
    reject = True,
    stderr_contains = "overflows int8",
)

# The value of a whole constant is judged. Before, only its parts were, so `3 - 5` gave
# 254 in a uint8 with no message.
goo_reject_probe(
    name = "constexact_reject_probe",
    src = "//examples:constexact_reject.goo",
    stderr_contains = [
        "constant 3 - 5 (-2) overflows uint8",
        "constant -(100 + 100) (-200) overflows int8",
        "constant (100000 * 100000) / 2 (5000000000) overflows int32",
        "constant 100000 * 100000 (10000000000) overflows int32",
        "constant (-(1 << 40) / (1 << 39)) + 1 (-1) overflows uint32",
    ],
)

# Rationale, moved from the deleted Make recipe:
# An int constant with a type in a float context, modulo shape: `(k % 2) * g`
# with `const k int = 5`. Go rejects it too. The division shape is
# tests/golden/reject/constdiv-reject-probe.{goo,err.txt}. See
# examples/constmod_reject.goo.
#
# constmod-reject-probe: a typed int modulo in a float context must reject
goo_fixture(
    name = "constmod_reject_probe",
    src = "//examples:constmod_reject.goo",
    reject = True,
    stderr_contains = "no implicit int/float conversion",
)

# Rationale, moved from the deleted Make recipe:
# var-init-cluster review-fix negative gate: a constant that overflows the
# BASE type behind a NULLABLE declared type must be REJECTED (`var gz ?int8
# = 300` compiled and printed 44 before this fix — untyped_const_adapt_initializer
# bailed on any TYPE_NULLABLE declared type since it isn't itself numeric, so
# the range check never saw the literal). Go-conformant (go run rejects the
# unwrapped equivalent with "constant 300 overflows int8" too). See
# examples/constnul_reject.goo and untyped_const_adapt_initializer's doc comment
# in expression_checker.c. The accept side (boundary + negation through a
# nullable declared type) lives in nullable_adapt_probe.goo.
#
# constnul-reject-probe: var gz ?int8 = 300 must reject (Go-conformant)
goo_fixture(
    name = "constnul_reject_probe",
    src = "//examples:constnul_reject.goo",
    reject = True,
    stderr_contains = "overflows int8",
)

# Rationale, moved from the deleted Make recipe:
# Task 2 (float-literal-fidelity) negative gate: a CONSTANT integer
# conversion whose FLOAT operand is not integral must be REJECTED (`a :=
# int(3.5)` compiled and printed 3 before this fix) while an INTEGRAL float
# constant (`int(2.0)`, `int32(-4.0)` — see const_range_probe.goo's Task 2
# lines) and a runtime-value conversion (`int(x)`, x float) both stay
# legal — that asymmetry is Go's, same shape as constconv-reject-probe's
# overflow case above. Go-conformant: go run rejects (current toolchain
# wording differs — "cannot convert 3.5 (untyped float constant) to type
# int" — Goo's own diagnostic vocabulary continues const_range_check_literal's
# "constant %s overflows %s" sibling wording instead; see task-2 report).
# See examples/consttrunc_reject.goo and check_literal_integral /
# const_range_check_conversion in const_range.c.
#
# consttrunc-reject-probe: a := int(3.5) constant conversion must reject (Go-conformant)
goo_fixture(
    name = "consttrunc_reject_probe",
    src = "//examples:consttrunc_reject.goo",
    reject = True,
    stderr_contains = "truncated to integer",
)

# Rationale, moved from the deleted Make recipe:
# Task 3 negative gate: a negative constant assigned to an unsigned declared
# type must be REJECTED, not silently wrapped (`var u uint8 = -1` printed
# 255 before this fix). Go-conformant (go run rejects with "... overflows
# uint8" too). See examples/constuint8_reject.goo — the key edge this probe
# guards is the NEGATION-THREADING itself: literal_fits_type must see
# negated=true here to reject correctly (a naive unsigned check that ignored
# the sign would let -1 alias raw magnitude 1, which trivially fits).
#
# constuint8-reject-probe: var u uint8 = -1 must reject (Go-conformant)
goo_fixture(
    name = "constuint8_reject_probe",
    src = "//examples:constuint8_reject.goo",
    reject = True,
    stderr_contains = "overflows uint8",
)

# Rationale, moved from the deleted Make recipe:
# Task 1 (checker hygiene) negative gate: `%` on FLOAT operands must be
# REJECTED at the checker (`g := 2.5; h := g % 2.0` crashed codegen with two
# opaque errors — "Failed to generate binary operation" then "Failed to
# generate initializer" — before this fix; type_check_arithmetic_op's float-
# promotion branch happily returned FLOAT64 for `%`, and codegen's
# TOKEN_MODULO arm is integer-only). Go-conformant: go run rejects the same
# program too ("invalid operation: operator % not defined on g (variable of
# type float64)"). See examples/floatmod_reject.goo and
# type_check_arithmetic_op's `%` gate in operator_types.c.
#
# floatmod-reject-probe: g % 2.0 (g float64) must reject (Go-conformant)
goo_fixture(
    name = "floatmod_reject_probe",
    src = "//examples:floatmod_reject.goo",
    reject = True,
    stderr_contains = "not defined on float",
)

# Rationale, moved from the deleted Make recipe:
# Closures Task 2 fix: capturing a LOOP VARIABLE in a closure must be a clean
# checker error. Modern Go (1.22+) ACCEPTS examples/loopcapture_reject.goo and
# prints 3 (per-iteration loopvar semantics); Goo's one-slot-per-declaration
# promotion model would silently compute the pre-1.22 shared-slot answer (9),
# so it rejects instead (the #101 reject-rather-than-silently-deviate
# precedent; per-iteration slots are the recorded follow-up). The `i := i`
# body-local-copy workaround is the positive control in closure_probe.goo
# (golden suite), expected 3.
#
# loopcapture-reject-probe: closure capturing a loop variable must reject
goo_fixture(
    name = "loopcapture_reject_probe",
    src = "//examples:loopcapture_reject.goo",
    reject = True,
    stderr_contains = "cannot capture loop variable",
)

# Rationale, moved from the deleted Make recipe:
# fix/const-array-length: a genuinely non-constant array length (a plain
# runtime variable, not a const) must be a clean type error — NOT a silent
# fallback to the placeholder length, and not a crash. See
# examples/nonconst_arraylen_reject.goo.
#
# nonconst-arraylen-reject-probe: [n]int with a runtime variable n must be rejected
goo_fixture(
    name = "nonconst_arraylen_reject_probe",
    src = "//examples:nonconst_arraylen_reject.goo",
    reject = True,
    stderr_contains = "array length must be a constant expression",
)

# Rationale, moved from the deleted Make recipe:
# M11 comptime BLOCK probe: sibling to comptime-probe that exercises
# the AST_COMPTIME_BLOCK dispatch path independently of the engine's
# function-call capability (which comptime-probe needs and which is
# blocked until M11-engine-recursion). This probe is the
# immediately-achievable counterpart and is part of the standard
# verification net per `verification_gates.md` (memory).
#
# comptime-block-probe: AST_COMPTIME_BLOCK ships: the binary prints "comptime block ok" and exits 0
goo_fixture(
    name = "comptime_block_probe",
    src = "//examples:comptime_block_probe.goo",
    expected = "comptime_block_probe.expected.txt",
)

# Rationale, moved from the deleted Make recipe:
# M11 comptime probe: compile + run examples/comptime_probe.goo and
# assert the binary exits with code 55 (= fib(10)). Exit-code verification
# is used instead of stdout-diff because fmt.Println(int_const) currently
# misprints ints as ASCII chars — see docs/COMPTIME_AUDIT.md. Once the
# Println bug (M9-fmt-println-int) is fixed, this gate could optionally
# check stdout too. Was the aspirational red gate during M11; promoted
# into the `verify` aggregate once M11 closed, so any regression that
# breaks compile-time fib(10) evaluation now fails the standard net.
#
# comptime-probe: fib(10) evaluated at compile time: the binary exits 55
goo_fixture(
    name = "comptime_probe",
    src = "//examples:comptime_probe.goo",
    exit_code = 55,
)

# Rationale, moved from the deleted Make recipe:
# Task 3 (func-values): calling a nil function value must abort cleanly
# (Go: "invalid memory address or nil pointer dereference"-class panic),
# not jump to a NULL instruction pointer. `var f func(int) int` zero-values
# to the fat pointer {NULL, NULL}. Mirrors bits-div-abort-probe/divzero-
# probe's runtime-abort pattern: compiles cleanly (rc=0), the RUN exits 2
# (Go-conformant per Task 6; GOO_PANIC_ABORT=1 restores the old abort()/134
# for debugging), and the panic message is grepped.
#
# funcnil-abort-probe: nil func value call must abort with 'nil function' (exit 2)
goo_fixture(
    name = "funcnil_abort_probe",
    src = "//examples:funcnil_abort.goo",
    exit_code = 2,
    stderr_contains = "nil function",
)

# Rationale, moved from the deleted Make recipe:
# queue #3 (funcval == nil): a function value compares to nil. A zero-valued
# `var f func(int) int` is the {NULL,NULL} fat pointer, so `f == nil` reads
# its fn-ptr word and is true; after `f = dbl` it is false and `f != nil` is
# true, and the assigned value still calls. Exercises the typecheck exception
# (operator_types.c) and the codegen fn-ptr compare (expression_codegen.c).
# The probe panics on any wrong answer, so a clean rc=0 is the pass signal.
#
# funcval-nilcmp-probe: funcval == nil / != nil must be correct (exit 0)
goo_fixture(
    name = "funcval_nilcmp_probe",
    src = "//examples:funcval_nilcmp.goo",
    exit_code = 0,
)

# Rationale, moved from the deleted Make recipe:
# Interface-type-descriptor plan, Task 4: a failed `x.(T)` panic must name
# the DYNAMIC (actually held) type — read from the interface value's vtable
# slot 0 -> descriptor field 1 at RUNTIME (goo_panic_iface_conversion,
# runtime.c) — not just the static interface/target names the old message
# was limited to. examples/iface_assert_dynname_probe.goo holds a bool and
# asserts to string; mirrors typeassert-abort-probe's compile/run/grep shape.
# exit 2 is Go-conformant per Task 6 (GOO_PANIC_ABORT=1 restores the old
# abort()/134 for debugging).
#
# iface-assert-dynname-probe: failed x.(T) names the dynamic type (exit 2, 'is bool, not string')
goo_fixture(
    name = "iface_assert_dynname_probe",
    src = "//examples:iface_assert_dynname_probe.goo",
    exit_code = 2,
    stderr_contains = "is bool, not string",
)

# Rationale, moved from the deleted Make recipe:
# Interface-target RTTI plan, Task 1: a failed single-return `x.(I)` where I
# is an INTERFACE target (not a concrete type) must panic cleanly, naming the
# dynamic type via Go's own "is not" wording for this shape
# (goo_panic_iface_notimpl, runtime.c — distinct from goo_panic_iface_conversion's
# concrete-target "X is Y, not Z"). examples/iface_target_assert_abort_probe.goo
# boxes an int (Goo names it "int64") that does not implement Speaker; mirrors
# typeassert-abort-probe's compile/run/grep shape. exit 2 is Go-conformant
# per Task 6 (GOO_PANIC_ABORT=1 restores the old abort()/134 for debugging).
#
# iface-target-assert-abort-probe: failed x.(I) on an interface target must panic (exit 2, 'is not Speaker')
goo_fixture(
    name = "iface_target_assert_abort_probe",
    src = "//examples:iface_target_assert_abort_probe.goo",
    exit_code = 2,
    stderr_contains = "is not Speaker",
)

# Rationale, moved from the deleted Make recipe:
# P2.8 T4.2: the `:=`-chain residual cascade-reject-probe's own comment
# flagged as uncovered ("a failed `:=` RHS has no type to fall back on, so
# `c := <bad-rhs>` still cascades"). `x := undefinedFn(); y := x + 1;
# println(y)` produced FIVE errors before this fix (the real undefined-
# function error, plus "Undefined variable 'x'", "Invalid initializer
# expression" x2, and "Undefined variable 'y'") — see
# examples/cascade_binop_reject.goo for the full before/after account. Fix:
# register a TYPE_POISON marker in scope instead of nothing on a `:=`
# initializer failure, propagate it silently through
# type_check_binary_expr, and skip the generic wrapper diagnostic once the
# specific cause already reported. Unlike cascade-reject-probe's <=2
# headroom, this asserts the count EXACTLY — the recon's acceptance bar for
# this probe shape is precisely one diagnostic, not "fewer than before".
#
# cascade-binop-reject-probe: a failed := decl must not cascade through later uses.
# The recipe wanted exactly 1 line with "error". The compile stderr of this
# source has one such line, and it holds the diagnostic (measured, R62), so
# max_error_lines = 1 plus the diagnostic is the same check.
goo_fixture(
    name = "cascade_binop_reject_probe",
    src = "//examples:cascade_binop_reject.goo",
    max_error_lines = 1,
    reject = True,
    stderr_contains = "Undefined variable 'undefinedFn'",
)

# Rationale, moved from the deleted Make recipe:
# Task 3 (checker hygiene): a rejected declaration must not cascade into a
# pile of spurious "Undefined variable" errors for every later use of the
# name. Before this fix, `var b int8 = 300; fmt.Println(int(b)); c := b;
# fmt.Println(int(c))` produced FIVE errors (the real overflow, plus
# "Undefined variable 'b'" x2, "Invalid initializer expression", and
# "Undefined variable 'c'") — go run reports exactly ONE. Root cause:
# type_check_var_decl skipped scope registration on every initializer-
# failure path, so `b` was never bound and every downstream reference
# looked undefined. Fix: on a failed initializer where the declaration
# carries an EXPLICIT type, register the name(s) with that declared type
# before returning failure (see register_declared_names_after_failure in
# type_checker.c) — compilation still fails, only the checker's scope
# state recovers so it stops manufacturing new errors. Today's count with
# the fix applied is 1 (down from 5); the assertion below allows up to 2
# to leave headroom without re-tightening the probe. See
# examples/cascade_reject.goo and the task-3 report for the `:=`-chain
# residual this fix does NOT cover (a failed `:=` RHS has no type to fall
# back on, so `c := <bad-rhs>` still cascades).
#
# cascade-reject-probe: one rejected decl must not cascade into spurious errors (at most 2 error lines)
goo_fixture(
    name = "cascade_reject_probe",
    src = "//examples:cascade_reject.goo",
    max_error_lines = 2,
    reject = True,
    stderr_contains = "overflows int8",
)

# Rationale, moved from the deleted Make recipe:
# decl-surface breadth task 1: `var a, b int = 1` — an arity-mismatched
# initializer (2 names, 1 value) on the multi-name var-decl form. The
# no-initializer form (`var a, b int`) shipped this task; the initializer
# form (`var a, b int = 1, 2`) did not (needs codegen changes to walk a
# values chain in lockstep with names — out of this task's file set, see
# the task-1 report). Consequently this shape is GRAMMAR-rejected (a parse
# error, mirroring the parser.y explicit-production arity: the 2-name
# production has no `= expr` continuation at all), not checker-rejected —
# unlike cascade-reject-probe above, which asserts a checker diagnostic.
# Go itself rejects this with "assignment mismatch: 2 variables but 1
# value" (see the task-1 report's go build comparison); either rejection
# reason satisfies the must-not-compile bar the brief sets.
#
# multivar-reject-probe: var a, b int = 1 (arity mismatch) must reject.
# The recipe used grep -qi, so the match ignores case (R64).
goo_fixture(
    name = "multivar_reject_probe",
    src = "//examples:multivar_reject.goo",
    reject = True,
    stderr_contains = "syntax error",
    stderr_ignorecase = True,
)

# Rationale, moved from the deleted Make recipe:
# Task 2 (variadic ...T params): the #102 narrow-integer range-check net must
# fire for a variadic ELEMENT type at the call-site PACK, not just for an
# ordinary fixed parameter. `small(300)` into `func small(bs ...int8)` routes
# through the same untyped_const_is_int_rooted/untyped_const_adapt_int path a
# non-variadic int8 param already uses (expression_checker.c's call-arg
# loop, keyed off the variadic param's element type once the fixed prefix is
# exhausted) — this is what proves that reuse actually happened instead of
# the pack site silently truncating 300 to whatever int8 that bit pattern
# aliases.
#
# variadic-range-reject-probe: narrow variadic element overflow must reject
goo_fixture(
    name = "variadic_range_reject_probe",
    src = "//examples:variadic_range_reject.goo",
    reject = True,
    stderr_contains = "overflows int8",
)

# Rationale, moved from the deleted Make recipe:
# Task 2 (variadic ...T params): a variadic parameter must be the FINAL
# parameter (Go: "can only use ... with final parameter in list"). Guards
# declare_function_signature's must-be-last check, which fires at signature-
# build time (before the body is even checked) so `func f(a ...int, b int)`
# gets a clean, specific rejection instead of a confusing downstream error
# from treating `b` as part of the (already-consumed) variadic slot.
#
# variadic-reject-probe: non-final variadic parameter must reject
goo_fixture(
    name = "variadic_reject_probe",
    src = "//examples:variadic_reject.goo",
    reject = True,
    stderr_contains = "variadic parameter must be the final parameter",
)

# Task 8 part 2: three printf gates whose recipe checks ONE source's diagnostic
# with a regex, which tools/gen_probe_targets.py refuses (its stderr_contains is
# a fixed string). Each regex source has a target pinned to the compiler's
# actual message. A fixed string that matches implies the recipe's regex
# matches, and it is case-sensitive where the recipe used grep -i, so the
# target asserts at least what the recipe did. The recipes are deleted: the
# other targets moved here from generated.bzl, and the sources live in
# fixtures/. Each gate's comment is its recipe's.

# P2-2: a user-function call whose argument type is incompatible with the
# declared parameter must be rejected at type-check with a clean,
# position-named diagnostic, NOT reach the LLVM verifier ("Call parameter
# type does not match function signature!").
goo_reject_probe(
    name = "call_argtype_probe__cat_method",
    src = "//tests/probes/fixtures:call-argtype-probe/cat_method.goo",
    stderr_contains = "cannot use string as int",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "call_argtype_probe__cat_ok",
    src = "//tests/probes/fixtures:call-argtype-probe/cat_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "call_argtype_probe__cat_str",
    src = "//tests/probes/fixtures:call-argtype-probe/cat_str.goo",
    stderr_contains = "cannot use string as int",
    stderr_ignorecase = True,
)

# call-argtype-probe, source cat_int: the recipe greps -qiE "cannot use .* as string".
goo_reject_probe(
    name = "call_argtype_probe__cat_int",
    src = "//tests/probes/fixtures:call-argtype-probe/cat_int.goo",
    stderr_contains = "cannot use int64 as string",
)

test_suite(
    name = "call_argtype_probe",
    tests = [
        ":call_argtype_probe__cat_int",
        ":call_argtype_probe__cat_method",
        ":call_argtype_probe__cat_ok",
        ":call_argtype_probe__cat_str",
    ],
)

# P2-1: a value-producing catch handler (final statement is a non-void
# expression) recovers with that expression's value, so its type must be
# assignable to the error union's value type T. A string handler over an !int
# union is rejected here with a clean type error, NOT an LLVM-verifier crash.
# Over-rejection guard: a void trailing handler (fmt.Println) and an int-typed
# value handler over !int must both still compile.
goo_fixture(
    name = "erru_catch_type_reject_probe__catch_type_ok",
    src = "//tests/probes/fixtures:erru-catch-type-reject-probe/catch_type_ok.goo",
    accept = True,
)
goo_fixture(
    name = "erru_catch_type_reject_probe__catch_type_void",
    src = "//tests/probes/fixtures:erru-catch-type-reject-probe/catch_type_void.goo",
    accept = True,
)

# erru-catch-type-reject-probe, source catch_type_bad: the recipe greps -qiE "catch handler value of type .* is not assignable".
goo_reject_probe(
    name = "erru_catch_type_reject_probe__catch_type_bad",
    src = "//tests/probes/fixtures:erru-catch-type-reject-probe/catch_type_bad.goo",
    stderr_contains = "catch handler value of type string is not assignable",
)

test_suite(
    name = "erru_catch_type_reject_probe",
    tests = [
        ":erru_catch_type_reject_probe__catch_type_bad",
        ":erru_catch_type_reject_probe__catch_type_ok",
        ":erru_catch_type_reject_probe__catch_type_void",
    ],
)

# P4-3/P4-4: interface satisfaction + method-call type checking. A non-implementer
# assigned to an interface is rejected ("does not implement"); a signature
# mismatch is rejected; an unknown interface method and a wrong-arity call are
# rejected. A genuine implementer passes the type checker and reaches the clean
# P4-5 "not yet implemented" codegen boundary (NOT a verifier crash). No invalid
# IR may escape in any case.
goo_reject_probe(
    name = "iface_satisfaction_probe__iface_missing",
    src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_missing.goo",
    stderr_contains = "does not implement",
    stderr_ignorecase = True,
)
goo_fixture(
    name = "iface_satisfaction_probe__iface_ok",
    src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "iface_satisfaction_probe__iface_unknownm",
    src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_unknownm.goo",
    stderr_contains = "has no method",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "iface_satisfaction_probe__iface_wrongargs",
    src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_wrongargs.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)

# iface-satisfaction-probe, source iface_mm: the recipe greps -qiE "does not implement|signature mismatch".
goo_reject_probe(
    name = "iface_satisfaction_probe__iface_mm",
    src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_mm.goo",
    stderr_contains = "does not implement Shape (signature mismatch",
)

test_suite(
    name = "iface_satisfaction_probe",
    tests = [
        ":iface_satisfaction_probe__iface_missing",
        ":iface_satisfaction_probe__iface_mm",
        ":iface_satisfaction_probe__iface_ok",
        ":iface_satisfaction_probe__iface_unknownm",
        ":iface_satisfaction_probe__iface_wrongargs",
    ],
)

# Go rejects a CONSTANT out-of-bounds (or negative) array index at COMPILE time.
# This probe pins that: arr[5] on a [3]int, a const-identifier OOB, and arr[-1]
# must all be compile errors (the runtime bounds check covers variable indices).
goo_reject_probe(
    name = "const_index_reject_probe__cir_neg",
    src = "//tests/probes/fixtures:const-index-reject-probe/cir_neg.goo",
    stderr_contains = "must not be negative",
)
goo_fixture(
    name = "const_index_reject_probe__cir_ok",
    src = "//tests/probes/fixtures:const-index-reject-probe/cir_ok.goo",
    accept = True,
)
goo_reject_probe(
    name = "const_index_reject_probe__cir_oob",
    src = "//tests/probes/fixtures:const-index-reject-probe/cir_oob.goo",
    stderr_contains = "out of bounds",
)
goo_reject_probe(
    name = "const_index_reject_probe__cir_open_index",
    src = "//tests/probes/fixtures:const-index-reject-probe/cir_open_index.goo",
    stderr_contains = "out of bounds",
)
goo_reject_probe(
    name = "const_index_reject_probe__cir_open_type",
    src = "//tests/probes/fixtures:const-index-reject-probe/cir_open_type.goo",
    stderr_contains = "unexpected '...'",
)
test_suite(
    name = "const_index_reject_probe",
    tests = [
        ":const_index_reject_probe__cir_neg",
        ":const_index_reject_probe__cir_ok",
        ":const_index_reject_probe__cir_oob",
        ":const_index_reject_probe__cir_open_index",
        ":const_index_reject_probe__cir_open_type",
    ],
)

# Task 4 (copy builtin): two distinct reject shapes, each with its own
# diagnostic (expression_checker.c's copy() arm) — an element-type mismatch
# ([]string source into a []int destination, neither identical-elem nor the
# byte/string special case) and a non-slice destination (a string passed as
# dst, which Go also rejects: only src may be a string).
goo_reject_probe(
    name = "copy_reject_probe__copy_elemmismatch",
    src = "//tests/probes/fixtures:copy-reject-probe/copy_elemmismatch.goo",
    stderr_contains = "copy: cannot copy []string into []int64",
)
goo_reject_probe(
    name = "copy_reject_probe__copy_stringdst",
    src = "//tests/probes/fixtures:copy-reject-probe/copy_stringdst.goo",
    stderr_contains = "copy: destination must be a slice",
)
test_suite(
    name = "copy_reject_probe",
    tests = [
        ":copy_reject_probe__copy_elemmismatch",
        ":copy_reject_probe__copy_stringdst",
    ],
)

# Task 8 batch 3: six printf gates with a source that no generator rule reads.
# Four recipes name no diagnostic (they assert a non-zero exit, and the
# genb_op recipe also asserts no verifier noise), so those sources use
# reject_only with a reason (ruling R142: a signal exit also fails, which is
# stricter than the recipe). Two recipes compile a source that must stay legal
# and compare the output with a literal: the target also checks exit 0 (D3).
# Each comment below names the Makefile recipe that the target came from.

# Makefile recipe `blank-read-reject-probe` (Makefile:791 at base c1f580e5, now deleted).
# Blank identifier `_` is a discard, never a binding: it may repeat across `:=`
# in one scope, but it can NEVER be read back as a value (Go: "cannot use _ as
# value"). This probe pins the reject side — reading `_` must be a compile error.
goo_reject_probe(
    name = "blank_read_reject_probe__blank_read",
    src = "//tests/probes/fixtures:blank-read-reject-probe/blank_read.goo",
    reject_only = True,
    reason = "Makefile:791 asserts only that the compile fails, and names no diagnostic",
)
test_suite(
    name = "blank_read_reject_probe",
    tests = [
        ":blank_read_reject_probe__blank_read",
    ],
)

# Makefile recipe `embed-badtype-reject-probe` (Makefile:2094 at base c1f580e5, now deleted).
# Embedding: two structs that hold each other by value have no size. The recipe
# accepted ANY refusal, so the gate was green because of a defect: the compiler
# refused to embed a struct that is declared after its use. The gate names the
# diagnostic now, and it refuses the message of that defect. The rule for a type that
# is not a named type has its own fixture, tests/golden/reject/embed_enum_type_reject.goo.
goo_reject_probe(
    name = "embed_badtype_reject_probe__embed_badtype_reject",
    src = "//tests/probes/fixtures:embed-badtype-reject-probe/embed_badtype_reject.goo",
    stderr_contains = "invalid recursive type 'B'",
    stderr_excludes = "must be a named type",
)
test_suite(
    name = "embed_badtype_reject_probe",
    tests = [
        ":embed_badtype_reject_probe__embed_badtype_reject",
    ],
)

# Makefile recipe `if-init-scope-reject-probe` (Makefile:1682 at base c1f580e5, now deleted).
# Papercut batch Task 3 (if-init guard): `if init; cond { }` desugars to a
# wrapping block `{ init; if cond {...} }` (parser.y if_stmt) so the init
# var's scope is naturally bounded to that wrapper — it must NOT be visible
# after the if, matching Go's scoping rule. Compile-must-fail.
goo_reject_probe(
    name = "if_init_scope_reject_probe__ifscope",
    src = "//tests/probes/fixtures:if-init-scope-reject-probe/ifscope.goo",
    reject_only = True,
    reason = "Makefile:1682 asserts only that the compile fails, and names no diagnostic",
)
test_suite(
    name = "if_init_scope_reject_probe",
    tests = [
        ":if_init_scope_reject_probe__ifscope",
    ],
)

# Makefile recipe `generics-bound-reject-probe` (Makefile:1963 at base c1f580e5, now deleted).
# Function generics Tier B Task 1: a type constraint must be an interface
# (named interface, or `any` the 0-method interface). A non-interface bound
# (e.g. `[T int]`) is rejected here with a dedicated diagnostic.
# genb_nomethod, genb_noniface, genb_notsat and genb_sigmismatch were generated
# from the recipe, and moved here with it (their diagnostics are the recipe's,
# matched case-insensitively as `grep -qi`). genb_op is the fifth: its recipe
# block asserts a non-zero exit and no verifier noise (Makefile:1979-1982) and
# names no diagnostic.
goo_reject_probe(
    name = "generics_bound_reject_probe__genb_nomethod",
    src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_nomethod.goo",
    stderr_contains = "has no method",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "generics_bound_reject_probe__genb_noniface",
    src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_noniface.goo",
    stderr_contains = "constraint must be an interface",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "generics_bound_reject_probe__genb_notsat",
    src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_notsat.goo",
    stderr_contains = "does not implement",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "generics_bound_reject_probe__genb_sigmismatch",
    src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_sigmismatch.goo",
    stderr_contains = "does not satisfy",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "generics_bound_reject_probe__genb_op",
    src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_op.goo",
    reject_only = True,
    reason = "Makefile:1979 asserts a non-zero exit and no verifier noise, and names no diagnostic",
)
test_suite(
    name = "generics_bound_reject_probe",
    tests = [
        ":generics_bound_reject_probe__genb_nomethod",
        ":generics_bound_reject_probe__genb_noniface",
        ":generics_bound_reject_probe__genb_notsat",
        ":generics_bound_reject_probe__genb_op",
        ":generics_bound_reject_probe__genb_sigmismatch",
    ],
)

# Makefile recipe `embed-literal-reject-probe` (Makefile:2122 at base c1f580e5, now deleted).
# Embedding: promoted names are NOT valid composite-literal keys (Go rule) —
# only the embedded type's own name is. Pins the literal checker's flat scan.
# embed_lit_reject: Makefile:2125-2129, a non-zero exit and no diagnostic.
# embed_lit_ok: Makefile:2130-2134, the keyed embedded-type name stays LEGAL
# and prints 7.
goo_reject_probe(
    name = "embed_literal_reject_probe__embed_lit_reject",
    src = "//tests/probes/fixtures:embed-literal-reject-probe/embed_lit_reject.goo",
    reject_only = True,
    reason = "Makefile:2125 asserts only that the compile fails, and names no diagnostic",
)
goo_expect_probe(
    name = "embed_literal_reject_probe__embed_lit_ok",
    src = "//tests/probes/fixtures:embed-literal-reject-probe/embed_lit_ok.goo",
    stdout_equals = "7",
)
test_suite(
    name = "embed_literal_reject_probe",
    tests = [
        ":embed_literal_reject_probe__embed_lit_ok",
        ":embed_literal_reject_probe__embed_lit_reject",
    ],
)

# Makefile recipe `embed-ambiguous-reject-probe` (Makefile:2105 at base c1f580e5, now deleted).
# Embedding: same-depth collision is an error only when the BARE name is used.
# embed_ambig_reject was generated from the recipe (it names "ambiguous
# selector 'X'") and moved here with it.
# embed_ambig_ok: Makefile:2114-2118, declaring the ambiguous struct stays
# LEGAL, and the explicit path s.A.X prints 4.
goo_reject_probe(
    name = "embed_ambiguous_reject_probe__embed_ambig_reject",
    src = "//tests/probes/fixtures:embed-ambiguous-reject-probe/embed_ambig_reject.goo",
    stderr_contains = "ambiguous selector 'X'",
)
goo_expect_probe(
    name = "embed_ambiguous_reject_probe__embed_ambig_ok",
    src = "//tests/probes/fixtures:embed-ambiguous-reject-probe/embed_ambig_ok.goo",
    stdout_equals = "4",
)
test_suite(
    name = "embed_ambiguous_reject_probe",
    tests = [
        ":embed_ambiguous_reject_probe__embed_ambig_ok",
        ":embed_ambiguous_reject_probe__embed_ambig_reject",
    ],
)

# Task 8 batch 4: eight printf gates with a regex, a literal with dots, two
# diagnostics, a non-zero run exit, or a forbidden string. Each comment below
# names the Makefile recipe that the target came from. The recipes are deleted
# and their comments are kept here. A reject target also
# checks that no binary is emitted and that stderr has no verifier noise (the
# recipes of cvr, gen_uninferable and println_bad check the noise, the others
# do not: stricter, and each passes on the plain tree).

# Makefile recipe `comptime-value-reject-probe` (Makefile:820 at base 43fd0f8f, now deleted).
# Comptime-value params: a runtime value to a comptime parameter is a clean
# type error (not invalid IR). Recipe pattern (grep -qiE): "compile-time constant|comptime parameter".
goo_reject_probe(
    name = "comptime_value_reject_probe__cvr",
    src = "//tests/probes/fixtures:comptime-value-reject-probe/cvr.goo",
    stderr_regex = "compile-time constant|comptime parameter",
    stderr_ignorecase = True,
)
test_suite(
    name = "comptime_value_reject_probe",
    tests = [
        ":comptime_value_reject_probe__cvr",
    ],
)

# Makefile recipe `generics-reject-probe` (Makefile:1908 at base 43fd0f8f, now deleted).
# Function generics Task 4: generic-declaration invariants. An un-inferable
# type param (never appears in a parameter type) is rejected; a non-interface
# type constraint is rejected (Tier B: interface bounds incl. named
# interfaces are legal, see :generics_bound_reject_probe for the
# interface-vs-non-interface boundary); arithmetic on an opaque type param is
# rejected. No invalid IR may escape in any case.
# gen_conflict was generated from the recipe ("conflicting types", grep -qi)
# and moved here with it. The other three are hand targets:
# gen_uninferable: Makefile:1915-1918, regex (grep -qiE).
# gen_badconstraint: Makefile:1919-1921, regex (grep -qiE)
# `constraint must be an interface|constraint`. That check could not fail: the
# second alternative also matches the fixture PATH, which holds
# "badconstraint", so the compile line of ANY error in this file satisfied it,
# and a reworded diagnostic left it green (measured 2026-12-09). Tightened
# (R141, and the owner's println-badtype ruling of 2026-12-09) to the first
# alternative, case-insensitive as the recipe had it. Red control:
# tools/teeth/fixture-probe-generated-source/generics-reject-probe-gen_badconstraint.patch,
# which rewords the diagnostic and keeps its position.
# gen_opaque_op: Makefile:1922-1924, a non-zero exit and no verifier noise, and
# no diagnostic.
goo_reject_probe(
    name = "generics_reject_probe__gen_uninferable",
    src = "//tests/probes/fixtures:generics-reject-probe/gen_uninferable.goo",
    stderr_regex = "never used in a parameter|cannot be inferred",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "generics_reject_probe__gen_badconstraint",
    src = "//tests/probes/fixtures:generics-reject-probe/gen_badconstraint.goo",
    stderr_contains = "constraint must be an interface",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "generics_reject_probe__gen_opaque_op",
    src = "//tests/probes/fixtures:generics-reject-probe/gen_opaque_op.goo",
    reject_only = True,
    reason = "Makefile:1922 asserts a non-zero exit and no verifier noise, and names no diagnostic",
)
goo_reject_probe(
    name = "generics_reject_probe__gen_conflict",
    src = "//tests/probes/fixtures:generics-reject-probe/gen_conflict.goo",
    stderr_contains = "conflicting types",
    stderr_ignorecase = True,
)
test_suite(
    name = "generics_reject_probe",
    tests = [
        ":generics_reject_probe__gen_badconstraint",
        ":generics_reject_probe__gen_conflict",
        ":generics_reject_probe__gen_opaque_op",
        ":generics_reject_probe__gen_uninferable",
    ],
)

# Makefile recipe `println-badtype-probe` (Makefile:1879 at base 43fd0f8f, now deleted).
# P0-3: printing an unsupported type must be a clean compile error, not invalid IR.
# Was []int (slice) until P3.8 (2026-07-10) added TYPE_SLICE/TYPE_ARRAY arms
# to codegen_emit_fmt_value, making that a green compile: map stays
# genuinely unsupported (no TYPE_MAP arm), so it keeps this probe honest.
# Recipe pattern (grep -qiE): "unsupported|cannot print|Println". STRICTER here,
# by owner ruling (2026-12-09): the diagnostic begins "fmt.Println: ..." and the
# snippet prints the source line, so the alternative "Println" matched any error
# and the recipe never checked the text. The target pins the phrase of the real
# diagnostic (call_codegen.c), which the source line does not hold. A control
# that rewords it (println-badtype-probe-text.patch) turns the target red; the
# recipe regex stayed green under it.
goo_reject_probe(
    name = "println_badtype_probe__println_bad",
    src = "//tests/probes/fixtures:println-badtype-probe/println_bad.goo",
    stderr_contains = "unsupported argument type",
    stderr_ignorecase = True,
)
test_suite(
    name = "println_badtype_probe",
    tests = [
        ":println_badtype_probe__println_bad",
    ],
)

# Makefile recipe `struct-map-key-reject-probe` (Makefile:2038 at base 43fd0f8f, now deleted).
# Struct-typed map keys (Task 3, struct_is_comparable_key in type_checker.c):
# a struct key is admitted only if every field is recursively comparable.
# (a) a slice field is never comparable in Go (permanently rejected).
# (b) an array field IS comparable in Go but the v1 synthesized comparator has
# no per-element loop yet (deferred, "not yet supported in v1").
# struct_mapkey_slice: Makefile:2041-2047, regex (grep -qE, case sensitive):
# "not comparable|invalid map key type". struct_mapkey_array was generated
# from the recipe and moved here with it.
goo_reject_probe(
    name = "struct_map_key_reject_probe__struct_mapkey_slice",
    src = "//tests/probes/fixtures:struct-map-key-reject-probe/struct_mapkey_slice.goo",
    stderr_regex = "not comparable|invalid map key type",
)
goo_reject_probe(
    name = "struct_map_key_reject_probe__struct_mapkey_array",
    src = "//tests/probes/fixtures:struct-map-key-reject-probe/struct_mapkey_array.goo",
    stderr_contains = "not yet supported in v1",
)
test_suite(
    name = "struct_map_key_reject_probe",
    tests = [
        ":struct_map_key_reject_probe__struct_mapkey_array",
        ":struct_map_key_reject_probe__struct_mapkey_slice",
    ],
)

# Makefile recipe `spread-reject-probe` (Makefile:2087 at base 43fd0f8f, now deleted).
# Task 3 (spread `f(s...)`): four distinct reject shapes, each with its own
# diagnostic (expression_checker.c's has_spread block): spread on a
# non-variadic callee, a spread element-type mismatch (no coercion, even
# though int32->int64 is otherwise a permitted numeric widening), a spread
# call missing a required fixed argument, and the same element-type mismatch
# reached through a function-valued struct field callee (`o.Sum(s...)`).
# spread_missingfixed and spread_nonvariadic were generated from the recipe
# and moved here with it.
# spread_elemmismatch (Makefile:2099-2102) and spread_fieldelemmismatch
# (Makefile:2107-2110) grep without -F, and their pattern holds `...`, which a
# BRE reads as three wildcards. Ruling D3: the dots are literal characters, so
# each target holds a fixed string. That is stricter than the recipe.
goo_reject_probe(
    name = "spread_reject_probe__spread_elemmismatch",
    src = "//tests/probes/fixtures:spread-reject-probe/spread_elemmismatch.goo",
    stderr_contains = "cannot spread []int32 into variadic parameter ...int64",
)
goo_reject_probe(
    name = "spread_reject_probe__spread_fieldelemmismatch",
    src = "//tests/probes/fixtures:spread-reject-probe/spread_fieldelemmismatch.goo",
    stderr_contains = "cannot spread []int32 into variadic parameter ...int64",
)
goo_reject_probe(
    name = "spread_reject_probe__spread_missingfixed",
    src = "//tests/probes/fixtures:spread-reject-probe/spread_missingfixed.goo",
    stderr_contains = "spread call must supply exactly the fixed arguments then one slice",
)
goo_reject_probe(
    name = "spread_reject_probe__spread_nonvariadic",
    src = "//tests/probes/fixtures:spread-reject-probe/spread_nonvariadic.goo",
    stderr_contains = "spread argument requires a variadic function",
)
test_suite(
    name = "spread_reject_probe",
    tests = [
        ":spread_reject_probe__spread_elemmismatch",
        ":spread_reject_probe__spread_fieldelemmismatch",
        ":spread_reject_probe__spread_missingfixed",
        ":spread_reject_probe__spread_nonvariadic",
    ],
)

# Makefile recipe `const-array-bounds-probe` (Makefile:799 at base 43fd0f8f, now deleted).
# fix/const-array-length: an array-type length written as a const identifier
# (`[N]int`) or a const expression (`[N+1]int`) used to silently fall back to
# a fixed placeholder length of 10, which made bounds checks meaningless. This
# probe pins the LENGTH resolution: arr[i]=x with i out of range against the
# real const-resolved length (3, not 10) must abort.
# cabp_oob: Makefile:799-808. The compile must succeed, the run must exit 2,
# and stderr must hold "bounds check failed" (grep -qi, case insensitive) AND
# "length 3" (grep -q, case sensitive). One flag sets the case mode of every
# stderr_* value, so the first pattern is a regex with a character class for
# each letter: that is exactly a case-insensitive match, and "length 3" stays
# case sensitive. cabp_expr was generated from the recipe ("length 5") and
# moved here with it.
# Red controls of cabp_oob, each through one assertion only:
#   tools/teeth/fixture-probe-generated-source/const-array-bounds-probe-cabp_oob.patch
#     rewords "bounds check failed" (both lines) and keeps exit 2 and "length 3":
#     the target fails on the regex ("wanted a match of '[Bb][Oo]...'").
#   tools/teeth/fixture-probe-generated-source/const-array-bounds-probe-cabp_oob-case.patch
#     prints the phrase in capitals (the regex must accept it) and "LENGTH 3":
#     the target fails on "length 3", which proves the match is case sensitive.
# NOT proved by them: that every letter class is spelled right. The capitals
# alone keep the target green (measured 2026-12-09), which shows that a letter
# class accepts both cases, but a typo in one class that no program text meets
# would stay unseen.
goo_expect_probe(
    name = "const_array_bounds_probe__cabp_oob",
    src = "//tests/probes/fixtures:const-array-bounds-probe/cabp_oob.goo",
    exit_code = 2,
    stderr_regex = "[Bb][Oo][Uu][Nn][Dd][Ss] [Cc][Hh][Ee][Cc][Kk] [Ff][Aa][Ii][Ll][Ee][Dd]",
    stderr_contains = "length 3",
)
goo_expect_probe(
    name = "const_array_bounds_probe__cabp_expr",
    src = "//tests/probes/fixtures:const-array-bounds-probe/cabp_expr.goo",
    exit_code = 2,
    stderr_contains = "length 5",
)
test_suite(
    name = "const_array_bounds_probe",
    tests = [
        ":const_array_bounds_probe__cabp_expr",
        ":const_array_bounds_probe__cabp_oob",
    ],
)

# Makefile recipe `iface-map-key-uncomparable-probe` (Makefile:2068 at base 43fd0f8f, now deleted).
# Interface-typed map keys (Task 3, uncomparable dynamic key): the map's static
# key type (`any`) is always comparable, so `map[any]int{}` and `m[k] = v` must
# COMPILE even when k's dynamic value is a slice. The first `m[k] = 1` inserts,
# and the second `m[k] = 2` must panic at run time while it probes for an
# existing entry (the shared goo.uncmpeq stub in equality.c), as Go does.
# An uncomparable dynamic key must compile and then panic at run time. The
# recipe asserts a run exit that is not 0 (any code) and the message
# "comparing uncomparable" (grep -qi). exit_nonzero also refuses 124 and 128 or
# more (a hang or a signal), which is stricter than the recipe.
goo_expect_probe(
    name = "iface_map_key_uncomparable_probe__imk_unc",
    src = "//tests/probes/fixtures:iface-map-key-uncomparable-probe/imk_unc.goo",
    exit_nonzero = True,
    stderr_contains = "comparing uncomparable",
    stderr_ignorecase = True,
)
test_suite(
    name = "iface_map_key_uncomparable_probe",
    tests = [
        ":iface_map_key_uncomparable_probe__imk_unc",
    ],
)

# Makefile recipe `conv-reject-probe` (Makefile:674 at base 43fd0f8f, now deleted).
# F2 boundary gate for `T(x)` conversions: the soundness and clean-rejection
# properties that conv-probe (positive numeric cases) does not guard.
#  1. cr_shadow: a user `func int` shadows the predeclared type, so `int(5)`
#     must CALL the function (prints 105), not convert (would print 5).
#  2. cr_string: `string(byte(66))` converts (prints B). `bool` stays
#     unsupported and is the clean-rejection exemplar (cr_bool).
#  3. cr_numok: a plain numeric conversion still compiles and runs (200).
# cr_shadow, cr_string and cr_numok were generated from the recipe and moved
# here with it. cr_bool is
# Makefile:687-690: the compile fails, stderr must NOT hold "Undefined
# variable" (grep -qiE) and must hold "cannot convert to bool" (grep -qiE).
# Neither pattern has a metacharacter, so both are fixed strings. The recipe
# never checks the verifier noise of cr_bool: the target does (stricter).
goo_reject_probe(
    name = "conv_reject_probe__cr_bool",
    src = "//tests/probes/fixtures:conv-reject-probe/cr_bool.goo",
    stderr_contains = "cannot convert to bool",
    stderr_excludes = "Undefined variable",
    stderr_ignorecase = True,
)
genrule(
    name = "conv_reject_probe__cr_numok_expected",
    outs = ["conv_reject_probe__cr_numok.expected.txt"],
    cmd = "printf '%s\\n' '200' > $@",
)
goo_fixture(
    name = "conv_reject_probe__cr_numok",
    src = "//tests/probes/fixtures:conv-reject-probe/cr_numok.goo",
    expected = ":conv_reject_probe__cr_numok_expected",
)
genrule(
    name = "conv_reject_probe__cr_shadow_expected",
    outs = ["conv_reject_probe__cr_shadow.expected.txt"],
    cmd = "printf '%s\\n' '105' > $@",
)
goo_fixture(
    name = "conv_reject_probe__cr_shadow",
    src = "//tests/probes/fixtures:conv-reject-probe/cr_shadow.goo",
    expected = ":conv_reject_probe__cr_shadow_expected",
)
genrule(
    name = "conv_reject_probe__cr_string_expected",
    outs = ["conv_reject_probe__cr_string.expected.txt"],
    cmd = "printf '%s\\n' 'B' > $@",
)
goo_fixture(
    name = "conv_reject_probe__cr_string",
    src = "//tests/probes/fixtures:conv-reject-probe/cr_string.goo",
    expected = ":conv_reject_probe__cr_string_expected",
)
test_suite(
    name = "conv_reject_probe",
    tests = [
        ":conv_reject_probe__cr_bool",
        ":conv_reject_probe__cr_numok",
        ":conv_reject_probe__cr_shadow",
        ":conv_reject_probe__cr_string",
    ],
)

# Receiver-kind soundness, RTTI sweep (arc 18): iface-recv-kind-probe (Bazel)
# covers the checker-level gate (type_interface_satisfied) at a direct
# variable declaration — a statically-known concrete type boxed into a
# statically-known interface. It does NOT reach the closed-world RTTI path
# (codegen_interface_target_match, interface_codegen.c) that backs `x.(I)` /
# `case I:` when the OPERAND's static type is a wider interface
# (`interface{}`) and the target `I` is itself an interface — that path
# enumerates known implementers at compile time and matches by runtime
# descriptor identity, entirely independent of type_interface_satisfied's
# direct-assignment gate. Before this fixture existed, that RTTI path built
# a value-form vtable for T unconditionally whenever *T (the superset)
# satisfied I, so a value-boxed `T{...}` wrongly matched `x.(I)` even when
# I's method has a pointer receiver — this probe pins the single-result
# panic; examples/iface_target_recvkind_probe.goo (test-golden) pins the
# comma-ok and type-switch shapes plus the pointer-boxed over-reject guard.
goo_expect_probe(
    name = "iface_recv_kind_rtti_probe__recvkind_rtti_abort",
    src = "//tests/probes/fixtures:iface-recv-kind-rtti-probe/recvkind_rtti_abort.goo",
    exit_code = 2,
    stderr_contains = "is not Counter",
)
test_suite(
    name = "iface_recv_kind_rtti_probe",
    tests = [
        ":iface_recv_kind_rtti_probe__recvkind_rtti_abort",
    ],
)

# RTTI concrete-type-switch plan, Task 1: a failed `x.(T)` assert on the
# empty interface (no comma-ok to absorb the miss) must still panic cleanly
# now that the empty-interface guard is lifted — mirrors typeassert-abort-probe
# but with an `interface{}` operand instead of a method-bearing interface.
# exit 2 is Go-conformant per Task 6 (GOO_PANIC_ABORT=1 restores the old
# abort()/134 for debugging).
goo_expect_probe(
    name = "rtti_assert_panic_probe__rtti_panic",
    src = "//tests/probes/fixtures:rtti-assert-panic-probe/rtti_panic.goo",
    exit_code = 2,
)
test_suite(
    name = "rtti_assert_panic_probe",
    tests = [
        ":rtti_assert_panic_probe__rtti_panic",
    ],
)

# Implicit float->int is a silent bit-store, not a conversion: codegen has no
# narrowing path for this direction, so it reinterprets the float's raw bits
# as an int (`var i int64 = float32(2.5)` produced 1075838976, not 2). Guards
# the type_compatible() float->int asymmetry across the four shapes that used
# to silently accept it (var-decl init, plain assignment, append elem,
# chan-send — the last added in T4 since type_check_channel_send_op routes
# through the same type_compatible()), plus a positive control confirming
# int->float stays permitted (PR #99 probes depend on it: `var y float64 = x`,
# `[]float64{1, 2.5}`).
goo_reject_probe(
    name = "floatint_reject_probe__fi_append",
    src = "//tests/probes/fixtures:floatint-reject-probe/fi_append.goo",
    stderr_contains = "append: cannot use float32 as element of []int64",
)
goo_reject_probe(
    name = "floatint_reject_probe__fi_assign",
    src = "//tests/probes/fixtures:floatint-reject-probe/fi_assign.goo",
    stderr_contains = "Cannot assign float32 to int64",
)
goo_reject_probe(
    name = "floatint_reject_probe__fi_chansend",
    src = "//tests/probes/fixtures:floatint-reject-probe/fi_chansend.goo",
    stderr_contains = "Cannot send float32 to channel of int64",
)
genrule(
    name = "floatint_reject_probe__fi_int2float_expected",
    outs = ["floatint_reject_probe__fi_int2float.expected.txt"],
    cmd = "printf '%s\\n' '3 1 2.5' > $@",
)
goo_fixture(
    name = "floatint_reject_probe__fi_int2float",
    src = "//tests/probes/fixtures:floatint-reject-probe/fi_int2float.goo",
    expected = ":floatint_reject_probe__fi_int2float_expected",
)
goo_reject_probe(
    name = "floatint_reject_probe__fi_vardecl",
    src = "//tests/probes/fixtures:floatint-reject-probe/fi_vardecl.goo",
    stderr_contains = "Cannot assign float32 to int64",
)
test_suite(
    name = "floatint_reject_probe",
    tests = [
        ":floatint_reject_probe__fi_append",
        ":floatint_reject_probe__fi_assign",
        ":floatint_reject_probe__fi_chansend",
        ":floatint_reject_probe__fi_int2float",
        ":floatint_reject_probe__fi_vardecl",
    ],
)

# Forward references (Go package-scope semantics): a function body may call a
# function declared LATER in the same file/package. Requires the type checker's
# two-pass signature hoist AND the codegen prototype pre-pass; for a package it
# additionally requires intra-package calls to resolve the package-mangled
# symbol. Regression guard: neither a clean "Undefined" type error nor an LLVM
# verifier failure is acceptable — the programs must compile and run.
# main_fwd: main -> helper -> leaf, both declared below main.
# Package case: goostd/fwdref (Triple declared before the Double it calls).
genrule(
    name = "forward_ref_probe__fr_main_expected",
    outs = ["forward_ref_probe__fr_main.expected.txt"],
    cmd = "printf '%s\\n' '41' > $@",
)
goo_fixture(
    name = "forward_ref_probe__fr_main",
    src = "//tests/probes/fixtures:forward-ref-probe/fr_main.goo",
    expected = ":forward_ref_probe__fr_main_expected",
)
genrule(
    name = "forward_ref_probe__fr_pkg_expected",
    outs = ["forward_ref_probe__fr_pkg.expected.txt"],
    cmd = "printf '%s\\n' '42' > $@",
)
goo_fixture(
    name = "forward_ref_probe__fr_pkg",
    src = "//tests/probes/fixtures:forward-ref-probe/fr_pkg.goo",
    expected = ":forward_ref_probe__fr_pkg_expected",
)
test_suite(
    name = "forward_ref_probe",
    tests = [
        ":forward_ref_probe__fr_main",
        ":forward_ref_probe__fr_pkg",
    ],
)

# Stdlib Phase 1: a CROSS-PACKAGE call (`pkg.Fn(args)`) into a source-compiled
# package must type-check its arguments against the export's real signature. A
# width mismatch from a NON-LITERAL operand (an int32 variable into an int64
# param) or wrong arity must be rejected at type-check with a clean diagnostic,
# NOT reach the LLVM verifier ("Call parameter type does not match function
# signature!"). An untyped integer LITERAL, by contrast, ADAPTS to the parameter
# type (narrow integer-literal adaptation) — pac_lit below proves Half(84) both
# compiles and computes. The hardcoded stdlib shims (fmt.Println etc.) carry
# param-less stubs and stay UNchecked — the happy-path arm drives fmt.Println.
# Fixture package: goostd/pkgcheck (Half(int64) int64, Double(int) int); imports
# resolve via the ./goostd cwd fallback (compiler run from the repo root).
goo_reject_probe(
    name = "pkg_argcheck_probe__pac_arity",
    src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_arity.goo",
    stderr_contains = "wrong number of arguments",
    stderr_ignorecase = True,
)
genrule(
    name = "pkg_argcheck_probe__pac_lit_expected",
    outs = ["pkg_argcheck_probe__pac_lit.expected.txt"],
    cmd = "printf '%s\\n' '42' > $@",
)
goo_fixture(
    name = "pkg_argcheck_probe__pac_lit",
    src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_lit.goo",
    expected = ":pkg_argcheck_probe__pac_lit_expected",
)
genrule(
    name = "pkg_argcheck_probe__pac_ok_expected",
    outs = ["pkg_argcheck_probe__pac_ok.expected.txt"],
    cmd = "printf '%s\\n' '42' > $@",
)
goo_fixture(
    name = "pkg_argcheck_probe__pac_ok",
    src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_ok.goo",
    expected = ":pkg_argcheck_probe__pac_ok_expected",
)
goo_reject_probe(
    name = "pkg_argcheck_probe__pac_width",
    src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_width.goo",
    stderr_contains = "cannot use int32 as int64",
    stderr_ignorecase = True,
)
test_suite(
    name = "pkg_argcheck_probe",
    tests = [
        ":pkg_argcheck_probe__pac_arity",
        ":pkg_argcheck_probe__pac_lit",
        ":pkg_argcheck_probe__pac_ok",
        ":pkg_argcheck_probe__pac_width",
    ],
)


# ---------------------------------------------------------------------------
# The script-probe family (Task 9, family 3). The script is the assertion, so
# a target runs the script with the arguments of its Make recipe, and nothing
# else. The Make recipes are deleted in the next commit.
# ---------------------------------------------------------------------------

# The Make recipe of diag-format-probe is the MAIN path only. Its --self-test is
# the paired gate diag-format-selftest above. The script writes only below
# mktemp -d, so it shares no path with that target.
goo_script_probe(
    name = "diag_format_probe",
    size = "small",
    script = "//:scripts/diag_format_probe.sh",
    data = ["//tests/diag_format:fixtures"],
)

# The main path of quantum-emit-probe. Its --self-test is the paired gate
# quantum_emit_selftest above.
goo_script_probe(
    name = "quantum_emit_probe",
    size = "small",
    script = "//:scripts/quantum_emit_probe.sh",
    data = [
        "//goostd:files",
        "//tests/quantum_emit:fixtures",
    ],
    env = {"GOO_BIN": "$(rootpath //tools/san:goo)"},
)

# The archive that this gate checks is //src/runtime:goo_runtime_archive. Since
# the flip (`make lexer` installs the Bazel outputs) the Make gate read that
# same archive as lib/libgoo_runtime.a. RUNTIME_LIB_PROBE names it, as the two
# scheduler self-tests above do. The script reads the file and writes only the
# mktemp -d of its informational round trip, which needs ar and ranlib on PATH.
goo_script_probe(
    name = "archive_determinism_probe",
    size = "small",
    script = "//:scripts/archive_determinism_probe.sh",
    data = ["//src/runtime:goo_runtime_archive"],
    env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
    needs_compiler = False,
)

# The runtime library is in each compiled program, and the build mode adds no -O.
goo_script_probe(
    name = "runtime_optimized_probe",
    size = "small",
    script = "//:scripts/runtime_optimized_probe.sh",
    args = [
        "$(rootpath //src/runtime:goo_runtime_archive)",
        "$(rootpath //src/runtime:goo_runtime_sim_archive)",
    ],
    data = [
        "//src/runtime:goo_runtime_archive",
        "//src/runtime:goo_runtime_sim_archive",
    ],
    needs_compiler = False,
)

goo_script_probe(
    name = "runtime_optimized_selftest",
    size = "small",
    script = "//:scripts/runtime_optimized_probe.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# The Make recipe runs `--self-test`, then the main path. The self-test feeds
# synthetic files and a synthetic tree. The main path builds the golden-family
# fixtures twice, in two directories of different length, and compares the
# binaries. It reads tools/families.tsv, tests/probes/BUILD and generated.bzl
# to find the fixtures, so all three are data. GOO is the compiler: the script
# changes directory before it runs it, so the script makes the path absolute.
goo_script_probe(
    name = "fixture_determinism_selftest",
    size = "small",
    script = "//tools:fixture_determinism_probe.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

goo_script_probe(
    name = "fixture_determinism_run",
    size = "medium",
    script = "//tools:fixture_determinism_probe.sh",
    data = [
        "BUILD",
        "generated.bzl",
        "//goostd:files",
        "//third_party:nng-1.12.0.tar.gz",
        "//tools:families.tsv",
    ] + glob(["asi_gocompat/*.goo"]),
    env = {"GOO": "$(rootpath //tools/san:goo)"},
)

test_suite(
    name = "fixture_determinism_probe",
    tests = [
        ":fixture_determinism_run",
        ":fixture_determinism_selftest",
    ],
)


# ---------------------------------------------------------------------------
# The meta-gate family (Task 9, family 4): gates that read the Makefile, the
# workflows and other repository files. None runs the compiler.
# ---------------------------------------------------------------------------

# The main half of diagnostics-drift-probe. diagnostics_drift_selftest above
# runs the --self-test half only, so it never compared the catalogue.
goo_script_probe(
    name = "diagnostics_drift_probe",
    size = "small",
    script = "//:scripts/diagnostics_drift_probe.sh",
    data = [
        "//:catalogue/diagnostics.tsv",
        "//:scripts/extract_diagnostics.py",
        "//src/types:probe_sources",
    ],
    needs_compiler = False,
)

# The main half of vendor-drift-probe. vendor_drift_selftest above builds
# synthetic trees; this one compares the real vendored tree with its pristine
# copy and the ledger.
goo_script_probe(
    name = "vendor_drift_probe",
    size = "small",
    script = "//:scripts/vendor_drift_probe.sh",
    data = [
        "//goostd:files",
        "//src/lexer:probe_sources",
        "//third_party:go_pristine",
        "//tools:goo_reserved.py",
    ],
    needs_compiler = False,
)

# `goo test` on each library package that has tests, in goostd/ and in
# tests/stdlib/. The coverage gate below counts the symbols in those files.
goo_script_probe(
    name = "package_test_probe",
    size = "small",
    script = "//:scripts/package_test_probe.sh",
    data = [
        "//goostd:files",
        "//tests/stdlib:package_tests",
    ],
)

goo_script_probe(
    name = "package_test_selftest",
    size = "small",
    script = "//:scripts/package_test_probe.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

# P4.11 shim-table drift catch: every stdlib symbol needs smoke coverage. It
# reads the shim tables in src/types, the golden fixtures in examples/ (the
# .goo with a sibling .expected.txt) and the goostd package tests.
goo_script_probe(
    name = "stdlib_smoke_coverage",
    size = "small",
    script = "//:scripts/check_stdlib_coverage.sh",
    data = [
        "//:probe_scripts",
        "//examples:all_fixtures",
        "//goostd:files",
        "//src/types:probe_sources",
        "//tests/stdlib:tables",
    ],
    needs_compiler = False,
)

# Gate T-4 stdlib-api-ratchet (trusted-stdlib design section 7): the count of
# linux/amd64 API symbols that a golden fixture or a goostd test calls never
# falls below tests/stdlib/api-floor.txt. It needs python3 and bash only (the
# denominator is a committed snapshot), and it never skips. It runs
# scripts/stdlib-coverage.py, which runs scripts/check_stdlib_coverage.sh, so
# the data holds the scripts (the .py file apart), the fixtures, the stdlib, the shim tables in
# src/types and the three files of tests/stdlib. The paired gate is
# stdlib_api_ratchet_selftest below.
goo_script_probe(
    name = "stdlib_api_ratchet",
    size = "small",
    script = "//:scripts/stdlib_api_ratchet.sh",
    data = [
        "//:probe_scripts",
        "//:scripts/stdlib-coverage.py",
        "//examples:all_fixtures",
        "//goostd:files",
        "//src/types:probe_sources",
        "//tests/stdlib:ratchet",
    ],
    needs_compiler = False,
)

# The self-test runs each fault in a temporary copy of that data, and it runs
# package_toolchain.sh for fault (m), so the data is the same as the main
# path. The copies use cp -RL, because Bazel data arrives as symlinks. It takes
# about 135 s, and CI needs 1.6 times longer, so it is `large`.
#
# NIGHTLY ONLY. This one target takes about 215 s in CI and reads every probe
# script, so a one-line script edit would rerun it, past the Task 12 budget (b)
# of 180 s for such a rerun. It is tagged `manual`, so
# //:verify_core and `//...` in PR CI never run it. It runs when it is named:
# the Make gate stdlib-api-ratchet-selftest, a prerequisite of verify-nightly
# and verify, names it. The control patch is
# tools/teeth/self-test/stdlib-api-ratchet-selftest.patch.
goo_script_probe(
    name = "stdlib_api_ratchet_selftest",
    size = "large",
    tags = ["manual"],
    script = "//:scripts/stdlib_api_ratchet.sh",
    args = ["--self-test"],
    data = [
        "//:probe_scripts",
        "//:scripts/stdlib-coverage.py",
        "//examples:all_fixtures",
        "//goostd:files",
        "//src/types:probe_sources",
        "//tests/stdlib:ratchet",
    ],
    needs_compiler = False,
)

# compile-commands-current-probe: the Make recipe runs the gate and then its
# --self-test, so the gate is a suite of both. The gate reads the Makefile
# through `make -Bn lexer-legacy`, a DRY RUN that prints recipes and runs none.
# Every file the Makefile names as a prerequisite or reads while it parses is
# data, because a missing prerequisite is a make error.
#
# LLVM_CONFIG is set because the Makefile otherwise runs
# tools/hermetic_llvm_config.sh, which runs a nested `bazel cquery`, while it
# parses (Makefile `ifeq ($(origin LLVM_CONFIG),undefined)`). A path that does
# not exist makes the Makefile build without LLVM flags, which the probe's
# checks (an entry count and unique files) do not read.
_COMPILE_COMMANDS_DATA = [
    "//:Makefile",
    "//:MODULE.bazel",
    "//src/ast:probe_sources",
    "//src/codegen:probe_sources",
    "//src/comptime:probe_sources",
    "//src/compiler:probe_sources",
    "//src/compiler:version.bzl",
    "//src/errors:probe_sources",
    "//src/lexer:probe_sources",
    "//src/package:probe_sources",
    "//src/parser:parser.y",
    "//src/parser:probe_sources",
    "//src/runtime:probe_sources",
    "//src/types:probe_sources",
    "//third_party:nng-1.12.0.tar.gz",
    "//third_party/llvm:components.txt",
    "//tools:families.tsv",
    "//tools:gen_compile_commands.sh",
]

goo_script_probe(
    name = "compile_commands_current_run",
    size = "small",
    script = "//:scripts/compile_commands_current_probe.sh",
    data = _COMPILE_COMMANDS_DATA,
    env = {"LLVM_CONFIG": "/nonexistent"},
    needs_compiler = False,
)

goo_script_probe(
    name = "compile_commands_current_selftest",
    size = "small",
    script = "//:scripts/compile_commands_current_probe.sh",
    args = ["--self-test"],
    data = _COMPILE_COMMANDS_DATA,
    env = {"LLVM_CONFIG": "/nonexistent"},
    needs_compiler = False,
)

test_suite(
    name = "compile_commands_current_probe",
    tests = [
        ":compile_commands_current_run",
        ":compile_commands_current_selftest",
    ],
)

# The --self-test of doc-claims-probe and probe-teeth-probe: no gate ran either
# one before. Each injects a fault into a scratch copy of the tree and requires
# the probe to go red.
goo_script_probe(
    name = "doc_claims_selftest",
    size = "small",
    script = "//:scripts/doc_claims_probe.sh",
    args = ["--self-test"],
    # The same tables as doc_claims_probe: mk_tree copies the ship list into
    # every control tree, and an undeclared file is absent from the sandbox.
    data = SRC_PROBE_SOURCES + [
        "//:Makefile",
        "//:probe_scripts",
        "//goostd:files",
        "//tests/stdlib:tables",
    ],
    needs_compiler = False,
)

goo_script_probe(
    name = "probe_teeth_selftest",
    size = "small",
    script = "//:scripts/probe_teeth_probe.sh",
    args = ["--self-test"],
    data = ["//:probe_scripts"],
    needs_compiler = False,
)

# Makefile recipe `blank-lines-probe` (Makefile:726 at base 72b6fa17, now
# deleted).
# P0-3: a run of blank lines must NOT overflow the stack. The newline ASI
# handler now iterates instead of tail-recursing, so 1,000,000 consecutive
# blank lines lex without a SIGSEGV. The fixture is generated at test time
# (1MB+), never committed. Guards against a regression back to recursion.
# The source is a genrule, as the recipe built it with `yes '' | head`, so no
# 1 MB file enters the tree. awk replaces `yes | head`, because a genrule runs
# under pipefail and `yes` dies of SIGPIPE (exit 141). The recipe checks the
# compile exit 0 and the program exit 0: exit_code = 0 holds both (a compile
# failure fails the runner, then the run exit is compared with 0). Equal.
genrule(
    name = "blank_lines_probe_src",
    outs = ["blank_lines_probe.goo"],
    cmd = "awk 'BEGIN { for (i = 0; i < 1000000; i++) print \"\"; " +
          "print \"package main\"; print \"func main() {}\" }' > $@",
)

goo_expect_probe(
    name = "blank_lines_probe",
    src = ":blank_lines_probe_src",
    exit_code = 0,
)

# Makefile recipe `comment-lines-probe` (Makefile:741 at base 72b6fa17, now
# deleted).
# P0-5: a run of consecutive line comments must NOT overflow the stack. The
# `//` and `/* */` comment-skip paths now iterate (continue the scan loop)
# instead of tail-recursing, so 400,000 consecutive comment lines lex without
# a SIGSEGV. The fixture is generated at test time, never committed. Guards
# against a regression back to recursion (sibling of blank-lines-probe).
# Same shape as blank_lines_probe: a genrule source, compile exit 0 and
# program exit 0 (equal to the recipe).
genrule(
    name = "comment_lines_probe_src",
    outs = ["comment_lines_probe.goo"],
    cmd = "awk 'BEGIN { print \"package main\"; print \"func main() {\"; " +
          "for (i = 0; i < 400000; i++) print \"// c\"; print \"}\" }' > $@",
)

goo_expect_probe(
    name = "comment_lines_probe",
    src = ":comment_lines_probe_src",
    exit_code = 0,
)

# Makefile recipe `asi-hardening-probe` (Makefile:1814 at base 72b6fa17, now
# deleted).
# ASI greedy-join hardening: a value-ending token must NOT silently absorb a
# following `(`, `[`, or `.` across a newline. These three cases cannot be
# run-and-diff goldens (the un-joined line 2 -- `(5)`, `[0]`, `.x` -- is not a
# valid standalone statement), so each asserts the implementation-agnostic
# invariant: the program must NOT compile-and-print the joined-WRONG value, and
# must never reach the LLVM verifier with a crash. A clean front-end rejection
# or a correct reparse both pass.
# Per case the recipe checks: stderr holds no verifier text, and it is not
# true that the compile exits 0 and the program prints the joined value.
# stdout_not holds both. The runner compares `$(cat stdout)` with the value,
# as the recipe's `$(./out)` does (trailing newlines dropped). The runner is
# stricter: a signal exit of the compiler or the program fails the target,
# and the program run has a timeout.
# Case 1: `g := id` <nl> `(5)` -- pre-fix joins to `g := id(5)` -> prints 5.
goo_expect_probe(
    name = "asi_hardening_probe__asi_call",
    src = "//tests/probes/fixtures:asi-hardening-probe/asi_call.goo",
    stdout_not = "5",
)

# Case 2: `b := a` <nl> `[0]` -- pre-fix joins to `b := a[0]` -> prints 10.
# Red control of this target: tools/teeth/fixture-probe-generated-source/asi-hardening-probe-asi_index.patch (an
# identifier followed by a newline and `[` joins again, so the program prints 10).
goo_expect_probe(
    name = "asi_hardening_probe__asi_index",
    src = "//tests/probes/fixtures:asi-hardening-probe/asi_index.goo",
    stdout_not = "10",
)

# Case 3: `q := p` <nl> `.x` -- pre-fix joins to `q := p.x` -> prints 7.
# Red control of this target: tools/teeth/fixture-probe-generated-source/asi-hardening-probe-asi_sel.patch (an
# identifier followed by a newline and `.` joins again, so the program prints 7).
goo_expect_probe(
    name = "asi_hardening_probe__asi_sel",
    src = "//tests/probes/fixtures:asi-hardening-probe/asi_sel.goo",
    stdout_not = "7",
)

test_suite(
    name = "asi_hardening_probe",
    tests = [
        ":asi_hardening_probe__asi_call",
        ":asi_hardening_probe__asi_index",
        ":asi_hardening_probe__asi_sel",
    ],
)

# Makefile recipe `iface-parse-probe` (Makefile:1767 at base 2f81be9f, now
# deleted).
# P4-1/P4-2: interface type declarations parse and resolve to TYPE_INTERFACE.
# Empty interface, single-method, and a multi-method (sort.Interface-shaped)
# form must all compile, and the interface name must be usable as a variable
# type. Dispatch/satisfaction are later tasks (P4-3...P4-5); this gates the
# front-end (grammar + type_from_ast) against regression.
# The recipe compiles, requires exit 0, and requires that the COMPILE stderr
# does not match `grep -qiE "Module verification failed|LLVM ERROR|syntax
# error"`. It does not run the program. The recipe ERE is an alternation of 3
# plain words, so 3 fixed strings with -i are the same check. That check is
# compile_stderr_excludes with stderr_ignorecase (the runner reads the compile
# stderr for it, not the stderr of the run). The run with exit 0 is stricter
# than the recipe (owner ruling D3): the program must also run and exit 0.
goo_expect_probe(
    name = "iface_parse_probe",
    src = "//tests/probes/fixtures:iface-parse-probe/iface_parse.goo",
    compile_stderr_excludes = [
        "Module verification failed",
        "LLVM ERROR",
        "syntax error",
    ],
    stderr_ignorecase = True,
    exit_code = 0,
)

# Task 9 group A1: six printf gates that moved from Make to Bazel. Each comment
# below names the Makefile recipe that the target came from. The recipe checks
# are listed beside each target. A target may be stricter than its recipe, and
# each passes on the plain tree.

# Makefile recipe `composite-literal-reject-probe` (Makefile:1784 at base 445f45eb, now deleted).
# P3-1: Go-standard composite literals (`[]T{...}` / `map[K]V{...}`). This is
# the NEGATIVE/boundary gate for the type-check + lowering rules; the positive
# construction+indexing cases live in examples/composite_{slice,map}_probe.goo
# under test-golden. Four rejections + a no-over-rejection group:
#   REJECT (clean type error, never a silent miscompile or LLVM-verifier crash):
#     * element/value type mismatch — the DECLARED element/key/value type is
#       honored over first-element inference ([]string{1}, []int{1,"two"},
#       map[string]int{"a":"notint"}). This is the core of fix d242a56.
#     * non-i32-width typed slice ([]int64{...}) — codegen lowers the typed form
#       with i32 element constants laid out against the declared width, so wider
#       widths SILENTLY MISCOMPILE (e.g. []int64{100,200,300} -> 858993459300,0).
#       Until P3-2 lowers these, the type-checker rejects them with a clear
#       "not yet supported" error instead of emitting garbage.
#   ACCEPT (no over-rejection): []int / []string (incl. empty {}), the native
#     untyped [1,2,3] form, and the bare empty `[]` literal followed on the NEXT
#     line by an identifier-led statement (the lexer's same-line `[]` lookahead
#     must not swallow it as the slice element type).
# Five of the six targets (clr_slice_elem, clr_slice_mix, clr_map_val, clr_ok and
# clr_empty_ok) come from tools/gen_probe_targets.py and moved here from
# generated.bzl with the recipe. clr_slice_width is a hand target, because the
# recipe asserts three things on it:
#   - compile exit 0                       -> the runner fails a non-zero compile
#   - compile stderr holds no verifier text (grep -qiE "Module verification
#     failed|LLVM ERROR": two plain words) -> compile_stderr_excludes, with -i
#   - program output == "100 300" ($(...) drops trailing newlines)
#                                          -> stdout_equals (exact, stricter)
# It is stricter in one more way: the program must exit 0.
# The five targets that the generator made, as it made them (the sources moved
# from the extracted copies to tests/probes/fixtures). The two accept cases compare
# the stdout with `diff -u`, byte exact, which is stricter than the recipe.
genrule(
    name = "composite_literal_reject_probe__clr_empty_ok_expected",
    outs = ["composite_literal_reject_probe__clr_empty_ok.expected.txt"],
    cmd = "printf '%s\\n' '0' > $@",
)

goo_fixture(
    name = "composite_literal_reject_probe__clr_empty_ok",
    src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_empty_ok.goo",
    expected = ":composite_literal_reject_probe__clr_empty_ok_expected",
)

goo_reject_probe(
    name = "composite_literal_reject_probe__clr_map_val",
    src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_map_val.goo",
    stderr_contains = "not compatible with declared value type",
    stderr_ignorecase = True,
)

genrule(
    name = "composite_literal_reject_probe__clr_ok_expected",
    outs = ["composite_literal_reject_probe__clr_ok.expected.txt"],
    cmd = "printf '%s\\n' '1 6 lang 0 0' > $@",
)

goo_fixture(
    name = "composite_literal_reject_probe__clr_ok",
    src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_ok.goo",
    expected = ":composite_literal_reject_probe__clr_ok_expected",
)

goo_reject_probe(
    name = "composite_literal_reject_probe__clr_slice_elem",
    src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_slice_elem.goo",
    stderr_contains = "not compatible with declared element type",
    stderr_ignorecase = True,
)

goo_reject_probe(
    name = "composite_literal_reject_probe__clr_slice_mix",
    src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_slice_mix.goo",
    stderr_contains = "not compatible with declared element type",
    stderr_ignorecase = True,
)

goo_expect_probe(
    name = "composite_literal_reject_probe__clr_slice_width",
    src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_slice_width.goo",
    exit_code = 0,
    stdout_equals = "100 300",
    compile_stderr_excludes = [
        "Module verification failed",
        "LLVM ERROR",
    ],
    stderr_ignorecase = True,
)

test_suite(
    name = "composite_literal_reject_probe",
    tests = [
        ":composite_literal_reject_probe__clr_empty_ok",
        ":composite_literal_reject_probe__clr_map_val",
        ":composite_literal_reject_probe__clr_ok",
        ":composite_literal_reject_probe__clr_slice_elem",
        ":composite_literal_reject_probe__clr_slice_mix",
        ":composite_literal_reject_probe__clr_slice_width",
    ],
)

# Makefile recipe `embed-iface-probe` (Makefile:1828 at base 445f45eb, now deleted).
# Embedding: an interface embedded in a struct promotes its method set.
#
# POLARITY FLIPPED. This target used to assert the REJECTION ("embedded
# interface types are not yet supported"), because the feature was deferred.
# It now asserts the feature works. The slot is kept rather than deleted so
# the gate count does not silently shrink, and so the flip is visible in the
# diff instead of looking like a removed test.
#
# Deliberately minimal: promotion through the embedded interface, dispatched
# to the concrete stored in the field. The thorough shapes (shadowing by an
# outer method, two-hop promotion, value vs pointer outer, satisfaction of
# the interface by the outer VALUE) live in the golden fixture
# examples/iface_embed_probe.goo, whose expected output came from go run.
# The recipe checks: compile exit 0, then `./embed_iface | tr '\n' ' '` ==
# "7 7 " (the promoted call s.M() prints 7, and the boxed call i.M() prints 7).
# The target compares stdout exactly ("7\n7" plus one newline) and also needs
# program exit 0. Both are stricter (the pipe hid the program exit, and the tr
# made newline and space the same).
goo_expect_probe(
    name = "embed_iface_probe",
    src = "//tests/probes/fixtures:embed-iface-probe/embed_iface.goo",
    exit_code = 0,
    stdout_equals = "7\n7",
)

# Makefile recipe `globalcall-init-probe` (Makefile:579 at base 445f45eb, now deleted).
# A call (including a builtin like append) in a package-level var initializer
# used to SIGSEGV: codegen_generate_var_decl's global path had no positioned
# LLVM builder (codegen->current_function is NULL), but builtin codegen
# issues LLVMBuildXxx calls unconditionally, dereferencing a null insert
# block before the "requires constant initializer" backstop was ever reached.
# An early AST_CALL_EXPR check used to reject this cleanly instead of
# crashing. Task 2 (var-init cluster) replaced that guard: a call — including
# a builtin — in a global initializer is now DEFERRED to a synthesized
# goo.start(), evaluated (with a real positioned builder) before user
# main, so it compiles AND runs correctly instead of being rejected. This
# probe now asserts the new behavior; the rc!=139 assertion stays as the
# regression guard for the original crash.
# The recipe checks: compile exit is not 139 and is 0; a binary exists; output ==
# "2\n1\n2" ($(...) drops the final newline). The runner fails any non-zero
# compile exit (139 included) and runs the binary, so a missing binary fails.
# The target compares stdout exactly ("2\n1\n2" plus one newline, stricter) and
# needs program exit 0 (stricter).
goo_expect_probe(
    name = "globalcall_init_probe",
    src = "//tests/probes/fixtures:globalcall-init-probe/globalcall_init.goo",
    exit_code = 0,
    stdout_equals = "2\n1\n2",
)

# Makefile recipe `outoftree-probe` (Makefile:1585 at base 445f45eb, now deleted).
# port-unblockers #1: goostd resolution (GOOROOT) must be cwd-independent
# too, not just the runtime archive (cwd-link-probe covers that half).
# Compiled+run from build/oot (cwd != repo root) with an `import "strings"`
# program: pass 1 unsets GOOROOT so resolution must fall through to the
# dev-tree exe-relative branch (<exe-dir>/../goostd, mirroring how
# cwd-link-probe's binary resolves lib/libgoo_runtime.a); pass 2 pins
# GOOROOT explicitly to the repo root (the directory containing goostd/)
# to prove the env-var override in goo_gooroot_dir()'s precedence works
# standalone. See src/package/import_resolver.c: goo_gooroot_dir().
# The recipe compiles from build/oot, with a cwd that is not the repo root, in
# two passes: GOOROOT="" (the compiler finds goostd beside its own executable),
# then GOOROOT set to the repo root. A pass needs compile exit 0 and the output
# "3". goo_expect_probe cannot hold this: its runner compiles in the runfiles
# root (where the ./goostd fallback hides the tier under test), exports no
# GOOROOT and runs the compiler where no goostd sits beside it. So this is a
# script probe, scripts/outoftree_probe.sh, which holds both passes. See its
# header. The program must also exit 0 there (stricter).
goo_script_probe(
    name = "outoftree_probe",
    # The script copies the compiler: goo finds goostd beside its executable.
    plain_runtime = True,
    script = "//:scripts/outoftree_probe.sh",
    size = "small",
    args = ["$(rootpath //tests/probes/fixtures:outoftree-probe/prog.goo)"],
    data = [
        "//goostd:files",
        "//tests/probes/fixtures:outoftree-probe/prog.goo",
    ],
)

# Makefile recipe `rawstring-cr-probe` (Makefile:622 at base 445f45eb, now deleted).
# Task 5 (raw string literals): CR (0x0D) bytes must be STRIPPED from a raw
# string's content per the Go spec (`a\r\nb` -> "a\nb"), so a raw string read
# from a CRLF source file is line-ending-independent. A literal CR byte inside
# a committed .goo golden fixture is risky — git autocrlf, an editor's line-
# ending normalization, or a future `gofmt`-alike could silently rewrite CRLF
# to LF before the compiler ever sees it, quietly defeating the coverage. This
# probe sidesteps that by generating the source with `printf`, which writes
# the exact byte every run instead of depending on a text file surviving
# untouched.
# The source is a genrule that writes the CR byte at build time, as the recipe's
# printf did, so no CR byte sits in a committed file. The recipe checks:
# compile (a failing compile stops make), run (a failing run stops make), and
# `diff -u` of the stdout against "3\n97\n10\n98\n", which is byte exact.
# stdout_equals is byte exact too, and the exit code is 0 for the compile and
# the run, as in the recipe.
genrule(
    name = "rawstring_cr_probe_src",
    outs = ["rawstring_cr_probe.goo"],
    cmd = "printf 'package main\\nimport \"fmt\"\\nfunc main() {\\n\\ts := `a\\r\\nb`\\n" +
          "\\tfmt.Println(len(s))\\n\\tfmt.Println(int(s[0]))\\n\\tfmt.Println(int(s[1]))\\n" +
          "\\tfmt.Println(int(s[2]))\\n}\\n' > $@",
)

goo_expect_probe(
    name = "rawstring_cr_probe",
    src = ":rawstring_cr_probe_src",
    exit_code = 0,
    stdout_equals = "3\n97\n10\n98",
)

# Makefile recipe `reldir-import-probe` (Makefile:1853 at base 445f45eb, now deleted).
# P4.5: source-dir-relative imports. Three throwaway package trees under
# build/reldir_probe/, each proving one resolution rule from the design doc
# (docs/superpowers/specs/2026-07-10-p4-packages-a-design.md):
#   - rel: "./mathx" resolves against the MAIN FILE'S OWN DIRECTORY, with no
#     matching entry anywhere under GOOROOT (proves the source-dir tier is
#     real, not an accidental GOOROOT hit).
#   - local: a bare "onlylocal" import — absent from GOOROOT — falls back to
#     the main file's directory as the LAST tier.
#   - shadow: a bare "mypkg" import exists in BOTH goostd/mypkg (Double(n) =
#     n+n) and a same-named local directory (Double(n) = n*3, deliberately
#     different). GOOROOT must win — asserted by behavior (21 -> 42, not 63)
#     since the resolver returns no other signal distinguishing the tiers.
#     This is the deliberate roadmap deviation: source-dir is a FALLBACK,
#     never a shadow, to avoid a local dir silently hijacking a stdlib name.
# The recipe builds three package trees under one directory and compiles three
# main files there. Each case needs compile exit 0 and the output of the
# comment above ($(...) drops the final newline): rel 42, local 77, shadow 42.
# One goo_expect_probe case for each main file, with the three package
# directories beside the mains as in the recipe. The goostd directory comes from
# the cwd fallback (./goostd in the runfiles root). The target compares stdout
# exactly and needs program exit 0 (both stricter).
filegroup(
    name = "reldir_import_probe_pkgs",
    srcs = [
        "//tests/probes/fixtures:reldir-import-probe/mathx/mathx.go",
        "//tests/probes/fixtures:reldir-import-probe/mypkg/mypkg.go",
        "//tests/probes/fixtures:reldir-import-probe/onlylocal/onlylocal.go",
    ],
)

goo_expect_probe(
    name = "reldir_import_probe__rel",
    src = "//tests/probes/fixtures:reldir-import-probe/rel_main.goo",
    exit_code = 0,
    stdout_equals = "42",
    extra_data = [":reldir_import_probe_pkgs"],
)

goo_expect_probe(
    name = "reldir_import_probe__local",
    src = "//tests/probes/fixtures:reldir-import-probe/local_main.goo",
    exit_code = 0,
    stdout_equals = "77",
    extra_data = [":reldir_import_probe_pkgs"],
)

goo_expect_probe(
    name = "reldir_import_probe__shadow",
    src = "//tests/probes/fixtures:reldir-import-probe/shadow_main.goo",
    exit_code = 0,
    stdout_equals = "42",
    extra_data = [":reldir_import_probe_pkgs"],
)

test_suite(
    name = "reldir_import_probe",
    tests = [
        ":reldir_import_probe__local",
        ":reldir_import_probe__rel",
        ":reldir_import_probe__shadow",
    ],
)

# The --self-test arm of scripts/outoftree_probe.sh: a pass-through stub stays
# green, and four stubs that each break one check turn the script red.
goo_script_probe(
    name = "outoftree_selftest",
    script = "//:scripts/outoftree_probe.sh",
    args = [
        "--self-test",
        "$(rootpath //tests/probes/fixtures:outoftree-probe/prog.goo)",
    ],
    data = [
        "//goostd:files",
        "//tests/probes/fixtures:outoftree-probe/prog.goo",
    ],
    size = "small",
)

# Makefile recipes `spmd-bench-probe` and `stencil-parallel-probe` (Makefile:1034
# and Makefile:1232 at base 7568f031, now deleted). Two timing probes. Each one
# compiles a program that does CPU-bound work in 8 goroutines, and a serial
# program that does the identical work, runs both, and diffs the output. Timing
# is only REPORTED. The recipes asserted: each compile exits 0, each run exits
# 0, and the outputs are identical. scripts/parallel_timing_probe.sh keeps all
# three, keeps the report lines and the opt-in speedup gate
# (SPMD_BENCH_ASSERT_SPEEDUP, LANES_BENCH_ASSERT_SPEEDUP), and adds one
# stricter check (the output is not empty). The sources were printf text in the
# recipes, and are now tests/probes/fixtures/<gate>/.
# The 8-lane program runs 8 busy threads, so each target takes 8 CPUs from
# Bazel (cpu:8). Measured 2026-12-09, 3 plain runs and 3 runs under a
# `stress-ng --cpu 32` load, in four configs: the slowest run that passed took
# 8.6s, so `small` (60s) holds it with a margin over 2x, and cpu:8 is enough
# (exclusive is not needed). Sanitizer tags, and the cause of each:
#   spmd_bench_probe: noasan. The asan-built compiler crashes at
#     src/codegen/monomorphize.c:827 (comptime_instantiate) on `burn`, a
#     comptime function. The same crash is the _ASAN_COMPILER case in
#     examples/BUILD. ubsan and tsan pass (4.2s to 6.2s).
#   stencil_parallel_probe: notsan. `import "lanes"` links the NNG objects of
#     the runtime archive, and under tsan the host gcc link has no runtime for
#     them. The same link cause as the `link` case in examples/BUILD.
goo_script_probe(
    name = "spmd_bench_probe",
    script = "//:scripts/parallel_timing_probe.sh",
    size = "small",
    tags = ["cpu:8", "noasan"],
    args = [
        "spmd-bench-probe",
        "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo)",
        "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo)",
    ],
    data = [
        "//goostd:files",
        "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo",
        "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo",
    ],
)

goo_script_probe(
    name = "stencil_parallel_probe",
    script = "//:scripts/parallel_timing_probe.sh",
    size = "small",
    tags = ["cpu:8", "notsan"],
    args = [
        "stencil-parallel-probe",
        "$(rootpath //tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_8lane.goo)",
        "$(rootpath //tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_serial.goo)",
    ],
    data = [
        "//goostd:files",
        "//tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_8lane.goo",
        "//tests/probes/fixtures:stencil-parallel-probe/stencil_parallel_serial.goo",
    ],
)

# The --self-test arm of scripts/parallel_timing_probe.sh. It runs for both gate
# names (the name picks the opt-in variable). Stub compilers write programs
# that run for milliseconds: a control stays green, and seven stubs that each
# break one check turn the script red. The sources are read but never compiled.
goo_script_probe(
    name = "parallel_timing_selftest",
    script = "//:scripts/parallel_timing_probe.sh",
    size = "small",
    args = [
        "--self-test",
        "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo)",
        "$(rootpath //tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo)",
    ],
    data = [
        "//goostd:files",
        "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_8lane.goo",
        "//tests/probes/fixtures:spmd-bench-probe/spmd_bench_serial.goo",
    ],
)

# ---------------------------------------------------------------------------
# Task 9 group A2a: six Make gates that were not source printf probes.
# ---------------------------------------------------------------------------

# Makefile recipe `hexesc-reject-probe` (Makefile:572 at base dca90a3a, now
# deleted). Its own comment: "Stdlib table enabler B, negative gate: before the
# fix `\xG1` and `\x` fell through the forgiving default and produced garbage
# bytes with exit 0. Now the lexer returns NULL -> TOKEN_ERROR, so the program
# fails to compile (rc != 0, no binary, diagnostic emitted)." A MALFORMED hex escape (fewer than two hex digits, or a non-hex
# digit) must be REJECTED, not silently mis-decoded. The recipe, for each of the
# two sources: (1) the compile exits non-zero, (2) no binary is emitted, (3)
# `grep -qiE "error"` finds a diagnostic. goo_reject_probe holds all three, and
# adds one check: stderr has no verifier noise. The sources were printf text.
# The runner names the diagnostic with a fixed string, which is the same text
# as the recipe's regex because "error" has no regex metacharacter.
# Red control: tools/teeth/fixture-probe-bespoke/hexesc-reject-probe.patch (the
# lexer turns a string with a malformed escape into an empty string).
goo_reject_probe(
    name = "hexesc_reject_probe__nonhex",
    src = "//tests/probes/fixtures:hexesc-reject-probe/hexesc_reject_nonhex.goo",
    stderr_contains = "error",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "hexesc_reject_probe__short",
    src = "//tests/probes/fixtures:hexesc-reject-probe/hexesc_reject_short.goo",
    stderr_contains = "error",
    stderr_ignorecase = True,
)
test_suite(
    name = "hexesc_reject_probe",
    tests = [
        ":hexesc_reject_probe__nonhex",
        ":hexesc_reject_probe__short",
    ],
)

# Makefile recipe `charlit-reject-probe` (Makefile:594 at base dca90a3a, now
# deleted). Its own comment: "F3 negative gate: the lexer emits TOKEN_ERROR for
# ''/'\z'/unterminated 'a), which the Bison bridge maps to an unknown token and
# skips, so before the fix the literal vanished and the program compiled to a
# running binary with exit 0 and no diagnostic." A MALFORMED char literal ('',
# '\z', an unterminated 'a) must be
# rejected cleanly, not dropped. The recipe, for each of the three sources:
# (1) the compile exits non-zero, (2) no binary is emitted, (3)
# `grep -qiE "error:"` finds a positioned lexer diagnostic. goo_reject_probe
# holds all three and adds the verifier-noise check.
# Red control: tools/teeth/fixture-probe-bespoke/charlit-reject-probe.patch (the
# lexer turns a malformed char literal into the integer 0).
goo_reject_probe(
    name = "charlit_reject_probe__empty",
    src = "//tests/probes/fixtures:charlit-reject-probe/charlit_reject_empty.goo",
    stderr_contains = "error:",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "charlit_reject_probe__badescape",
    src = "//tests/probes/fixtures:charlit-reject-probe/charlit_reject_badescape.goo",
    stderr_contains = "error:",
    stderr_ignorecase = True,
)
goo_reject_probe(
    name = "charlit_reject_probe__unterminated",
    src = "//tests/probes/fixtures:charlit-reject-probe/charlit_reject_unterminated.goo",
    stderr_contains = "error:",
    stderr_ignorecase = True,
)
test_suite(
    name = "charlit_reject_probe",
    tests = [
        ":charlit_reject_probe__empty",
        ":charlit_reject_probe__badescape",
        ":charlit_reject_probe__unterminated",
    ],
)

# Makefile recipe `comptime-value-reject-matrix` (Makefile:698 at base dca90a3a,
# now deleted). 19 comptime-param safety walls in one gate. The recipe, for each
# case: (1) the compile exits non-zero, (2) stdout and stderr have no
# `Module verification failed|LLVM ERROR` (grep -qiE), (3) they match the case
# regex (grep -qE: case sensitive, and a REGEX, so the `.` of "out of bounds
# .0:2." is a wildcard). goo_reject_probe holds (1) to (3), but it cannot give
# the compiler a GOOROOT, and two cases import `cpkg` from the recipe's
# throwaway GOOROOT. A local `cpkg` beside the source is no substitute: the
# repo's own goostd/cpkg shadows it (measured 2026-12-09: package-runtime-arg
# passed on the wrong package, and package-generic-comptime failed with
# "Package 'cpkg' has no member 'GenFill'"). So the matrix is a script probe,
# scripts/comptime_value_reject_matrix.sh, whose header is the assertion table.
# The 19 sources (printf text in the recipe) and the throwaway GOOROOT are
# tests/probes/fixtures/comptime-value-reject-matrix/.
# Red control: tools/teeth/fixture-probe-generated-matrix/
# comptime-value-reject-matrix.patch (the channel-send wall is down).
goo_script_probe(
    name = "comptime_value_reject_matrix",
    script = "//:scripts/comptime_value_reject_matrix.sh",
    size = "small",
    # noasan: the asan-built compiler segfaults at src/codegen/monomorphize.c:827
    # (comptime_instantiate) on the cases whose wall is checked after the
    # instance is made (measured 2026-12-09: 5 of 19 cases, for example
    # negative-length). The same crash is the _ASAN_COMPILER case in
    # examples/BUILD. ubsan and tsan pass.
    tags = ["noasan"],
    data = ["//tests/probes/fixtures:comptime-value-reject-matrix-files"],
)

# The --self-test arm of scripts/comptime_value_reject_matrix.sh: a stub
# compiler prints the sample message of each case. The control is green, and 12
# mutations each break one check, turn the script red, and name the case.
goo_script_probe(
    name = "comptime_value_reject_matrix_selftest",
    script = "//:scripts/comptime_value_reject_matrix.sh",
    size = "small",
    args = ["--self-test"],
    data = ["//tests/probes/fixtures:comptime-value-reject-matrix-files"],
)

# Makefile recipes `comptime-generic-compose-ir-pin` (Makefile:784),
# `lanes-monomorphize-ir-pin` (Makefile:856) and `lanes-kernel-ir-pin`
# (Makefile:946) at base dca90a3a, now deleted. Three IR pins: each emits the
# LLVM IR of one example with --emit-llvm and greps it for symbols, call edges
# and array types. A pin is a count of `define` lines, a total count and a
# `call` line, and goo_probe cannot state any of them, so one script holds the
# three: scripts/ir_pin_probe.sh. The header of the script is the assertion
# table (C1 to C7, M1 to M5, K1 to K7), and every recipe check keeps its regex,
# its count and its threshold. The comments of the three recipes moved into the
# script and the examples. The recipes had no program source to move: they
# compile examples/*.goo, which the script reads from the runfiles.
# Red controls, one for each pin: tools/teeth/ir-pin-probe/<gate>.patch (a
# combined instance is stamped twice, a Partition call looks up the wrong
# instance, every bounds check also calls goo_bounds_check).
goo_script_probe(
    name = "comptime_generic_compose_ir_pin",
    script = "//:scripts/ir_pin_probe.sh",
    size = "small",
    args = ["comptime-generic-compose-ir-pin"],
    data = ["//goostd:files"],
)

goo_script_probe(
    name = "lanes_monomorphize_ir_pin",
    script = "//:scripts/ir_pin_probe.sh",
    size = "small",
    args = ["lanes-monomorphize-ir-pin"],
    data = ["//goostd:files"],
)

goo_script_probe(
    name = "lanes_kernel_ir_pin",
    script = "//:scripts/ir_pin_probe.sh",
    size = "small",
    args = ["lanes-kernel-ir-pin"],
    data = ["//goostd:files"],
)

# The --self-test arm of scripts/ir_pin_probe.sh, for all three gates. A stub
# compiler copies a canned IR file. The control IR stays green, and each of 25
# mutations breaks one check, must turn the script red, and must name that
# check in its message. The stub refuses a wrong source or flag (-O2 for the
# kernel gate only), so the control also proves the command line.
goo_script_probe(
    name = "ir_pin_selftest",
    script = "//:scripts/ir_pin_probe.sh",
    size = "small",
    args = ["--self-test"],
    data = ["//goostd:files"],
)

# ---------------------------------------------------------------------------
# Task 9 group A2b: five Make gates, four families (abort expected, cwd
# independence, stdin piped, doc/runbook).
# ---------------------------------------------------------------------------

# Makefile recipe `deadlock-probe` (Makefile:582 at base 4df3f213, now deleted).
# M9: a fully-deadlocked program (main receives on an empty channel, no sender)
# aborts with Go's message and exit 2, and does not hang. The recipe asserts, in
# this order: the run does not hang (`timeout 10`, exit 124 is a FAIL), the exit
# code is 2, and stderr holds "all goroutines are asleep - deadlock!" (grep -q:
# a regex, case sensitive, written here as stderr_regex and not as a literal).
# The runner holds all three: it runs the program under `timeout -k 5 10` and
# fails on exit 124 (and on a 137 after the limit) before it reads the exit
# code. The verdict is the same as the recipe's; the text says "timeout after
# 10s" and not "hang". The compile must exit 0 in both. The red control is
# tools/teeth/fixture-probe-abort-expected/deadlock-probe.patch: it changes the
# abort exit code, so it proves the EXIT branch, not the hang branch.
goo_expect_probe(
    name = "deadlock_probe",
    src = "//examples:deadlock_probe.goo",
    exit_code = 2,
    stderr_regex = "all goroutines are asleep - deadlock!",
    timeout_s = 10,
)

# Makefile recipes `deadlock-goroutine-probe` (Makefile:591), `cwd-link-probe`
# (Makefile:825) and `readline-probe` (Makefile:1002), and
# `stencil-race-runbook-probe` (Makefile:646), at base 4df3f213, now deleted.
# The runner (tools/run_probe.sh) cannot state them: it has no way to feed
# stdin or to run from another directory, and its stdout checks do not hold
# "stdout is empty" (--expected compares through $(...), which drops trailing
# newlines, and --stdout-equals demands one newline). So one script holds the
# four, with the gate name as its first argument. The head of
# scripts/env_probes.sh lists each recipe assertion and the function that holds
# it, and each stricter check. The fixtures are read from examples/ by name.
goo_script_probe(
    name = "deadlock_goroutine_probe",
    script = "//:scripts/env_probes.sh",
    size = "small",
    args = ["deadlock-goroutine-probe"],
)

goo_script_probe(
    name = "cwd_link_probe",
    # The compiler finds the archive from its own place, with no GOO_RUNTIME.
    plain_runtime = True,
    script = "//:scripts/env_probes.sh",
    size = "small",
    args = ["cwd-link-probe"],
)

goo_script_probe(
    name = "readline_probe",
    script = "//:scripts/env_probes.sh",
    size = "small",
    args = ["readline-probe"],
    data = ["//goostd:files"],
)

# The runbook gate needs no compiler. Its comment in the Makefile: helgrind is
# structurally blind to goroutine races under the M:N scheduler, so there is no
# automated race gate. The documented manual runbook replaces it, and this probe
# only asserts that the runbook exists and still holds its four load-bearing
# section headings, so the doc cannot rot out from under the gate that cites it.
goo_script_probe(
    name = "stencil_race_runbook_probe",
    script = "//:scripts/env_probes.sh",
    size = "small",
    needs_compiler = False,
    args = [
        "stencil-race-runbook-probe",
        "$(rootpath //:docs/lanes-race-runbook.md)",
    ],
    data = ["//:docs/lanes-race-runbook.md"],
)

# The --self-test arm of scripts/env_probes.sh, for all four gates. A stub
# compiler (or a copy of the doc) that is right stays green, and each of 25
# mutations breaks one check, must turn the script red, and must name that
# check in its message.
goo_script_probe(
    name = "env_probes_selftest",
    script = "//:scripts/env_probes.sh",
    size = "small",
    args = ["--self-test"],
    data = ["//:docs/lanes-race-runbook.md"],
)

# The gates of the hybrid quantum replay plan (spec section 7), one target for
# each mode of scripts/sim_quantum_probe.sh. Each builds its programs ONCE with
# `goo build --sim` and runs the binary for every seed. The simulator archive
# comes from GOO_RUNTIME_SIM, the quantum package from //goostd:files.
_SIM_QUANTUM_DATA = [
    "//demos/hybrid_replay:demo",
    "//goostd:files",
    "//src/runtime:goo_runtime_sim_archive",
    "//tests/sim_quantum:fixtures",
]

_SIM_QUANTUM_ENV = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"}

# 256 runs of a simulated program. Under ASan in CI they took 22 to 58 s in 42 runs
# and more than 60 s in 2 (2026-12-28), so the limit of a small test is too short.
goo_script_probe(
    name = "sim_quantum_replay_probe",
    size = "medium",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["replay"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

goo_script_probe(
    name = "sim_quantum_seed_probe",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["seed"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

# The seed reaches the scheduler's choice of the next runnable thread (ruling
# R20). Its control keeps every draw of the stream but ignores it in the three
# scheduler choices (runnable_pick, sim_wake_one, seeded preemption), so the
# arrival order collapses to one value. The pick alone leaves 59 of 64 orders.
goo_script_probe(
    name = "sim_quantum_schedule_probe",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["schedule"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

goo_script_probe(
    name = "sim_quantum_machine_probe",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["machine"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

goo_script_probe(
    name = "sim_quantum_kernel_probe",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["kernel"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

goo_script_probe(
    name = "sim_quantum_panic_probe",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["panic"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

goo_script_probe(
    name = "sim_quantum_hash_probe",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["hash"],
    data = _SIM_QUANTUM_DATA,
    env = _SIM_QUANTUM_ENV,
)

# The canned checks of every mode. No compiler, no runtime archive, no clock:
# the live half of the hash check is sim_quantum_hash_probe.
goo_script_probe(
    name = "sim_quantum_selftest",
    size = "small",
    script = "//:scripts/sim_quantum_probe.sh",
    args = ["--self-test"],
)

# The final fix wave of the hybrid quantum replay branch
# (scripts/sim_regression_probe.sh). Each mode has its own target, and the
# self-test holds the canned checks of every mode.

# The scratch temporaries of a loop (the send temporary, the array index base,
# and so on) are allocas in the entry block of their function.
goo_script_probe(
    name = "alloca_in_entry_probe",
    size = "small",
    script = "//:scripts/sim_regression_probe.sh",
    args = ["alloca"],
    data = ["//tests/sim_cli:fixtures"],
)

# The quantum package's own tests, under `goo test` and `goo test --sim`.
goo_script_probe(
    name = "goostd_quantum_test_probe",
    size = "small",
    script = "//:scripts/sim_regression_probe.sh",
    args = ["qtests"],
    data = [
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# A simulator stack overflow faults on the guard page under the stack.
goo_script_probe(
    name = "sim_stack_guard_probe",
    size = "small",
    script = "//:scripts/sim_regression_probe.sh",
    args = ["guard"],
    data = [
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# Under --sim a real deadlock reads `deadlock`, a select that waits for ever
# included, and a live program or a panic never does (#549).
goo_script_probe(
    name = "sim_deadlock_run",
    # 24 programs on 40 seeds each. The asan job of CI needs 28 to 52 s for them,
    # and one run reached the 60 s of "small" (2026-12-25).
    size = "medium",
    script = "//:scripts/sim_deadlock_probe.sh",
    data = [
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_deadlock_selftest",
    size = "small",
    script = "//:scripts/sim_deadlock_probe.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

test_suite(
    name = "sim_deadlock_probe",
    tests = [
        ":sim_deadlock_run",
        ":sim_deadlock_selftest",
    ],
)

# --sim refuses a call of a C function, except with --sim-allow-extern. The control of
# the gate accepts each call.
goo_script_probe(
    name = "sim_extern_run",
    size = "small",
    script = "//:scripts/sim_extern_probe.sh",
    data = [
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_extern_selftest",
    size = "small",
    script = "//:scripts/sim_extern_probe.sh",
    args = ["--self-test"],
    data = ["//tests/sim_cli:fixtures"],
    needs_compiler = False,
)

test_suite(
    name = "sim_extern_probe",
    tests = [
        ":sim_extern_run",
        ":sim_extern_selftest",
    ],
)

# The short demo of --sim. Its script checks each claim of demos/replay/README.md:
# a rare deadlock, its replay with an identical trace, and the repaired code.
goo_script_probe(
    name = "sim_replay_demo_probe",
    size = "small",
    script = "//demos/replay:run_demo.sh",
    data = [
        "//demos/replay:packages",
        "//src/runtime:goo_runtime_sim_archive",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# The grid demo. The first script checks each claim of demos/grid/README.md about
# the simulator: a lost tile that needs a late message, its replay with an
# identical trace, and the repair of one line.
goo_script_probe(
    name = "sim_grid_demo_probe",
    # medium: three runs of 500 seeds, about 20 s with three CPUs.
    size = "medium",
    script = "//demos/grid:run_demo.sh",
    # notsan: the normal test links the NNG objects, as sim_far_contract.
    # noasan: 100 s with 32 CPUs, and the nightly job runs each sim_ target 20
    # times. sim_far_world and sim_fault_probe run the same simulator under asan.
    tags = ["cpu:3", "noasan", "notsan"],
    data = [
        "//demos/grid:packages",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# The second script runs the grid as processes over TCP on the loopback of the
# sandbox. It kills a worker, pauses one, and compares the pictures.
goo_script_probe(
    name = "grid_live_probe",
    size = "medium",
    script = "//demos/grid:run_live.sh",
    args = ["--check"],
    tags = ["cpu:8"],
    data = [
        "//demos/grid:packages",
        "//goostd:files",
    ],
)

# The fluid demo: the flow and each frame have the bits that Go gives, and a frame allocates
# nothing.
goo_script_probe(
    name = "fluid_demo_probe",
    script = "//demos/fluid:check.sh",
    # nosan: a sanitizer lane has no valgrind, and the demo uses very little of the runtime.
    tags = ["nosan", "requires-valgrind"],
    data = [
        "//demos/fluid:expected.txt",
        "//demos/fluid:fluid.go",
        "//goostd:files",
    ],
)

# Package far under --sim. The contract compares the model of the network with
# NNG, so it also builds a program for the real transport.
goo_script_probe(
    name = "sim_far_contract",
    size = "small",
    script = "//:scripts/sim_far_probe.sh",
    args = ["contract"],
    # notsan: the reference program links the NNG objects, as stencil_parallel_probe.
    tags = ["notsan"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# lanes.RunFar with worlds of 1, 2 and 4 ranks. The control of the gate removes
# the wait for the peer from its teardown (issue #621).
goo_script_probe(
    name = "sim_far_world",
    # medium: 21 s here, but 48 s under asan, and CI needs 1.6 times longer.
    size = "medium",
    script = "//:scripts/sim_far_probe.sh",
    args = ["world"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# The report of a failed seed names the lost messages.
goo_script_probe(
    name = "sim_far_report",
    size = "small",
    script = "//:scripts/sim_far_probe.sh",
    args = ["report"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_far_selftest",
    size = "small",
    script = "//:scripts/sim_far_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
    ],
    needs_compiler = False,
)

test_suite(
    name = "sim_far_probe",
    tests = [
        ":sim_far_contract",
        ":sim_far_report",
        ":sim_far_selftest",
        ":sim_far_world",
    ],
)

# The files of a program under --sim. The contract compares the simulated disk with the
# real one, so it also builds a program for the real disk. The control of the gate lets a
# new part of a file keep old bytes.
goo_script_probe(
    name = "sim_disk_contract",
    size = "small",
    script = "//:scripts/sim_disk_probe.sh",
    # notsan: the reference program links the NNG objects, as sim_far_contract.
    tags = ["notsan"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_disk_selftest",
    size = "small",
    script = "//:scripts/sim_disk_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
    ],
    needs_compiler = False,
)

# The comparisons that both probes of the simulated computer use.
goo_script_probe(
    name = "sim_probe_lib_selftest",
    size = "small",
    script = "//:scripts/sim_probe_lib.sh",
    args = ["--self-test"],
    data = ["//:scripts/strip_asan_notice.sh"],
    needs_compiler = False,
)

test_suite(
    name = "sim_disk_probe",
    tests = [
        ":sim_disk_contract",
        ":sim_disk_selftest",
        ":sim_probe_lib_selftest",
    ],
)

# A test that a power cut or a kill stops, and that starts again on its disk. The control of
# the gate lets a power cut keep all data.
goo_script_probe(
    name = "sim_stop_store",
    # medium: more than 60 s under asan in CI, where #811 was red.
    size = "medium",
    script = "//:scripts/sim_stop_probe.sh",
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_stop_selftest",
    size = "small",
    script = "//:scripts/sim_stop_probe.sh",
    args = ["--self-test"],
    data = [
        "//:scripts/sim_probe_lib.sh",
        "//:scripts/strip_asan_notice.sh",
    ],
    needs_compiler = False,
)

test_suite(
    name = "sim_stop_probe",
    tests = [
        ":sim_stop_selftest",
        ":sim_stop_store",
    ],
)

# The network faults of --fault. The control of the gate turns every fault off.
goo_script_probe(
    name = "sim_fault_effects",
    # medium: 32 s under asan here, and CI needs 1.6 times longer.
    size = "medium",
    script = "//:scripts/sim_fault_probe.sh",
    args = ["effects"],
    data = [
        "//:scripts/strip_asan_notice.sh",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

# Under ASan in CI it took 17 to 52 s in 44 runs (2026-12-28), and a small test may
# take 60 s.
goo_script_probe(
    name = "sim_fault_recover",
    size = "medium",
    script = "//:scripts/sim_fault_probe.sh",
    args = ["recover"],
    data = [
        "//:scripts/strip_asan_notice.sh",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_fault_report",
    size = "small",
    script = "//:scripts/sim_fault_probe.sh",
    args = ["report"],
    data = [
        "//:scripts/strip_asan_notice.sh",
        "//goostd:files",
        "//src/runtime:goo_runtime_sim_archive",
        "//tests/sim_cli:fixtures",
    ],
    env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
)

goo_script_probe(
    name = "sim_fault_selftest",
    size = "small",
    script = "//:scripts/sim_fault_probe.sh",
    args = ["--self-test"],
    needs_compiler = False,
)

test_suite(
    name = "sim_fault_probe",
    tests = [
        ":sim_fault_effects",
        ":sim_fault_recover",
        ":sim_fault_report",
        ":sim_fault_selftest",
    ],
)

goo_script_probe(
    name = "sim_regression_selftest",
    size = "small",
    script = "//:scripts/sim_regression_probe.sh",
    args = ["--self-test"],
    data = ["//tests/sim_cli:fixtures"],
    needs_compiler = False,
)
