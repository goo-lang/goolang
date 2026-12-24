# Freestanding objects: `goo build --target`

Status: approved 2026-12-24 (start after stage 1 of the simulated network). This
document covers stage 1, the i386 object. The later stages are listed at the end.

## Goal

One `goo build` command makes an ELF object that a C kernel links in place of a C
object. The object needs no Goo runtime, no libc and no start code.

    goo build --target i386-unknown-none-elf -O 2 -o frames.o frames.goo

Not in stage 1: calls from Goo to C, ARM and RISC-V, an address of a local that
goes to C, static data beyond what the compiler has now.

## The contract

**A freestanding object refers only to the five failure hooks.** (ARMv5 has one addition,
the division functions, see the target table.) The compiler reads
the undefined symbols of the object that it wrote, and refuses each other symbol.

The check reads the object and not the IR, because the back end of LLVM adds library
calls after the IR: `__udivdi3` for a division of two `int64`, `memset` for a large
clear. The list names what is permitted, so a new allocation path in codegen fails
the check until somebody adds it.

This one rule gives "no heap", "no goroutines" and "no libc". There is no second
runtime and no second mode of the language.

The hooks are in `include/goo_freestanding.h`, and the kernel writes them:

    _Noreturn void goo_panic(const char *message);
    _Noreturn void goo_panic_n(const char *message, int64_t length);
    _Noreturn void goo_bounds_fail(int64_t index, int64_t length, const char *file, int32_t line);
    _Noreturn void goo_slice_bounds_fail(int64_t low, int64_t high, int64_t max, const char *file, int32_t line);
    _Noreturn void goo_nil_deref_fail(const char *file, int32_t line);

The types have a fixed width. `include/runtime.h` declares `goo_bounds_fail` with
`size_t`, which has 32 bits on i386, and codegen passes 64 bits. With `size_t` the
hook reads a wrong length and a bad file pointer (measured).

## The target table

`src/codegen/freestanding.c` holds a closed table: triple, CPU, features, relocation
model, code model, the extension of a 32-bit result, and the permitted division functions.

| Triple | CPU and features | Code model | Division functions |
|---|---|---|---|
| `armv5te-none-eabi` | `arm926ej-s`, strict alignment | default | `__aeabi_idiv`, `__aeabi_uidiv`, `__aeabi_idivmod`, `__aeabi_uidivmod`, `__aeabi_ldivmod`, `__aeabi_uldivmod` |
| `i386-unknown-none-elf` | `i686`, soft floats | default | none |
| `riscv64-unknown-none-elf` | `rv64imac` | medium | none |

- **ARMv5 division.** The ARM926EJ-S has no divide instruction, so each `a / b` with a
  variable `b` is a call. A rule that refuses it would refuse most kernel code. The kernel
  links libgcc or writes the functions. i386 needs a helper only for 64 bits, and the rule
  stays strict there.
- **ARMv5 alignment.** The processor reads a wrong value from an unaligned address, with no
  trap. QEMU permits such an access, so a run cannot show the error. The gate compares the
  processor attributes of the object with those of an object that clang wrote.
- **riscv64 ABI.** The object has the ABI `lp64`, the default of clang for this triple. The
  plan said `lp64d`. That ABI passes floats in floating-point registers, and a kernel does
  not save them. ld.lld refuses to link an object of the other ABI, so a mistake is loud.
- **riscv64 code model.** A kernel runs above 2 GiB, where the default model cannot reach
  its data. The gate links the program at 4 GiB.
- **Small results.** A C caller trusts the upper bits of the register, so a function gets
  `signext` or `zeroext` on its result. On riscv64 a 32-bit result, also `uint32`, is
  extended with its sign.
- **ARM triple.** LLVM reads the ABI from the fourth part of a triple. The compiler
  normalises the name first, or the object calls `__udivsi3` in place of `__aeabi_uidiv`.

A closed table has one tested set of values for each row. Free flags for the features
and the code model would permit a wrong combination that gives bad code with no error.
An unknown triple is an error that prints the rows.

`--target` is an error together with an option about the host (`--target-cpu`, `--sim`,
`-l`, `--linker`, `--link-flag`), a run (`goo run`, `goo test`, `--run`) or another output
(`--emit-qir`, `--emit-qasm3`, `--emit-mlir`, `--emit-sv`, `--check-fpga`). `--emit-llvm` is permitted.

`int` has 64 bits on each target. The Go specification permits both widths. A division
of two `int` variables therefore calls `__divdi3` on i386, and the check refuses it.
`uint32` needs no helper.

## What the object contains

- The package can have any name. `func main` is an error, because nothing calls it.
- A top-level function of the program is a C symbol with its own name if C can call it:
  each parameter and the result is `int8` to `int64`, `uint8` to `uint64`, `bool` or a
  pointer. A top-level variable is a C symbol if its type is one of these, or an array
  or a struct of them.
- Each other function, each method and each symbol of an imported package is internal.
  Then a wrong call from C to a function with a slice parameter is a link error. As a
  C symbol it would read wrong values with no error.
- `int` and `uint` are permitted. C sees them as `int64_t` and `uint64_t`.
- A variable whose initialiser needs code at start is an error.
- The object never uses the floating-point registers, because a kernel does not save
  them for the program that it interrupts. The target row has the feature `soft-float`.
  Arithmetic on a float is then a call such as `__muldf3`, and the contract refuses it.
- A clear or a copy of a large value is a loop in the object. The back end would turn the
  LLVM intrinsic into a call of `memset` or `memcpy`.
- `error("...")` allocates today, so a function that makes an error is refused. An error
  value with no allocation is later work.

## Errors

| Cause | Message |
|---|---|
| An unknown triple | `--target=<triple>: not a known target (known: <the rows>)` |
| `--target` with a host mode | `--target cannot be used with <option>` |
| `func main` | `a freestanding object has no func main, because nothing calls it` |
| An initialiser that needs code | `the initialiser of '<name>' needs code at start, and a freestanding object has no start code` |
| A top-level name with the prefix `goo_` | `the name '<name>' is reserved, because the Goo runtime uses the prefix goo_` |
| A symbol that is not a hook | `the object needs '<symbol>', and a freestanding object has only the hooks of goo_freestanding.h` |

The last message has a symbol and no source line. A line needs a position on each call
instruction (stage 4).

## The gate

`//tests/probes:freestanding_probe` compiles a Goo file for each target, links it with a C
file that includes the contract header, runs the program and compares its output. The
pinned `clang` and `ld.lld` do the C part. The C file has its own `_start` and makes
its system calls directly, so the program needs no libc of the target. The ARM and riscv64
programs run in `qemu-arm` and `qemu-riscv64` (package `qemu-user`).

The gate must be able to fail. Its self-test has three controls:

1. Hooks with `size_t` parameters. The output changes.
2. A program with `append`. The compiler refuses it.
3. A C file that calls a Goo function with a slice parameter. The link fails.

An i386 program runs on an x86-64 machine only if the kernel permits it. If it does not,
or if an emulator is missing, the gate fails and says so. It does not skip.

## Later stages

2. ARMv5 and riscv64: done, in the target table above.
3. `extern "C" func`, with a type for `size_t` and variadic calls.
4. Locals whose address goes to C, and source positions in the messages.
5. Static data for more initialisers. Today a constant expression such as `4 * 1024`
   counts as code at start.
