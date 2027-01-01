"""The compiler version: the ONE place it is written down.

GOO_VERSION below is the version both builds stamp into bin/goo:

  Make   reads this line with sed (the Makefile's GOO_VERSION) and passes
         -DGOO_VERSION to its own link of the compiler, and
         --//src/compiler:version to Bazel.
  Bazel  takes it as the default of the build setting //src/compiler:version,
         which the goo binary reads as the make variable $(GOO_VERSION).

A release overrides it in one place: `make GOO_VERSION=0.2.0 lexer`, which
reaches Bazel as --//src/compiler:version=0.2.0. A plain `bazel build` gets the
default below. src/compiler/options.c has no fallback literal, so a build that
forgets the define fails to compile instead of printing a stale version.

Keep the GOO_VERSION line in exactly this form, `GOO_VERSION = "x.y.z"`. The
Makefile reads it with a fixed pattern and refuses an empty match.
"""

GOO_VERSION = "0.1.0"

# A version reaches a C string literal and a shell command line. Only these
# characters are safe in both, so any other one is refused rather than escaped.
_ALLOWED = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.+-_~"

def _goo_version_flag_impl(ctx):
    value = ctx.build_setting_value
    if not value:
        fail("//src/compiler:version is empty; set a version such as 0.1.0")
    for c in value.elems():
        if c not in _ALLOWED:
            fail("//src/compiler:version '%s' has the character '%s'; use only [0-9A-Za-z.+-_~]" % (value, c))
    return [platform_common.TemplateVariableInfo({"GOO_VERSION": value})]

goo_version_flag = rule(
    implementation = _goo_version_flag_impl,
    build_setting = config.string(flag = True),
    doc = "The compiler version, exposed as the make variable $(GOO_VERSION).",
)
