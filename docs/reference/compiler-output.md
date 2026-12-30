# CPU targets, linking and diagnostics reference

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## Unused functions

An import brings each function of a package into the module. `codegen_emit_executable` removes the
unused ones with the LLVM pass `globaldce` before it makes machine code, also without `-O`.
`--emit-llvm` without `-O` still shows all of them, because that text is the IR as codegen made it.
So an unused package function that calls a missing C function gives no link error. The gate is
`dead_package_code_probe`.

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

## `--target`

`goo build --target i386-unknown-none-elf -O 2 -o frames.o frames.goo` writes one ELF
object for a C kernel. There is no Goo runtime, no libc and no start code, and nothing
is linked. The targets are `i386-unknown-none-elf`, `armv5te-none-eabi` and
`riscv64-unknown-none-elf` (`rv64imac`, ABI `lp64`). The design is
`docs/superpowers/specs/2026-12-24-freestanding-object-design.md`.

- **The contract is one rule.** The object may refer only to the five failure hooks of
  `include/goo_freestanding.h`, which the kernel defines, and to the functions that the
  sources declare with `extern "C"`. `freestanding_check_object`
  reads the symbol table of the finished object, so it also sees the calls that the
  back end adds (`__udivdi3` for a division of two 64-bit integers on i386). When the
  check fails, no file is written.
- One addition for `armv5te-none-eabi`: the processor has no divide instruction, so the
  object may also call the `__aeabi_` division functions of libgcc. The kernel links them.
- The rule refuses each form that allocates or needs the runtime: `append`, a map, a
  goroutine, `defer`, `println`, a local whose address escapes, a closure that captures,
  `error("...")`, and `==` on two strings.
- The target has soft floats, so the object never uses the floating-point registers.
  Arithmetic on a float is a call (`__muldf3`), and the rule refuses it.
- Refused at the source: `func main`, `func init`, and a package variable whose
  initialiser needs code at start. Codegen folds only a literal and a composite of literals, so
  `var level int8 = -5` and `var size uint64 = 4 * 1024` are refused. A top-level name
  with the prefix `goo_` is refused too, because the runtime uses it.
- C sees a top-level function if each parameter and the result is an integer, a `bool` or
  a pointer, and a package variable of these types, or of arrays and structs of them.
  Everything else is internal, so a wrong call from C is a link error. `int` is
  `int64_t` in C on each target.
- A clear or a copy of a large value is a loop in the object (`goo.fill`, `goo.copy`),
  because the back end turns the LLVM intrinsic into a call of `memset` or `memcpy`.
- The target table in `src/codegen/freestanding.c` is closed: one row for each triple
  that the gate runs.

Gated by `//tests/probes:freestanding_probe` (`scripts/freestanding_probe.sh`). It links
`tests/freestanding/frames.goo` with `caller.c`, a C program with no libc, for each target
and runs it. The machine must run 32-bit programs and have `qemu-arm` and `qemu-riscv64`
(package `qemu-user`). If one of these is missing, the gate fails.

## Symbol names

A top-level name `x` of package `main` has the symbol `goo_main.x`, and a name of
another package `p` has `goo_pkg__p__x`. `objdump`, `gdb`, `valgrind` and `--emit-llvm`
show these names. With the bare name, the program and C shared one name space: a function
`write` of the program replaced the C function inside the runtime, and the optimiser took a
function `exp` for the C function (#723).

`codegen_symbol_name` gives the name when codegen makes the symbol. So the program can also
have a function with the name of a runtime function (`goo_alloc`). Four kinds of symbol keep
their names: `main`, an `extern "C"` declaration, a method (`T__m`) or an instance of a generic
function (`f__int64`), and each name of package `main` in an object of `--target`.

A gate that looks for a function of a fixture must use the symbol, not the source name. A gate
that proves an absence needs a control for this reason, because a wrong name is always absent.

Gated by the fixtures `examples/c_names_*_probe.goo` and `extern_c_memcmp_probe.goo`.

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
