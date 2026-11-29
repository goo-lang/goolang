"""The @nng repository: the vendored NNG tarball, extracted, with an overlay BUILD.

No network. The tarball is third_party/nng-1.12.0.tar.gz in this repository.
The sha256 is checked here as well as in the Makefile (Makefile:154), because
Bazel would otherwise build whatever bytes the file holds.
"""

_NNG_SHA256 = "50b7264bd8f0901f7ebdf3ec7c48f4e23dd689bbe7b2917d9d8fad58ffd09e5c"

def _nng_repo_impl(rctx):
    tarball = rctx.path(rctx.attr.tarball)
    # A changed tarball re-runs this rule, so a bump cannot be missed.
    rctx.watch(tarball)

    got = rctx.execute(["sha256sum", str(tarball)])
    if got.return_code != 0:
        fail("nng: sha256sum failed: " + got.stderr)
    digest = got.stdout.split(" ")[0]
    if digest != _NNG_SHA256:
        fail("nng: tarball sha256 MISMATCH: expected %s, got %s" % (_NNG_SHA256, digest))

    rctx.extract(archive = tarball, strip_prefix = "nng-1.12.0")
    rctx.symlink(rctx.attr.build_file, "BUILD.bazel")

_nng_repo = repository_rule(
    implementation = _nng_repo_impl,
    attrs = {
        "build_file": attr.label(default = "//third_party/nng:nng.BUILD", allow_single_file = True),
        "tarball": attr.label(default = "//third_party:nng-1.12.0.tar.gz", allow_single_file = True),
    },
)

def _nng_ext_impl(_mctx):
    _nng_repo(name = "nng")

nng_ext = module_extension(implementation = _nng_ext_impl)
