"""The gates of the memory management of compiled programs."""

load("//tools:goo_probe.bzl", "goo_script_probe")
load("//tools:goo_valgrind.bzl", "goo_valgrind_probe")

def memory_gates():
    """Declares the targets of this subject."""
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

    # cmp.Compare and cmp.Less allocate nothing. Each call of cmp.Or that names its values
    # leaves the slice of the arguments, as each variadic call does.
    goo_valgrind_probe(
        name = "cmp_heap_probe",
        script = "//:scripts/heap_growth_probe.sh",
        args = ["tests/probes/cmp_heap.goo", "compare", "less", "or=1", "orSpread"],
        data = ["//:scripts/prebuilt_fixture.sh"],
        fixtures = {
            "heap": ("cmp_heap.goo", "on", []),
        },
    )

    # The functions of utf16 on a rune allocate nothing. The slice that Encode or Decode returns
    # stays. The program says why.
    goo_valgrind_probe(
        name = "utf16_heap_probe",
        script = "//:scripts/heap_growth_probe.sh",
        args = ["tests/probes/utf16_heap.goo", "pair", "appendRune=0", "encode=1", "decode=1"],
        data = ["//:scripts/prebuilt_fixture.sh"],
        fixtures = {
            "heap": ("utf16_heap.goo", "on", []),
        },
    )

    # The functions of image/color on numbers, a model that returns its argument, and
    # Palette.Index allocate nothing. Model.Convert leaves two blocks. The program says why.
    goo_valgrind_probe(
        name = "image_color_heap_probe",
        script = "//:scripts/heap_growth_probe.sh",
        args = [
            "tests/probes/image_color_heap.goo",
            "numbers",
            "same",
            "index",
            "convert=2",
        ],
        data = ["//:scripts/prebuilt_fixture.sh"],
        fixtures = {
            "heap": ("image_color_heap.goo", "on", []),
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

    # The number of blocks that stay in memory for one call of each form. The same source is in
    # three layouts (tests/package_release): in main, in a package of one file, and in a package
    # of two files. A package must give the number of main, so a form has one number. A smaller
    # number is a repair of the compiler: write the new number here.
    _PACKAGE_RELEASE_ROWS = {
        "local_slice": 0,
        "local_string": 0,
        "helper_string": 0,
        "helper_reads": 0,
        "argument": 0,
        "new_string": 0,
        "new_slice": 0,
        "new_pointer": 0,
        "string_or_error": 0,
        "string_of_helper": 0,
        "append_then_string": 0,
        "local_in_helper_file": 0,
        "arena_in_helper_file": 0,
        # Known leaks.
        "string_or_error_catch": 1,
        "not_bound": 1,
        "appended_slice": 1,
        "parameter": 1,
        "string_and_length": 1,
        "string_and_nil": 1,
        "struct_with_string": 1,
        "slice_of_new": 2,
        "pointer_calls_method": 1,
        "string_in_method": 1,
        "stored_in_global": 1,
    }

    [goo_valgrind_probe(
        name = "package_release_%s_probe" % layout,
        script = "//:scripts/heap_growth_probe.sh",
        args = ["tests/package_release/driver.goo"] + [
            "%s=%d" % (form, blocks)
            for form, blocks in _PACKAGE_RELEASE_ROWS.items()
        ],
        data = ["//:scripts/prebuilt_fixture.sh"],
        prebuilt = {"heap": "//tests/package_release:" + layout},
    ) for layout in [
        "main",
        "one_file",
        "two_files",
    ]]

    native.test_suite(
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
        "arena_text_method",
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
    native.test_suite(
        name = "arena_free_probe",
        tests = ["//examples:golden__" + n for n in _ARENA_FREE_PROBE_NAMES],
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

    # These measure the COMPILED PROGRAM under valgrind, so a sanitizer leg learns
    # nothing from them (see arc_concat_operand_probe in BUILD).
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
