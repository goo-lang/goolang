# `goo test` reference

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## `goo test`

`goo test [dir]` (default `.`) runs one package's tests. It compiles the
directory as the entry package WITH its test files, discovers the tests,
synthesizes an entry point, runs the result, and exits on its verdict.

- **A test file** is `*_test.go` or `*_test.goo` in the package directory.
  Every other command excludes them, so `goo build .` is unaffected.
- **A test** is `func TestXxx(t *testing.T)` in a test file: the name begins
  with `Test` followed by a character that is not a lowercase letter (Go's
  rule, so `Testify` is an ordinary function), exactly one `*testing.T`
  parameter, no results. A `Test`-named function of any other shape is a
  **compile error**, never a silent skip.
- **Discovery scans test files only.** A `func TestHelper(x int)` in an
  ordinary package file stays an ordinary function, so the same source cannot
  compile under `goo build` and fail under `goo test`.
- **`_testmain.goo`** is generated in memory and parsed as one more file of the
  package — never written to disk. `goo test --emit-testmain .` prints it. Each
  test is passed to `testing.Run` as a VALUE, which is what lets the runtime own
  the call frame and `longjmp` out of `t.Fatal`.
- **`testing.T` methods:** `Error`, `Errorf`, `Log`, `Logf`, `Fail`, `Fatal`,
  `Fatalf`, `FailNow`. The `Fatal` family stops that test only; the run
  continues with the next one. The `Fatal` family must be called from the
  goroutine that runs the test: from any other goroutine it is a panic (exit
  2), because the `longjmp` would land on the stack of the test's thread. A test that `Fatal`
  stops still runs its deferred calls, as in Go (`goo_defer_unwind_to`, called
  before the `longjmp`).
- **Output** matches `go test` without `-v`: a passing test prints nothing, a
  failing one prints `--- FAIL: Name (0.00s)` followed by its indented
  `file:line: message` log lines. Exit 0 when all pass, 1 on any failure. A
  package with no test files prints `?   <name>  [no test files]` and exits 0.
  ONE deliberate divergence: the package summary line is a bare `ok` / `FAIL`,
  where Go prints `ok\t<pkg>\t0.002s` — neither the package path nor the
  elapsed time is reproducible.
- **Non-goals in this cut:** no subtests (`t.Run`), no benchmarks, no `-run`
  filter, no `-v`, no example tests, no coverage. `TestMain` is REJECTED with
  the ordinary signature diagnostic (it takes `*testing.M`), so it fails loudly
  rather than being skipped.
- **Known divergence — external test packages.** A `package foo_test` file in a
  `foo` directory is compiled as part of `foo`, because the compiler does not
  yet enforce that a package's files agree on their clause. Its tests therefore
  run, and they can see unexported identifiers that Go would hide. Do not rely
  on the isolation `package foo_test` gives in Go.

Gated by `//tests/probes:goo_test_probe` (`scripts/goo_test_probe.sh`, two
packages — one all-passing, one failing) in `//:verify_core`, and by the
`pkg_testing` conformance row.
