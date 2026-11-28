#!/usr/bin/env bash
# Make a golden .expected.txt from real Go output (the oracle), so an accept
# golden is never hand-written.
#   go_expected.sh <fixture.goo> [<dir>...]   writes <fixture>.expected.txt
#   go_expected.sh --reject <fixture.goo>     prints Go's error lines on stdout
# Not a gate: CI may lack Go. Exit 0 on success, non-zero otherwise.
set -u

GO="${GO:-go}"

usage() {
    echo "usage: $0 [--reject] <fixture.goo> [<dir>...]" >&2
    exit 2
}

reject=0
if [ "${1:-}" = "--reject" ]; then
    reject=1
    shift
fi
[ $# -ge 1 ] || usage
fixture="$1"
shift

if ! command -v "$GO" >/dev/null 2>&1; then
    echo "go_expected: go is not installed ($GO)" >&2
    exit 1
fi
if [ ! -f "$fixture" ]; then
    echo "go_expected: no such fixture: $fixture" >&2
    exit 1
fi

tmp="$(mktemp -d)" || exit 1
trap 'rm -rf "$tmp"' EXIT

cp "$fixture" "$tmp/main.go" || exit 1
printf 'module x\n\ngo 1.27\n' > "$tmp/go.mod"
for d in "$@"; do
    if [ ! -d "$d" ]; then
        echo "go_expected: not a directory: $d" >&2
        exit 1
    fi
    cp -R "$d" "$tmp/$(basename "$d")" || exit 1
done

if [ "$reject" -eq 1 ]; then
    out="$tmp/build.out"
    if (cd "$tmp" && "$GO" build -o "$tmp/x.bin" . >"$out" 2>&1); then
        echo "go_expected: --reject fixture compiles under Go: $fixture" >&2
        exit 1
    fi
    cat "$out"
    exit 0
fi

out="$tmp/run.out"
if ! (cd "$tmp" && "$GO" run . >"$out"); then
    echo "go_expected: go run failed for $fixture" >&2
    exit 1
fi
cp "$out" "${fixture%.goo}.expected.txt"
