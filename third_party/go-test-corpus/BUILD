# The pinned Go test corpus that superset-probe measures bin/goo against.
# `programs` is the work list (every .go program); `files` adds the .out files
# that level 3 compares against. The package holds no other file, so the
# tree is exactly what the probe's own `find ... -name '*.go'` sees.
filegroup(
    name = "programs",
    srcs = glob(["go1.27.4/**/*.go"]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "files",
    srcs = glob([
        "go1.27.4/**/*.go",
        "go1.27.4/**/*.out",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)
