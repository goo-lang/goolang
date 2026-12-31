#!/usr/bin/env bash
# P5.4: CLI exit-code and stderr discipline — table-driven audit of bin/goo.
#
# Contract under test (docs/2026-07-08-v1-roadmap.md P5.4):
#   success = exit 0, parse error = 1, type error = 1, link failure nonzero,
#   run-failure propagation, ALL error text on stderr (stdout carries only
#   the program's requested output: compiled-program stdout, `goo help`).
#
# Runs in `make test` (target test-cli). Each row asserts three channels at
# once: exit code, exact-or-contains stdout, and a stderr mode (empty /
# nonempty / substring) — a regression on any one stream fails the row.
set -u

COMPILER=${1:?usage: cli_test.sh <path-to-goo>}
case "$COMPILER" in
  /*) ;;
  *) COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")" ;;
esac

WORK=build/cli_tests
rm -rf "$WORK"
mkdir -p "$WORK"

pass=0
fail=0

cat > "$WORK/ok.goo" <<'EOF'
package main

import "fmt"

func main() {
	fmt.Println("ok")
}
EOF

cat > "$WORK/parse_err.goo" <<'EOF'
package main

func main() { if { {
EOF

# Parse error where the bridge has read ahead: the rejected token is the `}`
# on line 5, column 1. The old text reported the lexer position instead.
printf 'package main\n\nfunc main() {\n\tx := 1 +\n}\n' > "$WORK/parse_err_tok.goo"

cat > "$WORK/type_err.goo" <<'EOF'
package main

import "fmt"

func main() {
	var x int = "not an int"
	fmt.Println(x)
}
EOF

cat > "$WORK/exit5.goo" <<'EOF'
package main

import "os"

func main() {
	os.Exit(5)
}
EOF

# A DIRECTORY entry package: `goo build .` compiles every source file in the
# directory as one package (Go's unit of compilation). Two files, with main.go
# calling a function declared in the sibling file, so the case fails if the
# files are compiled separately rather than as one package.
mkdir -p "$WORK/dirpkg"
cat > "$WORK/dirpkg/main.go" <<'EOF'
package main

import "fmt"

func main() {
	fmt.Println(greeting(), answer())
}
EOF
cat > "$WORK/dirpkg/helper.go" <<'EOF'
package main

func greeting() string {
	return "hello"
}

func answer() int {
	return 42
}
EOF

# A directory whose FIRST file (sorted) uses a const and a var that its SECOND
# file declares. Files are emitted in sorted order, so main.go's body is
# generated before helper.go's declarations unless every file's const and var
# declarations are emitted first.
mkdir -p "$WORK/constdir"
cat > "$WORK/constdir/a.go" <<'EOF2'
package main

import "fmt"

func main() {
	fmt.Println(N*2, V+1)
}
EOF2
cat > "$WORK/constdir/b.go" <<'EOF2'
package main

const N = 4

var V = 10
EOF2

# Issue #504: a const in the FIRST file (sorted) names a const that the
# SECOND file declares. The type checker must check Whole on demand.
mkdir -p "$WORK/constorder"
cat > "$WORK/constorder/a.go" <<'EOF2'
package main

const Half = Whole / 2
EOF2
cat > "$WORK/constorder/b.go" <<'EOF2'
package main

import "fmt"

const Whole = 64

func main() {
	fmt.Println(Half)
}
EOF2

# Issue #506: main is in the FIRST file and a LATER file has a var with a
# call in its initialiser. The call from main to goo.start needs the
# prototype before main's body is generated, whichever file has the var.
mkdir -p "$WORK/initorder"
cat > "$WORK/initorder/a.go" <<'EOF2'
package main

import "fmt"

func main() {
	fmt.Println(D)
}
EOF2
cat > "$WORK/initorder/b.go" <<'EOF2'
package main

func f() int {
	return 7
}

var D = f()
EOF2

# The two files of main give the name `util` to two packages. An import belongs to its
# file, so each file must call its own package.
mkdir -p "$WORK/importscope/one/util" "$WORK/importscope/two/util"
cat > "$WORK/importscope/a.go" <<'EOF2'
package main

import (
	"./one/util"
	"fmt"
)

func main() {
	fmt.Println(util.F(), other())
}
EOF2
cat > "$WORK/importscope/b.go" <<'EOF2'
package main

import "./two/util"

func other() int {
	return util.F()
}
EOF2
printf 'package util\n\nfunc F() int { return 1 }\n' > "$WORK/importscope/one/util/util.go"
printf 'package util\n\nfunc F() int { return 2 }\n' > "$WORK/importscope/two/util/util.go"

# The initialisation order across the files of main. The first variable is in
# the FIRST file, and it depends, through a function body in that file, on a
# variable of the SECOND file. Go initialises c, then b, then a.
mkdir -p "$WORK/bodyorder"
cat > "$WORK/bodyorder/a.go" <<'EOF2'
package main

import "fmt"

var a = show("a", get())

func get() int {
	return b
}

func main() {
	fmt.Println(a)
}
EOF2
cat > "$WORK/bodyorder/b.go" <<'EOF2'
package main

import "fmt"

var c = show("c", 3)

var b = show("b", 2)

func show(name string, v int) int {
	fmt.Println(name)
	return v
}
EOF2

# The init functions of a package run in the order of the file names, and in `goo test` the
# test files come last, although a_test.go sorts before b.go. The variables of ALL files
# come before the first init function.
mkdir -p "$WORK/initfuncs"
cat > "$WORK/initfuncs/b.go" <<'EOF2'
package main

import "fmt"

var fromB = show("var b", 1)

func init() { fmt.Println("init b", fromA) }

func main() { fmt.Println("main") }
EOF2
cat > "$WORK/initfuncs/a.go" <<'EOF2'
package main

import "fmt"

func init() { fmt.Println("init a 1", fromB) }

var fromA = show("var a", 2)

func show(name string, v int) int {
	fmt.Println(name)
	return v
}

func init() { fmt.Println("init a 2") }
EOF2
cat > "$WORK/initfuncs/a0_test.go" <<'EOF2'
package main

import (
	"fmt"
	"testing"
)

var fromTest = show("var test", 3)

func init() { fmt.Println("init test", fromB) }

func TestAll(t *testing.T) { fmt.Println("test") }
EOF2

# Issue #656: a method of one name in both files of main keeps its receiver on one
# type only, so the local of each caller must go to the heap. Before the repair,
# lines 1, 2 and 4 printed a value of clobber: the facts came from the file that
# codegen handled, and a generic function is emitted with the FIRST file.
mkdir -p "$WORK/methodfiles"
cat > "$WORK/methodfiles/a.go" <<'EOF2'
package main

type U struct{ n int }

func (u *U) keep() { u.n++ }

func inFirst(n int) {
	var t T
	t.v[0] = n
	t.keep()
}


type A struct{ v [4]int }

var keptA *A

func (a *A) set() { keptA = a }
EOF2
cat > "$WORK/methodfiles/b.go" <<'EOF2'
package main

import "fmt"

type T struct{ v [4]int }

var kept *T

func (t *T) keep() { kept = t }

type B struct{ n int }

func (b *B) set() { b.n++ }

func inSecond(n int) {
	var a A
	a.v[0] = n
	a.set()
}

func generic[X any](n int, x X) {
	var a A
	a.v[0] = n
	a.set()
}

func inBoth[X any](n int, x X) {
	var t T
	t.v[0] = n
	t.keep()
}

func clobber() int {
	var a [64]int
	for i := range a {
		a[i] = 900 + i
	}
	return a[7]
}

func main() {
	inFirst(1)
	clobber()
	fmt.Println(kept.v[0])
	inSecond(2)
	clobber()
	fmt.Println(keptA.v[0])
	generic[string](3, "x")
	clobber()
	fmt.Println(keptA.v[0])
	inBoth[string](4, "x")
	clobber()
	fmt.Println(kept.v[0])
	u, b := U{}, B{}
	u.keep()
	b.set()
	fmt.Println(u.n + b.n)
}
EOF2

# The second file of main declares functions with the names of builtins, and each
# one keeps its argument (#656). The first file calls them. Taken for the builtin,
# `cap(s)` and `append(w, ...)` let ARC free a slice that is still in use, which
# GOO_ARC_POISON makes visible, and `len(&a)` leaves `a` on the stack.
mkdir -p "$WORK/builtinfiles"
cat > "$WORK/builtinfiles/a.go" <<'EOF2'
package main

import "fmt"

func toCap(n int) {
	s := []int{n, n + 1}
	cap(s)
}

func toAppend(n int) {
	w := []string{fmt.Sprint("word ", n)}
	append(w, "unused")
}

func generic[X any](n int, x X) {
	var a A
	a.v[0] = n
	len(&a)
}

func clobber() int {
	var a [64]int
	for i := range a {
		a[i] = 900 + i
	}
	return a[7]
}

func main() {
	toCap(1)
	fmt.Println(ints[0], ints[1])
	toAppend(3)
	fmt.Println(words[0])
	generic[string](4, "x")
	clobber()
	fmt.Println(kept.v[0])
}
EOF2
cat > "$WORK/builtinfiles/b.go" <<'EOF2'
package main

type A struct{ v [4]int }

var (
	kept  *A
	ints  []int
	words []string
)

func len(a *A) { kept = a }

func cap(p []int) { ints = p }

func append(p []string, w string) { words = p }
EOF2

# A directory with no buildable source files must be refused cleanly.
mkdir -p "$WORK/emptydir"

# A package with no _test files: `goo test` reports Go's no-tests line, exit 0.
mkdir -p "$WORK/notests"
cat > "$WORK/notests/only.goo" <<'EOF'
package notests

func Add(a int, b int) int { return a + b }
EOF

# A Test-named function of the wrong shape is a COMPILE ERROR under `goo test`,
# never a silent skip — a skipped test reports success, which is worse than
# having no test at all. The reject-fixture harness cannot express this case:
# run_golden_reject.sh compiles in legacy mode, and discovery deliberately does
# not run for `goo build`, so a fixture there would compile clean and the suite
# would report a false failure. Hence a CLI row.
mkdir -p "$WORK/badsig"
cat > "$WORK/badsig/x_test.goo" <<'EOF'
package badsig

import "testing"

func TestWrongShape(a int, b int) int {
	return a + b
}

func main() {
	testing.Summary()
}
EOF

# The companion positive case. Without it, a discovery bug that rejects EVERY
# Test function still satisfies the negative row above.
#
# No main: the compiler synthesizes _testmain.goo. A hand-written main here
# would now collide with the generated one.
mkdir -p "$WORK/goodsig"
cat > "$WORK/goodsig/y_test.goo" <<'EOF'
package goodsig

import "testing"

func TestFine(t *testing.T) {
}
EOF

# A FAILING test. This is the row that proves a discovered test was actually
# CALLED: a passing run prints only `ok`, which a synthesized main that called
# nothing would also print. The --- FAIL header names the test, so it can only
# appear if testing.Run("TestBoom", TestBoom) was generated and executed.
mkdir -p "$WORK/failpkg"
cat > "$WORK/failpkg/boom_test.goo" <<'EOF'
package failpkg

import "testing"

func TestBoom(t *testing.T) {
	t.Errorf("boom %d", 42)
}
EOF

# A `package main` PROGRAM with tests. Every CLI tool is package main, so if
# this cannot be tested, no CLI tool can be. The synthesized _testmain.goo used
# to collide with the program's own main ("Function 'main' already declared").
mkdir -p "$WORK/mainpkg"
cat > "$WORK/mainpkg/tool.goo" <<'EOF'
package main

import "fmt"

func double(x int) int { return x * 2 }

func main() {
	fmt.Println(double(21))
}
EOF
cat > "$WORK/mainpkg/tool_test.goo" <<'EOF'
package main

import "testing"

func TestDouble(t *testing.T) {
	if double(21) != 42 {
		t.Errorf("double(21) = %d, want 42", double(21))
	}
}
EOF

# A _test file that declares NO test functions is not an error: the synthesized
# main just summarizes an empty run, the way `go test` does.
mkdir -p "$WORK/emptytests"
cat > "$WORK/emptytests/e_test.goo" <<'EOF'
package emptytests

func helper() int { return 1 }
EOF

# check <name> <want_exit> <want_stdout> <stderr_mode> <cmd...>
#   want_stdout: exact string, or "~substr" for contains
#   stderr_mode: "empty", "nonempty", or a substring stderr must contain
check() {
  local name="$1" want_exit="$2" want_stdout="$3" stderr_mode="$4"
  shift 4
  local out rc err bad=""
  out=$("$@" 2>"$WORK/stderr.txt")
  rc=$?
  err=$(cat "$WORK/stderr.txt")

  if [ "$rc" -ne "$want_exit" ]; then
    bad="exit=$rc want=$want_exit"
  fi
  case "$want_stdout" in
    "~"*)
      case "$out" in
        *"${want_stdout#\~}"*) ;;
        *) bad="$bad; stdout missing '${want_stdout#\~}'" ;;
      esac
      ;;
    *)
      if [ "$out" != "$want_stdout" ]; then
        bad="$bad; stdout='$out' want='$want_stdout'"
      fi
      ;;
  esac
  case "$stderr_mode" in
    empty)
      if [ -n "$err" ]; then bad="$bad; stderr not empty: '$(printf '%s' "$err" | head -c 100)'"; fi
      ;;
    nonempty)
      if [ -z "$err" ]; then bad="$bad; stderr empty (error text lost or on stdout)"; fi
      ;;
    *)
      case "$err" in
        *"$stderr_mode"*) ;;
        *) bad="$bad; stderr missing '$stderr_mode': got '$(printf '%s' "$err" | head -c 100)'" ;;
      esac
      ;;
  esac

  if [ -z "$bad" ]; then
    echo "  PASS $name"
    pass=$((pass + 1))
  else
    echo "  FAIL $name: ${bad#; }"
    fail=$((fail + 1))
  fi
}

# Diagnostic snippets (Review Focus 3 and 5). The type error sits in the SECOND
# file of a package directory, so the snippet must come from that file's text
# and not from the first one registered. A "./x.goo" spelling must render the
# snippet too, because the registry keys on the exact filename string.
mkdir -p "$WORK/twofile"
cat > "$WORK/twofile/a.go" <<'EOF2'
package main

func main() {
	helper()
}
EOF2
cat > "$WORK/twofile/b.go" <<'EOF2'
package main

func helper() {
	var second int = "in second file"
	_ = second
}
EOF2
cp "$WORK/type_err.goo" "$WORK/dotslash.goo"

echo "=== cli_test: exit-code and stderr discipline (P5.4) ==="

#     name                    exit  stdout        stderr-mode          command
check compile-success         0     ""            empty                "$COMPILER" "$WORK/ok.goo" -o "$WORK/ok_bin"
check compiled-binary-runs    0     "ok"          empty                "$WORK/ok_bin"
check run-success             0     "ok"          empty                "$COMPILER" run "$WORK/ok.goo"
check run-exit-propagation    5     ""            empty                "$COMPILER" run "$WORK/exit5.goo"
check parse-error             1     ""            ": error: syntax error" "$COMPILER" "$WORK/parse_err.goo" -o "$WORK/pe_bin"
check parse-error-names-token 1     ""            ":5:1: error: syntax error, unexpected '}'" "$COMPILER" "$WORK/parse_err_tok.goo" -o "$WORK/pet_bin"
check parse-error-no-trailer  0     ""            empty                sh -c "! '$COMPILER' '$WORK/parse_err_tok.goo' -o '$WORK/pet_bin' 2>&1 | grep -q 'Parse failed'"
check type-error              1     ""            ": error: Cannot assign string to int64"        "$COMPILER" "$WORK/type_err.goo" -o "$WORK/te_bin"
check snippet-on-type-error   1     ""            " | 	var x int = \"not an int\"" "$COMPILER" "$WORK/type_err.goo" -o "$WORK/te_bin"
check missing-input           1     ""            "Cannot open file"   "$COMPILER" "$WORK/does_not_exist.goo" -o "$WORK/mi_bin"
check no-input-file           1     ""            "No input file"      "$COMPILER"
check no-position-error-form  0     ""            empty                sh -c "'$COMPILER' '$WORK/does_not_exist.goo' -o '$WORK/mi_bin' 2>&1 >/dev/null | head -n 1 | grep -q '^goo: error: '"
check no-position-no-input-form 0   ""            empty                sh -c "'$COMPILER' 2>&1 >/dev/null | head -n 1 | grep -q '^goo: error: '"
check unknown-flag            1     ""            nonempty             "$COMPILER" --totally-bogus-flag "$WORK/ok.goo"
check link-failure            1     ""            "-lgootest_bogus_xyz" "$COMPILER" "$WORK/ok.goo" -l gootest_bogus_xyz -o "$WORK/lf_bin"
check build-extra-arg         1     ""            "unexpected argument" "$COMPILER" build "$WORK/ok.goo" stray_arg
check run-emit-llvm-conflict  1     ""            "cannot be combined" "$COMPILER" run --emit-llvm "$WORK/ok.goo"
check help-on-stdout          0     "~Usage:"     empty                "$COMPILER" help
check snippet-second-file     1     ""            "var second int = \"in second file\"" sh -c "cd '$WORK/twofile' && '$COMPILER' build ."
check snippet-dot-slash-name  1     ""            " | 	var x int = \"not an int\"" sh -c "cd '$WORK' && '$COMPILER' ./dotslash.goo -o dot_bin"
# Directory entry package (`goo build .`). The output is named after the
# DIRECTORY, which is Go's rule for `go build .`, so the binary is dirpkg.
check dir-build                0     ""            empty                sh -c "cd '$WORK/dirpkg' && '$COMPILER' build ."
check dir-binary-runs          0     "hello 42"    empty                "$WORK/dirpkg/dirpkg"
# Building ./dirpkg from the PARENT would name the output after the directory
# that already exists there. Real go1.26.1 refuses with this same wording.
check dir-output-collision     1     ""            "already exists and is a directory" sh -c "cd '$WORK' && '$COMPILER' build ./dirpkg"
check dir-const-forward-ref    0     ""            empty                sh -c "cd '$WORK/constdir' && '$COMPILER' build ."
check dir-const-forward-run    0     "8 11"        empty                "$WORK/constdir/constdir"
check dir-const-order-build    0     ""            empty                sh -c "cd '$WORK/constorder' && '$COMPILER' build ."
check dir-const-order-run      0     "32"          empty                "$WORK/constorder/constorder"
check dir-body-order-build     0     ""            empty                sh -c "cd '$WORK/bodyorder' && '$COMPILER' build ."
check dir-body-order-run       0     $'c\nb\na\n2'  empty                "$WORK/bodyorder/bodyorder"
check dir-init-order-build     0     ""            empty                sh -c "cd '$WORK/initorder' && '$COMPILER' build ."
check dir-init-order-run       0     "7"           empty                "$WORK/initorder/initorder"
check dir-init-funcs-build     0     ""            empty                sh -c "cd '$WORK/initfuncs' && '$COMPILER' build ."
check dir-init-funcs-run       0     $'var a\nvar b\ninit a 1 1\ninit a 2\ninit b 2\nmain' empty "$WORK/initfuncs/initfuncs"
check test-init-funcs          0     $'var a\nvar b\nvar test\ninit a 1 1\ninit a 2\ninit b 2\ninit test 1\ntest\nok' empty sh -c "cd '$WORK/initfuncs' && '$COMPILER' test ."
check dir-import-scope-build   0     ""            empty                sh -c "cd '$WORK/importscope' && '$COMPILER' build ."
check dir-import-scope-run     0     "1 2"         empty                "$WORK/importscope/importscope"
check dir-method-files-build   0     ""            empty                sh -c "cd '$WORK/methodfiles' && '$COMPILER' build ."
check dir-method-files-run     0     $'1\n2\n3\n4\n2' empty             "$WORK/methodfiles/methodfiles"
check dir-builtin-files-build  0     ""            empty                sh -c "cd '$WORK/builtinfiles' && '$COMPILER' build ."
check dir-builtin-files-run    0     $'1 2\nword 3\n4' empty            env GOO_ARC_POISON=1 "$WORK/builtinfiles/builtinfiles"

# Two packages with the same name each declare a type T. The program dump gives each
# type its own entry. It keyed a named type by the package name, so the two were one.
mkdir -p "$WORK/dumpnames/a/util" "$WORK/dumpnames/b/util"
printf 'package util\n\ntype T struct{ A int }\n\nfunc New() T { return T{1} }\n' > "$WORK/dumpnames/a/util/util.goo"
printf 'package util\n\ntype T struct{ B string }\n\nfunc New() T { return T{"x"} }\n' > "$WORK/dumpnames/b/util/util.goo"
printf 'package main\n\nimport (\n\ta "./a/util"\n\tb "./b/util"\n\t"fmt"\n)\n\nfunc main() {\n\tfmt.Println(a.New().A, b.New().B)\n}\n' > "$WORK/dumpnames/main.goo"
check dump-same-name-types     0     "2"           empty                sh -c "cd '$WORK/dumpnames' && '$COMPILER' --emit-program main.goo | grep -c '\"kind\": \"STRUCT\"'"
# One release plan covers the files of a package. The dump puts each function in its own file.
mkdir -p "$WORK/dumpfiles"
printf 'package main\n\nfunc main() {\n\tprintln(size([]byte("ab")))\n}\n' > "$WORK/dumpfiles/a.goo"
printf 'package main\n\nfunc size(b []byte) int {\n\ts := string(b)\n\treturn len(s)\n}\n' > "$WORK/dumpfiles/b.goo"
check dump-plan-of-each-file   0     $'"./a.goo" "main"\n"./b.goo" "size"' empty sh -c "cd '$WORK/dumpfiles' && '$COMPILER' --emit-program . | sed -n 's/^      \"file\": \(.*\),\$/\1/p; s/^          \"function\": \(\".*\"\),\$/\1/p' | paste -d ' ' - -"
check dir-no-sources           1     ""            "no buildable source files" "$COMPILER" build "$WORK/emptydir"
# `goo test` on a package with no _test files: Go prints a no-tests line and
# exits 0 rather than treating it as an error.
check test-no-test-files       0     "~[no test files]" empty  sh -c "cd '$WORK/notests' && '$COMPILER' test ."
# Test discovery: a Test-named function of the wrong shape is rejected by name,
# with the expected signature spelled out. The positive row is the guard that
# the rejection is targeted rather than blanket.
check test-bad-signature       1     ""            "must have signature func(t *testing.T)" sh -c "cd '$WORK/badsig' && '$COMPILER' test ."
check test-good-signature      0     "~ok"         empty                sh -c "cd '$WORK/goodsig' && '$COMPILER' test ."
# Synthesis: `goo test` on a package with NO hand-written main runs its tests.
# The failure row is the one that proves a discovered test was really called.
check test-runs-tests          0     "~ok"         empty                sh -c "cd examples/testpkg && '$COMPILER' test ."
check test-reports-failure     1     "~--- FAIL: TestBoom" empty        sh -c "cd '$WORK/failpkg' && '$COMPILER' test ."
check test-empty-test-file     0     "~ok"         empty                sh -c "cd '$WORK/emptytests' && '$COMPILER' test ."
# A package main PROGRAM must be testable: the synthesized main replaces the
# program's own, which is what `go test` does for package main too.
check test-package-main       0     "~ok"         empty                sh -c "cd '$WORK/mainpkg' && '$COMPILER' test ."
# ...and the program itself still builds and runs normally.
check test-package-main-builds 0    "42"          empty                sh -c "cd '$WORK/mainpkg' && '$COMPILER' run ."

# M2: a source file that is a pipe has no size, so the reader cannot use
# ftell to size its buffer. The file reaches the compiler through a pipe, not
# a regular file. bash sets pipefail so a failing cat cannot hide behind goo.
check stdin-source-builds     0     ""            empty                bash -c "set -o pipefail; cat '$WORK/ok.goo' | timeout 10 '$COMPILER' build -o '$WORK/stdin_bin' /dev/stdin"
check stdin-binary-runs       0     "ok"          empty                "$WORK/stdin_bin"

# L5: a FIFO named like a source file must be skipped. Opening it blocks
# forever, so every run carries timeout 10 and a hang fails the row.
FIFO_DIR=$(mktemp -d "$WORK/fifo.XXXXXX") || { echo "  FAIL fifo-setup: mktemp"; exit 1; }
cp "$WORK/ok.goo" "$FIFO_DIR/main.go"
mkfifo "$FIFO_DIR/y.go" || { echo "  FAIL fifo-setup: mkfifo"; exit 1; }
check fifo-source-skipped     0     ""            empty                sh -c "cd '$FIFO_DIR' && timeout 10 '$COMPILER' build ."
rm -rf "$FIFO_DIR"

# M4: ast_add_child appends in constant time, so the parse of a call with
# 200,000 arguments finishes well under the 5 s deadline (0.5 s measured on
# 2026-11-27). This row checks the parse only. A full `goo build` of the same
# input took 41 s on 2026-11-27: a later stage is still quadratic. The
# follow-up is coord task goolang:A-m4-build-quadratic.
python3 -c '
with open("'"$WORK"'/large_args.goo", "w") as f:
    f.write("package main\n\nfunc f(a ...int) {}\n\nfunc main() {\n    f(")
    f.write(", ".join(["1"] * 200000))
    f.write(")\n}\n")
'
check large-arg-list          0     ""            empty                sh -c "timeout 5 '$COMPILER' --emit-ast-json '$WORK/large_args.goo' >/dev/null"

# A long sibling list must not cost one stack frame per node when the AST is
# freed. 200,000 statements in one block overflowed the 8 MiB stack in
# ast_node_free (SIGSEGV, exit 139) after the dump was written.
python3 -c '
with open("'"$WORK"'/long_block.goo", "w") as f:
    f.write("package main\n\nfunc main() {\n")
    for i in range(100000):
        f.write("    x%d := 1\n    _ = x%d\n" % (i, i))
    f.write("}\n")
'
check long-block-free         0     ""            empty                sh -c "timeout 20 '$COMPILER' --emit-ast-json '$WORK/long_block.goo' >/dev/null"

# A copied or moved compiler has no lib/ beside it. It must find the runtime
# archive through GOOROOT, from a working directory that is not the repo root.
ROOT_ABS="$(pwd)"
mkdir -p "$WORK/moved"
cp "$COMPILER" "$WORK/moved/goo"
check moved-compiler-gooroot  0     ""            empty                sh -c "cd '$WORK/moved' && env -u GOO_RUNTIME GOOROOT='$ROOT_ABS' ./goo '$ROOT_ABS/$WORK/ok.goo' -o moved_bin"

# The lexer checks syntax only. A literal whose VALUE is too large is valid Go
# syntax, so --emit-ast-json (parse only) must accept it. The type checker
# refuses it (tests/golden/reject/*_overflow*).
cat > "$WORK/float_overflow_lit.goo" <<'EOF2'
package main

const n = 1e646456992

func main() {
	_ = n
}
EOF2
cat > "$WORK/int_overflow_lit.goo" <<'EOF2'
package main

const q = 100000000000000000000

func main() {
	_ = q
}
EOF2
check parse-float-overflow-lit 0 ""           empty                sh -c "'$COMPILER' --emit-ast-json '$WORK/float_overflow_lit.goo' >/dev/null"
check parse-int-overflow-lit   0 ""           empty                sh -c "'$COMPILER' --emit-ast-json '$WORK/int_overflow_lit.goo' >/dev/null"

# --sim: a program runs on the deterministic simulator (spec 5.1). Each row
# is one shell script, so a row can compare two runs.
SIMDIR="$ROOT_ABS/tests/sim_cli"
cat > "$WORK/sim_run_pass.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf goo-sim-traces
plain=\$('$COMPILER' run '$SIMDIR/chan_fanin.goo') || exit 91
simout=\$('$COMPILER' run --sim --seed=3 '$SIMDIR/chan_fanin.goo') || exit 92
[ "\$plain" = "\$simout" ] || { echo "stdout differs: '\$plain' vs '\$simout'"; exit 93; }
head -n 1 goo-sim-traces/3.trace | grep -q 'seed=3' || exit 94
head -n 1 goo-sim-traces/3.trace | grep -q 'workers=8' || exit 95
echo sim-ok
EOS
check sim_run_pass 0 "sim-ok" empty bash "$WORK/sim_run_pass.sh"

cat > "$WORK/sim_run_replays.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf goo-sim-traces
'$COMPILER' run --sim --seed=3 '$SIMDIR/chan_fanin.goo' >/dev/null || exit 91
cp goo-sim-traces/3.trace first.trace || exit 92
'$COMPILER' run --sim --seed=3 '$SIMDIR/chan_fanin.goo' >/dev/null || exit 93
cmp first.trace goo-sim-traces/3.trace || exit 94
echo replay-ok
EOS
check sim_run_replays 0 "replay-ok" empty bash "$WORK/sim_run_replays.sh"

cat > "$WORK/sim_build_binary.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf goo-sim-traces simbin_traces
'$COMPILER' run --sim --seed=3 '$SIMDIR/chan_fanin.goo' >/dev/null || exit 91
'$COMPILER' build --sim -o simbin '$SIMDIR/chan_fanin.goo' || exit 92
mkdir simbin_traces
GOO_SIM_SEED=3 GOO_SIM_TRACE_DIR=simbin_traces GOO_SIM_WORKERS=8 ./simbin >/dev/null || exit 93
cmp goo-sim-traces/3.trace simbin_traces/3.trace || exit 94
echo build-ok
EOS
check sim_build_binary 0 "build-ok" empty bash "$WORK/sim_build_binary.sh"

cat > "$WORK/sim_ir_unchanged.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
# The module id carries the output name, so both runs write ir.ll, in two directories.
mkdir -p ir_plain ir_sim
'$COMPILER' --emit-llvm -o ir_plain/ir.ll '$SIMDIR/chan_fanin.goo' || exit 91
'$COMPILER' --emit-llvm --sim -o ir_sim/ir.ll '$SIMDIR/chan_fanin.goo' || exit 92
grep -q 'goo_sim_program_main' ir_sim/ir.ll || exit 93
! grep -q 'goo_sim_program_main' ir_plain/ir.ll || exit 94
sed 's/goo_sim_program_main/main/g' ir_sim/ir.ll > ir_sim/back.ll
cmp ir_plain/ir.ll ir_sim/back.ll || exit 95
echo ir-ok
EOS
check sim_ir_unchanged 0 "ir-ok" empty bash "$WORK/sim_ir_unchanged.sh"

# Package far under --sim is the simulated network. sim-far-probe holds its rules.
check sim_far_runs 0 "far 2.5" "" "$COMPILER" run --sim --trace-dir="$WORK/far_tr" "$SIMDIR/far_import.goo"

check flag_seeds_zero        1 "" "goo: error: --seeds" "$COMPILER" test --sim --seeds=0 "$WORK/goodsig"
check flag_seed_not_number   1 "" "goo: error: --seed" "$COMPILER" run --sim --seed=abc "$WORK/ok.goo"
check flag_workers_17        1 "" "goo: error: --sim-workers" "$COMPILER" run --sim --sim-workers=17 "$WORK/ok.goo"
check flag_seed_without_sim  1 "" "goo: error: --seed" "$COMPILER" run --seed=3 "$WORK/ok.goo"
check flag_seeds_with_run    1 "" "goo: error: --seeds" "$COMPILER" run --sim --seeds=3 "$WORK/ok.goo"
# `goo build --sim` makes a binary and runs nothing, so a seed, a trace
# directory and a worker count do nothing there (the binary reads
# GOO_SIM_SEED and the other variables when it runs). One diagnostic each.
check flag_build_seed        1 "" "goo: error: --seed is for" "$COMPILER" build --sim --seed=3 -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_build_trace_dir   1 "" "goo: error: --trace-dir is for" "$COMPILER" build --sim --trace-dir=x -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_build_workers     1 "" "goo: error: --sim-workers is for" "$COMPILER" build --sim --sim-workers=4 -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_build_expect      1 "" "goo: error: --expect is for" "$COMPILER" build --sim --expect=deadlock -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_build_fault       1 "" "goo: error: --fault is for" "$COMPILER" build --sim --fault=loss -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_fault_no_sim      1 "" "goo: error: --fault needs --sim" "$COMPILER" run --fault=loss "$WORK/ok.goo"
check flag_fault_unknown     1 "" "goo: error: --fault takes a list of disconnect, kill, late, loss, power-cut, repeat, split, sync-error, torn-block, got 'loss,lost'" "$COMPILER" run --sim --fault=loss,lost "$WORK/ok.goo"
check flag_fault_empty       1 "" "goo: error: --fault takes a list of disconnect, kill, late, loss, power-cut, repeat, split, sync-error, torn-block, got ''" "$COMPILER" run --sim --fault= "$WORK/ok.goo"
check flag_stop_with_run     1 "" "goo: error: --fault: kill and power-cut are for 'goo test' only" "$COMPILER" run --sim --fault=late,kill "$WORK/ok.goo"
check flag_torn_no_cut       1 "" "goo: error: --fault: torn-block needs power-cut" "$COMPILER" test --sim --fault=kill,torn-block "$WORK/goodsig"
check flag_cut_at_no_fault   1 "" "goo: error: --power-cut-at needs --fault=power-cut or --fault=kill" "$COMPILER" test --sim --fault=late --power-cut-at=3 "$WORK/goodsig"
check flag_cut_at_no_sim     1 "" "goo: error: --power-cut-at needs --sim" "$COMPILER" test --power-cut-at=3 "$WORK/goodsig"
check flag_cut_at_zero       1 "" "goo: error: --power-cut-at needs a number from 1" "$COMPILER" test --sim --fault=kill --power-cut-at=0 "$WORK/goodsig"
check flag_expect_no_sim     1 "" "goo: error: --expect needs --sim" "$COMPILER" run --expect=deadlock "$WORK/ok.goo"
check flag_expect_value      1 "" "goo: error: --expect takes one value, 'deadlock', got 'pass'" "$COMPILER" run --sim --expect=pass "$WORK/ok.goo"

# --target writes one object for another machine, so an option about the host, a run or
# another output is one diagnostic. tests/freestanding holds what the object can contain.
check flag_target_unknown    1 "" "goo: error: --target=arm: not a known target (known: armv5te-none-eabi, i386-unknown-none-elf, riscv64-unknown-none-elf)" "$COMPILER" build --target=arm -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_run        1 "" "goo: error: --target cannot be used with 'goo run'" "$COMPILER" run --target=i386-unknown-none-elf "$WORK/ok.goo"
check flag_target_test       1 "" "goo: error: --target cannot be used with 'goo test'" "$COMPILER" test --target=i386-unknown-none-elf "$WORK/goodsig"
check flag_target_sim        1 "" "goo: error: --target cannot be used with --sim" "$COMPILER" build --target=i386-unknown-none-elf --sim -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_cpu        1 "" "goo: error: --target cannot be used with --target-cpu" "$COMPILER" build --target=i386-unknown-none-elf --target-cpu=haswell -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_lib        1 "" "goo: error: --target cannot be used with -l" "$COMPILER" build --target=i386-unknown-none-elf -l m -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_qir        1 "" "goo: error: --target cannot be used with --emit-qir" "$COMPILER" build --target=i386-unknown-none-elf --emit-qir -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_qasm       1 "" "goo: error: --target cannot be used with --emit-qasm3" "$COMPILER" build --target=i386-unknown-none-elf --emit-qasm3 -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_mlir       1 "" "goo: error: --target cannot be used with --emit-mlir" "$COMPILER" build --target=i386-unknown-none-elf --emit-mlir -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_sv       1 "" "goo: error: --target cannot be used with --emit-sv" "$COMPILER" build --target=i386-unknown-none-elf --emit-sv -o "$WORK/flag_bin" "$WORK/ok.goo"
check flag_target_fpga       1 "" "goo: error: --target cannot be used with --check-fpga" "$COMPILER" build --target=i386-unknown-none-elf --check-fpga -o "$WORK/flag_bin" "$WORK/ok.goo"

cat > "$WORK/sim_deadlock_verdict.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
'$COMPILER' run --sim --seed=5 '$SIMDIR/deadlock.goo' >/dev/null 2>dl_err.txt
rc=\$?
[ \$rc -eq 10 ] || { echo "rc=\$rc"; exit 91; }
grep -q 'goo: sim: seed 5 ended deadlock; replay: goo run --sim --seed=5 --sim-workers=8 ' dl_err.txt || { cat dl_err.txt; exit 92; }
echo deadlock-ok
EOS
check sim_deadlock_verdict 0 "deadlock-ok" empty bash "$WORK/sim_deadlock_verdict.sh"

# The replay line of `goo run --sim` is paste-ready: it keeps --trace-dir and
# the program arguments, and it quotes a path or an argument that a shell
# would split. Run a failing program (exit 3) with a path that holds a space
# and with `-- x 'y z'`, paste the printed line into eval, and require the
# same exit code and stdout.
mkdir -p "$WORK/replay dir"
cat > "$WORK/replay dir/args it.goo" <<'EOF2'
package main

import (
	"fmt"
	"os"
)

func main() {
	for i, a := range os.Args[1:] {
		fmt.Printf("arg%d=<%s>\n", i, a)
	}
	os.Exit(3)
}
EOF2
cat > "$WORK/sim_replay_line_pasteable.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf tr3
out1=\$('$COMPILER' run --sim --trace-dir=tr3 --seed=5 'replay dir/args it.goo' -- x 'y z' 2>rl_err.txt)
rc1=\$?
[ \$rc1 -eq 3 ] || { echo "rc1=\$rc1"; cat rl_err.txt; exit 91; }
line=\$(sed -n 's/^goo: sim: seed 5 ended [^;]*; replay: //p' rl_err.txt)
[ -n "\$line" ] || { echo "no replay line"; cat rl_err.txt; exit 92; }
case "\$line" in
  *"--trace-dir=tr3"*"'replay dir/args it.goo'"*"-- x 'y z'") ;;
  *) echo "replay line: \$line"; exit 93 ;;
esac
rm -rf tr3
cmd="'$COMPILER' \${line#goo }"
out2=\$(eval "\$cmd" 2>/dev/null)
rc2=\$?
[ \$rc2 -eq 3 ] || { echo "rc2=\$rc2 for: \$cmd"; exit 94; }
[ "\$out1" = "\$out2" ] || { echo "stdout differs: [\$out1] [\$out2]"; exit 95; }
case "\$out1" in *"arg1=<y z>"*) ;; *) echo "args lost: \$out1"; exit 96 ;; esac
echo replay-ok
EOS
check sim_replay_line_pasteable 0 "replay-ok" empty bash "$WORK/sim_replay_line_pasteable.sh"

cat > "$WORK/sim_time_limit_busy_main.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf busy_tr
'$COMPILER' run --sim --seed=1 --trace-dir=busy_tr '$SIMDIR/busy_main.goo' >/dev/null 2>busy_err.txt
rc=\$?
[ \$rc -eq 13 ] || { echo "rc=\$rc"; cat busy_err.txt; exit 91; }
! grep -q 'ASSERT FAILED' busy_err.txt || { cat busy_err.txt; exit 92; }
head -1 busy_tr/1.trace | grep -q 'verdict=time-limit' || exit 93
echo busy-ok
EOS
check sim_time_limit_busy_main 0 "busy-ok" empty bash "$WORK/sim_time_limit_busy_main.sh"

cat > "$WORK/loop_allocas_in_entry.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
'$COMPILER' --emit-llvm -o loop_scratch.ll '$SIMDIR/loop_scratch.goo' || exit 91
[ -s loop_scratch.ll ] || exit 92
python3 -I '$SIMDIR/alloca_in_entry.py' loop_scratch.ll || exit 93
'$COMPILER' run '$SIMDIR/loop_scratch.goo' > loop_scratch.out 2>&1 || exit 94
cmp -s loop_scratch.out '$SIMDIR/loop_scratch.expected.txt' || { cat loop_scratch.out; exit 95; }
echo allocas-ok
EOS
check loop_allocas_in_entry 0 "allocas-ok" empty bash "$WORK/loop_allocas_in_entry.sh"

# goo test --sim --seeds N: one process per seed, a replay of each failure.
cat > "$WORK/sim_test_all_pass.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf goo-sim-traces
out=\$('$COMPILER' test --sim --seeds=50 '$SIMDIR/pkg_pass') || exit 91
printf '%s\n' "\$out" | grep -qx 'sim: 50 seeds: 50 pass' || { echo "\$out"; exit 92; }
[ "\$(printf '%s\n' "\$out" | grep -cx ok)" -eq 1 ] || { echo "\$out"; exit 93; }
[ -f goo-sim-traces/1.trace ] && [ -f goo-sim-traces/50.trace ] || exit 94
echo all-pass-ok
EOS
check test_sim_all_pass 0 "all-pass-ok" empty bash "$WORK/sim_test_all_pass.sh"

# pkg_order fails only when the sender of 2 is scheduled first. The row also
# needs seeds that PASS, or the test would be a test of "always fails".
cat > "$WORK/sim_test_order_bug.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf goo-sim-traces
out=\$('$COMPILER' test --sim --seeds=200 '$SIMDIR/pkg_order')
rc=\$?
[ "\$rc" -eq 1 ] || { echo "rc=\$rc"; echo "\$out" | tail -5; exit 91; }
nfail=\$(printf '%s\n' "\$out" | grep -c '^sim: seed ')
[ "\$nfail" -ge 1 ] && [ "\$nfail" -lt 200 ] || { echo "nfail=\$nfail"; exit 92; }
echo "failing seeds: \$nfail of 200" >&2
printf '%s\n' "\$out" | grep -q '^sim: 200 seeds: .* pass' || { echo "\$out" | tail -3; exit 93; }
line=\$(printf '%s\n' "\$out" | grep -m1 '^ *replay: ')
seed=\$(printf '%s\n' "\$out" | grep -m1 '^sim: seed ' | cut -d' ' -f3)
cmd=\${line#*replay: }
case \$cmd in 'goo test --sim --seeds=1 --first-seed='*) ;; *) echo "line: \$line"; exit 94 ;; esac
rout=\$(eval "'$COMPILER'" \${cmd#goo })
rrc=\$?
[ "\$rrc" -eq 1 ] || { echo "replay rc=\$rrc"; exit 95; }
printf '%s\n' "\$rout" | grep -q "^sim: seed \$seed " || { echo "\$rout"; exit 96; }
echo order-bug-ok
EOS
check test_sim_order_bug 0 "order-bug-ok" nonempty bash "$WORK/sim_test_order_bug.sh"

cat > "$WORK/sim_test_deadlock_seed.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
out=\$('$COMPILER' test --sim --seeds=20 '$SIMDIR/pkg_deadlock' 2>/dev/null)
rc=\$?
[ "\$rc" -eq 1 ] || { echo "rc=\$rc"; exit 91; }
printf '%s\n' "\$out" | grep -qx 'sim: 20 seeds: 20 deadlock' || { echo "\$out"; exit 92; }
echo deadlock-seed-ok
EOS
check deadlock_seed 0 "deadlock-seed-ok" empty bash "$WORK/sim_test_deadlock_seed.sh"

cat > "$WORK/sim_test_step_limit_seed.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
# The default step limit is 1,000,000, but a loop on a channel reaches the time
# limit first (1 us a step plus the cost of every wake-up), so the row lowers
# the step limit. The driver passes its own environment to the child.
out=\$(GOO_SIM_STEP_LIMIT=2000 '$COMPILER' test --sim --seeds=1 '$SIMDIR/pkg_step')
rc=\$?
[ "\$rc" -eq 1 ] || { echo "rc=\$rc"; exit 91; }
printf '%s\n' "\$out" | grep -q '^sim: seed 1 step-limit\$' || { echo "\$out"; exit 92; }
echo step-limit-ok
EOS
check step_limit_seed 0 "step-limit-ok" empty bash "$WORK/sim_test_step_limit_seed.sh"

# argv[0] is the last element of the package path as given, so the same seed
# prints the same text wherever the package sits. "." reads "pkg".
cat > "$WORK/sim_test_argv0.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
rm -rf argv_a argv_b
mkdir -p argv_a/deep/pkg_args argv_b/pkg_args
cp '$SIMDIR'/pkg_args/*.goo argv_a/deep/pkg_args/
cp '$SIMDIR'/pkg_args/*.goo argv_b/pkg_args/
a=\$('$COMPILER' test --sim --seeds=1 --first-seed=5 argv_a/deep/pkg_args) || exit 91
b=\$('$COMPILER' test --sim --seeds=1 --first-seed=5 argv_b/pkg_args/) || exit 92
[ "\$a" = "\$b" ] || { echo "a=\$a b=\$b"; exit 93; }
printf '%s\n' "\$a" | grep -qx 'argv0 pkg_args' || { echo "\$a"; exit 94; }
dot=\$(cd argv_b/pkg_args && '$COMPILER' test --sim --seeds=1 --first-seed=5 .) || exit 95
printf '%s\n' "\$dot" | grep -qx 'argv0 pkg' || { echo "\$dot"; exit 96; }
echo argv0-ok
EOS
check argv0_stable 0 "argv0-ok" empty bash "$WORK/sim_test_argv0.sh"

# The duration in `--- FAIL: Name (...s)` comes from the virtual clock, so two
# runs of one seed print the same bytes.
cat > "$WORK/sim_test_duration.sh" <<EOS
set -u
cd "$ROOT_ABS/$WORK" || exit 90
a=\$('$COMPILER' test --sim --seeds=1 --first-seed=5 '$SIMDIR/pkg_fail')
b=\$('$COMPILER' test --sim --seeds=1 --first-seed=5 '$SIMDIR/pkg_fail')
printf '%s\n' "\$a" | grep -q '^--- FAIL: TestAlwaysFails (' || { echo "\$a"; exit 91; }
[ "\$a" = "\$b" ] || { echo "a=\$a"; echo "b=\$b"; exit 92; }
# The test sleeps 1.5 s of virtual time, so a zero duration means the clock is not virtual.
da=\$(printf '%s\n' "\$a" | sed -n 's/^--- FAIL: TestAlwaysFails (\(.*\))\$/\1/p')
db=\$(printf '%s\n' "\$b" | sed -n 's/^--- FAIL: TestAlwaysFails (\(.*\))\$/\1/p')
[ -n "\$da" ] && [ "\$da" != "0.00s" ] || { echo "duration=\$da"; exit 93; }
[ "\$da" = "\$db" ] || { echo "da=\$da db=\$db"; exit 94; }
echo duration-ok
EOS
check testing_duration_virtual 0 "duration-ok" empty bash "$WORK/sim_test_duration.sh"

echo "--- cli_test: $pass passed, $fail failed ---"
[ "$fail" -eq 0 ]
