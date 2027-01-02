exports_files(["MODULE.bazel"])

# Private on purpose: a target that reads the Makefile takes //:makefiles.
exports_files(
    ["Makefile"],
    visibility = ["//visibility:private"],
)

# The committed table that diagnostics-drift-probe diffs against its extractor.
exports_files(["catalogue/diagnostics.tsv"])

# The script-backed probe gates (task 14). scripts/ is deliberately NOT its own
# package: //tools:grammar_tripwire_test already reaches scripts/ through the
# filegroup below, and a scripts/BUILD would put those files in a subpackage
# the parent can no longer name.
exports_files(glob(["scripts/*.sh"]))

# The python helpers that the self-test gates call. A self-test target names the
# ones it reads in `data`, so a missing one fails under --config=hermetic.
exports_files(glob(["scripts/*.py"]))

# Goo-0 (ADR 0008): the walking skeleton and the subset's reject fixtures,
# which goo0-probe reads. tests/goo0 has no BUILD of its own.
filegroup(
    name = "goo0_sources",
    srcs = glob(["tests/goo0/*.goo", "tests/goo0/reject/*.goo"]),
    visibility = ["//tests/probes:__pkg__"],
)

# The Goo-0 stage-1 compiler and what its lexer, parser and checker are
# measured on: the corpus lists, Go's goldens (go/scanner's, go/parser's and
# go/types', kept fresh by the Make gate goo0-goldens-fresh), the edge-case
# and reject fixtures.
filegroup(
    name = "goo0_stage1_files",
    srcs = glob([
        "stage1/*.goo",
        "tests/goo0/token_corpus.txt",
        "tests/goo0/tokens/*.tokens",
        "tests/goo0/lex/*.goo",
        "tests/goo0/lex_reject/*.goo",
        "tests/goo0/ast_corpus.txt",
        "tests/goo0/ast/*.ast",
        "tests/goo0/parse/*.goo",
        "tests/goo0/parse_reject/*.goo",
        "tests/goo0/types_corpus.txt",
        "tests/goo0/types/*.types",
        "tests/goo0/check/*.goo",
        "tests/goo0/type_reject/*.goo",
        "tests/goo0/run/*",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)

# The superset ratchet: the lists that superset-probe compares with the
# result of a run. tests/superset has no BUILD of its own.
exports_files(glob(["tests/superset/*.txt"]))

# The doc that spec-conformance checks against its manifest.
exports_files(["docs/GO_SPEC_CONFORMANCE.md"])

# The runbook that stencil-race-runbook-probe checks for its section headings.
exports_files(["docs/lanes-race-runbook.md"])

# The documents that scripts/package_toolchain.sh puts into a release package.
filegroup(
    name = "release_docs",
    srcs = [
        "LICENSE",
        "//third_party/licenses:texts",
        "//tools/release:README.md",
    ],
    visibility = ["//tests/probes:__pkg__"],
)

# Task 14 needs whole-directory reads as sh_test data.
#
# THERE IS NO //:c_sources, and there cannot be one from here. A glob does not
# cross a package boundary, so src/**/*.c mostly belongs to //src/runtime,
# //src/types and the other nine src/* packages, each of which carries its own
# probe_sources filegroup (task 14e). NOT EVERY src/* DIRECTORY HAS A BUILD,
# though: src/ide does not, so its one file is an ORPHAN no src/* filegroup
# reaches. See src_orphan_sources below.
#
# scripts/ and .github/workflows/ have no BUILD of their own, so these two
# globs do resolve.
filegroup(
    name = "probe_scripts",
    srcs = glob(["scripts/*.sh"]) + glob(["scripts/*.txt"], allow_empty = True),
    visibility = ["//visibility:public"],
)

# The files of the cppcheck lane that docs/ holds (docs/ has no BUILD of its
# own). //tools/analysis:cppcheck stages them at these paths, so the Bazel
# action runs docs/misra/tools/scan.sh as the Make lane did (the recipe is deleted; scripts/analyzer_lanes_probe.sh keeps the function).
filegroup(
    name = "cppcheck_lane_docs",
    srcs = [
        "docs/misra/misra-suppressions.txt",
        "docs/misra/tools/aggregate.py",
        "docs/misra/tools/misra.json",
        "docs/misra/tools/misra_sorted.py",
        "docs/misra/tools/scan.sh",
    ],
    visibility = ["//tools/analysis:__pkg__", "//tests/probes:__pkg__"],
)

# What findings_probe reads besides the lane SARIF and the sources: the
# baselines, the suppression list and the deviation records it checks, and
# the vendored SARIF schema with its sha256.
filegroup(
    name = "findings_probe_files",
    srcs = glob([
        "docs/misra/deviations/*.md",
        "docs/misra/tools/sarif-schema-2.1.0.json",
        "docs/misra/tools/sarif-schema-2.1.0.json.sha256",
        "scripts/findings-baseline.*.tsv",
    ]) + [
        "docs/misra/findings-suppressions.tsv",
        "scripts/pthread-return-baseline.txt",
    ],
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "workflow_files",
    srcs = glob([".github/workflows/*.yml", ".github/workflows/*.yaml"], allow_empty = True),
    visibility = ["//visibility:public"],
)

# A glob never crosses a package boundary, so from the root this collects
# exactly the files that no src/* package owns -- today src/ide/lsp_enhanced.c,
# part of a framework quarantined to attic/src (CLAUDE.md) that kept its lone
# source file behind with no BUILD of its own. Stays correct if another
# orphan directory appears: a source file dropped under a NEW, BUILD-less
# src/* directory lands here too, rather than silently going unscanned.
filegroup(
    name = "src_orphan_sources",
    srcs = glob(["src/**/*.c", "src/**/*.h"], allow_empty = True),
    visibility = ["//tests/probes:__pkg__"],
)

# The grammar conflict tripwire, for //tools:grammar_tripwire_test.
filegroup(
    name = "grammar_tripwire_script",
    srcs = ["scripts/grammar-tripwire.sh"],
    visibility = ["//visibility:public"],
)

# The Bazel half of `make verify-core` (spec 6.3). Its tests are the targets of
# the gates whose row in tools/families.tsv has a bazel_target AND a red_control
# (ruling R2). `make verify-core` runs this suite, then VERIFY_MAKE_DEPS, so a
# gate is in exactly one half. tools/verify_core_split_probe.sh checks that the
# two lists agree.
#
# THE SUITE IS NEVER EMPTY. A test_suite with no `tests` holds every non-manual
# test of its package, and this package has none, so `bazel test //:verify_core`
# of an empty suite exits 4 ("no test targets"). Add a target here in the same
# commit that gives its row a bazel_target.
test_suite(
    name = "verify_core",
    # manual: keeps the suite out of `//...`. A test_suite that a wildcard
    # matches expands to its tests WITHOUT --build_tag_filters, so the
    # layering and sanitizer jobs (-analysis) built the analyser lanes through
    # it and stopped on "tool identity". Each member test is in `//...` on its
    # own, with its own tags, and `make verify-core` names this suite
    # directly. The tag does not filter the members: tests(//:verify_core)
    # is 21 with and without it.
    tags = ["manual"],
    tests = [
        "//examples:golden__chan_loop_stack",
        "//examples:test_golden",
        "//examples:test_golden_o2",
        "//examples:test_golden_poison",
        "//tests/concurrency:chan_mt_stress",
        "//tests/concurrency:deadlock_poll_probe",
        "//tests/concurrency:default_thread_count_test",
        "//tests/concurrency:false_deadlock_probe",
        "//tests/concurrency:fanin_stress",
        "//tests/concurrency:mt_scheduler_stress",
        "//tests/concurrency:parallel_select_soak_probe",
        "//tests/concurrency:parallel_soak_probe",
        "//tests/golden/reject:test_golden_reject",
        "//tests/package:resolver_probe",
        "//tests/probes:alloc_doors_probe",
        "//tests/probes:alloca_in_entry_probe",
        "//tests/probes:alloc_doors_selftest",
        "//tests/probes:analyzer_lanes_selftest",
        "//tests/probes:append_probe",
        "//tests/probes:arc_concat_operand_probe",
        "//tests/probes:arc_daemon_blocks_probe",
        "//tests/probes:arc_daemon_blocks_selftest",
        "//tests/probes:arc_loop_carried_probe",
        "//tests/probes:arc_loop_carried_selftest",
        "//tests/probes:arc_map_key_local_probe",
        "//tests/probes:arc_multi_assign_probe",
        "//tests/probes:arc_reassign_probe",
        "//tests/probes:arc_release_probe",
        "//tests/probes:arc_release_selftest",
        "//tests/probes:arc_uaf_probe",
        "//tests/probes:arc_uaf_selftest",
        "//tests/probes:archive_determinism_probe",
        "//tests/probes:arena_free_probe",
        "//tests/probes:arena_rss_probe",
        "//tests/probes:arena_valgrind_probe",
        "//tests/probes:container_list_heap_probe",
        "//tests/probes:package_release_probe",
        "//tests/probes:io_heap_probe",
        "//tests/probes:fluid_demo_probe",
        "//tests/probes:os_file_heap_probe",
        "//tests/probes:defer_panic_valgrind_probe",
        "//tests/probes:defer_panic_valgrind_selftest",
        "//tests/probes:arena_valgrind_selftest",
        "//tests/probes:array_bounds_probe",
        "//tests/probes:asi_gocompat_probe",
        "//tests/probes:asi_hardening_probe",
        "//tests/probes:assert_corpus_selftest",
        "//tests/probes:assertion_density_probe",
        "//tests/probes:ast_free_leak_probe",
        "//tests/probes:ast_free_leak_selftest",
        "//tests/probes:baremod_reject_probe",
        "//tests/probes:baseline_probe",
        "//tests/probes:bits_div_abort_probe",
        "//tests/probes:blank_lines_probe",
        "//tests/probes:blank_read_reject_probe",
        "//tests/probes:block_scope_probe",
        "//tests/probes:break_nested_probe",
        "//tests/probes:break_probe",
        "//tests/probes:bytesconv_reject_probe",
        "//tests/probes:call_argtype_probe",
        "//tests/probes:call_arity_probe",
        "//tests/probes:cap_probe",
        "//tests/probes:cascade_binop_reject_probe",
        "//tests/probes:cascade_reject_probe",
        "//tests/probes:census_current_probe",
        "//tests/probes:chan_elem_probe",
        "//tests/probes:chan_padded_probe",
        "//tests/probes:chan_probe",
        "//tests/probes:chan_uint_probe",
        "//tests/probes:charlit_probe",
        "//tests/probes:charlit_reject_probe",
        "//tests/probes:commaok_probe",
        "//tests/probes:comment_lines_probe",
        "//tests/probes:compile_commands_current_probe",
        "//tests/probes:composite_literal_reject_probe",
        "//tests/probes:comptime_block_probe",
        "//tests/probes:comptime_generic_compose_ir_pin",
        "//tests/probes:comptime_probe",
        "//tests/probes:comptime_value_reject_matrix",
        "//tests/probes:comptime_value_reject_matrix_selftest",
        "//tests/probes:comptime_value_reject_probe",
        "//tests/probes:const_array_bounds_probe",
        "//tests/probes:const_index_reject_probe",
        "//tests/probes:constconv_reject_probe",
        "//tests/probes:constelem_reject_probe",
        "//tests/probes:constexact_reject_probe",
        "//tests/probes:constf32_reject_probe",
        "//tests/probes:constf64_reject_probe",
        "//tests/probes:constint8_reject_probe",
        "//tests/probes:constmod_reject_probe",
        "//tests/probes:constnul_reject_probe",
        "//tests/probes:conststr_nul_probe",
        "//tests/probes:conststr_probe",
        "//tests/probes:consttrunc_reject_probe",
        "//tests/probes:constuint8_reject_probe",
        "//tests/probes:continue_probe",
        "//tests/probes:conv_probe",
        "//tests/probes:conv_reject_probe",
        "//tests/probes:copy_reject_probe",
        "//tests/probes:cwd_link_probe",
        "//tests/probes:dead_package_code_probe",
        "//tests/probes:deadlock_goroutine_probe",
        "//tests/probes:deadlock_poll_selftest",
        "//tests/probes:deadlock_probe",
        "//tests/probes:diag_format_probe",
        "//tests/probes:diag_format_selftest",
        "//tests/probes:diagnostics_drift_probe",
        "//tests/probes:diagnostics_drift_selftest",
        "//tests/probes:doc_claims_probe",
        "//tests/probes:embed_ambiguous_reject_probe",
        "//tests/probes:embed_badtype_reject_probe",
        "//tests/probes:embed_dup_reject_probe",
        "//tests/probes:extern_c_float_probe",
        "//tests/probes:extern_c_reject_probe",
        "//tests/probes:embed_enum_reject_probe",
        "//tests/probes:embed_iface_probe",
        "//tests/probes:embed_literal_reject_probe",
        "//tests/probes:emit_llvm_probe",
        "//tests/probes:emit_llvm_selftest",
        "//tests/probes:enum_probe",
        "//tests/probes:env_probes_selftest",
        "//tests/probes:error_arity_probe",
        "//tests/probes:erru_abi_probe",
        "//tests/probes:erru_catch_probe",
        "//tests/probes:erru_catch_type_reject_probe",
        "//tests/probes:erru_error_probe",
        "//tests/probes:escape_probe",
        "//tests/probes:escape_range_probe",
        "//tests/probes:examples_parse_probe",
        "//tests/probes:examples_parse_selftest",
        "//tests/probes:exit_code_probe",
        "//tests/probes:false_deadlock_selftest",
        "//tests/probes:far_world_probe",
        "//tests/probes:file_io_probe",
        "//tests/probes:findings_probe",
        "//tests/probes:findings_probe_selftest",
        "//tests/probes:fixed_tmp_lint",
        "//tests/probes:fixed_tmp_lint_selftest",
        "//tests/probes:fixture_determinism_probe",
        "//tests/probes:floatint_reject_probe",
        "//tests/probes:floatmod_reject_probe",
        "//tests/probes:forward_ref_probe",
        "//tests/probes:fpga_equiv_probe",
        "//tests/probes:fpga_equiv_selftest",
        "//tests/probes:freestanding_probe",
        "//tests/probes:frontend_diff_selftest",
        "//tests/probes:funcnil_abort_probe",
        "//tests/probes:funcval_nilcmp_probe",
        "//tests/probes:generics_bound_reject_probe",
        "//tests/probes:generics_reject_probe",
        "//tests/probes:globalcall_init_probe",
        "//tests/probes:go_probe",
        "//tests/probes:golden_selftest",
        "//tests/probes:goo0_probe",
        "//tests/probes:goo0_selftest",
        "//tests/probes:goo0_lexer_probe",
        "//tests/probes:goo0_lexer_selftest",
        "//tests/probes:goo0_parser_probe",
        "//tests/probes:goo0_checker_probe",
        "//tests/probes:goo0_emitter_probe",
        "//tests/probes:goo0_emitter_selftest",
        "//tests/probes:goo0_rss_probe",
        "//tests/probes:goo0_rss_selftest",
        "//tests/probes:goo_assert_probe",
        "//tests/probes:goo_check_probe",
        "//tests/probes:goo_test_probe",
        "//tests/probes:goo_testcase_probe",
        "//tests/probes:goostd_quantum_test_probe",
        "//tests/probes:gpu_kernel_reject_probe",
        "//tests/probes:gpu_kernel_reject_selftest",
        "//tests/probes:grid_live_probe",
        "//tests/probes:guard_probe",
        "//tests/probes:heap_growth_selftest",
        "//tests/probes:hermetic_link_probe",
        "//tests/probes:hermetic_link_selftest",
        "//tests/probes:hexesc_probe",
        "//tests/probes:hexesc_reject_probe",
        "//tests/probes:if_init_scope_reject_probe",
        "//tests/probes:iface_assert_dynname_probe",
        "//tests/probes:iface_map_key_uncomparable_probe",
        "//tests/probes:iface_parse_probe",
        "//tests/probes:iface_recv_kind_probe",
        "//tests/probes:iface_recv_kind_rtti_probe",
        "//tests/probes:iface_satisfaction_probe",
        "//tests/probes:iface_target_assert_abort_probe",
        "//tests/probes:int64_probe",
        "//tests/probes:ir_pin_selftest",
        "//tests/probes:lanes_kernel_ir_pin",
        "//tests/probes:lanes_monomorphize_ir_pin",
        "//tests/probes:lexer_keyword_probe",
        "//tests/probes:link_cleanup_probe",
        "//tests/probes:link_cleanup_selftest",
        "//tests/probes:link_flags_probe",
        "//tests/probes:link_flags_selftest",
        "//tests/probes:link_libs_probe",
        "//tests/probes:link_libs_selftest",
        "//tests/probes:link_spaces_probe",
        "//tests/probes:link_spaces_selftest",
        "//tests/probes:llvm_repack_selftest",
        "//tests/probes:loopcapture_reject_probe",
        "//tests/probes:lvalue_probe",
        "//tests/probes:m10_probe",
        "//tests/probes:map_addr_reject_probe",
        "//tests/probes:map_nilfunc_abort_probe",
        "//tests/probes:map_probe",
        "//tests/probes:map_work_probe",
        "//tests/probes:map_work_selftest",
        "//tests/probes:mapkey_reject_probe",
        "//tests/probes:match_probe",
        "//tests/probes:cmp_heap_probe",
        "//tests/probes:image_color_heap_probe",
        "//tests/probes:math_exact_heap_probe",
        "//tests/probes:utf16_heap_probe",
        "//tests/probes:math_float_bits_heap_probe",
        "//tests/probes:methods_probe",
        "//tests/probes:misra_r3_2_probe",
        "//tests/probes:multivar_reject_probe",
        "//tests/probes:named_return_reject_probe",
        "//tests/probes:new_probe",
        "//tests/probes:nil_deref_probe",
        "//tests/probes:nonconst_arraylen_reject_probe",
        "//tests/probes:nullable_abi_probe",
        "//tests/probes:nullable_assign_probe",
        "//tests/probes:nullable_iflet_probe",
        "//tests/probes:nullable_intret_probe",
        "//tests/probes:nullable_nilcmp_probe",
        "//tests/probes:nullable_width_probe",
        "//tests/probes:opt_differs_probe",
        "//tests/probes:opt_differs_selftest",
        "//tests/probes:osargs_probe",
        "//tests/probes:outoftree_probe",
        "//tests/probes:outoftree_selftest",
        "//tests/probes:package_test_probe",
        "//tests/probes:package_test_selftest",
        "//tests/probes:panic_abort_probe",
        "//tests/probes:parallel_timing_selftest",
        "//tests/probes:park_handoff_probe",
        "//tests/probes:park_lost_wake_probe",
        "//tests/probes:park_mutant_selftest",
        "//tests/probes:park_scale_probe",
        "//tests/probes:park_starvation_probe",
        "//tests/probes:pkg_argcheck_probe",
        "//tests/probes:pointer_probe",
        "//tests/probes:pointer_write_probe",
        "//tests/probes:print_aggregate_probe",
        "//tests/probes:println_badtype_probe",
        "//tests/probes:probe_teeth_probe",
        "//tests/probes:program_dump_probe",
        "//tests/probes:program_dump_selftest",
        "//tests/probes:proof_cache_shell_probe",
        "//tests/probes:pthread_return_probe",
        "//tests/probes:ptr_recv_nonaddr_probe",
        "//tests/probes:quantum_emit_probe",
        "//tests/probes:quantum_emit_selftest",
        "//tests/probes:rawstring_cr_probe",
        "//tests/probes:readline_probe",
        "//tests/probes:reldir_import_probe",
        "//tests/probes:release_package_probe",
        "//tests/probes:release_plan_scaling_probe",
        "//tests/probes:release_plan_scaling_selftest",
        "//tests/probes:release_range_probe",
        "//tests/probes:release_range_selftest",
        "//tests/probes:release_search_probe",
        "//tests/probes:release_search_selftest",
        "//tests/probes:return_mismatch_probe",
        "//tests/probes:return_type_erru_probe",
        "//tests/probes:rtti_assert_panic_probe",
        "//tests/probes:run_exit_probe",
        "//tests/probes:run_exit_selftest",
        "//tests/probes:run_fixture_test_selftest",
        "//tests/probes:runtime_optimized_probe",
        "//tests/probes:runtime_optimized_selftest",
        "//tests/probes:runtime_seam_probe",
        "//tests/probes:runtime_seam_selftest",
        "//tests/probes:safety_baseline_check",
        "//tests/probes:select_probe",
        "//tests/probes:selectsend_reject_probe",
        "//tests/probes:sim_deadlock_probe",
        "//tests/probes:sim_disk_probe",
        "//tests/probes:sim_extern_probe",
        "//tests/probes:sim_stop_probe",
        "//tests/probes:sim_far_probe",
        "//tests/probes:sim_fault_probe",
        "//tests/probes:sim_false_deadlock_selftest",
        "//tests/probes:sim_grid_demo_probe",
        "//tests/probes:sim_quantum_hash_probe",
        "//tests/probes:sim_quantum_kernel_probe",
        "//tests/probes:sim_quantum_machine_probe",
        "//tests/probes:sim_quantum_panic_probe",
        "//tests/probes:sim_quantum_replay_probe",
        "//tests/probes:sim_quantum_schedule_probe",
        "//tests/probes:sim_quantum_seed_probe",
        "//tests/probes:sim_quantum_selftest",
        "//tests/probes:sim_regression_selftest",
        "//tests/probes:sim_replay_demo_probe",
        "//tests/probes:sim_stack_guard_probe",
        "//tests/probes:slice_expr_bounds_probe",
        "//tests/probes:slice_write_bounds_probe",
        "//tests/probes:smoke_stdlib",
        "//tests/probes:smoke_stdlib_selftest",
        "//tests/probes:spec_conformance",
        "//tests/probes:spec_conformance_selftest",
        "//tests/probes:spin_bootstrap_probe",
        "//tests/probes:spin_deadlock_model_probe",
        "//tests/probes:spmd_bench_probe",
        "//tests/probes:spread_reject_probe",
        "//tests/probes:stdlib_api_ratchet",
        "//tests/probes:stdlib_smoke_coverage",
        "//tests/probes:stencil_parallel_probe",
        "//tests/probes:stencil_race_runbook_probe",
        "//tests/probes:strindex_probe",
        "//tests/probes:strindex_reject_probe",
        "//tests/probes:string_bounds_probe",
        "//tests/probes:string_literal_header_probe",
        "//tests/probes:strip_asan_notice_selftest",
        "//tests/probes:struct_map_key_reject_probe",
        "//tests/probes:subcommand_probe",
        "//tests/probes:subcommand_selftest",
        "//tests/probes:superset_probe",
        "//tests/probes:superset_selftest",
        "//tests/probes:switch_probe",
        "//tests/probes:target_cpu_probe",
        "//tests/probes:target_cpu_selftest",
        "//tests/probes:targets_current_probe",
        "//tests/probes:targets_current_selftest",
        "//tests/probes:try_nonerru_probe",
        "//tests/probes:typeassert_reject_probe",
        "//tests/probes:typeswitch_reject_probe",
        "//tests/probes:unbuffered_probe",
        "//tests/probes:variadic_range_reject_probe",
        "//tests/probes:variadic_reject_probe",
        "//tests/probes:vendor_drift_probe",
        "//tests/probes:vendor_drift_selftest",
        "//tests/probes:workflow_targets_probe",
        "//tests/runtime:far_collective_probe",
        "//tests/runtime:far_halo_probe",
        "//tests/runtime:far_shim_probe",
        "//tests/runtime:far_stencil_r2_probe",
        "//tests/runtime:far_transport_test",
        "//tests/sim:sim_entry_test",
        "//tests/sim:sim_false_deadlock_probe",
        "//tests/sim:sim_park_probe",
        "//tests/sim:sim_sched_test",
        "//tests/unit/ast:directives_test",
        "//tests/unit/ast:json_writer_test",
        "//tests/unit/codegen:arena_routing_test",
        "//tests/unit/error:diagnostic_test",
        "//tests/unit/lexer:token_names_test",
        "//tests/unit/runtime:defer_test",
        "//tests/unit/runtime:map_test",
        "//tests/unit/runtime:obj_header_test",
        "//tests/unit/types:block_escape_test",
        "//tests/unit/types:local_escape_test",
        "//tests/unit/types:param_escape_test",
        "//tests/unit/types:release_decision_test",
        "//tests/unit:qsim_test",
        "//tools:gen_probe_targets_test",
        "//tools:makefiles_test",
        "//tools:ci_packages_test",
        "//tools:cache_prune_test",
        "//tools:ci_shard_test",
        "//tools:cppcheck_parts_test",
        "//tools:family_ci_test",
        "//tools:function_length_selftest",
        "//tools:function_length_test",
        "//tools:go_compare_test",
        "//tools:host_fingerprint_gate",
        "//tools:module_borders_selftest",
        "//tools:module_borders_test",
        "//tools:no_heap_list_selftest",
        "//tools:no_heap_list_test",
        "//tools:run_probe_selftest",
    ],
)

# Makefile, the parts that it includes, and the tool that lists them. A target cannot
# take Makefile alone (see exports_files above), because it would miss the parts.
filegroup(
    name = "makefiles",
    srcs = ["Makefile", "//tools:makefiles.py"] + glob(["mk/*.mk"]),
    visibility = ["//visibility:public"],
)
