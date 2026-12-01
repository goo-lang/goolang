# Only the vendored NNG tarball is exported: the @nng repository rule reads it
# (third_party/nng/nng.bzl). The other directories here have their own BUILD.
exports_files(["nng-1.12.0.tar.gz"])

# The pristine Go sources that goostd/ is vendored from. vendor-drift-probe
# compares each vendored file with its copy here.
filegroup(
    name = "go_pristine",
    srcs = glob(["go1.27.4-src/**"]),
    visibility = ["//tests/probes:__pkg__"],
)
