#!/usr/bin/env bash
# check_stdlib_coverage.sh — P4.11 shim-table drift catch.
#
# Extracts the ENTIRE stdlib symbol surface mechanically from source (not a
# hand-maintained list) and requires each symbol to appear in at least one
# COVERAGE SOURCE. A shim row or goostd export added without smoke coverage
# FAILS this script — the drift catch docs/2026-07-08-v1-roadmap.md:159 asks
# for. Wired into `verify-core` as //tests/probes:stdlib_smoke_coverage.
#
# TWO coverage sources, both of which actually run in verify-core:
#
#   1. Golden-wired examples/*.goo fixtures (a .goo with a sibling
#      .expected.txt — the exact set scripts/run_golden.sh compiles, runs and
#      asserts stdout/exit code for).
#   2. *_test.go / *_test.goo files of the goostd packages, which `goo test`
#      compiles and runs (goo-test-probe / the package's own test run).
#
# Source 2 was added once `goo test` existed. Before it, a stdlib function
# could be exercised by a real test asserting real behaviour and still be
# reported as uncovered, which pushed authors toward writing a second,
# weaker proof — a fixture whose only assertion is one stdout string —
# purely to satisfy this gate. A test is the STRONGER evidence of the two,
# so refusing to count it inverted the incentive.
#
# Surface extracted:
#   1. SHIM_TABLE rows                  (src/types/shim_signatures.c)
#   2. Package VALUE members            (os.Args, os.Stdout — expression_checker.c)
#   2b. math constants                  (const_fold.c: the goo_math_const table,
#                                        which expression_checker.c reads for math.<Name>)
#   3. time.Duration constants          (package_exports.c: time_export_value calls)
#   4. Seeded package funcs             (package_exports.c: shim_export_func calls, package
#                                        taken from the enclosing seed_<pkg>_package_exports)
#   5. Seeded methods                   (package_exports.c: sync_export_method + time_export_method)
#   6a. goostd exported funcs           (^func [A-Z] in the REAL stdlib source
#      dirs, listed in tests/stdlib/goostd-packages.txt; test-only goostd packages like
#      kinds/shapes/mypkg/pkgcheck/fwdref/cpkg are compiler-test fixtures, not
#      stdlib, and are intentionally out of scope here.)
#   6b. goostd exported METHODS         (^func (r T) Name / ^func (r *T) Name in
#      the same dirs). 6a's regex cannot see these — the receiver sits between
#      `func` and the name — so they used to be extracted not at all.
#
# Robustness: every extraction step asserts a sane MINIMUM count and dies
# loudly if it comes up short — a shim_signatures.c/package_exports.c rename or
# move that broke the awk/sed/grep patterns below must be a hard failure,
# never a silent "extracted zero symbols, vacuously PASS".
#
# Matching is intentionally loose (substring/word-bounded, not full parse):
# a callable is "covered" if `<pkg>.<Name>(` appears anywhere in a coverage
# source. A seeded METHOD (sync/time) is covered if `.<Method>(` appears
# anywhere (methods are called on arbitrary receiver names, e.g. `mu.Lock()`,
# so there is no fixed package-qualified spelling to anchor on).
#
# One asymmetry is deliberate. A goostd package's OWN test file calls its
# functions unqualified — `HasPrefix(...)`, not `strings.HasPrefix(...)`,
# because the test file is in that package. The `<pkg>.<Name>(` pattern
# therefore does not match there, so goostd symbols additionally accept the
# bare `<Name>(` spelling, but ONLY within that package's own test files
# (see covered_in_own_tests). Accepting a bare name across all sources would
# make any fixture with a local helper called `Index()` mask a real gap.
#
# A METHOD needs no such exception either way: it is always called through a
# receiver, so `.<Name>(` is the only spelling in every source.
#
# METHOD RULE (PR #379 and #383 reviews). A method is called through a receiver
# of any name, so `.<Name>(` alone matched ANY type's method of that name, in
# any fixture. A method now counts as covered only in a file that ALSO shows the
# receiver package: the file imports "<import path>", or it is a test file
# inside that package's own goostd directory. For a goostd method the file must
# in addition contain `<pkg>.<Type>` (a composite literal, a declaration, a
# conversion or a type assertion), so a user type that has a method of the same
# name cannot credit the package's type. LIMITS: two methods of one type that
# share a name across receivers of the same file still cover each other, and a
# file that names `<pkg>.<Type>` but calls the method on another value of the
# same name still counts. A type-aware match needs the type checker.
#
# KNOWN, CONSERVATIVE LIMIT: a seeded shim method (sync.Mutex Lock, time.Time
# methods, testing.T methods) has no goostd receiver type in this script, so
# the emission carries no type for it and the metric credits nothing for it.
# The count is an undercount for those types. Undercount beats overclaim.
#
# IMPORT PATHS. Each emitted row carries the Go import path (for example
# unicode/utf8, not the goostd directory utf8). tests/stdlib/goostd-packages.txt
# is the one map. scripts/stdlib-coverage.py refuses an emitted path that is
# neither in the API snapshot nor a Goo-only package.
#
# --emit-covered FILE writes one tab-separated line per COVERED symbol:
#     kind  import-path  name  type  sole-caller
# kind is func, value, type or method. `type` is set for a goostd method.
# `sole-caller` is the one file that covers the symbol, or `*` for several.
# scripts/stdlib-coverage.py reads this file to count the API symbols that a
# test or golden calls (gate T-4). The emission also lists exported goostd
# types, consts and vars covered by a qualified reference, which the missing
# list below does not require.
#
# Exit 0 = every extracted symbol covered. Exit 1 = uncovered symbol(s)
# (all listed, never truncated) or an extraction sanity check failed.
set -u

EMIT_FILE=""
if [ "${1:-}" = "--emit-covered" ]; then
    EMIT_FILE="${2:-}"
    if [ -z "$EMIT_FILE" ]; then
        echo "check-stdlib-coverage: FAIL (--emit-covered needs a file)"
        exit 1
    fi
    : > "$EMIT_FILE" || exit 1
fi

# Under Bazel the script can run through a launcher in tests/probes/, so the
# directory of the script is then not the tree: the runfiles root is. A copy of
# the script inside a tree (the ratchet self-test) must read its OWN tree, so
# the tree of the script wins when the script sits in <tree>/scripts/.
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [ ! -f "$REPO_ROOT/scripts/check_stdlib_coverage.sh" ] && [ -n "${TEST_SRCDIR:-}" ]; then
    REPO_ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
fi
cd "$REPO_ROOT" || exit 1

SHIM_SRC="src/types/shim_signatures.c"
# The seed_<pkg>_package_exports functions and their export calls are here.
# Sections 3/4/5 below grep this file.
SEED_SRC="src/types/package_exports.c"
EXPR_CHECKER="src/types/expression_checker.c"
MATH_CONST_SRC="src/types/const_fold.c"
EXAMPLES_DIR="examples"

for f in "$SHIM_SRC" "$SEED_SRC" "$EXPR_CHECKER" "$MATH_CONST_SRC"; do
    if [ ! -f "$f" ]; then
        echo "check-stdlib-coverage: FAIL (source file moved: $f not found)"
        exit 1
    fi
done

# --- Unlisted goostd packages (runs before any emission) ------------------
# A goostd directory that holds a top-level exported identifier is a package.
# It needs a row in $PKG_TABLE, or it must be a test-only fixture. A package
# with no row was never checked, and no gate noticed it. The fixture list lives
# only here. This runs before section 1, so an emitting run writes no rows: the
# empty emission makes stdlib-coverage.py report the same path. A partial
# emission would read as a coverage drop instead.
PKG_TABLE="tests/stdlib/goostd-packages.txt"
if [ ! -f "$PKG_TABLE" ]; then
    echo "check-stdlib-coverage: FAIL ($PKG_TABLE not found)"
    exit 1
fi
# The ship list comes from one helper. It fails on a missing table and on an
# empty list, and this script stops on that failure, because a check that loops
# over an empty list passes on nothing.
if ! GOOSTD_PKG_DIRS="$("$REPO_ROOT/scripts/goostd_pkg_dirs.sh" "$PKG_TABLE")"; then
    echo "check-stdlib-coverage: FAIL (no stdlib ship list: scripts/goostd_pkg_dirs.sh failed)"
    exit 1
fi
TEST_ONLY_GOOSTD_DIRS="goostd/cpkg goostd/fwdref goostd/kinds goostd/mypkg goostd/pkgcheck goostd/shapes"
TABLE_GOOSTD_DIRS="$(awk '$1 !~ /^#/ && NF >= 3 {print $2}' "$PKG_TABLE")"
for dir in $(find goostd \( -name '*.go' -o -name '*.goo' \) -exec dirname {} + 2>/dev/null | sort -u); do
    exported="$(find "$dir" -maxdepth 1 \( -name '*.go' -o -name '*.goo' \) \
        -exec grep -lE -- '^(func|type|const|var) [A-Z]' {} + 2>/dev/null)"
    [ -z "$exported" ] && continue
    case " $TEST_ONLY_GOOSTD_DIRS " in *" $dir "*) continue ;; esac
    # A vendored package that has no ship decision yet carries the ledger row
    # `<rel> - unshipped <reason>`. The path must match exactly (a row for a
    # parent path accepts nothing below it), and the reason must not be empty.
    # This is the rule that scripts/doc_claims_probe.sh uses. Such a package
    # is not in the ship list and is not counted.
    rel="${dir#goostd/}"
    if [ -f goostd/VENDOR.tsv ] && \
       awk -F'\t' -v p="$rel" '$1==p && $2=="-" && $3=="unshipped" && $4!="" {f=1} END{exit !f}' goostd/VENDOR.tsv; then
        continue
    fi
    if ! printf '%s\n' "$TABLE_GOOSTD_DIRS" | grep -qxF -- "$dir"; then
        echo "check-stdlib-coverage: FAIL[goostd-dir] $dir exports a symbol, but $PKG_TABLE has no row for it and it is not a test-only fixture"
        exit 1
    fi
done

# --- Golden-wired fixture list (name.goo + sibling name.expected.txt) ----
GOLDEN_LIST="$(mktemp)"
STRIP_ROOT="$(mktemp -d)"
trap 'rm -rf "$STRIP_ROOT"; rm -f "$GOLDEN_LIST"' EXIT
for f in "$EXAMPLES_DIR"/*.goo; do
    exp="${f%.goo}.expected.txt"
    [ -f "$exp" ] && printf '%s\n' "$f" >> "$GOLDEN_LIST"
done

GOLDEN_MIN=100
golden_count="$(wc -l < "$GOLDEN_LIST" | tr -d '[:space:]')"
if [ "${golden_count:-0}" -lt "$GOLDEN_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (found only $golden_count golden-wired $EXAMPLES_DIR/*.goo fixtures, expected >= $GOLDEN_MIN — run_golden.sh wiring or examples/ layout may have moved)"
    exit 1
fi

# --- Coverage source 2: goostd package test files (`goo test` runs these) --
GOOSTD_TEST_LIST="$(mktemp)"
COVERAGE_LIST="$(mktemp)"
trap 'rm -rf "$STRIP_ROOT"; rm -f "$GOLDEN_LIST" "$GOOSTD_TEST_LIST" "$COVERAGE_LIST"' EXIT
find goostd -maxdepth 2 \( -name '*_test.go' -o -name '*_test.goo' \) \
    > "$GOOSTD_TEST_LIST" 2>/dev/null || true

# Same reasoning as GOLDEN_MIN: if the find pattern or the goostd layout moves,
# this source must vanish LOUDLY. Silently dropping it would report every
# test-only symbol as uncovered, which reads as "add a fixture" rather than
# "the gate broke". Raise this as more packages gain tests.
GOOSTD_TEST_MIN=1
goostd_test_count="$(wc -l < "$GOOSTD_TEST_LIST" | tr -d '[:space:]')"
if [ "${goostd_test_count:-0}" -lt "$GOOSTD_TEST_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (found only $goostd_test_count goostd *_test.go/*_test.goo files, expected >= $GOOSTD_TEST_MIN — goostd layout or the test-file naming may have moved)"
    exit 1
fi

cat "$GOLDEN_LIST" "$GOOSTD_TEST_LIST" > "$COVERAGE_LIST"

# --- Comment and literal stripping ----------------------------------------
# Every match below runs on a STRIPPED copy of each coverage source. Go
# comments and string, raw-string and rune literals are blanked, and the line
# structure and columns stay. Before this, a comment or a string that named
# `sort.Interface` credited the symbol. Import declarations keep their string
# literals, because the method rule matches `"<import path>"` there.
STRIP_PY='
import os, re, sys

QUOTE = chr(39)

def blank(seg):
    return "".join("\n" if ch == "\n" else " " for ch in seg)

def strip(src):
    lines = src.split("\n")
    keep = set()
    block = False
    for i, ln in enumerate(lines):
        s = ln.strip()
        if block:
            keep.add(i)
            if s.startswith(")"):
                block = False
        elif re.match(r"import\b", s):
            keep.add(i)
            block = s.endswith("(")

    out = []
    i = 0
    line = 0
    n = len(src)
    while i < n:
        c = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if c == "\n":
            out.append(c)
            line += 1
            i += 1
        elif c == "/" and nxt == "/":
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(blank(src[i:j]))
            i = j
        elif c == "/" and nxt == "*":
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            seg = src[i:j]
            out.append(blank(seg))
            line += seg.count("\n")
            i = j
        elif c == "`" or c == "\"" or c == QUOTE:
            j = i + 1
            if c == "`":
                while j < n and src[j] != "`":
                    j += 1
                j = min(j + 1, n)
            else:
                while j < n and src[j] != c and src[j] != "\n":
                    j += 2 if src[j] == "\\" else 1
                j = min(j + 1, n) if j < n and src[j] == c else min(j, n)
            seg = src[i:j]
            if c == "\"" and line in keep:
                out.append(seg)
            else:
                out.append(blank(seg))
            line += seg.count("\n")
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)

for name in sys.stdin.read().splitlines():
    copy = os.path.join(sys.argv[1], name)
    try:
        with open(name, encoding="utf-8", errors="replace") as f:
            text = strip(f.read())
        os.makedirs(os.path.dirname(copy), exist_ok=True)
        with open(copy, "w", encoding="utf-8") as f:
            f.write(text)
    except OSError as e:
        sys.exit("check-stdlib-coverage: cannot strip comments and literals from %s: %s" % (name, e.strerror))
'

# strip_files: write the stripped copy of each repo-relative file that stdin
# names under STRIP_ROOT. One Python process does them all, because one for
# each file took 14 of the 21 seconds of this script. A failure names the file
# and returns 1, so the caller cannot read an unstripped file.
strip_files() {
    python3 -I -c "$STRIP_PY" "$STRIP_ROOT"
}

if ! strip_files < "$COVERAGE_LIST"; then
    echo "check-stdlib-coverage: FAIL (cannot strip the comments and literals of a coverage source)"
    exit 1
fi
MIRROR_LIST="$STRIP_ROOT/.list"
sed "s#^#$STRIP_ROOT/#" "$COVERAGE_LIST" > "$MIRROR_LIST"

# KNOWN, DOCUMENTED carve-outs: one "symbol:probe-name" pair per line.
# Each of these symbols is exercised by a REAL functional probe (its own
# Makefile target, in VERIFY_ALL_DEPS already) that a golden fixture
# structurally cannot replace — see each entry's own comment for why.
#
#   os.ReadLine reads real stdin, and run_golden.sh has no mechanism to pipe
#   stdin into a fixture (see its own header comment and
#   examples/os_readline_probe.goo's doc comment) — a golden fixture calling
#   it would either hang waiting on a real terminal's stdin or behave
#   nondeterministically depending on the invoker's stdin. Covered by
#   //tests/probes:readline_probe (stdin fed by file redirection).
#
#   lanes.RunFar (M2-B1 T4) spawns cooperating OS PROCESSES over a real NNG
#   transport (scripts/far-probe.sh) — run_golden.sh compiles and runs ONE
#   binary with no argv, so it cannot multi-process a fixture. RunFar's own
#   fixture (examples/far_halo_probe.goo) deliberately has NO sibling
#   .expected.txt for exactly this reason (see its doc comment) and so is
#   invisible to $GOLDEN_LIST by construction, not oversight. Covered by
#   //tests/runtime:far_halo_probe (near-mode single-process reference check plus the
#   real 2-rank far-mode run via scripts/far-probe.sh).
#
# Listed explicitly (not silently dropped) so each exception is visible to
# any reader/reviewer of this script.
NON_GOLDEN_COVERABLE="os.ReadLine:readline-probe
lanes.RunFar:far-halo-probe"

# covering_files PATTERN: every coverage source whose STRIPPED copy matches the
# extended regex. The output names the real file. Go/Goo identifiers are
# [A-Za-z0-9_] only, so pkg/name tokens need no metachar escaping.
covering_files() {
    xargs grep -lE -- "$1" < "$MIRROR_LIST" 2>/dev/null | sed "s#^$STRIP_ROOT/##"
}

# A goostd package's OWN test file is IN that package, so it calls the function
# unqualified. Scoped to that one package's test files on purpose: accepting a
# bare `<Name>(` across every source would let an unrelated fixture's local
# helper named `Index()` mask a genuine coverage gap.
own_test_files() {
    # $1 = package dir, $2 = bare-name extended-regex pattern
    local f
    while IFS= read -r f; do
        [ -f "$STRIP_ROOT/$f" ] || strip_files <<< "$f" || continue
        grep -qE -- "$2" "$STRIP_ROOT/$f" && printf '%s\n' "$f"
    done < <(find "$1" -maxdepth 1 \( -name '*_test.go' -o -name '*_test.goo' \) 2>/dev/null)
}

# symbol_files PATTERN [OWN_DIR OWN_PATTERN]: every file that covers a symbol which is not a
# method. The tests of the package itself count also when a fixture covers the symbol. Without
# them, `emit` names that fixture as the sole caller of a symbol that has two.
symbol_files() {
    {
        covering_files "$1"
        [ -z "${2:-}" ] || own_test_files "$2" "$3"
    } | sort -u
}

# method_files IMPORT_PATH PATTERN [OWN_DIR] [TYPE]: the method rule. A file
# covers a method only when it also shows the receiver package: an import of
# "IMPORT_PATH", or a location under OWN_DIR (the package's own tests). When
# TYPE is set (a goostd method), an import is not enough: the file must also
# name the type as `<pkg>.<TYPE>` (a composite literal, a declaration, a
# conversion or a type assertion). A user type with a same-named method then
# cannot credit the package's type.
method_files() {
    local ipath="$1" pattern="$2" own="${3:-}" typ="${4:-}" f
    local short="${ipath##*/}"
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        if [ -n "$own" ] && [ "${f#"$own"/}" != "$f" ]; then
            printf '%s\n' "$f"
        elif ! grep -qF -- "\"$ipath\"" "$STRIP_ROOT/$f" 2>/dev/null; then
            continue
        elif [ -z "$typ" ] || grep -qE -- "\\b${short}\\.${typ}\\b" "$STRIP_ROOT/$f" 2>/dev/null; then
            printf '%s\n' "$f"
        fi
    done < <(covering_files "$pattern")
}

# emit KIND IPATH NAME TYPE FILES: append one line to the emission file.
emit() {
    [ -z "$EMIT_FILE" ] && return
    local files="$5" sole="*"
    if [ "$(printf '%s\n' "$files" | grep -c .)" -eq 1 ]; then
        sole="$files"
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" "$sole" >> "$EMIT_FILE"
}

missing=()
skipped=()
total=0

# Set by the caller before each record: the emission fields. IPATH is the Go
# import path, which differs from the short package name for a nested package.
REC_KIND=func REC_IPATH="" REC_TYPE=""

record() {
    # $1 = human label, $2 = regex pattern, $3 = optional "symbol key" to
    # check against NON_GOLDEN_COVERABLE (defaults to $1). $4/$5 = optional
    # own-package test dir + bare-name pattern, set only for goostd symbols.
    # REC_KIND=method switches to the method rule (import of REC_IPATH).
    local label="$1" pattern="$2" key="${3:-$1}" own_dir="${4:-}" own_pattern="${5:-}"
    total=$((total + 1))
    local probe
    probe="$(printf '%s\n' "$NON_GOLDEN_COVERABLE" | awk -F: -v k="$key" '$1==k{print $2; exit}')"
    if [ -n "$probe" ]; then
        skipped+=("$label (documented non-golden carve-out; see ${probe})")
        return
    fi
    local files=""
    if [ "$REC_KIND" = method ]; then
        files="$(method_files "$REC_IPATH" "$pattern" "$own_dir" "$REC_TYPE")"
    else
        files="$(symbol_files "$pattern" "$own_dir" "$own_pattern")"
    fi
    if [ -z "$files" ]; then
        missing+=("$label")
        return
    fi
    emit "$REC_KIND" "$REC_IPATH" "${label##*.}" "$REC_TYPE" "$files"
}

# --- 1. SHIM_TABLE rows (shim_signatures.c) ------------------------------
shim_pairs="$(awk '/static const ShimSignature SHIM_TABLE\[\] = \{/{flag=1; next} /^\};/{flag=0} flag' "$SHIM_SRC" \
    | grep -E '^[[:space:]]*\{[[:space:]]*"' \
    | sed -E 's|^[[:space:]]*\{[[:space:]]*"([A-Za-z0-9_/]+)",[[:space:]]*"([A-Za-z0-9_]+)".*|\1 \2|' \
    | grep -E ' [A-Z]')"   # a name with a small letter is private: only the package's own source sees it

SHIM_MIN=25
shim_count="$(printf '%s\n' "$shim_pairs" | grep -c . || true)"
if [ "${shim_count:-0}" -lt "$SHIM_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $shim_count SHIM_TABLE rows from $SHIM_SRC, expected >= $SHIM_MIN — table may have moved/renamed; update this script's awk/sed range)"
    exit 1
fi

while IFS=' ' read -r pkg name; do
    [ -z "$pkg" ] && continue
    REC_KIND=func REC_IPATH="$pkg" REC_TYPE=""
    record "${pkg}.${name}" "\\b${pkg}\\.${name}\\(" "${pkg}.${name}"
done <<< "$shim_pairs"

# --- 2. Value members (expression_checker.c: os.Args, os.Stdout) ----------
value_pairs="$(grep -oE 'strcmp\(package, "[A-Za-z0-9_]+"\) == 0 && strcmp\(name, "[A-Za-z0-9_]+"\) == 0' "$EXPR_CHECKER" \
    | sed -E 's/strcmp\(package, "([A-Za-z0-9_]+)"\) == 0 && strcmp\(name, "([A-Za-z0-9_]+)"\) == 0/\1 \2/')"

VALUE_MIN=2
value_count="$(printf '%s\n' "$value_pairs" | grep -c . || true)"
if [ "${value_count:-0}" -lt "$VALUE_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $value_count package value members from $EXPR_CHECKER, expected >= $VALUE_MIN — the os.Args/os.Stdout intercept may have moved)"
    exit 1
fi

while IFS=' ' read -r pkg name; do
    [ -z "$pkg" ] && continue
    REC_KIND=value REC_IPATH="$pkg" REC_TYPE=""
    record "${pkg}.${name}" "\\b${pkg}\\.${name}\\b" "${pkg}.${name}"
done <<< "$value_pairs"

# --- 2b. math constants (const_fold.c: the goo_math_const table) ----
# Section 2's strcmp pattern once found math.Pi. Since the checker reads every
# math constant from one table, that pattern matches nothing for math, and the
# VALUE_MIN guard above did not notice: os still matched. So this section has
# its own two guards. The table must parse to at least MATH_CONST_MIN names,
# and the checker must still route math.<Name> through goo_math_const; without
# that route the table's names are not package values at all.
MATH_ROUTE='strcmp(package, "math") == 0 && goo_math_const('
if ! grep -qF -- "$MATH_ROUTE" "$EXPR_CHECKER"; then
    echo "check-stdlib-coverage: FAIL ($EXPR_CHECKER no longer resolves math.<Name> through goo_math_const — update section 2b)"
    exit 1
fi

math_names="$(awk '/^int goo_math_const\(/ { inside = 1 } inside && /^}/ { exit }
    inside { if (match($0, /\{ *"[A-Za-z0-9_]+" *,/)) { s = substr($0, RSTART, RLENGTH); gsub(/[{ ",]/, "", s); print s } }' "$MATH_CONST_SRC")"

MATH_CONST_MIN=5
math_count="$(printf '%s\n' "$math_names" | grep -c . || true)"
if [ "${math_count:-0}" -lt "$MATH_CONST_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $math_count math constants from the goo_math_const table in $MATH_CONST_SRC, expected >= $MATH_CONST_MIN — the table may have moved or changed shape)"
    exit 1
fi

while IFS= read -r name; do
    [ -z "$name" ] && continue
    REC_KIND=value REC_IPATH=math REC_TYPE=""
    record "math.${name}" "\\bmath\\.${name}\\b" "math.${name}"
done <<< "$math_names"

# --- 2c. error values (shim_signatures.c: the ERROR_VALUES table) --------
error_pairs="$(awk '/^\} ERROR_VALUES\[\] = \{/{flag=1; next} /^\};/{flag=0} flag' "$SHIM_SRC" \
    | sed -nE 's/^[[:space:]]*\{[[:space:]]*"([A-Za-z0-9_]+)",[[:space:]]*"([A-Za-z0-9_]+)".*/\1 \2/p')"

ERROR_MIN=1
error_count="$(printf '%s\n' "$error_pairs" | grep -c . || true)"
if [ "${error_count:-0}" -lt "$ERROR_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $error_count error values from the ERROR_VALUES table in $SHIM_SRC, expected >= $ERROR_MIN — the table may have moved or changed shape)"
    exit 1
fi

while IFS=' ' read -r pkg name; do
    [ -z "$pkg" ] && continue
    REC_KIND=value REC_IPATH="$pkg" REC_TYPE=""
    record "${pkg}.${name}" "\\b${pkg}\\.${name}\\b" "${pkg}.${name}"
done <<< "$error_pairs"

# --- 3. time.Duration constants (package_exports.c: time_export_value calls) --
time_value_pairs="$(grep -oE 'time_export_value\(pkg, "[A-Za-z0-9_]+"' "$SEED_SRC" \
    | sed -E 's/time_export_value\(pkg, "([A-Za-z0-9_]+)"/time \1/')"

TIME_VALUE_MIN=4
time_value_count="$(printf '%s\n' "$time_value_pairs" | grep -c . || true)"
if [ "${time_value_count:-0}" -lt "$TIME_VALUE_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $time_value_count time Duration constants from $SEED_SRC, expected >= $TIME_VALUE_MIN — a seed_<pkg>_package_exports may have moved)"
    exit 1
fi

while IFS=' ' read -r pkg name; do
    [ -z "$pkg" ] && continue
    REC_KIND=value REC_IPATH="$pkg" REC_TYPE=""
    record "${pkg}.${name}" "\\b${pkg}\\.${name}\\b" "${pkg}.${name}"
done <<< "$time_value_pairs"

# --- 4. Seeded package-level funcs (package_exports.c: shim_export_func calls) -
# The package is taken from the ENCLOSING seed_<pkg>_package_exports function,
# never assumed: shim_export_func is shared by every bespoke shim (time and
# testing today), and hard-coding "time" here silently filed testing.Run and
# testing.Summary under `time`, where no golden could ever match them.
time_func_pairs="$(awk '
    /^void seed_[a-z]+_package_exports/ {
        pkg = $2; sub(/^seed_/, "", pkg); sub(/_package_exports.*/, "", pkg)
    }
    /shim_export_func\(pkg, "/ {
        line = $0
        sub(/.*shim_export_func\(pkg, "/, "", line)
        sub(/".*/, "", line)
        if (pkg != "") print pkg, line
    }
' "$SEED_SRC")"

TIME_FUNC_MIN=2
time_func_count="$(printf '%s\n' "$time_func_pairs" | grep -c . || true)"
if [ "${time_func_count:-0}" -lt "$TIME_FUNC_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $time_func_count time package funcs from $SEED_SRC, expected >= $TIME_FUNC_MIN — a seed_<pkg>_package_exports may have moved)"
    exit 1
fi

while IFS=' ' read -r pkg name; do
    [ -z "$pkg" ] && continue
    REC_KIND=func REC_IPATH="$pkg" REC_TYPE=""
    record "${pkg}.${name}" "\\b${pkg}\\.${name}\\(" "${pkg}.${name}"
done <<< "$time_func_pairs"

# --- 5. Seeded methods (package_exports.c: sync_export_method + time_export_method) -
# "pkg name" pairs. The receiver package is the one of the ENCLOSING
# seed_<pkg>_package_exports (as in section 4), not the prefix of the export
# call.
method_names="$(awk '
    /^void seed_[a-z]+_package_exports/ {
        pkg = $2; sub(/^seed_/, "", pkg); sub(/_package_exports.*/, "", pkg)
    }
    /(sync|time|testing)_export_method\(/ {
        line = $0
        if (match(line, /, *"[A-Za-z0-9_]+"/)) {
            m = substr(line, RSTART, RLENGTH); gsub(/[^A-Za-z0-9_]/, "", m)
            if (pkg != "") print pkg, m
        }
    }
' "$SEED_SRC")"

METHOD_MIN=5
method_count="$(printf '%s\n' "$method_names" | grep -c . || true)"
if [ "${method_count:-0}" -lt "$METHOD_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $method_count seeded methods from $SEED_SRC, expected >= $METHOD_MIN — sync/time_export_method call sites may have moved)"
    exit 1
fi

while IFS=' ' read -r pkg name; do
    [ -z "$name" ] && continue
    REC_KIND=method REC_IPATH="$pkg" REC_TYPE=""
    record ".${name}(" "\\.${name}\\(" ".${name}("
done <<< "$method_names"

# --- 6. goostd exported funcs AND exported methods (real stdlib dirs only) --
# Section 6a takes bare package-level funcs (`^func [A-Z]`). 6b takes exported
# METHODS (`^func (r T) Name` / `^func (r *T) Name`), which 6a's regex cannot
# see because the receiver sits between `func` and the name.
#
# Methods were deliberately skipped while lanes was the only package with any:
# its eight Lane methods were covered by examples/lanes_stencil_probe.goo but
# never mechanically verified, and the note here called extending the extractor
# YAGNI "for one package". strings.Builder makes it two, and a TYPE with methods
# is exactly the shape the gate was blindest to — every Builder method could
# have shipped with no coverage at all. All eight lanes methods turned out to be
# golden-covered already, so 6b converts eight unverified claims into eight
# checked ones and costs no new fixtures.
#
# goostd/cpkg is a deliberate fixture package (comptime-generic compose
# probes) outside stdlib scope, same as kinds/shapes/mypkg/pkgcheck/fwdref —
# not added here.
# The goostd directory -> Go import path map is ONE file that the python
# metric also reads. GOOSTD_PKG_DIRS came from scripts/goostd_pkg_dirs.sh
# above. The short package name is the last import-path element.

GOOSTD_MIN=50
# A function with a C signature row and a Goo body has two owners of one answer: the row says
# if its result is fresh memory, and so does the analysis of the body.
shim_lines=$'\n'"$shim_pairs"$'\n'
two_bodies=()
goostd_total=0
goostd_method_total=0
for entry in $GOOSTD_PKG_DIRS; do
    ipath="${entry%%:*}"
    pkg="${ipath##*/}"
    dir="${entry#*:}"
    if [ ! -d "$dir" ]; then
        echo "check-stdlib-coverage: FAIL (goostd package dir moved: $dir not found)"
        exit 1
    fi
    # 6a. Bare package-level funcs.
    names="$(find "$dir" -maxdepth 1 -name '*.go' -exec grep -h -oE '^func [A-Z][A-Za-z0-9_]*' {} + \
        | sed -E 's/^func //')"
    while IFS= read -r name; do
        [ -z "$name" ] && continue
        goostd_total=$((goostd_total + 1))
        case "$shim_lines" in
            *$'\n'"$ipath $name"$'\n'*|*$'\n'"$pkg $name"$'\n'*) two_bodies+=("$ipath.$name ($dir)") ;;
        esac
        REC_KIND=func REC_IPATH="$ipath" REC_TYPE=""
        record "${pkg}.${name}" "\\b${pkg}\\.${name}\\(" "${pkg}.${name}" \
               "$dir" "\\b${name}\\("
    done <<< "$names"

    # 6b. Exported methods on exported types. Emitted as "Type Name" pairs.
    # A method is ALWAYS called through a receiver, so `.<Name>(` is the only
    # spelling — the bare-name asymmetry section 6a needs does not apply, and
    # this matches how the seeded sync/time methods are already checked.
    methods="$(find "$dir" -maxdepth 1 -name '*.go' \
        -exec grep -h -oE '^func \([a-z][A-Za-z0-9_]* \*?[A-Z][A-Za-z0-9_]*\) [A-Z][A-Za-z0-9_]*' {} + \
        | sed -E 's/^func \([a-z][A-Za-z0-9_]* \*?([A-Z][A-Za-z0-9_]*)\) ([A-Z][A-Za-z0-9_]*)$/\1 \2/')"
    while IFS= read -r pair; do
        [ -z "$pair" ] && continue
        mtype="${pair%% *}"
        mname="${pair##* }"
        goostd_method_total=$((goostd_method_total + 1))
        REC_KIND=method REC_IPATH="$ipath" REC_TYPE="$mtype"
        record "${pkg}.${mtype}.${mname}" "\\.${mname}\\(" "${pkg}.${mtype}.${mname}" "$dir"
    done <<< "$methods"

    # 6c. Exported types, consts and vars (EMISSION ONLY: not required, so the
    # missing list does not change). Covered by a qualified `pkg.Name` in a
    # fixture, or the bare name in the package's own tests.
    if [ -n "$EMIT_FILE" ]; then
        for kind_rx in "type:type" "const:value" "var:value"; do
            decl="${kind_rx%%:*}"
            ekind="${kind_rx##*:}"
            tnames="$(find "$dir" -maxdepth 1 -name '*.go' -exec grep -h -oE "^${decl} [A-Z][A-Za-z0-9_]*" {} + \
                | sed -E "s/^${decl} //")"
            while IFS= read -r tname; do
                [ -z "$tname" ] && continue
                tfiles="$(symbol_files "\\b${pkg}\\.${tname}\\b" "$dir" "\\b${tname}\\b")"
                [ -z "$tfiles" ] && continue
                emit "$ekind" "$ipath" "$tname" "" "$tfiles"
            done <<< "$tnames"
        done
    fi
done

if [ "$goostd_total" -lt "$GOOSTD_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $goostd_total exported funcs across the GOOSTD_PKG_DIRS packages, expected >= $GOOSTD_MIN — package layout may have moved)"
    exit 1
fi

# Same loud-failure reasoning as every other minimum here: if the receiver
# regex stops matching, the methods must not silently vanish from the surface.
GOOSTD_METHOD_MIN=8
if [ "$goostd_method_total" -lt "$GOOSTD_METHOD_MIN" ]; then
    echo "check-stdlib-coverage: FAIL (extracted only $goostd_method_total exported goostd methods, expected >= $GOOSTD_METHOD_MIN — the receiver regex or the goostd layout may have moved)"
    exit 1
fi

# --- Report ---------------------------------------------------------------
echo "check-stdlib-coverage: extracted $shim_count shim rows, $value_count value members, $error_count error values, $time_value_count time constants, $time_func_count time funcs, $method_count seeded methods, $goostd_total goostd funcs, $goostd_method_total goostd methods ($total symbols total) across $golden_count golden fixtures + $goostd_test_count goostd test files"

if [ "${#skipped[@]}" -gt 0 ]; then
    echo "check-stdlib-coverage: ${#skipped[@]} documented carve-out(s) (not golden-coverable, verified elsewhere):"
    for s in "${skipped[@]}"; do
        echo "  - $s"
    done
fi

if [ "${#two_bodies[@]}" -gt 0 ]; then
    echo "check-stdlib-coverage: FAIL (a row in $SHIM_SRC and a Goo body for the same function; remove one)"
    printf '  - %s\n' "${two_bodies[@]}"
    exit 1
fi

if [ "${#missing[@]}" -gt 0 ]; then
    echo "check-stdlib-coverage: FAIL — ${#missing[@]} symbol(s) with no golden smoke coverage:"
    for m in "${missing[@]}"; do
        echo "  - $m"
    done
    exit 1
fi

echo "check-stdlib-coverage: PASS"
exit 0
