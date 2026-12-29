#!/usr/bin/env bash
# package_toolchain.sh <outdir> — stage a self-contained Goo toolchain and tar it.
#
# The layout is NOT invented here. It is the one the compiler already looks for:
# goo_gooroot_dir() probes <exe-dir>/../lib/goostd, and goo_runtime_archive_path()
# probes <exe-dir>/../lib/libgoo_runtime.a. So a tree of
#
#     <root>/bin/goo
#     <root>/lib/goostd/<pkg>/...
#     <root>/lib/libgoo_runtime.a
#     <root>/lib/libgoo_runtime_sim.a
#     <root>/share/doc/goo/{LICENSE,README.md,licenses/}
#
# needs no environment variable and no wrapper. See ADR 0006.
#
# WHAT SHIPS IS NOT `cp -r goostd/`. goostd/ holds 15 directories and only 9 are
# standard library; the other six (cpkg, fwdref, pkgcheck, kinds, shapes, mypkg)
# are COMPILER TEST FIXTURES that each say so in their header comment. Shipping
# them would make `import "shapes"` resolve for a user. The real ones are
# named once, in tests/stdlib/goostd-packages.txt, and scripts/goostd_pkg_dirs.sh
# prints them.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

# Two modes, ONE definition of what a toolchain contains:
#   package_toolchain.sh <outdir>          -> a .tar.gz plus its .sha256
#   package_toolchain.sh --stage <prefix>  -> the same layout, written in place
# `make install` uses --stage, so an installed tree and a released tarball can
# never drift apart. That drift is exactly what left `make install` broken.
STAGE_ONLY=0
if [ "${1:-}" = "--stage" ]; then
	STAGE_ONLY=1
	PREFIX="${2:?usage: package_toolchain.sh --stage <prefix>}"
else
	OUT="${1:?usage: package_toolchain.sh <outdir> | --stage <prefix>}"
	mkdir -p "$OUT"
fi

# The Bazel probe passes the compiler and the archive it built; make and a
# person get the tree's own. Absolute, because the copies below run from
# wherever the caller stands. `make install` passes neither variable, and
# the Makefile has no global `export`, so a person's own exported
# GOO_RUNTIME would reach this script only if their shell, not make, is
# what exported it.
COMPILER="${COMPILER:-$ROOT/bin/goo}"
RUNTIME="${GOO_RUNTIME:-$ROOT/lib/libgoo_runtime.a}"
RUNTIME_SIM="${GOO_RUNTIME_SIM:-$ROOT/lib/libgoo_runtime_sim.a}"
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "$RUNTIME" in /*) ;; *) RUNTIME="$PWD/$RUNTIME" ;; esac
case "$RUNTIME_SIM" in /*) ;; *) RUNTIME_SIM="$PWD/$RUNTIME_SIM" ;; esac
for f in "$COMPILER" "$RUNTIME" "$RUNTIME_SIM"; do
	[ -f "$f" ] || { echo "package_toolchain: missing $f (run make first)" >&2; exit 1; }
done

# Single source of truth for the stdlib set. An empty extraction would silently
# ship a toolchain with no standard library, so it is a hard error.
PKGS="$("$ROOT/scripts/goostd_pkg_dirs.sh")" || { echo "package_toolchain: no stdlib ship list (goostd_pkg_dirs.sh failed)" >&2; exit 1; }

# Capture the WHOLE version token, not just digits and dots. A `[0-9.]*`
# pattern silently truncated "9.9.9-rc1" to "9.9.9", so a pre-release and its
# final would collide on one tarball name. Found by testing with a realistic
# pre-release string instead of a tidy one.
VERSION="$("$COMPILER" version 2>/dev/null | sed -n 's/^Goo Compiler v\([^ ]*\).*/\1/p' | head -1)"
[ -n "$VERSION" ] || { echo "package_toolchain: could not read the compiler version" >&2; exit 1; }
TRIPLE="$(uname -m)-unknown-linux-gnu"
NAME="goo-$VERSION-$TRIPLE"

STAGE="$(mktemp -d)"; trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/$NAME/bin" "$STAGE/$NAME/lib/goostd"
cp "$COMPILER" "$STAGE/$NAME/bin/goo"
cp "$RUNTIME"  "$STAGE/$NAME/lib/libgoo_runtime.a"
cp "$RUNTIME_SIM" "$STAGE/$NAME/lib/libgoo_runtime_sim.a"

count=0
for entry in $PKGS; do
	src="${entry#*:}"                      # "strings:goostd/strings" -> goostd/strings
	[ -d "$ROOT/$src" ] || { echo "package_toolchain: missing $src" >&2; exit 1; }
	# -L: a Bazel runfiles tree stages goostd's files as symlinks. Plain -r
	# copies a symlink AS a symlink, so the tarball would point back at this
	# machine's source tree instead of holding a copy. -L dereferences, so
	# the staged tree -- and everything packaged from it below -- holds
	# files. Measured: 0 of goostd's files are symlinks under make (`find
	# goostd -type l` is empty there), so this changes no byte of a
	# make-built release; it only fixes the Bazel-built one.
	# The destination keeps the path below goostd/ ("goostd/container/list" ->
	# lib/goostd/container/list), because the resolver joins the import path
	# "container/list" onto GOOROOT/goostd. A flat copy would land it at
	# lib/goostd/list and the packaged toolchain could not resolve it.
	dest="$STAGE/$NAME/lib/${src%/*}"
	mkdir -p "$dest"
	cp -rL "$ROOT/$src" "$dest/"
	count=$((count+1))
done
[ "$count" -ge 9 ] || { echo "package_toolchain: only $count stdlib packages staged" >&2; exit 1; }

# The licences. bin/goo holds LLVM, zlib and zstd, the runtime archive holds
# NNG, and lib/goostd holds source from Go. All but the zlib licence ask for their
# text in a binary copy, and a complete list is simpler to check.
DOC="$STAGE/$NAME/share/doc/goo"
mkdir -p "$DOC/licenses"
cp -L "$ROOT/LICENSE" "$ROOT/tools/release/README.md" "$DOC/"
cp -L "$ROOT"/third_party/licenses/*.txt "$ROOT/third_party/licenses/README.md" "$DOC/licenses/"

# The toolchain record, when a container build produced one (ADR 0006 wants a
# published artifact to name what built it). Absent on a native build.
[ -f /etc/goo-toolchain.txt ] && cp /etc/goo-toolchain.txt "$STAGE/$NAME/lib/goo-toolchain.txt"

if [ "$STAGE_ONLY" -eq 1 ]; then
	mkdir -p "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/share/doc"
	cp "$STAGE/$NAME/bin/goo" "$PREFIX/bin/goo"
	cp "$STAGE/$NAME/lib/libgoo_runtime.a" "$PREFIX/lib/libgoo_runtime.a"
	cp "$STAGE/$NAME/lib/libgoo_runtime_sim.a" "$PREFIX/lib/libgoo_runtime_sim.a"
	rm -rf "$PREFIX/lib/goostd"
	cp -r "$STAGE/$NAME/lib/goostd" "$PREFIX/lib/goostd"
	rm -rf "$PREFIX/share/doc/goo"
	cp -r "$DOC" "$PREFIX/share/doc/goo"
	[ -f "$STAGE/$NAME/lib/goo-toolchain.txt" ] && \
	    cp "$STAGE/$NAME/lib/goo-toolchain.txt" "$PREFIX/lib/goo-toolchain.txt"
	echo "installed: $PREFIX/bin/goo with $count stdlib packages at $PREFIX/lib/goostd"
	exit 0
fi

# Deterministic archive. Every one of these flags removes a source of
# difference: gzip stamps an mtime without -n, and tar records member order,
# mtime, uid and gid. The same class of defect that `ar` had before `ar -D`.
EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || echo 0)}"
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$EPOCH" \
    -cf - -C "$STAGE" "$NAME" | gzip -n > "$OUT/$NAME.tar.gz"

sha256sum "$OUT/$NAME.tar.gz" | awk '{print $1}' > "$OUT/$NAME.tar.gz.sha256"
echo "packaged: $OUT/$NAME.tar.gz ($count stdlib packages, $(wc -c < "$OUT/$NAME.tar.gz") bytes)"
