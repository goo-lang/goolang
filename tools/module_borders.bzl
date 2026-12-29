"""The input of //tools:module_borders_test: each C target of //src, its object files and its deps.

tools/module_borders.py compares the deps with the symbols of the object files, and says why.
"""

GooBorderInfo = provider(
    doc = "The targets of //src below a target.",
    fields = {
        "entries": "depset of JSON strings: label, objects (runfiles paths) and deps (labels)",
        "objects": "depset of the object files",
    },
)

_DEPS = ["deps", "implementation_deps"]

# The archive rule of //src/runtime names its targets in srcs.
_EDGES = _DEPS + ["srcs"]

def _in_src(label):
    return label.workspace_name == "" and (label.package == "src" or label.package.startswith("src/"))

def _name(label):
    return "//%s:%s" % (label.package, label.name)

def _aspect_impl(target, ctx):
    deps = []
    for attr in _EDGES:
        value = getattr(ctx.rule.attr, attr, [])
        if type(value) == "list":
            deps += [d for d in value if type(d) == "Target" and GooBorderInfo in d]
    entries, objects = [], depset()
    if _in_src(ctx.label) and ctx.rule.kind in ("cc_library", "cc_binary"):
        objects = getattr(target[OutputGroupInfo], "compilation_outputs", depset())
        entries.append(json.encode({
            "label": _name(ctx.label),
            "objects": [f.short_path for f in objects.to_list()],
            "deps": [_name(d.label) for attr in _DEPS for d in getattr(ctx.rule.attr, attr, []) if _in_src(d.label)],
        }))
    return [GooBorderInfo(
        entries = depset(entries, transitive = [d[GooBorderInfo].entries for d in deps]),
        objects = depset(transitive = [objects] + [d[GooBorderInfo].objects for d in deps]),
    )]

goo_border_aspect = aspect(
    implementation = _aspect_impl,
    attr_aspects = _EDGES,
    doc = "The object files and the declared deps of each C target of //src.",
)

def _manifest_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name + ".json")
    entries = depset(transitive = [t[GooBorderInfo].entries for t in ctx.attr.targets])
    ctx.actions.write(out, "[\n" + ",\n".join(entries.to_list()) + "\n]\n")
    objects = depset(transitive = [t[GooBorderInfo].objects for t in ctx.attr.targets])
    return [DefaultInfo(
        files = depset([out]),
        runfiles = ctx.runfiles(files = [out], transitive_files = objects),
    )]

goo_border_manifest = rule(
    implementation = _manifest_impl,
    attrs = {"targets": attr.label_list(aspects = [goo_border_aspect], mandatory = True)},
    doc = "One JSON list with an entry for each C target of //src below `targets`.",
)
