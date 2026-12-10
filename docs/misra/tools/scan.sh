#!/usr/bin/env bash
# Run the cppcheck MISRA addon over the Goo compiler sources.
#
#   docs/misra/tools/scan.sh <output-file> [extra cppcheck args...] -- <files...>
#
# Prerequisite: a rule-text file built from your own licensed copy of
# MISRA C:2012, and a misra.json pointing at it. See docs/misra/tools/README.md.
#
# The flags mirror Makefile CFLAGS so cppcheck sees the same view the build
# does, minus -std=c23, which cppcheck does not support (its ceiling is c11).
set -u -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
CONFIG="${MISRA_JSON:-$HERE/misra.json}"
LLVM_INC="$(llvm-config --includedir 2>/dev/null || echo /usr/include)"

if [ ! -f "$CONFIG" ]; then
  echo "scan.sh: no addon config at $CONFIG" >&2
  echo "scan.sh: see docs/misra/tools/README.md; set MISRA_JSON to override" >&2
  exit 2
fi

OUT="$1"; shift

ARGS=(
  "--addon=$CONFIG"
  --std=c11
  --enable=style
  --inline-suppr
  --library=posix
  --library=gnu
  -I.
  -Iinclude
  "-I$LLVM_INC"
  -D_GNU_SOURCE
  -DLLVM_AVAILABLE=1
  # llvm-c/DataTypes.h stops with #error unless <stdint.h> has defined
  # UINT32_MAX and UINT32_C. gcc reads the real <stdint.h>; cppcheck does
  # not read system headers (missingIncludeSystem below), and its std.cfg
  # defines UINT32_MAX but not UINT32_C. The -D__STDC_*_MACROS flags from
  # llvm-config --cflags are already in each entry and do not help: the
  # header tests the macro, not the flag. Without this define, every unit
  # that includes an LLVM header (src/codegen/*.c, src/compiler/goo.c)
  # stopped at that #error and cppcheck analysed nothing in it. The value
  # is glibc's.
  '-DUINT32_C(c)=c ## U'
  # llvm-c/Visibility.h tests `defined(__has_attribute) && __has_attribute(
  # visibility)` when llvm/Config/llvm-config.h defines
  # LLVM_ENABLE_LLVM_C_EXPORT_ANNOTATIONS. cppcheck's preprocessor has no
  # __has_attribute, so with the LLVM 23.1.5 download's headers (plan step
  # 12a) the #elif was a syntaxError that stopped the unit (measured
  # 2026-11-28). Fedora's host headers define the same macro and did not
  # fail; the reason was not found (its llvm-config.h is a wrapper over
  # llvm-config-x86_64.h). 0 is the answer for an attribute cppcheck does
  # not model; the header then defines LLVM_C_ABI empty.
  '-D__has_attribute(x)=0'
  --include=include/xalloc.h
  --include=include/goo_assert.h
  --suppress=missingIncludeSystem
  '--template={file}|{line}|{id}|{severity}|{message}'
)

while [ $# -gt 0 ]; do
  if [ "$1" = "--" ]; then shift; break; fi
  ARGS+=("$1"); shift
done

cd "$ROOT"
cppcheck "${ARGS[@]}" "$@" > "$OUT" 2>&1
rc=$?
echo "SCAN_EXIT=$rc" >> "$OUT"

# cppcheck exits 0 even when it reports violations. Read the report, never $?.
echo "cppcheck exit=$rc  misra findings=$(grep -c 'misra-c2012' "$OUT")  -> $OUT"
