# Source trees that unit tests read from the working directory.
# tests/package/resolver_probe.c sets GOOROOT=tests/fixtures and resolves
# packages under tests/fixtures/goostd and tests/fixtures/localsrc. A glob does
# not cross a package boundary, so this package names them.
filegroup(
    name = "files",
    srcs = glob(["**/*.go"]),
    visibility = ["//tests/package:__pkg__"],
)
