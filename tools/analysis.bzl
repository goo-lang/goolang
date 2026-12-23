"""The analyser lanes as Bazel actions (Task 4 of the verify-core stage 2 plan).

scripts/analyzer_lanes_probe.sh runs three lanes over every file of the Make
compile database on each call: gcc -fanalyzer, clang-tidy and cppcheck. Here
the gcc and clang-tidy lanes are ONE ACTION PER SOURCE FILE, so an edit to one
file re-analyses one file. cppcheck stays ONE action over all files: its CTU
pass and some MISRA rules read across files, and a run on one file would lose
those findings (a lower count passes the findings ratchet).

    goo_analysis_aspect   over the cc_library / cc_binary targets of //src/...,
                          reached through `deps` and `srcs` (the runtime
                          archive is a genrule whose srcs are the libraries).
                          Output groups clang_tidy_sarif and gcc_analyzer_sarif.
    goo_analysis_sarif    a rule that applies the aspect to its `targets` and
                          forwards the two per-file output groups.
    goo_cppcheck_project  a rule that writes one compile database from the
                          aspect's entries and runs cppcheck over it once.
                          Output group cppcheck_sarif.

OUTPUT KEYS. A per-file output is named after the source path with "/"
replaced by "__", the key that scripts/analyzer_lanes_probe.sh uses:
src/runtime/channels.c gives analysis/gcc/src__runtime__channels.c.sarif in
the package of its target. A generated source has no source path, so it takes
its Make path from GENERATED_MAKE_PATHS (tools/analysis/lane.py, "THE STAGE").
A generated source that is not in that map stops the analysis phase.

THE FLAG SET OF A LANE. The compile context of the pinned clang toolchain
carries clang-only flags (--target, -fcolor-diagnostics, -Wthread-safety, ...)
and the sysroot. gcc and cppcheck read the host system headers, as in Make, so
neither gets the toolchain flags. Each lane gets:

  1. LANE_FLAGS, the Makefile's CFLAGS (Makefile:34) without $(WERROR) and
     without -I/opt/homebrew/include, which names no directory on Linux.
     No -Werror: the lanes count findings, so a finding must not stop the
     compile (the build:nowerror mode of .bazelrc).
  2. The target's own copts, only the preprocessor flags (-include, -I, -D,
     -U, -iquote, -isystem). PRELUDE_COPTS (tools/defs.bzl) is the Make
     prelude, so this gives -I. -Iinclude -D_GNU_SOURCE and the two forced
     includes. The sanitizer copts of src/runtime are not preprocessor flags.
  3. From the compilation context: the defines and the local defines as -D,
     the quote includes as -iquote, the includes as -I, and the system
     includes as -isystem.

gcc adds GCC_ANALYZER_FLAGS (lane.py), the flags that the Make gcc lane adds.
clang-tidy adds -resource-dir of its own LLVM release. cppcheck reads the
flags from the database and adds docs/misra/tools/scan.sh's own set.

What the Make lane has and this set does not: the LLVM C++ defines of
`llvm-config --cflags` (-D_GLIBCXX_USE_CXX11_ABI=1, -D__STDC_*_MACROS) and
-DLLVM_AVAILABLE=1, which Make passes to EVERY file, and -pthread on the two
src/compiler files that Make compiles and links in one line. tools/flag_parity.sh
allows the same differences between the shipped build and Make
(tools/flag-parity-allow.txt), with the reason for each.

THE TOOLS. clang-tidy is bin/clang-tidy of the pinned LLVM release
(@llvm_toolchain_llvm), so the workstation and CI run one version. gcc and
cppcheck are host tools: gcc by the absolute path in --//tools/analysis:gcc
(an absolute path keeps a ccache shim on PATH out; lane.py also sets
CCACHE_DISABLE=1), cppcheck from the action PATH.

THE TOOL IDENTITY. Neither host tool is a declared input, so Bazel does not
hash it. The identity is the value of GOO_ANALYSIS_FP, from `lane.py tool-id`:
`gcc=<version line> sha256:<binary hash>;cppcheck=<the same>;`. The hash catches
a package revision that keeps the version line. It reaches the lanes through ONE FILE:

    --repo_env=GOO_ANALYSIS_FP=<id>
        -> the repository rule tools/analysis/tool_id.bzl
        -> @goo_analysis_tool_id//:tool_id.txt
        -> an input of each gcc action and of the cppcheck action only
        -> `lane.py --tool-id-file`, which compares it with the real tools.

`--repo_env` is in no action key, and no other action lists the file, so a
changed identity re-runs the gcc and cppcheck lane actions and nothing else.
In particular no compile action changes: an upgrade of cppcheck or gcc-14 does
not rebuild the compiler, and a job that sets no identity (hermetic, parity,
differential) has the same compile keys as the job that fills the disk cache.
A global --action_env would have put the value in the key of EVERY action. The
clang-tidy lane needs no identity: its tool is the pinned LLVM, a declared
input. tools/bazel_local.sh sets the value, and the Bazel CI job sets it from
gcc-14 and cppcheck (.bazelrc, build:ci --repo_env=GOO_ANALYSIS_FP). lane.py
stops an action whose file is empty or does not name the tool it runs, so a
missing or stale value cannot give a cached PASS. The value was chosen over a
string build setting because a starlark flag with a non-default value changes
the configuration of EVERY target. tools/analysis/tool_id_test.sh is the test.
"""

load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")

# The fallback -checks= of scripts/analyzer_lanes_probe.sh (CLANG_TIDY_CHECKS).
# No .clang-tidy file exists in the tree, so the Make lane uses this value for
# every file. Keep the two equal until the Make lane is deleted.
CLANG_TIDY_CHECKS = "clang-diagnostic-*,clang-analyzer-*,-clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling"

# Makefile:34 CFLAGS, minus $(WERROR) and -I/opt/homebrew/include.
LANE_FLAGS = ["-Wall", "-Wextra", "-Wpedantic", "-std=c23", "-g"]

# Generated file (short path) -> the path where `make` writes the same file.
GENERATED_MAKE_PATHS = {
    "src/parser/gen/parser.tab.c": "src/parser/parser.tab.c",
    "src/parser/gen/parser.tab.h": "src/parser/parser.tab.h",
}

# The cppcheck lane runs at -j1, as the Make lane does (CPPCHECK_JOBS): the
# order of misra.py's CTU summaries then follows the database order.
CPPCHECK_JOBS = 1

GooAnalysisInfo = provider(
    doc = "What the analyser lanes made or need for a target and its deps.",
    fields = {
        "gcc": "depset of per-file gcc -fanalyzer SARIF files",
        "tidy": "depset of per-file clang-tidy SARIF files",
        "entries": "depset of JSON strings: one compile database entry per source file",
        "inputs": "depset of Files: every source and header that an entry reads",
    },
)

GooToolPathInfo = provider(
    doc = "An absolute path to a host tool, from a build setting.",
    fields = {"path": "the absolute path"},
)

def _tool_path_impl(ctx):
    path = ctx.build_setting_value
    if not path.startswith("/"):
        fail("%s must be an absolute path, got %r" % (ctx.label, path))
    return [GooToolPathInfo(path = path)]

goo_tool_path = rule(
    implementation = _tool_path_impl,
    build_setting = config.string(flag = True),
    doc = "A string flag that names a host tool by absolute path.",
)

_PAIRED = ["-include", "-iquote", "-isystem", "-I", "-D", "-U"]
_JOINED = ["-I", "-D", "-U"]

def _preprocessor_copts(copts):
    """The preprocessor flags of a copts list, in order. See "THE FLAG SET"."""
    out = []
    i = 0
    for _ in range(len(copts)):
        if i >= len(copts):
            break
        c = copts[i]
        if c in _PAIRED:
            if i + 1 >= len(copts):
                fail("copt %r has no value" % c)
            out += [c, copts[i + 1]]
            i += 2
            continue
        if [p for p in _JOINED if c.startswith(p)]:
            out.append(c)
        i += 1
    return out

def _lane_flags(ctx, cc):
    flags = list(LANE_FLAGS)
    flags += _preprocessor_copts(getattr(ctx.rule.attr, "copts", []))
    flags += ["-D" + d for d in cc.defines.to_list()]
    flags += ["-D" + d for d in cc.local_defines.to_list()]
    for d in cc.quote_includes.to_list():
        flags += ["-iquote", d]
    flags += ["-I" + d for d in cc.includes.to_list()]
    for d in cc.system_includes.to_list():
        flags += ["-isystem", d]
    return flags

def _make_path(f):
    if f.is_source:
        return f.short_path
    if f.short_path not in GENERATED_MAKE_PATHS:
        fail("%s is generated and has no Make path; add it to GENERATED_MAKE_PATHS in tools/analysis.bzl" % f.short_path)
    return GENERATED_MAKE_PATHS[f.short_path]

# The directory that this function finds is a SOURCE directory (the lib/clang
# directory of the LLVM release), which Bazel does not hash by content. The
# sha256 pin of the LLVM release in MODULE.bazel covers it: the content cannot
# change without a new release, and so a new repository and a new action key.
def _resource_dir(files):
    """lib/clang/<major>/include among the builtin include directories."""
    found = [f for f in files if "/lib/clang/" in f.path and f.path.endswith("/include")]
    if len(found) != 1:
        fail("want one lib/clang/<major>/include in @llvm_toolchain_llvm//:cxx_builtin_include, got %s" % [f.path for f in files])
    return found[0]

def _map_args():
    return ["--map=%s=%s" % (k, v) for k, v in GENERATED_MAKE_PATHS.items()]

def _inputs_args(ctx, inputs):
    a = ctx.actions.args()
    a.set_param_file_format("multiline")
    a.use_param_file("--inputs=@%s", use_always = True)
    a.add_all(inputs)
    return a

def _analysed(ctx, target):
    return (ctx.label.workspace_name == "" and
            (ctx.label.package == "src" or ctx.label.package.startswith("src/")) and
            CcInfo in target and
            ctx.rule.kind in ("cc_library", "cc_binary"))

def _aspect_impl(target, ctx):
    deps = []
    for attr in ("deps", "srcs"):
        for d in getattr(ctx.rule.attr, attr, []):
            if type(d) == "Target" and GooAnalysisInfo in d:
                deps.append(d[GooAnalysisInfo])

    gcc_out, tidy_out, entries, inputs = [], [], [], []
    if _analysed(ctx, target):
        cc = target[CcInfo].compilation_context
        flags = _lane_flags(ctx, cc)
        gcc = ctx.attr._gcc[GooToolPathInfo].path
        tidy = ctx.executable._clang_tidy
        resource_dir = _resource_dir(ctx.files._clang_builtin)
        lane = ctx.executable._lane
        lane_files = ctx.files._lane_inputs
        tool_id = ctx.file._tool_id
        for src in getattr(ctx.rule.files, "srcs", []):
            if src.extension != "c":
                continue
            make_path = _make_path(src)
            key = make_path.replace("/", "__")
            src_inputs = depset([src], transitive = [cc.headers])
            inputs.append(src_inputs)

            out = ctx.actions.declare_file("analysis/gcc/%s.sarif" % key)
            a = ctx.actions.args()
            a.add("gcc")
            a.add("--gcc", gcc)
            a.add("--tool-id-file", tool_id)
            a.add("--file", make_path)
            a.add("--out", out)
            a.add_all(_map_args())
            ctx.actions.run(
                executable = lane,
                arguments = [a, _inputs_args(ctx, src_inputs), ctx.actions.args().add("--").add_all(flags)],
                inputs = depset(lane_files + [tool_id], transitive = [src_inputs]),
                outputs = [out],
                mnemonic = "GooGccAnalyzer",
                progress_message = "gcc -fanalyzer lane on %s" % make_path,
                use_default_shell_env = True,
                env = {"CCACHE_DISABLE": "1"},
            )
            gcc_out.append(out)

            out = ctx.actions.declare_file("analysis/clang-tidy/%s.sarif" % key)
            a = ctx.actions.args()
            a.add("tidy")
            a.add("--tidy", tidy)
            a.add("--resource-dir", resource_dir.dirname)
            a.add("--checks", CLANG_TIDY_CHECKS)
            a.add("--file", make_path)
            a.add("--out", out)
            a.add_all(_map_args())
            ctx.actions.run(
                executable = lane,
                arguments = [a, _inputs_args(ctx, src_inputs), ctx.actions.args().add("--").add_all(flags)],
                inputs = depset(lane_files + [resource_dir], transitive = [src_inputs]),
                tools = [tidy],
                outputs = [out],
                mnemonic = "GooClangTidy",
                progress_message = "clang-tidy lane on %s" % make_path,
                use_default_shell_env = True,
            )
            tidy_out.append(out)

            entries.append(json.encode({
                "directory": ".",
                "file": make_path,
                "arguments": ["gcc"] + flags + ["-c", make_path, "-o", key + ".o"],
            }))

    info = GooAnalysisInfo(
        gcc = depset(gcc_out, transitive = [d.gcc for d in deps]),
        tidy = depset(tidy_out, transitive = [d.tidy for d in deps]),
        entries = depset(entries, transitive = [d.entries for d in deps]),
        inputs = depset(transitive = inputs + [d.inputs for d in deps]),
    )
    return [info]

goo_analysis_aspect = aspect(
    implementation = _aspect_impl,
    attr_aspects = ["deps", "srcs"],
    attrs = {
        "_gcc": attr.label(default = "//tools/analysis:gcc"),
        "_clang_tidy": attr.label(
            default = "@llvm_toolchain_llvm//:bin/clang-tidy",
            executable = True,
            cfg = "exec",
            allow_single_file = True,
        ),
        # include/c++ and lib/clang/<major>/include of the same release, as
        # two source directories. _resource_dir picks the second.
        "_clang_builtin": attr.label(
            default = "@llvm_toolchain_llvm//:cxx_builtin_include",
            allow_files = True,
        ),
        "_lane": attr.label(
            default = "//tools/analysis:lane.py",
            executable = True,
            cfg = "exec",
            allow_single_file = True,
        ),
        "_lane_inputs": attr.label(
            default = "//tools/analysis:lane_inputs",
            allow_files = True,
        ),
        "_tool_id": attr.label(
            default = "@goo_analysis_tool_id//:tool_id.txt",
            allow_single_file = True,
        ),
    },
    doc = "One gcc -fanalyzer and one clang-tidy action per C source file of //src/...",
)

def _analysis_sarif_impl(ctx):
    infos = [t[GooAnalysisInfo] for t in ctx.attr.targets]
    gcc = depset(transitive = [i.gcc for i in infos])
    tidy = depset(transitive = [i.tidy for i in infos])
    return [
        DefaultInfo(files = depset(transitive = [gcc, tidy])),
        OutputGroupInfo(clang_tidy_sarif = tidy, gcc_analyzer_sarif = gcc),
    ]

goo_analysis_sarif = rule(
    implementation = _analysis_sarif_impl,
    attrs = {
        "targets": attr.label_list(aspects = [goo_analysis_aspect]),
    },
    doc = "The per-file SARIF of the gcc and clang-tidy lanes over `targets`.",
)

def _cppcheck_project_impl(ctx):
    infos = [t[GooAnalysisInfo] for t in ctx.attr.targets]
    entries = depset(transitive = [i.entries for i in infos]).to_list()

    # Sorted by file, like tools/gen_compile_commands.sh (LC_ALL=C sort): at
    # -j1 the database order is the order of misra.py's CTU summaries.
    entries = sorted(entries, key = lambda e: json.decode(e)["file"])
    files = [json.decode(e)["file"] for e in entries]
    for i in range(1, len(files)):
        if files[i] == files[i - 1]:
            fail("two compile entries for %s" % files[i])

    db = ctx.actions.declare_file(ctx.label.name + "/compile_commands.json")
    ctx.actions.write(db, "[\n" + ",\n".join(entries) + "\n]\n")
    sarif = ctx.actions.declare_file(ctx.label.name + "/cppcheck.sarif")
    log = ctx.actions.declare_file(ctx.label.name + "/cppcheck-run.log")
    summary = ctx.actions.declare_file(ctx.label.name + "/cppcheck-summary.txt")
    # The staged copy of each generated file at its Make path (lane.py, "THE
    # STAGE"). findings_probe reads a finding's line from it, because the
    # runfiles hold the generated file only at its own path.
    make_paths = [
        ctx.actions.declare_file("%s/make_paths/%s" % (ctx.label.name, m))
        for m in sorted(GENERATED_MAKE_PATHS.values())
    ]
    src_inputs = depset(transitive = [i.inputs for i in infos])
    stage_inputs = depset([db] + ctx.files.lane_files, transitive = [src_inputs])

    a = ctx.actions.args()
    a.add("cppcheck")
    a.add("--db", db)
    a.add("--tool-id-file", ctx.file._tool_id)
    a.add("--out-dir", sarif.dirname)
    a.add("--jobs", str(CPPCHECK_JOBS))
    a.add_all(_map_args())
    ctx.actions.run(
        executable = ctx.executable._lane,
        arguments = [a, _inputs_args(ctx, stage_inputs)],
        inputs = depset(ctx.files._lane_inputs + [ctx.file._tool_id], transitive = [stage_inputs]),
        outputs = [sarif, log, summary] + make_paths,
        mnemonic = "GooCppcheck",
        progress_message = "cppcheck lane over %d files" % len(entries),
        use_default_shell_env = True,
    )
    return [
        DefaultInfo(files = depset([sarif, summary, log, db])),
        OutputGroupInfo(
            cppcheck_sarif = depset([sarif]),
            # Every source and header that a lane read, and the staged copies:
            # each place a finding can point to.
            analysed_inputs = depset(make_paths, transitive = [src_inputs]),
        ),
    ]

goo_cppcheck_project = rule(
    implementation = _cppcheck_project_impl,
    attrs = {
        "targets": attr.label_list(aspects = [goo_analysis_aspect]),
        # The Make lane's own files, staged at their paths: the lane script,
        # scan.sh, the addon config and suppression list, and the two Python
        # tools it calls.
        "lane_files": attr.label_list(allow_files = True),
        "_lane": attr.label(
            default = "//tools/analysis:lane.py",
            executable = True,
            cfg = "exec",
            allow_single_file = True,
        ),
        "_lane_inputs": attr.label(
            default = "//tools/analysis:lane_inputs",
            allow_files = True,
        ),
        "_tool_id": attr.label(
            default = "@goo_analysis_tool_id//:tool_id.txt",
            allow_single_file = True,
        ),
    },
    doc = "One cppcheck action over every source file of `targets`.",
)
