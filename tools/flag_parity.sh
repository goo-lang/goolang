#!/usr/bin/env bash
# Flag parity between Make and Bazel, measured on EVERY C file of the compiler
# and the runtime archive.
#
# Usage:
#   tools/flag_parity.sh [--self-test]
#
# WHY. Make compiles with -Wpedantic -Werror and Bazel once did not, so a
# warning could break one build and pass the other. The Bazel binary will ship,
# so a flag difference in any file matters, not in one sample file.
#
# TWO COMPARISONS, ONE COMPILER FAMILY EACH (plan step 12a). The shipped build
# compiles with the downloaded clang 23.1.5; the legacy Make build compiles
# with gcc. A direct clang-against-gcc comparison differs in ten toolchain
# flags on every file, and an allowlist that accepts those on every file would
# also hide a real difference among them. So the gate is a chain:
#   1. make           against bazel-host_cc   (gcc and gcc)
#      `make -n -B lexer-legacy` against `bazel aquery --config=host_cc`, with
#      tools/flag-parity-allow.txt. This is the comparison the gate always
#      made; host_cc is the old default toolchain.
#   2. bazel-host_cc  against bazel-default   (gcc and clang, ONE build system)
#      The copts come from the same .bazelrc and BUILD files in both, so the
#      only accepted differences are the flags each toolchain adds itself,
#      listed in tools/flag-parity-toolchain-allow.txt.
# Together: every flag that the project sets reaches the shipped compile, and
# Make sets the same ones.
#
# Extraction (one "<source>TAB<command>" line for each translation unit):
#   Make:  `make -n -B lexer-legacy`, the Make compile rules. Since the flip
#          (plan Task 8) `make lexer` builds through Bazel and prints no gcc
#          line, so the Make side reads the legacy rules, which write only
#          under build/legacy/. A gcc line that names several src/*.c files
#          (the link line of the compiler) gives one pair for each file.
#   Bazel: `bazel aquery` of the CppCompile actions of //src/compiler:goo and
#          //src/runtime:goo_runtime_archive and their deps, kept when the
#          source is under src/. External repositories are dropped. A generated
#          source is mapped to its Make path (see ALIAS in the python code).
#
# Normalisation drops options that only name a path or only link: -I, -iquote,
# -isystem, -idirafter, -o, -MF, -MT, -MQ, -c, -MD, -MMD, -MP, -frandom-seed,
# -l*, -L*, -B*, -resource-dir <dir>, and .o/.a inputs. `-include X` and `-D X` keep their argument. The
# result is a set, so repetition and order do not count.
#
# A source that only one side compiles is a FAILURE, except a `@only` entry.
#
# Allowlists: tools/flag-parity-allow.txt (comparison 1) and
# tools/flag-parity-toolchain-allow.txt (comparison 2). Three line forms:
#   <flag> <reason>                    applies to every file
#   <flag> @<glob> <reason>            applies to the src/ files that match
#   @only <path> <reason>              the file may exist on one side only
# A line with no reason is a tool failure (exit 2). A scoped entry that allows
# nothing, and an @only entry for a file that both sides compile, are stale
# entries and fail the gate.
#
# Environment (used by --self-test):
#   FLAG_PARITY_MAKE_PAIRS, FLAG_PARITY_BAZEL_PAIRS,
#   FLAG_PARITY_SHIPPED_PAIRS                         pair files (Make,
#                                                     host_cc, default)
#   FLAG_PARITY_ALLOW, FLAG_PARITY_TOOLCHAIN_ALLOW    allowlist files
#
# Exit codes: 0 parity, 1 a difference or stale entry, 2 a tool failed (also:
# zero file pairs compared). Exit status is never read through a pipe.
set -uo pipefail
# Python sorts by code point, and sorted output must agree with it.
export LC_ALL=C

self="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
root="$(cd "$(dirname "$self")/.." && pwd)"
ALLOW="${FLAG_PARITY_ALLOW:-$root/tools/flag-parity-allow.txt}"
TOOLCHAIN_ALLOW="${FLAG_PARITY_TOOLCHAIN_ALLOW:-$root/tools/flag-parity-toolchain-allow.txt}"

PY='
import fnmatch, json, re, shlex, sys

# Bazel compiles the generated parser from a different directory than Make.
ALIAS = {"src/parser/gen/parser.tab.c": "src/parser/parser.tab.c"}
PATH_ARGS = {"-o", "-MF", "-MT", "-MQ", "-iquote", "-isystem", "-idirafter", "-I", "-L", "-l", "-resource-dir"}
DROP = {"-c", "-MD", "-MMD", "-MP"}

def norm(cmd):
    toks = shlex.split(cmd)
    if toks and toks[0].endswith("ccache"):
        toks = toks[1:]
    toks = toks[1:]
    out, i = set(), 0
    # -Wfoo and -Wno-foo cancel by order, and gcc takes the last. Keep only the
    # net state, so a toolchain -Wno-foo that a later -Wfoo overrides is not a
    # difference, and one that is NOT overridden is.
    warn = {}
    while i < len(toks):
        t = toks[i]; i += 1
        if t in PATH_ARGS:
            i += 1; continue
        if t in DROP or t.endswith((".c", ".o", ".a")) or t.startswith(("-frandom-seed=", "-I", "-L", "-l", "-iquote", "-isystem", "-B")):
            continue
        if t.startswith("-W") and t not in ("-W", "-Wl,"):
            name = t[5:] if t.startswith("-Wno-") else t[2:]
            warn[name] = not t.startswith("-Wno-")
            continue
        if t == "-include":
            out.add("-include " + toks[i]); i += 1; continue
        if t == "-D":
            out.add("-D" + toks[i]); i += 1; continue
        out.add(t)
    out.update(("-W" if on else "-Wno-") + n for n, on in warn.items())
    return out

def read_pairs(path):
    d = {}
    for line in open(path):
        line = line.rstrip("\n")
        if not line:
            continue
        src, cmd = line.split("\t", 1)
        d[src] = norm(cmd)
    return d

def read_allow(path):
    flags, only = [], {}
    for n, line in enumerate(open(path), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 3 if line.startswith("@only") else 2)
        if parts[0] == "@only":
            if len(parts) < 3:
                sys.exit("flag_parity: allowlist line %d: @only needs a path and a reason" % n)
            only[parts[1]] = parts[2]; continue
        if len(parts) >= 2 and parts[1].startswith("@"):
            scope = parts[1][1:]; reason = parts[2] if len(parts) > 2 else ""
        else:
            scope = None; reason = line[len(parts[0]):].strip()
        if not reason:
            sys.stderr.write("flag_parity: allowlist entry \x27%s\x27 has no reason\n" % parts[0])
            sys.exit(2)
        flags.append((parts[0], scope))
    return flags, only

def in_scope(scope, src):
    # A scope that starts with ! excludes the files it matches.
    if scope is None:
        return True
    if scope.startswith("!"):
        return not fnmatch.fnmatch(src, scope[1:])
    return fnmatch.fnmatch(src, scope)

def compare(mpath, bpath, apath, a_name="make", b_name="bazel"):
    try:
        m, b = read_pairs(mpath), read_pairs(bpath)
        flags, only = read_allow(apath)
    except OSError as e:
        sys.stderr.write("flag_parity: %s\n" % e); return 2
    both = sorted(set(m) & set(b))
    if not both:
        sys.stderr.write("flag_parity: no file pairs compared\n"); return 2
    bad, used_flags, used_only = [], set(), set()
    for s in sorted(set(m) ^ set(b)):
        if s in only:
            used_only.add(s); continue
        bad.append("%s-only file: %s" % (a_name if s in m else b_name, s))
    for s in both:
        for side, flagset in ((a_name + "-only", m[s] - b[s]), (b_name + "-only", b[s] - m[s])):
            for f in sorted(flagset):
                hit = [e for e in flags if e[0] == f and in_scope(e[1], s)]
                if hit:
                    used_flags.update(hit)
                else:
                    bad.append("%s: %s  %s" % (s, side, f))
    for e in flags:
        if e[1] is not None and e not in used_flags:
            bad.append("stale entry: %s @%s allows nothing" % e)
    for s in only:
        if s not in used_only:
            bad.append("stale entry: @only %s (both sides compile it, or neither)" % s)
    if bad:
        print("flag_parity: FAIL (%s against %s: %d file pairs compared)" % (a_name, b_name, len(both)))
        print("\n".join(bad)); return 1
    print("flag_parity: PASS (%s against %s: %d file pairs compared)" % (a_name, b_name, len(both))); return 0

def pairs_make(text, cc):
    # The value of $(CC), from the Makefile. Never guessed: a guess that
    # misses the CI spelling compares nothing (see the self-test).
    if not cc.strip():
        sys.stderr.write("flag_parity: no compiler given (FLAG_PARITY_CC is empty)\n"); sys.exit(2)
    prefix = cc.strip() + " "
    for line in text.splitlines():
        if not line.lstrip().startswith(prefix):
            continue
        for s in dict.fromkeys(t for t in shlex.split(line) if t.endswith(".c") and t.startswith("src/")):
            print(s + "\t" + line)

def pairs_bazel(text):
    for a in json.loads(text).get("actions", []):
        args = a["arguments"]
        srcs = [t for t in args if t.endswith(".c")]
        if len(srcs) != 1:
            sys.exit("flag_parity: action with %d sources" % len(srcs))
        s = re.sub(r"^bazel-out/[^/]+/bin/", "", srcs[0])
        if not s.startswith("src/"):
            continue
        print(ALIAS.get(s, s) + "\t" + shlex.join(args))

cmd = sys.argv[1]
if cmd == "compare":
    sys.exit(compare(*sys.argv[2:7]))
elif cmd == "make":
    pairs_make(sys.stdin.read(), sys.argv[2] if len(sys.argv) > 2 else "")
else:
    pairs_bazel(sys.stdin.read())
'

pyrun() { python3 -I -c "$PY" "$@"; }

extract_make() {
    local out
    [ -n "${FLAG_PARITY_CC:-}" ] || {
        echo "flag_parity: FLAG_PARITY_CC is not set (the Makefile passes \$(CC))" >&2; return 2; }
    out="$(cd "$root" && make -n -B lexer-legacy 2>&1)" || {
        echo "flag_parity: make -n failed" >&2; return 2; }
    printf '%s\n' "$out" | pyrun make "$FLAG_PARITY_CC"
}

# extract_bazel [bazel flags...]
extract_bazel() {
    local out
    out="$(cd "$root" && bazel aquery "$@" 'mnemonic("CppCompile", deps(//src/compiler:goo) union deps(//src/runtime:goo_runtime_archive))' --output=jsonproto 2>/dev/null)" || {
        echo "flag_parity: bazel aquery $* failed" >&2; return 2; }
    printf '%s\n' "$out" | pyrun bazel
}

self_test() {
    # A scrubbed PATH: the result must not depend on the tools of this machine.
    export PATH=/usr/bin:/bin
    local d; d="$(mktemp -d)" || return 2
    trap 'rm -rf "$d"' RETURN
    local fail=0 T=$'\t'
    pair() { printf '%s\t%s\n' "$1" "$2"; }
    {
        pair src/a.c 'gcc -Wall -Wpedantic -std=c23 -g -I. -c src/a.c -o a.o'
        pair src/b.c 'gcc -Wall -Wpedantic -std=c23 -g -c src/b.c -o b.o'
    } > "$d/m_ok"
    {
        pair src/a.c 'gcc -Wall -Wpedantic -std=c23 -g -iquote . -MF x.d -c src/a.c -o a.o'
        pair src/b.c 'gcc -Wall -Wpedantic -std=c23 -g -c src/b.c -o b.o -lm src/x.o'
    } > "$d/b_ok"
    { pair src/a.c 'gcc -Wall -Wpedantic -std=c23 -g -c src/a.c'
      pair src/b.c 'gcc -Wall -std=c23 -g -c src/b.c'; } > "$d/b_second"
    { pair src/a.c 'gcc -Wall -Wpedantic -std=c23 -g -c src/a.c'; } > "$d/b_missing"
    { pair src/a.c 'gcc -Wall -Wpedantic -std=c23 -g -c src/a.c'
      pair src/b.c 'gcc -Wall -Wpedantic -std=c23 -g -c src/b.c'
      pair src/c.c 'gcc -Wall -c src/c.c'; } > "$d/b_extra"
    : > "$d/empty"
    : > "$d/allow_empty"
    printf -- '-Wpedantic reason given\n' > "$d/allow_flag"
    printf -- '-Wpedantic @src/b.* only for b\n' > "$d/allow_scoped"
    printf -- '-Wpedantic @src/zzz/* stale\n' > "$d/allow_stale"
    printf -- '-Wpedantic\n' > "$d/allow_bare"
    printf -- '@only src/c.c Bazel-only until later\n' > "$d/allow_only"

    t() { # name want_rc make bazel allow [grep-pattern]
        local got out; out="$(pyrun compare "$d/$3" "$d/$4" "$d/$5" 2>&1)"; got=$?
        if [ "$got" -ne "$2" ]; then
            echo "self-test FAIL: $1 (want $2, got $got)"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        elif [ -n "${6:-}" ] && ! printf '%s\n' "$out" | grep -qF -- "$6"; then
            echo "self-test FAIL: $1 (output lacks '$6')"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        fi
    }
    t "identical flag sets pass" 0 m_ok b_ok allow_empty "2 file pairs compared"
    t "difference in the second file fails" 1 m_ok b_second allow_empty "src/b.c: make-only"
    t "file on one side only fails" 1 m_ok b_missing allow_empty "make-only file: src/b.c"
    t "bazel-only file fails" 1 m_ok b_extra allow_empty "bazel-only file: src/c.c"
    t "@only entry allows a one-sided file" 0 m_ok b_extra allow_only
    t "unscoped entry allows the difference" 0 m_ok b_second allow_flag
    t "scoped entry allows its own file" 0 m_ok b_second allow_scoped
    t "scoped entry does not cover another file" 1 m_ok b_missing allow_scoped
    t "stale scoped entry fails" 1 m_ok b_ok allow_stale "stale entry"
    t "stale @only entry fails" 1 m_ok b_ok allow_only "stale entry: @only"
    t "bare entry refused" 2 m_ok b_second allow_bare
    t "empty extraction exits 2" 2 empty empty allow_empty "no file pairs"

    # Make-side extraction. A compile line starts with $(CC). CI runs
    # `make CC=gcc-14` with no ccache, so the line starts with "gcc-14 ",
    # where a workstation prints "/usr/bin/ccache gcc ". A match on the
    # text " gcc " found 0 lines on CI and 69 here (PR 396, 2026-11-29).
    x() { # name cc want_rc want_pairs input
        local out got; out="$(printf '%s\n' "$5" | pyrun make "$2" 2>&1)"; got=$?
        if [ "$got" -ne "$3" ]; then
            echo "self-test FAIL: $1 (want rc $3, got $got)"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        elif [ "$3" -eq 0 ] && [ "$(printf '%s' "$out" | grep -c .)" -ne "$4" ]; then
            echo "self-test FAIL: $1 (want $4 pairs)"; printf '%s\n' "$out" | sed 's/^/    /'; fail=1
        fi
    }
    x "ccache-prefixed compile line" "/usr/bin/ccache gcc" 0 1 '/usr/bin/ccache gcc -Wall -c src/a.c -o a.o'
    x "bare gcc-14 compile line (CI)" "gcc-14" 0 1 'gcc-14 -Wall -c src/a.c -o a.o'
    x "bare gcc compile line" "gcc" 0 1 'gcc -Wall -c src/a.c -o a.o'
    x "other commands are not compile lines" "gcc" 0 0 $'bison -d src/parser/parser.y\nar rcs lib/x.a src/a.o\necho gcc src/a.c'
    x "no compiler given exits 2" "" 2 0 'gcc -Wall -c src/a.c -o a.o'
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
if [ -n "${FLAG_PARITY_MAKE_PAIRS:-}" ]; then cp "$FLAG_PARITY_MAKE_PAIRS" "$tmp/make"; else
    extract_make > "$tmp/make"; [ $? -eq 0 ] || exit 2; fi
if [ -n "${FLAG_PARITY_BAZEL_PAIRS:-}" ]; then cp "$FLAG_PARITY_BAZEL_PAIRS" "$tmp/bazel"; else
    extract_bazel --config=host_cc > "$tmp/bazel"; [ $? -eq 0 ] || exit 2; fi
if [ -n "${FLAG_PARITY_SHIPPED_PAIRS:-}" ]; then cp "$FLAG_PARITY_SHIPPED_PAIRS" "$tmp/shipped"; else
    extract_bazel > "$tmp/shipped"; [ $? -eq 0 ] || exit 2; fi

# Both comparisons run, so one report shows every difference. The worse
# status wins: 2 (a tool failed) over 1 (a difference) over 0.
pyrun compare "$tmp/make" "$tmp/bazel" "$ALLOW" make bazel-host_cc
rc1=$?
pyrun compare "$tmp/bazel" "$tmp/shipped" "$TOOLCHAIN_ALLOW" bazel-host_cc bazel-default
rc2=$?
if [ "$rc1" -eq 2 ] || [ "$rc2" -eq 2 ]; then exit 2; fi
if [ "$rc1" -ne 0 ] || [ "$rc2" -ne 0 ]; then exit 1; fi
exit 0
