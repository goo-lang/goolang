#!/usr/bin/env bash
# emit-llvm-probe (Makefile recipe, P5.2): --emit-llvm must emit IR ONLY, at
# exactly the -o path; without -o the default is <input-stem>.ll. Moved from
# the Make recipe; every assertion kept.
set -u

fail() { echo "FAIL: $1"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# COMPILER is the contract a Bazel sh_test uses to point this probe at the
# compiler it built: bin/goo does not exist inside the sandbox. Unset, this
# behaves as it did under make.
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
# A relative COMPILER (a Bazel rootpath) breaks as soon as a case changes
# directory, so name it absolutely. GOO_RUNTIME gets the same treatment.
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
if [ -n "${GOO_RUNTIME:-}" ]; then
    GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
    export GOO_RUNTIME
fi
# --self-test proves THIS script can go red. A pass-through stub (the control)
# must stay green, and a stub that breaks the behaviour under test (--emit-llvm without -o names the IR <stem>.out)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="emit_llvm_probe --self-test"
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT
    REAL="$COMPILER"
    stub() {
        { echo '#!/usr/bin/env bash'; echo "REAL='$REAL'"; printf '%s\n' "$1"; } > "$SW/goo"
        chmod +x "$SW/goo"
    }
    run() { COMPILER="$SW/goo" "$0" >"$SW/out.log" 2>&1; }

    stub '"$REAL" "$@"'
    if run; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$SW/out.log"; exit 1; fi

    stub '"$REAL" "$@"; rc=$?
has_o=0; src=""
for a in "$@"; do [ "$a" = "-o" ] && has_o=1; case "$a" in *.goo) src="$a";; esac; done
if [ "$has_o" -eq 0 ] && [ -n "$src" ] && [ -e "${src%.goo}.ll" ]; then mv "${src%.goo}.ll" "${src%.goo}.out"; fi
exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: --emit-llvm without -o names the IR <stem>.out)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: '--emit-llvm without -o names the IR <stem>.out' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"

printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("ir") }\n' > emit_llvm_probe.goo
[ -s emit_llvm_probe.goo ] || fail "empty fixture"
rm -f emit_llvm_probe.ll emit_llvm_probe.ll.ll
"$COMPILER" --emit-llvm emit_llvm_probe.goo -o emit_llvm_probe.ll >emit_llvm_probe.log 2>&1 \
    || { cat emit_llvm_probe.log; fail "compile failed"; }
if ! head -1 emit_llvm_probe.ll | grep -q '^; ModuleID'; then
    fail "-o path is not textual IR -- got: $(head -c 32 emit_llvm_probe.ll | LC_ALL=C tr -c '[:print:]' '.')"
fi
[ -e emit_llvm_probe.ll.ll ] && fail "stray .ll.ll written next to -o path"

# default naming without -o: IR at <stem>.ll, and no <stem>.out ELF
cp emit_llvm_probe.goo emit_llvm_default.goo
rm -f emit_llvm_default.ll emit_llvm_default.out emit_llvm_default.out.ll
"$COMPILER" --emit-llvm emit_llvm_default.goo >emit_llvm_default.log 2>&1 \
    || { cat emit_llvm_default.log; fail "default-name compile failed"; }
if ! head -1 emit_llvm_default.ll 2>/dev/null | grep -q '^; ModuleID'; then
    fail "default <stem>.ll missing or not IR"
fi
if [ -e emit_llvm_default.out ] || [ -e emit_llvm_default.out.ll ]; then
    fail "--emit-llvm still produced executable-path artifacts"
fi

# A value of no size: no load and no store. The address sanitizer reads the byte before the
# address of such an access, and reports an error or not, as the linker placed the globals.
cat > empty.goo <<'GOO'
package main

import "fmt"

type namer interface{ name() string }

type empty struct{}

func (empty) name() string { return "empty" }

type pair struct {
	none  empty
	count int
}

func main() {
	var n namer = empty{}
	p := &pair{count: 1}
	p.none = empty{}
	m := map[string]empty{"a": empty{}}
	c := make(chan empty, 1)
	c <- m["a"]
	fmt.Println(n.name(), p.none.name(), (<-c).name(), p.count)
}
GOO
"$COMPILER" --emit-llvm empty.goo -o empty.ll >empty.log 2>&1 || { cat empty.log; fail "empty.goo does not compile"; }
grep -q '^%empty = type {}$' empty.ll || fail "empty.goo has no type of no size, so the next check reads nothing"
if grep -nE '^ +(store|%[^ ]+ = load) (%empty|\{\}|\[0 x )' empty.ll; then
    fail "an access of 0 bytes, see above"
fi
"$COMPILER" empty.goo -o empty.bin >empty.log 2>&1 || { cat empty.log; fail "empty.goo does not link"; }
[ "$(./empty.bin)" = "empty empty empty 1" ] || fail "empty.goo prints: $(./empty.bin)"
echo "emit-llvm-probe: PASS (IR only, exact -o naming, <stem>.ll default, no access of 0 bytes)"
