# CPU targets, linking and diagnostics reference

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## `--target-cpu`

`goo --target-cpu=<cpu>` builds for one CPU: an LLVM name such as `haswell`
or `znver3`, or `native` for the build machine (its CPU name AND its feature
string, as clang's `-march=native`). Without the flag the CPU is generic
x86-64 (SSE2), so a program runs on any x86-64 machine. The CPU reaches the
backend and the optimizer's cost model, so at `-O2` a loop can vectorize with
256-bit AVX registers. A program built for a CPU runs only on machines that
have its features.

LLVM cannot validate a CPU through its C API, and it handles a bad one badly:
an unknown name prints "not a recognized processor" and silently builds for
the generic CPU, and a CPU that cannot run the triple (`i386`) ends in an
`LLVM ERROR` that exits the process. So `codegen_set_target_cpu` compiles an
empty function for the CPU in a FORKED CHILD first, and any complaint becomes
one `goo: error: --target-cpu=<cpu>: ...` diagnostic. An empty value is
refused. `--emit-llvm` IR does not record the CPU.

Gated by `//tests/probes:target_cpu_probe`
(`scripts/target_cpu_probe.sh`), which disassembles
`tests/target_cpu/axpy.goo` with the pinned `llvm-objdump`: the haswell build
must use ymm registers in `axpy`, and the default and `x86-64` builds must
not. `target_cpu_selftest` proves the probe can go red. Both need an x86_64
host with AVX2 to run the haswell build.

## Linking

`bin/goo` links a program by forking the system C toolchain: `gcc` on Linux,
`clang` on macOS, found on `PATH` (ADR 0006: a named prerequisite, as Rust's
`cc` is). `--linker <prog>` and `--link-flag <flag>` override it. When the
linker is not found, goo says so: `goo: error: linker 'gcc' not found on
PATH; install a C toolchain, or name one with --linker`. A linker that runs
and fails still prints the whole command.

**The hermetic recipe** links with the downloaded toolchain and no host C
toolchain at all:

    goo -o prog prog.goo --linker=<llvm>/bin/clang \
        --link-flag=--sysroot=<@llvm_sysroot>/sysroot \
        --link-flag=-fuse-ld=lld --link-flag=--rtlib=libgcc

Measured 2026-12-12: it links and runs, and only the C start files change
(host GCC against the sysroot's GCC 13). It does NOT lower the glibc floor:
either way a program needs glibc 2.38 or later, because
`libgoo_runtime.a` is compiled against the sysroot's 2.39 headers. Bundling a
linker by default was measured and deferred (ADR 0006 addendum): the
downloaded `lld` is 213 MB and `clang` 282 MB, against `bin/goo`'s 66 MB, for
no safety gain. Gated by `//tests/probes:hermetic_link_probe`, which also
checks through `--trace` that every C start file and shared library came from
the sysroot, and by `link_flags_probe` (the missing-linker message, with `gcc`
absent from `PATH`).

## Diagnostic format

Every user-facing compiler error and warning prints
`<file>:<line>:<col>: <severity>: <message>`, or `goo: <severity>: <message>`
when no position exists. When the source is registered, a snippet follows:
`%5d | <line>` and a caret line `      | <pad>^`. The column is a byte
offset, and the caret pad copies the tabs of the source line. Parse errors
print `syntax error, unexpected '<tok>'` at the rejected token. All of it goes
through `diag_emit` (`src/errors/diagnostic.c`). Lexer errors and the
in-memory `_testmain` file carry no snippet, on purpose.

A `  help: ` line is optional, and it holds a PASTE-READY fix or it is absent.
The text comes from the user's own call text. Where no correct fix exists (a
chained call, a package-level statement) the compiler prints no help.

Gated by `//tests/probes:diag_format_probe` (`scripts/diag_format_probe.sh`) in
`//:verify_core`. It checks the header grammar and the exact snippet and caret of the fixtures
in `tests/diag_format/format/`, and it builds each
`help/NAME.fixed.goo` to prove the help compiles. `diag-format-selftest`
(`//tests/probes:diag_format_selftest`) feeds it mutated stderr and bad help fixtures. The gate fails on zero
fixtures.
