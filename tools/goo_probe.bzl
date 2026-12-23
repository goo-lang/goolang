"""Probe macros: compile a .goo fixture, run it, assert on the result.

Two macros, because the 186 probe gates are not one shape. goo_probe covers
the 80 that compile an examples/*.goo and check stdout. goo_expect_probe
covers the 69 that generate their source and assert an exit code or a
diagnostic -- largely negative tests. They share ONE runner, so the two can
never drift apart on what a fixture means.

The runner in turn mirrors scripts/run_golden.sh's contract deliberately, so
the Make side and the Bazel side agree.
"""

load("@rules_shell//shell:sh_test.bzl", "sh_test")

# Bazel shell-tokenizes sh_test args, so any value containing a space arrives
# as several arguments. A diagnostic like "overflows int8" split into two and
# the runner rejected 'int8' as an unknown argument -- loudly, which is why the
# strict parser is worth having. Every free-text value below is single-quoted.
#
# _shq escapes embedded single quotes with the '\'' idiom, because at least one
# diagnostic is itself quoted -- "Undefined variable 'undefinedFn'" -- and naive
# wrapping closed the quote early.


_COMPILER = "//tools/san:goo"
_ARCHIVE = "//src/runtime:goo_runtime_archive"
_RUNNER = "//tools:run_probe.sh"

# The bare compiler and an archive with no sanitizer code in src/runtime
# (plain_runtime).
_PLAIN_COMPILER = "//src/compiler:goo"
_PLAIN_ARCHIVE = "//tools/san:plain_runtime_archive"
_SAN_CC = "//tools/san:cc_wrapper"

def _shq(v):
    """Single-quote a value for a shell-tokenized sh_test arg."""
    return "'" + v.replace("'", "'\\''") + "'"

def _as_list(v):
    """A string or a list of strings, as a list. None and "" give []."""
    if not v:
        return []
    if type(v) == "string":
        return [v]
    return list(v)

def _stderr_args(contains, regex, excludes, ignorecase):
    """The --stderr-* runner args. Each value is its own single-quoted arg."""
    args = []
    for v in contains:
        args += ["--stderr-contains", _shq(v)]
    for v in regex:
        args += ["--stderr-regex", _shq(v)]
    for v in excludes:
        args += ["--stderr-excludes", _shq(v)]
    if ignorecase and args:
        args.append("--stderr-ignorecase")
    return args

def _check_compile_timeout(name, compile_timeout_s, timeout_s, size):
    """Fail at load time on a compile limit the runner would refuse or that cannot fit."""
    if compile_timeout_s == None:
        return
    if type(compile_timeout_s) != "int" or compile_timeout_s <= 0:
        fail("%s: compile_timeout_s must be a positive int, got %r" % (name, compile_timeout_s))
    # A `small` Bazel test is killed at 60 s. The compile and the run share it,
    # so limits that add up to 60 or more can never both be reached.
    if size == "small" and compile_timeout_s + timeout_s >= 60:
        fail("%s: compile_timeout_s (%d) + timeout_s (%d) must stay below the 60 s limit of a small test" %
             (name, compile_timeout_s, timeout_s))

def _probe(name, src, expected, exit_code, stdout_contains, stderr_contains,
           gooflags, timeout_s, size, tags, extra_data,
           stderr_ignorecase = False, stdout_equals = None, stderr_regex = None,
           stderr_excludes = None, exit_nonzero = False, stdout_not = None,
           compile_stderr_excludes = None, compile_timeout_s = None):
    args = [
        "--compiler", "$(rootpath %s)" % _COMPILER,
        "--archive", "$(rootpath %s)" % _ARCHIVE,
        "--src", "$(rootpath %s)" % src,
        "--timeout", str(timeout_s),
    ]
    _check_compile_timeout(name, compile_timeout_s, timeout_s, size)
    if compile_timeout_s != None:
        args += ["--compile-timeout", str(compile_timeout_s)]
    data = [src, _COMPILER, _ARCHIVE, "//goostd:files"] + extra_data

    if expected:
        args += ["--expected", "$(rootpath %s)" % expected]
        data.append(expected)
    if exit_code != None:
        args += ["--exit", str(exit_code)]
    if stdout_contains:
        args += ["--stdout-contains", _shq(stdout_contains)]
    if stdout_equals != None:
        args += ["--stdout-equals", _shq(stdout_equals)]
    if stdout_not != None:
        args += ["--stdout-not", _shq(stdout_not)]
    if exit_nonzero:
        args.append("--exit-nonzero")
    args += _stderr_args(_as_list(stderr_contains), _as_list(stderr_regex),
                         _as_list(stderr_excludes), stderr_ignorecase)
    for v in _as_list(compile_stderr_excludes):
        args += ["--compile-stderr-excludes", _shq(v)]
    # The runner applies --stderr-ignorecase to the compile check as well, so
    # it must be passed when only compile_stderr_excludes is given.
    if stderr_ignorecase and compile_stderr_excludes and "--stderr-ignorecase" not in args:
        args.append("--stderr-ignorecase")
    if gooflags:
        args += ["--gooflags", gooflags]

    sh_test(
        name = name,
        srcs = [_RUNNER],
        args = args,
        data = data,
        size = size,
        tags = tags,
    )

def goo_probe(name, src, expected, exit_code = None, stderr_contains = None,
              gooflags = None, timeout_s = 10, size = "small", tags = [],
              extra_data = [], compile_timeout_s = None):
    """Compile a fixture, run it, and diff stdout against `expected`.

    timeout_s bounds the program run. compile_timeout_s bounds the compile and
    is passed to the runner only when set. When it is unset the runner uses
    its default of 30 s (tools/run_probe.sh). A compile that hangs fails with "compiler hung".
    """
    _probe(name, src, expected, exit_code, None, stderr_contains,
           gooflags, timeout_s, size, tags, extra_data,
           compile_timeout_s = compile_timeout_s)

def goo_expect_probe(name, src, exit_code = None, stdout_contains = None,
                     stderr_contains = None, expected = None, gooflags = None,
                     timeout_s = 10, size = "small", tags = [], extra_data = [],
                     stderr_ignorecase = False, stdout_equals = None,
                     stderr_regex = None, stderr_excludes = None,
                     exit_nonzero = False, stdout_not = None,
                     compile_stderr_excludes = None, compile_timeout_s = None):
    """Compile a fixture and assert an exit code and/or a diagnostic.

    At least one assertion is required. The runner refuses a probe with none,
    because it would compile, run and report PASS while checking nothing.

    stderr_contains, stderr_regex and stderr_excludes each take one string or
    a list of strings (all must hold). The flags are described at the top of
    tools/run_probe.sh:
      stdout_equals    stdout is this text plus exactly one newline
      stderr_regex     extended regex on stderr; stderr_ignorecase applies
      stderr_excludes  fixed strings that stderr must NOT contain
      exit_nonzero     the run exits non-zero, not 124, below 128; not with
                       exit_code
      compile_stderr_excludes
                       fixed strings (one string or a list) that the COMPILE
                       stderr must NOT contain. Every other stderr_* value
                       is checked on the stderr of the program run.
                       stderr_ignorecase applies to it. It is not an
                       assertion on its own, and it is refused with
                       stdout_not
      stdout_not       passes if the compile fails or the output is not this
                       text; it is its own mode and takes no other assertion
      compile_timeout_s
                       seconds the COMPILE may take. Passed to the runner
                       only when set (runner default 30 s); timeout_s bounds
                       the run alone. A hung
                       compile fails with "compiler hung" in every mode
    """
    if exit_code != None and exit_nonzero:
        fail("goo_expect_probe(%s): exit_code and exit_nonzero conflict" % name)
    if stdout_not and (exit_code != None or exit_nonzero or stdout_contains or
                       stdout_equals or expected or stderr_contains or
                       stderr_regex or stderr_excludes):
        fail("goo_expect_probe(%s): stdout_not takes no other assertion" % name)
    if stdout_not and compile_stderr_excludes:
        fail("goo_expect_probe(%s): stdout_not and compile_stderr_excludes conflict" % name)
    if (exit_code == None and not exit_nonzero and not stdout_contains and
        not stderr_contains and not expected and not stdout_equals and
        not stderr_regex and not stderr_excludes and not stdout_not):
        fail("goo_expect_probe(%s) asserts nothing" % name)
    _probe(name, src, expected, exit_code, stdout_contains, stderr_contains,
           gooflags, timeout_s, size, tags, extra_data, stderr_ignorecase,
           stdout_equals, stderr_regex, stderr_excludes, exit_nonzero,
           stdout_not, compile_stderr_excludes, compile_timeout_s)

def goo_reject_probe(name, src, stderr_contains = None, gooflags = None,
                     timeout_s = 10, size = "small", tags = [], extra_data = [],
                     stderr_ignorecase = False, stderr_regex = None,
                     stderr_excludes = None, reject_only = False,
                     reason = None, compile_timeout_s = None):
    """A fixture the compiler must REJECT, cleanly and with a named diagnostic.

    Four assertions, and the fourth is why this is not just an exit-code check:
    the compile must fail, no binary may be emitted, the named diagnostic must
    appear, and stderr must NOT carry "Module verification failed" or
    "LLVM ERROR" -- which would mean invalid IR reached the verifier instead of
    the compiler producing a diagnostic. Both give a non-zero exit, and only
    one of them is the language behaving correctly.

    A diagnostic is mandatory: stderr_contains (one string or a list) or
    stderr_regex. "The compile failed" is also satisfied by a crash, a missing
    file, or a typo in the fixture name. stderr_excludes adds strings that
    stderr must NOT contain, and does not count as naming a diagnostic.

    reject_only = True is the one exception, for a recipe that itself names no
    diagnostic. It keeps the other assertions (the compile fails with a
    non-zero exit below 128, no binary, no verifier noise) and needs a
    non-empty `reason` that says why no diagnostic is named. It cannot be
    combined with a stderr_* assertion, and `reason` is refused without it.

    compile_timeout_s (optional) bounds the compile; the runner fails a hung
    compile with "compiler hung", never as a rejection. It is passed only when
    set. The runner default is 30 s.
    """
    contains = _as_list(stderr_contains)
    regex = _as_list(stderr_regex)
    excludes = _as_list(stderr_excludes)
    if reject_only:
        if not reason or not reason.strip():
            fail("goo_reject_probe(%s): reject_only needs a non-empty reason" % name)
        if contains or regex or excludes:
            fail("goo_reject_probe(%s): reject_only names no diagnostic, so it takes no stderr_* value" % name)
    else:
        if reason:
            fail("goo_reject_probe(%s): reason is only for reject_only" % name)
        if not contains and not regex:
            fail("goo_reject_probe(%s) needs stderr_contains or stderr_regex" % name)
    _check_compile_timeout(name, compile_timeout_s, timeout_s, size)
    sh_test(
        name = name,
        srcs = [_RUNNER],
        args = [
            "--compiler", "$(rootpath %s)" % _COMPILER,
            "--archive", "$(rootpath %s)" % _ARCHIVE,
            "--src", "$(rootpath %s)" % src,
            "--timeout", str(timeout_s),
            "--reject",
        ] + (["--reject-only", "--reason", _shq(reason)] if reject_only else [])
          + _stderr_args(contains, regex, excludes, stderr_ignorecase)
          + (["--compile-timeout", str(compile_timeout_s)] if compile_timeout_s != None else [])
          + (["--gooflags", gooflags] if gooflags else []),
        data = [src, _COMPILER, _ARCHIVE, "//goostd:files"] + extra_data,
        size = size,
        tags = tags,
    )


def goo_script_probe(name, script, data = [], size = "medium", tags = [],
                     needs_compiler = True, needs_cc = False, args = [],
                     env = {}, plain_runtime = False):
    """Run one of the Makefile's script-backed probe gates under Bazel.

    Task 14. These 29 gates are whole shell scripts, not fixture declarations,
    so there is nothing to parse and nothing to generate -- the script IS the
    assertion. What they need is a way to be told where the compiler is: each
    derives `<script-dir>/../bin/goo`, which does not exist in the sandbox.

    The contract is one variable. COMPILER names the binary; the compiler then
    finds its own archive through GOO_RUNTIME, and its stdlib through the
    resolver's working-directory tier, which finds ./goostd in the runfiles
    root. Scripts that touch no compiler pass needs_compiler = False and take
    neither.

    needs_cc = True is a SEPARATE compiler: these gates compile small C
    fixtures with the compiler the Makefile would use
    (`CC_PROBE="$(CC)"`, Makefile:4633), which is the HOST gcc. The macro
    sets no CC_PROBE: it comes from `--test_env=CC_PROBE=...`, which .bazelrc
    sets to /usr/bin/gcc and CI overrides with /usr/bin/gcc-14 (the runner's
    gcc-13 rejects -std=c23).

    Not Bazel's `$(CC)`, and that is measured (2026-11-28). Since plan step
    12a the default toolchain is the downloaded clang, and its `$(CC)` is
    `external/toolchains_llvm++llvm+llvm_toolchain/bin/cc_wrapper.sh`, a path
    relative to the execroot that does not exist in a test's runfiles: all
    five needs_cc probes failed with "No such file or directory". And
    goo_testcase_probe reads gcov notes, which GNU gcov cannot read from
    clang. `-std=c23` matches the recipes' `CSTD_PROBE`.

    Under --config=asan and --config=ubsan the runtime archive has sanitizer
    code, and a host gcc cannot link it. So a needs_cc target then gets
    CC_PROBE = the pinned clang with the sanitizer flag (//tools/san:cc_wrapper).
    The `env` of a target wins over --test_env (measured 2026-12-23).

    plain_runtime = True gives the script the bare compiler and an archive with
    no sanitizer code in src/runtime under every config. It is for a script that tests the
    compiler's default linker, copies the compiler to another place, links the
    archive with gcc, or measures the memory of a program. Such a script says
    nothing about src/runtime under a sanitizer, so give a reason beside it.

    args is passed straight through to sh_test. The make gates for
    goo_check and goo_testcase run their script TWICE, the second time with
    --self-test, and the self-test is the teeth -- so it gets a target of
    its own rather than being folded into the first run.

    env is merged INTO the computed env after the contract variables above,
    so a target can add its own. One probe (ast_free_leak) needs the
    generated parser's path, which differs between make and Bazel, and
    $(rootpath) is the only honest way to name a generated file.

    GOO_PROBE_NO_SKIP is set for every probe, with or without a compiler. A
    script that cannot find its tool (valgrind, for instance) prints SKIPPED
    and exits 0 under make, where .github/workflows/tests.yml greps the log
    for that line and fails the job. A Bazel test log is read by nobody, so
    under Bazel the skip must be the failure itself: a script that honours the
    variable turns that branch into a FAIL and a non-zero exit instead.
    """
    computed_env = {"GOO_PROBE_NO_SKIP": "1"}
    probe_data = list(data)
    compiler = _PLAIN_COMPILER if plain_runtime else _COMPILER
    archive = _PLAIN_ARCHIVE if plain_runtime else _ARCHIVE
    if needs_compiler:
        # GOOROOT is deliberately NOT set. It names a DIRECTORY, and
        # //goostd:files is a filegroup that $(rootpath) refuses to expand.
        # A probe that imports a vendored package instead adds //goostd:files
        # to its own `data`: the compiler's last resolver tier is ./goostd
        # relative to the working directory, which under Bazel is the
        # runfiles root, so the filegroup being present there is enough.
        computed_env["COMPILER"] = "$(rootpath %s)" % compiler
        computed_env["GOO_RUNTIME"] = "$(rootpath %s)" % archive
        # Fixtures too: these scripts open examples/<name>.goo by NAME, so
        # there is no per-target edge to declare and no way to know which
        # script wants which without auditing 597 files.
        probe_data += [compiler, archive, "//examples:all_fixtures"]

    toolchains = []
    san_env = {}
    if needs_cc:
        computed_env["CSTD_PROBE"] = "-std=c23"
        san_env = {"CC_PROBE": "$(rootpath %s)" % _SAN_CC}

    # The caller's own env is layered on last, so a target can name a
    # variable the contract above does not know about (PARSER_TAB_C, for
    # instance) without having to duplicate COMPILER/GOO_RUNTIME/CC_PROBE.
    # A silent .update() would let a caller overwrite a contract value
    # instead -- COMPILER, say -- with no error, so refuse the collision
    # instead of resolving it in the caller's favour.
    for key in env:
        if key in computed_env or key in san_env:
            fail("goo_script_probe(%s): env cannot override contract key %s" % (name, key))
    computed_env.update(env)

    if san_env:
        computed_env = computed_env | select({
            "//tools/san:asan": san_env,
            "//tools/san:ubsan": san_env,
            "//conditions:default": {},
        })
        probe_data = probe_data + select({
            "//tools/san:asan": [_SAN_CC],
            "//tools/san:ubsan": [_SAN_CC],
            "//conditions:default": [],
        })

    sh_test(
        name = name,
        srcs = [script],
        args = args,
        data = probe_data,
        env = computed_env,
        size = size,
        tags = tags,
        toolchains = toolchains,
    )


# ---------------------------------------------------------------------------
# Whole-corpus runs, as one build action for each fixture.
#
# Task 5. A whole-corpus gate (program-dump-probe, superset-probe) used to be
# one shell loop. Here the EXPENSIVE part of each fixture -- a compile or a
# dump -- is its own Bazel action, so Bazel runs the fixtures in parallel and
# caches each by its own inputs. A gate's own test then takes every result
# file as `data` and makes every check of the loop, the totals included
# (see the `--aggregate` mode of each script). It is deliberately NOT a
# sharded test: the ratchet and the non-empty rule need the whole corpus.
#
# Only work that does not depend on timing goes into an action. A build
# action gets no test timeout, no TEST_TMPDIR and no --nocache_test_results
# re-run, so a run of an arbitrary program stays in the test. Each action
# that runs a program sets its own limit and records a timeout as a result,
# never as a failed action.
# ---------------------------------------------------------------------------

def _corpus_results_impl(ctx):
    by_path = {f.short_path: f for f in ctx.files.srcs}
    suffix = ctx.attr.suffix
    prefix = ctx.attr.strip_prefix
    inputs_common = ctx.files.extra_inputs + [ctx.file.compiler, ctx.file.archive, ctx.file.script]
    outputs = []
    for path in sorted(by_path):
        if not path.endswith(suffix):
            continue
        # A fixture is in the work list when it has the sibling file that the
        # gate's own list names (ls examples/*.expected.txt), or when its
        # path starts with the always-included prefix (the reject fixtures).
        # The test script recomputes the same list from the tree, so a
        # fixture that this filter drops makes the test fail by name.
        keep = not ctx.attr.sibling
        if ctx.attr.sibling and (path[:-len(suffix)] + ctx.attr.sibling) in by_path:
            keep = True
        for p in ctx.attr.always_prefixes:
            if path.startswith(p):
                keep = True
        if not keep:
            continue
        if not path.startswith(prefix):
            fail("%s is outside strip_prefix %s" % (path, prefix))
        rel = path[len(prefix):]
        outs = [ctx.actions.declare_file("%s/%s%s" % (ctx.label.name, rel, o)) for o in ctx.attr.out_suffixes]
        outputs += outs
        sidecars = [by_path[path[:-len(suffix)] + s] for s in ctx.attr.sidecars if (path[:-len(suffix)] + s) in by_path]
        ctx.actions.run(
            executable = ctx.file.script,
            arguments = ctx.attr.tool_args + [by_path[path].path] + [rel] + [o.path for o in outs],
            inputs = depset(
                [by_path[path]] + sidecars + inputs_common,
                transitive = [ctx.attr.compiler[DefaultInfo].default_runfiles.files],
            ),
            outputs = outs,
            env = {
                "COMPILER": ctx.file.compiler.path,
                "GOO_BIN": ctx.file.compiler.path,
                "GOO_RUNTIME": ctx.file.archive.path,
                # The leak report of a sanitized compiler is not a fixture
                # verdict (.bazelrc sets the same for tests).
                "ASAN_OPTIONS": "detect_leaks=0",
                # The compiler links with the host gcc (under asan and ubsan with
                # the pinned clang, //tools/san), and gcc finds its LTO
                # plugin relative to the path it was started by. Under
                # --config=hermetic the default PATH reaches it as /bin/gcc,
                # where the plugin is not found (measured 2026-12-01). The
                # tests pass the same PATH (.bazelrc, test:hermetic).
                "PATH": "/usr/bin:/usr/local/bin",
            },
            mnemonic = "GooCorpusFixture",
            progress_message = "%s %s" % (ctx.label.name, rel),
        )
    if not outputs:
        fail("%s: the work list is empty" % ctx.label)
    return [DefaultInfo(files = depset(outputs))]

_goo_corpus_results = rule(
    implementation = _corpus_results_impl,
    attrs = {
        "srcs": attr.label_list(allow_files = True, mandatory = True),
        "suffix": attr.string(mandatory = True),
        "sibling": attr.string(),
        "always_prefixes": attr.string_list(),
        "sidecars": attr.string_list(),
        "strip_prefix": attr.string(),
        "tool_args": attr.string_list(),
        "out_suffixes": attr.string_list(mandatory = True),
        "extra_inputs": attr.label_list(allow_files = True),
        "script": attr.label(allow_single_file = True, mandatory = True),
        "compiler": attr.label(allow_single_file = True, default = _COMPILER),
        "archive": attr.label(allow_single_file = True, default = _ARCHIVE),
    },
)

def goo_corpus_results(name, srcs, script, suffix, out_suffixes, sibling = "",
                       always_prefixes = [], sidecars = [], strip_prefix = "",
                       tool_args = [], extra_inputs = [], tags = []):
    """One action for each fixture of `srcs`; the result files are the outputs.

    The script is run as `script <tool_args...> <fixture> <rel> <out...>`.
    `rel` is the fixture's path without `strip_prefix`. Each output is
    `<name>/<rel><out_suffix>`. A script must exit 0 whatever the verdict
    and write the verdict to its first output.

    The target is `manual`: a wildcard build (the layering and sanitizer jobs
    build //... without running tests) must not run every fixture. It is
    built as a dependency of the gate's test.
    """
    _goo_corpus_results(
        name = name,
        srcs = srcs,
        script = script,
        suffix = suffix,
        out_suffixes = out_suffixes,
        sibling = sibling,
        always_prefixes = always_prefixes,
        sidecars = sidecars,
        strip_prefix = strip_prefix,
        tool_args = tool_args,
        extra_inputs = extra_inputs + ["//goostd:files"],
        tags = tags + ["manual"],
    )
