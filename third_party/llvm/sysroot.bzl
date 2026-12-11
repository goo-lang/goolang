"""A glibc 2.39 sysroot built from pinned Ubuntu 24.04 (noble) packages.

Why not a published sysroot archive: none was found for x86_64 with glibc 2.34
or later, libstdc++ with GLIBCXX_3.4.29 and zlib/zstd. Chromium's sysroots are
Debian bullseye (glibc 2.31, gcc 10); the toolchains_llvm tests use stretch.

Each .deb comes from snapshot.ubuntu.com at ONE timestamp (sysroot_lock.bzl),
which keeps old files, and is pinned by the sha256 of its Packages index entry.
There is no tarball and no script to run: Bazel extracts the packages itself,
so the repository content is a pure function of the lock file.
"""

load(":sysroot_lock.bzl", "PACKAGES", "SNAPSHOT")

def _sysroot_impl(rctx):
    for name in sorted(PACKAGES.keys()):
        p = PACKAGES[name]
        # type = "deb" unpacks the ar container only, so data.tar.* is a
        # second step. One directory per package keeps the members apart.
        rctx.download_and_extract(
            url = SNAPSHOT + p.path,
            sha256 = p.sha256,
            type = "deb",
            output = "debs/" + name,
        )
        rctx.extract(archive = "debs/" + name + "/data.tar.zst", output = "sysroot")
    rctx.delete("debs")

    # libgcc-13-dev ships libasan.so, libtsan.so and others as symlinks into
    # packages that this sysroot does not hold. Bazel refuses a dangling
    # symlink among the inputs of an action ("file type ... is not supported"),
    # and the filegroup below names the whole tree. Measured 2026-11-28.
    # Sanitizer runtimes come from the LLVM download, not from these links.
    res = rctx.execute(["find", "sysroot", "-xtype", "l", "-delete"])
    if res.return_code != 0:
        fail("find could not remove the dangling symlinks: " + res.stderr)

    # Ubuntu is usr-merged and the packages carry only /usr. libc.so is a
    # linker script that names /lib/x86_64-linux-gnu/..., so the sysroot needs
    # the merged-usr symlinks that the base-files package would give.
    rctx.symlink("sysroot/usr/lib", "sysroot/lib")
    rctx.symlink("sysroot/usr/lib64", "sysroot/lib64")
    rctx.file("sysroot/BUILD.bazel", """filegroup(
    name = "sysroot",
    srcs = ["."],
    visibility = ["//visibility:public"],
)
""")

ubuntu_noble_sysroot = repository_rule(
    implementation = _sysroot_impl,
    doc = "glibc 2.39 sysroot from pinned snapshot.ubuntu.com packages.",
)
