"""Planted defects: proof that a unit test finds a known defect.

goo_defect_tests() builds a test program again and again, each time with one defect in
one source file, and each build must fail for the reason that the defect names. The
changed file is a copy that a build action writes, so no defect touches the worktree,
all of them run at the same time, and Bazel caches each one.

The program names the source file itself. The linker takes a symbol from the objects of
the program first, so the copy wins over the library that holds the same file.
"""

load("@rules_cc//cc:defs.bzl", "cc_binary")
load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "PRELUDE_COPTS", "PRELUDE_DEPS", "goo_cc_test")

def _planted_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name + "/" + ctx.file.src.basename)
    args = ctx.actions.args()
    args.add("plant")
    args.add(ctx.file.src)
    args.add(out)
    args.add_all(ctx.attr.edits)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [ctx.file.src],
        outputs = [out],
        mnemonic = "PlantDefect",
        progress_message = "Planting the defect %{label}",
        use_default_shell_env = True,
    )
    return [DefaultInfo(files = depset([out]))]

_planted = rule(
    implementation = _planted_impl,
    attrs = {
        "edits": attr.string_list(mandatory = True, doc = "old, new, old, new, ..."),
        "src": attr.label(mandatory = True, allow_single_file = [".c"]),
        "_tool": attr.label(
            default = "//tools:defect.py",
            allow_single_file = True,
            executable = True,
            cfg = "exec",
        ),
    },
    doc = "A copy of `src` with each edit. The build fails if an old text does not occur exactly once.",
)

def defect(finds, *edits):
    """One planted defect.

    Args:
      finds: a part of the text of the check that must fail. If the defect stops the
        program, for example with a deadlock, a part of the text of the row that ran.
        It must name one check or row only.
      *edits: pairs (old, new). Each old text must occur exactly once in the source.
    """
    if not finds or not edits:
        fail("a defect needs the text of a check and an edit")
    if "'" in finds or "$" in finds:
        fail("the text of the check goes through the shell quoting of Bazel, so use a part without ' and $")
    return struct(finds = finds, edits = [text for edit in edits for text in edit])

def planted_source(name, src, edits):
    """A copy of the C file `src` with `edits` (old, new, old, new, ...), for a program that a
    gate builds with a known defect. No test and no normal build takes it by itself."""
    _planted(
        name = name,
        testonly = True,
        src = src,
        edits = edits,
        tags = ["manual"],
    )

def goo_defect_tests(name, program, src, defects, deps, copts, linkopts = [], local_defines = []):
    """A test for each defect, and the test <name>_control with the unchanged source.

    The control builds in the same way as the defects. Without it, a program that never
    works would look like a program that finds each defect.

    Args:
      name: the prefix of each test.
      program: the C file of the test, a suite of tests/unit/goo_check.h.
      src: the label of the source file that gets the defects.
      defects: a dict from a short name to a defect().
      deps: what `program` and `src` include, and the libraries to link.
      copts: the copts of the target that ships `src`. It has no default, because a copy
        with other flags is a proof about code that nobody runs.
      linkopts: as for a goo_cc_test.
      local_defines: as for a goo_cc_test.
    """

    # The copy is not in the directory of the source, where its own headers are.
    copts = copts + ["-iquote", native.package_relative_label(src).package]

    # The sanitizer lanes run the normal test, and a defect tells nothing new there.
    tags = ["nosan"]
    goo_cc_test(
        name = name + "_control",
        size = "small",
        srcs = [program, src],
        copts = copts,
        linkopts = linkopts,
        linkstatic = True,
        local_defines = local_defines,
        tags = tags,
        deps = deps,
    )
    for key, planted in defects.items():
        test = name + "_" + key
        _planted(
            name = test + "_src",
            testonly = True,
            src = src,
            edits = planted.edits,
            tags = ["manual"],
        )
        cc_binary(
            name = test + "_bin",
            testonly = True,
            srcs = [program, ":" + test + "_src"],
            # A defect can leave a variable with no use.
            copts = PRELUDE_COPTS + copts + ["-Wno-error"],
            linkopts = linkopts,
            linkstatic = True,
            local_defines = local_defines,
            tags = tags + ["manual"],
            deps = PRELUDE_DEPS + deps,
        )
        sh_test(
            name = test,
            size = "small",
            srcs = ["//tools:defect.py"],
            args = ["judge", "$(rootpath :%s_bin)" % test, "'%s'" % planted.finds],
            data = [":" + test + "_bin"],
            tags = tags,
        )
