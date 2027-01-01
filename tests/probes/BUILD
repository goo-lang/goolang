load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_valgrind.bzl", "goo_valgrind_probe")
load(":generated.bzl", "generated_probes")
load(":goo0.bzl", "goo0_gates")
load(":simulator.bzl", "simulator_gates")
load(":scheduler.bzl", "scheduler_gates")
load(":memory.bzl", "memory_gates")
load(":source_scans.bzl", "source_scans_gates")
load(":corpus.bzl", "corpus_gates")
load(":repository.bzl", "repository_gates")
load(":c_headers.bzl", "c_headers_gates")
load(":library.bzl", "library_gates")
load(":emitted_output.bzl", "emitted_output_gates")
load(":command_line.bzl", "command_line_gates")
load(":c_interop.bzl", "c_interop_gates")
load(":syntax.bzl", "syntax_gates")
load(":comptime.bzl", "comptime_gates")
load(":run_errors.bzl", "run_errors_gates")
load(":constant_checks.bzl", "constant_checks_gates")
load(":method_checks.bzl", "method_checks_gates")
load(":type_checks.bzl", "type_checks_gates")
load(":call_checks.bzl", "call_checks_gates")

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
        "//:makefiles",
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
        "//:makefiles",
        "//tools:gen_probe_targets.py",
    ],
)

# The fixture-shaped probes that the generator can read, emitted by
# tools/gen_probe_targets.py. It omits the others with a printed reason (see
# its header), and those are written by hand in the .bzl file of their subject. A count here goes stale.
generated_probes()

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

# One function for each subject. The targets stay in this package.
goo0_gates()
simulator_gates()
scheduler_gates()
memory_gates()
source_scans_gates()
corpus_gates()
repository_gates()
c_headers_gates()
library_gates()
emitted_output_gates()
command_line_gates()
c_interop_gates()
syntax_gates()
comptime_gates()
run_errors_gates()
constant_checks_gates()
method_checks_gates()
type_checks_gates()
call_checks_gates()
