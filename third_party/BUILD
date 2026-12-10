# The vendored NNG tarball is exported: the @nng repository rule reads it
# (third_party/nng/nng.bzl). The SPIN tarball is exported for :spin below and
# for the bootstrap probe. The other directories here have their own BUILD.
exports_files([
    "nng-1.12.0.tar.gz",
    "spin-6.5.2.tar.gz",
])

# The pristine Go sources that goostd/ is vendored from. vendor-drift-probe
# compares each vendored file with its copy here.
filegroup(
    name = "go_pristine",
    srcs = glob(["go1.27.4-src/**"]),
    visibility = ["//tests/probes:__pkg__"],
)

# The SPIN model checker (spin_deadlock_model_probe needs `spin -a`), built from
# the vendored tarball with no network read. CI installs no spin, and the
# hermetic test PATH does not hold ~/.local/bin, so a host spin is never the
# answer: the 2026-09-03 incident (scripts/spin_bootstrap.sh) is why.
#
# The sha256 is checked here as well as in scripts/spin_bootstrap.sh, because
# the build would otherwise compile whatever bytes the file holds. The flags
# are those of the script (SPIN_MAKE_CFLAGS): spin.y:1099 calls `free` with no
# <stdlib.h>, which gcc 14 and clang 16 and later reject by default. The
# compiler is the pinned toolchain's $(CC), not the host cc. YACC is
# `bison -y`, because a host `yacc` is not installed everywhere and bison is
# (the //src/parser/gen:bison genrule needs it too). The build runs in a
# directory next to the output, which the sandbox discards.
genrule(
    name = "spin",
    srcs = ["spin-6.5.2.tar.gz"],
    outs = ["spin_bin/spin"],
    cmd = """
set -eu
root=$$PWD
want=e46a3bd308c4cd213cc466a8aaecfd5cedc02241190f3cb9a1d1b87e5f37080a
got=$$(sha256sum $(SRCS) | cut -d' ' -f1)
if [ "$$got" != "$$want" ]; then
  echo "spin: tarball sha256 MISMATCH: expected $$want, got $$got" >&2
  exit 1
fi
work=$$root/$(@D)/spin-src
mkdir -p "$$work"
tar -xzf $(SRCS) -C "$$work" --strip-components=1
cd "$$work/Src"
# $(CC) is execroot-relative for the pinned toolchain and absolute under
# --config=host_cc (/usr/bin/gcc).
case "$(CC)" in /*) cc="$(CC)" ;; *) cc="$$root/$(CC)" ;; esac
make CC="$$cc" YACC="bison -y" \
  CFLAGS="-O2 -DNXT -Wall -pedantic -Wno-error=implicit-function-declaration" \
  >"$$work/make.log" 2>&1 || { cat "$$work/make.log" >&2; exit 1; }
cp spin "$$root/$@"
""",
    message = "Building spin from the vendored tarball",
    # `toolchains` gives the $(CC) make variable. `tools` makes the compiler's
    # files inputs of the action, so the sandbox holds them.
    tools = ["@bazel_tools//tools/cpp:current_cc_toolchain"],
    toolchains = ["@bazel_tools//tools/cpp:current_cc_toolchain"],
    visibility = ["//tests/probes:__pkg__"],
)
