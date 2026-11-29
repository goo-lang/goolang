#!/usr/bin/env bash
# Compare the Bazel build of NNG (@nng//:nng) with NNG's own CMake configure.
#
# Run BY HAND when third_party/nng-*.tar.gz changes. It is NOT a verify-core
# gate: it needs cmake and takes a full configure. The overlay in
# third_party/nng/nng.BUILD lists NNG's sources and -D defines by hand, so a
# version bump that adds a source file or a define would otherwise build a
# library that links and then misbehaves at run time.
#
# What it compares, for the `nng` CMake target only (not nng_testing):
#   - the set of compiled source files, relative to the NNG source root
#   - the set of -D defines, minus the ones Bazel's toolchain adds itself
# The CMake options are the ones of Makefile:180-186 that affect compilation.
#
# Exit codes: 0 equal, 1 a difference, 2 a tool failed.
set -uo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

tarball="${NNG_TARBALL:-third_party/nng-1.12.0.tar.gz}"
for t in cmake bazel python3 tar; do
    command -v "$t" >/dev/null 2>&1 || { echo "nng_overlay_check: TOOL FAILURE $t not found"; exit 2; }
done
[ -r "$tarball" ] || { echo "nng_overlay_check: TOOL FAILURE $tarball missing"; exit 2; }

scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT

mkdir "$scratch/src"
tar -xzf "$tarball" -C "$scratch/src" --strip-components=1 || { echo "nng_overlay_check: TOOL FAILURE tar"; exit 2; }
cmake -S "$scratch/src" -B "$scratch/cm" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF -DNNG_TESTS=OFF -DNNG_TOOLS=OFF -DNNG_ENABLE_NNGCAT=OFF \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >"$scratch/cmake.log" 2>&1 \
    || { echo "nng_overlay_check: TOOL FAILURE cmake configure"; tail -20 "$scratch/cmake.log"; exit 2; }

bazel aquery 'mnemonic("CppCompile", deps(@nng//:nng))' --output=jsonproto \
    >"$scratch/aquery.json" 2>"$scratch/aquery.err" \
    || { echo "nng_overlay_check: FAIL bazel aquery of @nng//:nng failed"; tail -5 "$scratch/aquery.err"; exit 1; }

python3 -I - "$scratch" <<'PY'
import json, re, shlex, sys

scratch = sys.argv[1]

# Defines Bazel's own toolchain adds. They are not part of NNG's build.
TOOLCHAIN = re.compile(r'^-D(_FORTIFY_SOURCE|__(DATE|TIME|TIMESTAMP)__)\b')

def defines(args):
    return {a for a in args if a.startswith('-D') and not TOOLCHAIN.match(a)}

cm = json.load(open(f'{scratch}/cm/compile_commands.json'))
cm_src, cm_def = set(), set()
for e in cm:
    args = shlex.split(e['command'])
    # The `nng` target writes objects under CMakeFiles/nng.dir/; the
    # nng_testing target (EXCLUDE_FROM_ALL) writes under nng_testing.dir/.
    out = args[args.index('-o') + 1]
    if not out.startswith('CMakeFiles/nng.dir/'):
        continue
    cm_src.add(e['file'].split(f'{scratch}/src/', 1)[1])
    cm_def |= defines(args)

aq = json.load(open(f'{scratch}/aquery.json'))
bz_src, bz_def = set(), set()
for a in aq.get('actions', []):
    args = a['arguments']
    src = args[args.index('-c') + 1]
    m = re.match(r'external/[^/]+/(.*)$', src)
    bz_src.add(m.group(1) if m else src)
    bz_def |= defines(args)

bad = False
for label, cmake, bazel in (('source', cm_src, bz_src), ('define', cm_def, bz_def)):
    for x in sorted(cmake - bazel):
        print(f'nng_overlay_check: FAIL {label} in CMake, missing in Bazel: {x}'); bad = True
    for x in sorted(bazel - cmake):
        print(f'nng_overlay_check: FAIL {label} in Bazel, absent in CMake: {x}'); bad = True

if not cm_src or not cm_def:
    print('nng_overlay_check: FAIL the CMake reference is empty'); sys.exit(1)
if bad:
    sys.exit(1)
print(f'nng_overlay_check: PASS {len(cm_src)} sources, {len(cm_def)} defines')
PY
