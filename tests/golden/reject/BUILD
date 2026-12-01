# The reject fixtures, as data for program-dump-probe. `goo` is the work list;
# `files` adds each fixture's .err.txt sidecar (the golden rejection text);
# `subpackages` is the source of the multi-file fixtures that import
# "./hygienepkg" and the like, which the compiler resolves from the fixture's
# own directory.
filegroup(
    name = "goo",
    srcs = glob(["*.goo"]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "files",
    srcs = glob([
        "*.goo",
        "*.err.txt",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "subpackages",
    srcs = glob(["*/**"]),
    visibility = ["//tests/probes:__pkg__"],
)
