#!/usr/bin/env bash
# Flag parity between Make and Bazel, measured on src/lexer/lexer.c.
#
# Usage:
#   tools/flag_parity.sh [--self-test]
#
# WHY. Make compiles with -Wpedantic -Werror and Bazel once did not, so a
# warning could break one build and pass the other. This gate extracts the
# compile command of one file from each build system, normalises both to a set
# of flags, and fails on any difference that tools/flag-parity-allow.txt does
# not name.
#
# Extraction:
#   Make:  `make -n -B build/lexer/lexer.o`, the line that compiles lexer.c.
#   Bazel: `bazel aquery 'mnemonic("CppCompile", //src/lexer:lexer_impl)'`.
#
# Normalisation drops options that only name a path: -I, -iquote, -isystem,
# -idirafter, -o, -MF, -MT, -MQ, -c, -MD, -MMD, -MP, -frandom-seed and the
# source file. `-include X` and `-D X` keep their argument. The result is a
# sorted set, so repetition and order do not count.
#
# Allowlist: tools/flag-parity-allow.txt. One line for each accepted flag:
#   <flag><whitespace><reason>
# A line with no reason is a tool failure (exit 2). A flag in the file applies
# to the side that carries it, Make or Bazel.
#
# Environment (used by --self-test, and by a caller that has the commands):
#   FLAG_PARITY_MAKE_CMD    file that holds the Make compile command
#   FLAG_PARITY_BAZEL_CMD   file that holds the Bazel compile command
#   FLAG_PARITY_ALLOW       allowlist file
#
# Exit codes: 0 parity, 1 a difference, 2 a tool failed.
# Exit status is never read through a pipe.
# comm needs one collation, and python sorts by code point.
export LC_ALL=C
set -uo pipefail

self="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
root="$(cd "$(dirname "$self")/.." && pwd)"
ALLOW="${FLAG_PARITY_ALLOW:-$root/tools/flag-parity-allow.txt}"

# Reads one command (backslash-newline continuations allowed) on stdin and
# prints its sorted, de-duplicated flag set. Exit 2 when no flag is left.
normalise() {
    python3 -I -c '
import re, shlex, sys
text = re.sub(r"\\\n", " ", sys.stdin.read())
text = re.sub(r"^.*?\(exec ", "", text, flags=re.S) if "(exec " in text else text
text = text.strip().rstrip(")")
toks = shlex.split(text)
# Drop a ccache wrapper, then the compiler itself.
if toks and toks[0].endswith("ccache"):
    toks = toks[1:]
toks = toks[1:]
path_args = {"-o", "-MF", "-MT", "-MQ", "-iquote", "-isystem", "-idirafter", "-I"}
drop = {"-c", "-MD", "-MMD", "-MP"}
two_arg = {"-include", "-D"}
out = set()
i = 0
while i < len(toks):
    t = toks[i]
    i += 1
    if t in path_args:
        i += 1
        continue
    if t in drop or t.endswith(".c") or t.startswith("-frandom-seed="):
        continue
    if t.startswith(("-I", "-iquote", "-isystem")):
        continue
    if t in two_arg:
        out.add(t + (" " if t == "-include" else "") + toks[i])
        i += 1
        continue
    out.add(t)
if not out:
    sys.exit(2)
print("\n".join(sorted(out)))
'
}

# Prints the allowlisted flags. Exit 2 on an entry with no reason.
allowed_flags() {
    [ -r "$ALLOW" ] || { echo "flag_parity: cannot read $ALLOW" >&2; return 2; }
    local line flag reason
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in ''|'#'*) continue ;; esac
        flag="${line%%[[:space:]]*}"
        reason="${line#"$flag"}"
        reason="${reason#"${reason%%[![:space:]]*}"}"
        if [ -z "$reason" ]; then
            echo "flag_parity: allowlist entry '$flag' has no reason" >&2
            return 2
        fi
        printf '%s\n' "$flag"
    done < "$ALLOW"
}

# compare <make-cmd-file> <bazel-cmd-file>: prints differences, exit 1 if any.
compare() {
    local m b allow rc
    m="$(normalise < "$1")"; rc=$?
    [ "$rc" -eq 0 ] || { echo "flag_parity: no flags in Make command ($1)" >&2; return 2; }
    b="$(normalise < "$2")"; rc=$?
    [ "$rc" -eq 0 ] || { echo "flag_parity: no flags in Bazel command ($2)" >&2; return 2; }
    allow="$(allowed_flags)"; rc=$?
    [ "$rc" -eq 0 ] || return 2
    local diff_out
    diff_out="$(
        comm -23 <(printf '%s\n' "$m") <(printf '%s\n' "$b") | sed 's/^/make-only:  /'
        comm -13 <(printf '%s\n' "$m") <(printf '%s\n' "$b") | sed 's/^/bazel-only: /'
    )"
    local bad="" line flag
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        flag="${line#*: }"
        flag="${flag# }"
        if ! printf '%s\n' "$allow" | grep -qxF -- "$flag"; then
            bad+="$line"$'\n'
        fi
    done <<< "$diff_out"
    if [ -n "$bad" ]; then
        printf 'flag_parity: FAIL, differences not in %s:\n%s' "$ALLOW" "$bad"
        return 1
    fi
    echo "flag_parity: PASS ($(printf '%s\n' "$m" | wc -l) Make flags, $(printf '%s\n' "$b" | wc -l) Bazel flags)"
    return 0
}

extract_make() {
    local out
    out="$(cd "$root" && make -n -B build/lexer/lexer.o 2>&1)" || {
        echo "flag_parity: make -n failed" >&2; return 2; }
    printf '%s\n' "$out" | grep -E -- '-c src/lexer/lexer\.c' | head -1
}

extract_bazel() {
    local out
    out="$(cd "$root" && bazel aquery 'mnemonic("CppCompile", //src/lexer:lexer_impl)' --output=text 2>/dev/null)" || {
        echo "flag_parity: bazel aquery failed" >&2; return 2; }
    printf '%s\n' "$out" | awk '/Command Line:/{f=1} f{print} f && /\)[[:space:]]*$/{exit}'
}

self_test() {
    # A scrubbed PATH: the result must not depend on the tools of this machine.
    export PATH=/usr/bin:/bin
    local d; d="$(mktemp -d)" || return 2
    trap 'rm -rf "$d"' RETURN
    local fail=0
    printf 'gcc -Wall -Wextra -Wpedantic -std=c23 -g -I. -Iinclude -c a.c -o a.o\n' > "$d/m_pedantic"
    printf '(exec /usr/bin/gcc \\\n -Wall -Wextra -std=c23 -g -iquote . -Iinclude -MF x.d -c a.c -o a.o)\n' > "$d/b_plain"
    printf 'gcc -Wall -Wextra -Wpedantic -std=c23 -g -I. -c a.c\n' > "$d/m_same"
    printf '(exec /usr/bin/gcc \\\n -Wall \\\n -Wextra \\\n -Wpedantic \\\n -std=c23 -g -iquote . -c a.c -o b.o)\n' > "$d/b_same"
    printf '# none\n-Wpedantic\n' > "$d/allow_bare"
    printf -- '-Wpedantic reason given\n' > "$d/allow_ok"
    : > "$d/allow_empty"
    : > "$d/empty"

    expect() { # name want_rc cmd...
        local name="$1" want="$2"; shift 2
        local got; "$@" >"$d/out" 2>&1; got=$?
        if [ "$got" -ne "$want" ]; then
            echo "self-test FAIL: $name (want $want, got $got)"; sed 's/^/    /' "$d/out"; fail=1
        fi
    }
    ALLOW="$d/allow_empty"
    expect "-Wpedantic difference fails" 1 compare "$d/m_pedantic" "$d/b_plain"
    grep -q 'make-only:  -Wpedantic' "$d/out" || { echo "self-test FAIL: difference not named"; fail=1; }
    expect "identical flags pass" 0 compare "$d/m_same" "$d/b_same"
    expect "empty extraction exits 2" 2 compare "$d/empty" "$d/b_same"
    ALLOW="$d/allow_ok"
    expect "allowlisted difference passes" 0 compare "$d/m_pedantic" "$d/b_plain"
    ALLOW="$d/allow_bare"
    expect "bare allowlist entry refused" 2 compare "$d/m_pedantic" "$d/b_plain"
    [ "$fail" -eq 0 ] && echo "flag_parity self-test: PASS"
    return "$fail"
}

case "${1:-}" in
    --self-test) self_test; exit $? ;;
    '') ;;
    *) echo "usage: $0 [--self-test]" >&2; exit 2 ;;
esac

tmp="$(mktemp -d)" || exit 2
trap 'rm -rf "$tmp"' EXIT
if [ -n "${FLAG_PARITY_MAKE_CMD:-}" ]; then cp "$FLAG_PARITY_MAKE_CMD" "$tmp/make"; else
    extract_make > "$tmp/make"; [ $? -eq 0 ] || exit 2; fi
if [ -n "${FLAG_PARITY_BAZEL_CMD:-}" ]; then cp "$FLAG_PARITY_BAZEL_CMD" "$tmp/bazel"; else
    extract_bazel > "$tmp/bazel"; [ $? -eq 0 ] || exit 2; fi
compare "$tmp/make" "$tmp/bazel"
exit $?
