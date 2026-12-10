"""The LLVM C API, in two forms. //third_party/llvm:llvm_c selects one.

@llvm_hermetic (THE DEFAULT). The C API of the LLVM distribution that
toolchains_llvm downloads for the C toolchain (MODULE.bazel, LLVM 23.1.5).
The compiler, the linker, the headers and the static libraries are one
download, so they agree on one LLVM version on every machine. This rule runs
the DOWNLOADED llvm-config and never the host one.

@llvm_host (--config=host_cc only). The host llvm-config, as Makefile:61 reads
it, kept for comparison runs. It is the only rule here that reads host state.

The headers are SYMLINKED into each repository rather than referenced by an
absolute -isystem path. Verified 2026-08-25: the absolute form fails with
"The include path ... references a path outside of the execution root", so
the symlink is load-bearing, not a style choice.
"""

# --- @llvm_host ------------------------------------------------------------
#
# The version check is a FLOOR, not an equality. Ubuntu 24.04's llvm-dev ships
# a VERSIONED binary (llvm-config-18) and no unversioned one, while a
# workstation can have any newer release as `llvm-config`. A floor keeps the
# property that matters -- a missing or too-old LLVM stops the build loudly.
_DEFAULT_MIN_MAJOR = 18

# Searched in order when GOO_LLVM_CONFIG is unset. The unversioned name first,
# then newest to oldest, mirroring how Makefile:61 probes.
_CANDIDATES = [
    "llvm-config",
    "llvm-config-23",
    "llvm-config-22",
    "llvm-config-21",
    "llvm-config-20",
    "llvm-config-19",
    "llvm-config-18",
]

def _run(rctx, args):
    res = rctx.execute(args)
    if res.return_code != 0:
        fail("llvm-config failed: {} -> {}".format(args, res.stderr))
    return res.stdout.strip()

def _find_host_llvm_config(rctx):
    explicit = rctx.getenv("GOO_LLVM_CONFIG", "")
    if explicit:
        found = rctx.path(explicit)
        if not found.exists:
            fail("GOO_LLVM_CONFIG points at {}, which does not exist".format(explicit))
        return found
    for name in _CANDIDATES:
        found = rctx.which(name)
        if found != None:
            return found
    fail(
        "no llvm-config on PATH. Looked for: {}. ".format(", ".join(_CANDIDATES)) +
        "Set GOO_LLVM_CONFIG to an explicit path, or install llvm-dev. " +
        "Only --config=host_cc needs it; the default build uses the downloaded LLVM.",
    )

def _major(version):
    head = version.split(".")[0]
    if not head.isdigit():
        fail("cannot read a major version out of llvm-config --version: " + version)
    return int(head)

def _llvm_host_impl(rctx):
    cfg = _find_host_llvm_config(rctx)

    # The rule's `environ` covers the PATH string, not what sits at the path
    # it finds. A llvm-config upgraded in place (same path, new version) would
    # leave the cached repository, and its headers and libs, stale. Watching
    # the file re-runs the rule when its content changes (spec 6.4, I3).
    rctx.watch(cfg)

    version = _run(rctx, [cfg, "--version"])
    floor = int(rctx.getenv("GOO_LLVM_MIN_MAJOR", str(_DEFAULT_MIN_MAJOR)))
    if _major(version) < floor:
        fail("goolang requires LLVM {} or newer, {} reports {}".format(
            floor,
            cfg,
            version,
        ))

    includedir = _run(rctx, [cfg, "--includedir"])
    libdir = _run(rctx, [cfg, "--libdir"])
    libs = _run(rctx, [cfg, "--libs", "core"]).split(" ")

    rctx.symlink(includedir, "include")
    rctx.file("VERSION", version + "\n")
    rctx.file("BUILD", '''load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "llvm_c",
    hdrs = glob(["include/**/*.h"]),
    includes = ["include"],
    linkopts = {linkopts},
    visibility = ["//visibility:public"],
)

exports_files(["VERSION"])
'''.format(linkopts = repr(["-L" + libdir] + libs)))

llvm_host_repo = repository_rule(
    implementation = _llvm_host_impl,
    local = True,
    environ = [
        "GOO_LLVM_CONFIG",
        "GOO_LLVM_MIN_MAJOR",
        "PATH",
    ],
    doc = "The host llvm-config's C API, for --config=host_cc. Asserts a version floor.",
)

# --- @llvm_hermetic ----------------------------------------------------------

# Libraries the LLVM archives need that the distribution does not hold. They
# come from the sysroot (@llvm_sysroot, step 12b), and libstdc++, zlib, zstd and
# libgcc are linked STATICALLY from it: the flags sit in the linkopts of this
# library, because a flag on `goo` comes too late on the link line. libc, libm,
# librt, libdl and libpthread stay dynamic (a static glibc breaks dlopen and
# NSS). The binary then needs libm, libc and the loader only, and glibc 2.38.
# `llvm-config --system-libs` is NOT used: for this release it prints the
# release machine's absolute /usr/lib/x86_64-linux-gnu/libzstd.a and -lxml2,
# and neither is right here (no archive links WindowsManifest, the only xml2
# user). -lstdc++: the archives were built against libstdc++ (std::_Rb_tree_*
# references). Makefile LLVM_STATIC_SYSLIBS is a similar list, for the legacy
# build, which uses the host libraries.
_SYSTEM_LIBS = [
    "-static-libgcc",
    "-Wl,-Bstatic",
    "-lstdc++",
    "-lz",
    "-lzstd",
    "-Wl,-Bdynamic",
    "-lrt",
    "-ldl",
    "-lm",
    "-lpthread",
]

def _read_components(rctx):
    """The llvm-config components, one for each line, from components.txt."""
    text = rctx.read(Label("//third_party/llvm:components.txt"))
    out = []
    for line in text.splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            out.append(line)
    if not out:
        fail("third_party/llvm/components.txt names no component")
    return out

def _archives(rctx, cfg, components):
    """The static archives, in link order, as the DOWNLOADED llvm-config gives them."""
    mode = _run(rctx, [cfg, "--shared-mode"])
    if mode != "static":
        fail("{} reports --shared-mode {}, not static; the archive list would be wrong".format(cfg, mode))
    out = _run(rctx, [cfg, "--link-static", "--libs"] + components)
    names = []
    for tok in out.split(" "):
        if not tok:
            continue
        if not tok.startswith("-lLLVM"):
            fail("unexpected token '{}' in `llvm-config --link-static --libs`: {}".format(tok, out))
        names.append(tok[2:])
    if not names:
        fail("`llvm-config --link-static --libs {}` printed no archive".format(" ".join(components)))
    return names

def _llvm_hermetic_impl(rctx):
    # A dependency on the download: if toolchains_llvm fetches a different
    # LLVM, this rule runs again.
    root = rctx.path(Label("@llvm_toolchain_llvm//:BUILD.bazel")).dirname
    cfg = root.get_child("bin").get_child("llvm-config")
    if not cfg.exists:
        fail("the LLVM download has no bin/llvm-config at {}".format(cfg))

    version = _run(rctx, [cfg, "--version"])
    libdir = rctx.path(_run(rctx, [cfg, "--libdir"]))
    names = _archives(rctx, cfg, _read_components(rctx))

    rctx.symlink(root.get_child("include"), "include")
    for name in names:
        src = libdir.get_child("lib" + name + ".a")
        if not src.exists:
            fail("llvm-config names {}, which is not in {}".format(src, libdir))
        rctx.symlink(src, "lib/lib" + name + ".a")
    rctx.file("VERSION", version + "\n")

    # One archive name for each line, in llvm-config's order, so a person can
    # read what this rule derived without running it.
    rctx.file("ARCHIVES", "\n".join(names) + "\n")

    rctx.file("BUILD", '''load("@rules_cc//cc:defs.bzl", "cc_library")

# The archives and their order come from `{cfg} --link-static --libs` over
# //third_party/llvm:components.txt, run by this repository rule.
cc_library(
    name = "llvm_c",
    # *.def and *.inc: llvm-c/Target.h includes llvm/Config/Targets.def.
    # Without them the compile could take that file from a host /usr/include.
    hdrs = glob(["include/**/*.h", "include/**/*.def", "include/**/*.inc"]),
    includes = ["include"],
    srcs = {srcs},
    linkopts = {linkopts},
    visibility = ["//visibility:public"],
)

exports_files(["VERSION", "ARCHIVES"])
'''.format(
        cfg = "llvm-config " + version,
        srcs = repr(["lib/lib" + n + ".a" for n in names]),
        linkopts = repr(_SYSTEM_LIBS),
    ))

llvm_hermetic_repo = repository_rule(
    implementation = _llvm_hermetic_impl,
    doc = "C API of the LLVM distribution inside @llvm_toolchain_llvm, from its own llvm-config.",
)
