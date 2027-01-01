# Sanitizer configs — recorded evidence

A gate that never fails and a gate that never runs look identical from the
outside. So no config here is trusted until a deliberate defect has been shown
to turn it red, AND shown to leave the build green when the config is off.

Both halves matter. A defect that fails with *and* without the sanitizer proves
only that the code is broken; it says nothing about the sanitizer.

## Verdict

Re-measured 2026-11-28 on the downloaded clang 23.1.5 (plan step 12a: the
default toolchain is now the pinned LLVM release, whose compiler-rt holds the
asan, ubsan and tsan runtimes). Bazel 9.2.0, Fedora, x86-64. Every config
has teeth, and the control is now the DEFAULT config: the same clang with no
sanitizer. `--config=clang` no longer exists, because the default is clang.

| Config | Red under its own config | Green under the default config | Verdict |
|---|---|---|---|
| `--config=asan`  | yes | yes | **has teeth** |
| `--config=ubsan` | yes | yes | **has teeth** |
| `--config=tsan`  | yes | yes | **has teeth** |

`bazel test --config=<c> //tests/unit/...` on the same day: asan 15 of 15,
ubsan 15 of 15, tsan 14 of 15. The tsan failure is
`//tests/unit/runtime:testing_test` ("ThreadSanitizer: can't find longjmp
buf" in `goo_testing_failnow`). It is not caused by the new toolchain: the
host clang 23.1.6 (`--config=tsan --config=host_cc
--repo_env=CC=/usr/bin/clang`, which is what the old config selected) fails
the same test the same way. The earlier explanation (src/runtime is built with
`-fno-sanitize=all`, so tsan misses the setjmp) is WRONG: a six-line C program
with setjmp and longjmp in one fully instrumented file fails the same way, with
clang 23.1.5 and with Fedora's gcc libtsan, and with `_setjmp`, `sigsetjmp` and
`__sigsetjmp` alike. The cause is the TSan runtime against this machine's glibc
2.44, not the repository. CI's glibc 2.39 is not affected by that finding and
was not re-measured with the downloaded clang.

Since 2026-12-23 the script also checks `src/runtime` inside a compiled Goo
program (`//testing/teeth:runtime_defect`, limit 1 below), and it accepts a red
result only with the report that the defect must cause. A link that fails is red
too, and is not evidence.

| Config | Error in | Red under its own config | Green under the default config |
|---|---|---|---|
| `--config=asan`  | `goo_utf8_decode`, a read past a heap block | yes | yes |
| `--config=ubsan` | `src/runtime/runtime.c`, a misaligned access | yes | yes |

Since 2026-12-30 a third row checks the code that the compiler emits
(`//testing/teeth:emitted_code_defect`): a Goo program that reads a freed cell. It
is red under `--config=asan` and green under the default config. Until then it was
green under both.

With `BAZEL_EXTRA=--//tools/san:runtime=none` the three rows say NO TEETH and the
script exits 1, so they depend on that flag.

Whole-suite results on the same day, with `src/runtime` instrumented under asan
and ubsan:

```
bazel test //... --config=asan     2721 of 2721 pass
bazel test //... --config=ubsan    2750 of 2750 pass
bazel test //... --config=tsan     2703 of 2704 pass (testing_test, see above)
bazel test //...                   2776 of 2776 pass
```

No report named an error in `src/runtime`. The 164 targets whose programs start
goroutines also passed 10 runs each under asan. The asan run is smaller than the
ubsan run because 29 targets carry `noasan` for a crash inside the compiler
(`_ASAN_COMPILER` in `examples/BUILD`).

The record of 2026-08-30 follows. Clang 22.1.8, Bazel 9.2.0, Fedora, x86-64.

| Config | Red under its own config | Green under `--config=clang` | Verdict |
|---|---|---|---|
| `--config=asan`  | yes | yes | **has teeth** |
| `--config=ubsan` | yes | yes | **has teeth** |
| `--config=tsan`  | yes | yes | **has teeth** |

THE CONTROL IS `--config=clang`, NOT "no config", and that is a correction.
The first version built the control with no config, which means this file's
default gcc. Two variables then separated the control from the test, the
sanitizer AND the compiler, so a difference could be attributed to neither.

It also failed on CI while passing here. This machine's `/usr/bin/gcc` is
16.2.1 and accepts `-std=c23`; the `ubuntu-24.04` runner's is gcc-13 and
rejects it, so the control would not BUILD there. `verify_sanitizers.sh`
reported it as a TOOL FAILURE with exit 2, which is the right answer: a control
that cannot build is not evidence that a sanitizer lacks teeth.

Reproduce with:

```sh
./tools/verify_sanitizers.sh    # exit 0 = every config has teeth
```

The deliberate defects live in `//testing/teeth`, tagged `manual` so
`bazel test //...` never expands to them and red is never the normal state.
They stay in the tree rather than being deleted after a one-off check, because
a claim in a commit message is not reproducible and a target is.

Whole-suite results on the same day:

```
bazel test //... --config=asan     80 of 80 pass
bazel test //... --config=ubsan    80 of 80 pass
bazel test //... --config=tsan     80 of 80 pass
bazel test //...                   81 of 81 pass
```

The sanitizer runs show 80 rather than 81 because `poison_test` is tagged
`nosan`: it reads freed memory deliberately, which is exactly the defect asan
reports, so the two cannot both run.

## Why clang, when this repo pins gcc

`/usr/bin/gcc` on the development machine cannot link `-fsanitize=address` at
all — `cannot find /usr/lib64/libasan.so.8.0.0`. Clang has the runtimes. Every
sanitizer config therefore pins clang, which inverts `.bazelrc`'s default and
costs a re-analysis when alternating configs. That is the trade.

## THREE LIMITS, and each is load-bearing

**1. src/runtime is instrumented under asan and ubsan, and NOT under tsan.**
Until 2026-12-23 every target in `src/runtime/BUILD` opted out of all three
(issue #613). The compiler links each compiled Goo program with the host gcc,
which has no sanitizer runtime, so an instrumented `libgoo_runtime.a` failed
that link. Three parts in `tools/san` close the gap:

- `--//tools/san:runtime` names the sanitizer of `src/runtime`. The asan and
  ubsan configs set it. `RUNTIME_COPTS` reads it.
- `//tools/san:goo` is the compiler that the tests run. Under the two configs it
  is a wrapper that adds `--linker=<the pinned clang>` and
  `--link-flag=-fsanitize=<name>`. `//tools/san:cc_wrapper` does the same for a
  probe that links the archive with `CC_PROBE`.
- `plain_runtime = True` on a `goo_script_probe` keeps the bare compiler and an
  archive with no sanitizer code. Eight targets use it, each with its reason in
  the `.bzl` files of `tests/probes/`. They say nothing about the runtime under a sanitizer.

To see if the instrumentation is the cause of a red test, change one variable:

    tools/bazel_local.sh test --config=asan --//tools/san:runtime=none <target>

A program that imports `lanes` does not link in that mode, because the NNG
objects in the archive keep their sanitizer code.

What a green run does not show:

- The code that the compiler emits is instrumented only under asan, and only in
  the programs that `goo_fixture_build` makes (all golden programs). There
  `tools/build_fixture.sh` adds `sanitize_address` to each function of the IR text
  and makes the binary again with the pinned clang. In a program that a script or
  the `goo_probe` macros compile, asan sees a wrong access in emitted code only if
  it goes through the runtime or through `memcpy` and `free`, which ASan replaces.
  Under ubsan and tsan, emitted code has no checks.
- The `golden_o2` programs get the checks after the optimizer of the compiler. An
  access that the optimizer removes gives no report. The machine code comes from
  clang, so under asan these programs do not test the code generator of
  `goo -O2`. The other configs do.
- A report in emitted code names the function and not the line, because the IR
  has no debug information.
- The runtime is built with `-fsanitize-address-use-after-return=never`. ASan's
  fake stack belongs to an OS thread, and a goroutine moves between threads.
  With the fake stack, `far_world_probe.goo` failed in 19 of 240 runs on a false
  report, and with this option in 0 of 240 (`tools/san/goo_san.bzl`). So asan
  misses a use after return in the runtime, and can miss an overflow in a stack
  frame that was live across a park.
- ASan writes "ASan doesn't fully support makecontext/swapcontext functions" to
  stderr at the first goroutine switch. A test that compares stderr removes it
  with `scripts/strip_asan_notice.sh`.
- The runtime handles SIGSEGV itself, so a segmentation fault in a Goo program
  gives the runtime's own message and no ASan report. For the report, run the
  program with `ASAN_OPTIONS=allow_user_segv_handler=0`.

**tsan keeps the opt-out**, so a green tsan run says nothing about the goroutine
scheduler, which is where a race would live. It was tried on 2026-11-27 and
stopped (parking plan, ruling 15): a goroutine that parks can resume on another
OS thread, and TSan's fiber calls failed a CHECK or gave false reports for the
deferred unlock. So a test program whose goroutines park is built with
`-fno-sanitize=thread` (`_PARKS_COPTS` in `tests/concurrency/BUILD`). With
instrumentation, `fanin_stress` crashed in the TSan runtime in 6 of 6 runs.

**2. Leak detection is OFF under asan.** Measured on
`examples/hello_world.goo` with an asan-built compiler: *1928 byte(s) leaked in
38 allocation(s)*, with **zero** frames in LLVM — every one is goolang's own
(`type_checker.c`, `goo.c`, `types.c`, `ast_constructors.c`, `parser.y`). Those
leaks are real, and they are the documented AST-free-leak class, which has its
own gate. A leak is not a memory-safety violation; asan is here for
use-after-free, buffer overflow and double free. Give leaks a floor of their
own before switching `detect_leaks` on.

**3. msan is absent.** It needs every linked library instrumented, glibc and
the host LLVM included, and this build links an LLVM it does not compile.

## What this does and does not replace

These configs sit beside, not instead of, the existing memory gates:
`test-golden-poison` (SQLite's poison-on-free, 495 fixtures),
`//tests/probes:ast_free_leak_probe`, `//tests/probes:arena_valgrind_probe`, and `obj-header-tsan`.
