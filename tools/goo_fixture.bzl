"""The compile/run split for fixture gates (spec D10, 6.6).

A fixture gate used to be one test: compile, link, run, diff. That test listed
the compiler in its `data`, so a compiler edit that changed no fixture's
output re-ran every run test anyway.

Here the gate is two targets:

  goo_fixture_build  one ACTION. Runs goo on the fixture and links it. Its
                     outputs are the binary, the compiler's stderr and the
                     compiler's exit status. Its inputs include the compiler.
  goo_fixture_test   one TEST. Its data is those three outputs and the expected
                     files. It does NOT list the compiler.

A compiler edit re-runs each build action. When a binary comes out byte
identical, Bazel finds the run test's inputs unchanged and keeps its cached
verdict. That needs the binary to be byte-identical across sandboxes, which
tools/fixture_determinism_probe.sh gates. The proof that the cache holds is
tools/fixture_split_cache_check.sh (a manual tool: it edits the source tree).

A compile that fails is a valid result (a reject fixture must fail). The action
exits 0 and writes the exit status. The binary output is an EMPTY file then,
because Bazel needs every declared output to exist. A compile that times out is
different: the action fails (ruling R16), so Bazel does not cache it.
"""

load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools/san:goo_san.bzl", "SanitizerInfo")

_COMPILER = "//tools/san:goo"
_ARCHIVE = "//src/runtime:goo_runtime_archive"

def _build_impl(ctx):
    bin = ctx.outputs.bin
    cstderr = ctx.outputs.compile_stderr
    cexit = ctx.outputs.compile_exit
    args = ctx.actions.args()
    args.add("--compiler", ctx.file.compiler)
    args.add("--archive", ctx.file.archive)
    args.add("--src", ctx.file.src)
    args.add("--bin", bin)
    args.add("--stderr", cstderr)
    args.add("--exit", cexit)
    args.add("--timeout", str(ctx.attr.compile_timeout))
    if ctx.attr.gooflags:
        args.add("--gooflags", " ".join(ctx.attr.gooflags))

    # Under --config=asan the code that the compiler emits gets checks too. With
    # --emit-llvm the output is the IR text that a gate reads, and not a program.
    clang = []
    if ctx.attr._runtime[SanitizerInfo].value == "address" and "--emit-llvm" not in ctx.attr.gooflags:
        args.add("--asan-clang", ctx.file._clang)
        clang = [ctx.file._clang] + ctx.files._clang_lib
    ctx.actions.run(
        executable = ctx.file._script,
        arguments = [args],
        inputs = depset(
            [ctx.file.src, ctx.file.compiler, ctx.file.archive] + ctx.files.inputs + clang,
            transitive = [
                ctx.attr._stdlib[DefaultInfo].files,
                ctx.attr.compiler[DefaultInfo].default_runfiles.files,
            ],
        ),
        outputs = [bin, cstderr, cexit],
        env = dict({
            # The compiler links with the host gcc (under asan and ubsan with
            # the pinned clang, //tools/san), and gcc finds its LTO
            # plugin relative to the path it was started by. Under
            # --config=hermetic the default PATH reaches it as /bin/gcc, where
            # the plugin is not found (measured 2026-12-01, the same rule as
            # the corpus actions in goo_probe.bzl).
            "PATH": "/usr/bin:/usr/local/bin",
            # The leak report of a sanitized compiler is not a fixture
            # verdict (.bazelrc sets the same for tests).
            "ASAN_OPTIONS": "detect_leaks=0",
        }, **ctx.attr.compile_env),
        mnemonic = "GooFixtureBuild",
        progress_message = "compiling fixture %s" % ctx.file.src.short_path,
    )
    return [DefaultInfo(files = depset([bin, cstderr, cexit]))]

goo_fixture_build = rule(
    implementation = _build_impl,
    doc = "Compile and link one fixture. Outputs: NAME.bin, NAME.compile_stderr, NAME.compile_exit.",
    attrs = {
        "src": attr.label(allow_single_file = [".goo"], mandatory = True),
        "gooflags": attr.string_list(),
        # The compiler's own environment, for a fixture that must be built with
        # GOO_ARC_RELEASE=0 (the control build of an ARC probe) or with
        # GOO_ARC_DEBUG=1 (its verdict lines land in NAME.compile_stderr). An
        # action starts with an empty environment, so nothing else leaks in.
        "compile_env": attr.string_dict(),
        # Files the compiler reads next to the source: the package directory
        # of an import "./x", for example. The compiler finds them relative to
        # the source file, so the sandbox must hold them at the same paths. A
        # fixture that lacks an entry here fails to compile, which shows as a
        # red test and never as a skip.
        "inputs": attr.label_list(allow_files = True),
        # A hang guard, not a verdict. See the header.
        "compile_timeout": attr.int(default = 120),
        "compiler": attr.label(allow_single_file = True, default = _COMPILER),
        "archive": attr.label(allow_single_file = True, default = _ARCHIVE),
        "_stdlib": attr.label(default = "//goostd:files"),
        "_clang": attr.label(default = "@llvm_toolchain_llvm//:bin/clang", allow_single_file = True),
        "_clang_lib": attr.label(default = "@llvm_toolchain_llvm//:lib"),
        "_runtime": attr.label(default = "//tools/san:runtime"),
        "_script": attr.label(allow_single_file = True, default = "//tools:build_fixture.sh"),
    },
    outputs = {
        "bin": "%{name}.bin",
        "compile_stderr": "%{name}.compile_stderr",
        "compile_exit": "%{name}.compile_exit",
    },
)

# Bazel shell-tokenizes sh_test args, so a value with a space arrives as several
# arguments. Every free-text value is single-quoted ('\'' escapes a quote).
def _shq(v):
    return "'" + v.replace("'", "'\\''") + "'"

def goo_fixture_test(name, build, expected = None, exit_code = None,
                     stdout_contains = None, stderr_contains = None,
                     reject = False, accept = False, run_args = None, timeout_s = 30,
                     stderr_ignorecase = False, size = "small", tags = [],
                     exit_file = None, stderr_contains_file = None,
                     env_file = None, env = None, visibility = None,
                     target_compatible_with = [], max_error_lines = None,
                     test_times = False):
    """Check the result of a goo_fixture_build. The compiler is not in `data`.

    `build` is the label of a goo_fixture_build. A test with no assertion is
    refused: it would run the binary and report PASS while it checks nothing.

    accept = True checks only that the compile succeeded cleanly and does not
    run the binary: the accept side of a reject probe. It is its own assertion
    and takes no other one.

    exit_file, stderr_contains_file and env_file name a sidecar that the test
    READS AT RUN TIME (Starlark cannot read a file at load time). The caller
    decides from a glob() whether the sidecar exists.

    test_times = True compares the measured time of a failed test
    ("--- FAIL: TestX (0.01s)") as 0.00s. `expected` must have such a line, and
    an expected file with one needs this attribute.

    max_error_lines (reject only) bounds the compile stderr lines that contain
    the text "error" (grep -c 'error': case sensitive). A reject test also
    refuses a compiler that exits with 128 or more (a signal). `env` is a dict for the
    test environment (the `env` attribute of the sh_test, never a global flag).
    """
    if max_error_lines != None and not reject:
        fail("goo_fixture_test(%s): max_error_lines is valid only with reject = True" % name)
    if accept:
        # The runner refuses these too; failing here names the target at load time.
        if reject:
            fail("goo_fixture_test(%s): accept and reject are exclusive" % name)
        if (expected != None or exit_code != None or exit_file or stdout_contains or
            stderr_contains or stderr_contains_file or env_file or run_args):
            fail("goo_fixture_test(%s): an accept test runs nothing, so it takes no run assertion" % name)
    elif reject:
        if not stderr_contains and not stderr_contains_file:
            fail("goo_fixture_test(%s): a reject test needs stderr_contains" % name)
    elif expected == None and exit_code == None and not exit_file and not stdout_contains and not stderr_contains and not stderr_contains_file:
        fail("goo_fixture_test(%s) asserts nothing" % name)

    b = build
    data = [b + ".bin", b + ".compile_stderr", b + ".compile_exit"]
    args = [
        "--bin", "$(rootpath %s.bin)" % b,
        "--compile-stderr", "$(rootpath %s.compile_stderr)" % b,
        "--compile-exit", "$(rootpath %s.compile_exit)" % b,
        "--timeout", str(timeout_s),
    ]
    if expected:
        args += ["--expected", "$(rootpath %s)" % expected]
        data.append(expected)
    if test_times:
        args.append("--test-times")
    if exit_code != None:
        args += ["--exit", str(exit_code)]
    if stdout_contains:
        args += ["--stdout-contains", _shq(stdout_contains)]
    if stderr_contains:
        args += ["--stderr-contains", _shq(stderr_contains)]
        if stderr_ignorecase:
            args.append("--stderr-ignorecase")
    for flag, f in (("--exit-file", exit_file),
                    ("--stderr-contains-file", stderr_contains_file),
                    ("--env-file", env_file)):
        if f:
            args += [flag, "$(rootpath %s)" % f]
            data.append(f)
    if reject:
        args.append("--reject")
    if max_error_lines != None:
        args += ["--max-error-lines", str(max_error_lines)]
    if accept:
        args.append("--accept")
    if run_args:
        args += ["--run-args", _shq(run_args)]

    sh_test(
        name = name,
        srcs = ["//tools:run_fixture_test.sh"],
        args = args,
        data = data,
        env = env or {},
        visibility = visibility,
        target_compatible_with = target_compatible_with,
        size = size,
        # goo_fixture_test lets tools/fixture_split_cache_check.sh find every
        # run test of the split.
        tags = tags + ["goo_fixture_test"],
    )

def goo_fixture(name, src, expected = None, exit_code = None,
                stdout_contains = None, stderr_contains = None, reject = False,
                accept = False, run_args = None, gooflags = [], compile_timeout = 120,
                timeout_s = 30, stderr_ignorecase = False, size = "small", tags = [],
                max_error_lines = None):
    """goo_fixture_build NAME_build plus goo_fixture_test NAME, in one call."""
    goo_fixture_build(
        name = name + "_build",
        src = src,
        gooflags = gooflags,
        compile_timeout = compile_timeout,
        tags = ["manual"],
    )
    goo_fixture_test(
        name = name,
        build = ":" + name + "_build",
        expected = expected,
        exit_code = exit_code,
        stdout_contains = stdout_contains,
        stderr_contains = stderr_contains,
        reject = reject,
        accept = accept,
        run_args = run_args,
        timeout_s = timeout_s,
        stderr_ignorecase = stderr_ignorecase,
        size = size,
        tags = tags,
        max_error_lines = max_error_lines,
    )
