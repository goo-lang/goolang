# The programs of freestanding_probe: a Goo package with no main, the C program that calls
# it, and the programs that --target refuses.
filegroup(
    name = "fixtures",
    srcs = [
        "bits/bits.goo",
        "caller.c",
        "expected.txt",
        "frames.goo",
        "linux.h",
        "symbols.txt",
    ] + glob(["refuse/**/*.goo"]),
    visibility = ["//tests/probes:__pkg__"],
)

exports_files(
    ["frames.goo"],
    visibility = ["//tests/probes:__pkg__"],
)
