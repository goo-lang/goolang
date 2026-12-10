"""The valgrind family on the compile/run split (Task 7, spec D10).

A valgrind gate measures a COMPILED PROGRAM. Its compile is a build action and
its measurement is a test, so a compiler change that leaves a binary
byte-identical leaves the verdict cached (the rule of tools/goo_fixture.bzl).

goo_valgrind_probe is one sh_test. It takes the built binaries as `data` and
does NOT list the compiler. The script finds each binary through the
environment variable PREBUILT_<key> (scripts/prebuilt_fixture.sh), the same
script that Make runs after it compiles by itself.

A gate that runs the compiler ITSELF under valgrind cannot use the split
(ruling R38): it stays a goo_script_probe with the compiler in data. No gate
of this family does that today (see task-7a-report.md).

Tags, on every target of the family:
  cpu:2             valgrind is slow and timing-sensitive (plan, Task 7).
  requires-valgrind the host tool the test needs. A missing valgrind FAILS the
                    test: GOO_PROBE_NO_SKIP=1 turns the SKIPPED branch of each
                    script into a FAIL (stage 0 PR D, tools/goo_probe.bzl).
  nosan             a sanitizer leg instruments the compiler, which this test
                    never runs, and installs no valgrind.
"""

load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:goo_fixture.bzl", "goo_fixture_build")

# The three build modes of scripts/prebuilt_fixture.sh.
_MODE_ENV = {
    "off": {"GOO_ARC_RELEASE": "0"},
    "on": {},
    "debug": {"GOO_ARC_DEBUG": "1"},
}

def goo_valgrind_probe(name, script, fixtures = {}, prebuilt = {}, data = [],
                       env = {}, args = [], size = "medium", tags = [],
                       prebuilt_dir = None):
    """One valgrind gate: build actions plus one test.

    fixtures: key -> (src label, mode, gooflags). One goo_fixture_build is made
        in this package for each, named NAME_KEY, and the test gets
        PREBUILT_KEY = its binary.
    prebuilt: key -> label of a goo_fixture_build made elsewhere. The test gets
        PREBUILT_KEY = its binary.
    prebuilt_dir: a package directory that holds KEY.bin, KEY.compile_exit and
        KEY.compile_stderr for every key the script asks for (the script then
        takes PREBUILT_DIR). `data` must carry those files.
    """
    test_data = list(data)
    test_env = {"GOO_PROBE_NO_SKIP": "1"}

    # A key in both dicts would build one binary and test the other: the
    # fixtures loop below overwrites the prebuilt entry without a word.
    for key in fixtures:
        if key in prebuilt:
            fail("goo_valgrind_probe(%s): key '%s' is in both fixtures and prebuilt" % (name, key))
    for key, spec in fixtures.items():
        src, mode, flags = spec
        if mode not in _MODE_ENV:
            fail("goo_valgrind_probe(%s): unknown mode '%s'" % (name, mode))
        build = "%s_%s" % (name, key)
        goo_fixture_build(
            name = build,
            src = src,
            gooflags = flags,
            compile_env = _MODE_ENV[mode],
            tags = ["manual"],
        )
        prebuilt = dict(prebuilt, **{key: ":" + build})
        if src not in test_data:
            test_data.append(src)
    for key, label in prebuilt.items():
        test_env["PREBUILT_" + key] = "$(rootpath %s.bin)" % label
        test_data += [label + ".bin", label + ".compile_exit", label + ".compile_stderr"]
    if prebuilt_dir:
        test_env["PREBUILT_DIR"] = prebuilt_dir
    for k in env:
        if k in test_env:
            fail("goo_valgrind_probe(%s): env cannot override %s" % (name, k))
    test_env.update(env)
    sh_test(
        name = name,
        srcs = [script],
        args = args,
        data = test_data,
        env = test_env,
        size = size,
        tags = tags + ["cpu:2", "requires-valgrind", "nosan"],
    )
