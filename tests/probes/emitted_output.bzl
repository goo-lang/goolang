"""The gates of the text and the objects that the compiler writes."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def emitted_output_gates():
    """Declares the targets of this subject."""
    # --target-cpu reaches the backend: the haswell build of axpy uses ymm
    # registers, the default and x86-64 builds do not, and a CPU LLVM cannot use
    # is one diagnostic, never an LLVM fatal error. The disassembler is the PINNED
    # llvm-objdump of the downloaded LLVM, so the verdict does not depend on a
    # host binutils.
    _TARGET_CPU_DATA = [
        "//tests/target_cpu:axpy.goo",
        "@llvm_toolchain_llvm//:bin/llvm-objdump",
    ]

    _TARGET_CPU_ENV = {
        "OBJDUMP": "$(rootpath @llvm_toolchain_llvm//:bin/llvm-objdump)",
        "TARGET_CPU_FIXTURE": "$(rootpath //tests/target_cpu:axpy.goo)",
    }

    goo_script_probe(
        name = "target_cpu_probe",
        script = "//:scripts/target_cpu_probe.sh",
        data = _TARGET_CPU_DATA,
        env = _TARGET_CPU_ENV,
    )

    goo_script_probe(
        name = "target_cpu_selftest",
        script = "//:scripts/target_cpu_probe.sh",
        args = ["--self-test"],
        data = _TARGET_CPU_DATA,
        env = _TARGET_CPU_ENV,
    )

    # `goo build --target`: the object links with a C program that has no libc, the program runs,
    # and each program that needs a runtime is refused. The pinned clang and LLVM tools do
    # the C part. The ARM and riscv64 programs run in qemu-arm and qemu-riscv64 (package
    # qemu-user).
    _FREESTANDING_DATA = [
        "//include:goo_freestanding.h",
        "//tests/freestanding:fixtures",
        "//tests/freestanding:frames.goo",
        # clang reads stddef.h and stdint.h from its own directory.
        "@llvm_toolchain_llvm//:include",
        "@llvm_toolchain_llvm//:bin/clang",
        "@llvm_toolchain_llvm//:bin/ld.lld",
        "@llvm_toolchain_llvm//:bin/lld",
        "@llvm_toolchain_llvm//:bin/llvm-nm",
        "@llvm_toolchain_llvm//:bin/llvm-readelf",
    ]

    [goo_script_probe(
        name = "freestanding_" + name,
        size = "small",
        script = "//:scripts/freestanding_probe.sh",
        args = args,
        data = _FREESTANDING_DATA,
        # The object has no runtime and the compiler links nothing, so the wrapper that adds
        # --linker for a sanitizer does not fit. The compiler itself stays instrumented.
        plain_runtime = True,
        env = {
            "FREESTANDING_FIXTURE": "$(rootpath //tests/freestanding:frames.goo)",
            "FREESTANDING_HEADER": "$(rootpath //include:goo_freestanding.h)",
            "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
            "HERMETIC_LLD": "$(rootpath @llvm_toolchain_llvm//:bin/ld.lld)",
            "HERMETIC_NM": "$(rootpath @llvm_toolchain_llvm//:bin/llvm-nm)",
            "HERMETIC_READELF": "$(rootpath @llvm_toolchain_llvm//:bin/llvm-readelf)",
        },
    ) for name, args in [
        ("run_arm", ["run", "armv5te-none-eabi"]),
        ("run_i386", ["run", "i386-unknown-none-elf"]),
        ("run_riscv64", ["run", "riscv64-unknown-none-elf"]),
        ("refuse", ["refuse"]),
        ("selftest", ["--self-test"]),
    ]]

    native.test_suite(
        name = "freestanding_probe",
        tests = [
            ":freestanding_refuse",
            ":freestanding_run_arm",
            ":freestanding_run_i386",
            ":freestanding_run_riscv64",
            ":freestanding_selftest",
        ],
    )

    # Task 8 batch 5: eight generated-source gates whose recipes are whole shell
    # scripts (Makefile recipes deleted in the C2 commit). Each script holds every
    # assertion of its recipe, and writes only under TEST_TMPDIR.
    goo_script_probe(
        name = "emit_llvm_probe",
        script = "//:scripts/emit_llvm_probe.sh",
    )

    goo_script_probe(
        name = "emit_llvm_selftest",
        script = "//:scripts/emit_llvm_probe.sh",
        args = ["--self-test"],
    )

    # The generated fixture imports "strings", and the compiler's last resolver
    # tier is ./goostd relative to the working directory -- the runfiles root --
    # so the stdlib is DATA here, the same shape as the four arc_* gates in BUILD.
    goo_script_probe(
        name = "dead_package_code_probe",
        script = "//:scripts/dead_package_code_probe.sh",
        data = ["//goostd:files"],
    )

    # Makefile recipe `fpga-equiv-probe` (deleted in Task 9 group B1). The compiler
    # emits SystemVerilog and MLIR of examples/fpga_qec_decoder_probe.goo, and a
    # python3 model of the SystemVerilog `assign` lines is compared with the -O2
    # binary. The script uses COMPILER and the relative path examples/..., and a
    # Bazel test starts in the runfiles root, so no path change is needed. The
    # fixture is in //examples:all_fixtures, which the macro adds. Measured
    # 2026-12-10: 0.1 s plain and 0.3 s under `stress-ng --cpu 32`.
    goo_script_probe(
        name = "fpga_equiv_probe",
        script = "//:scripts/fpga_equiv_probe.sh",
        size = "small",
    )

    # Its generated source imports only fmt, a C shim, and it never changes
    # directory, so the macro's contract is all it needs.
    goo_script_probe(
        name = "string_literal_header_probe",
        script = "//:scripts/string_literal_header_probe.sh",
    )

    goo_script_probe(
        name = "fpga_equiv_selftest",
        size = "small",
        script = "//:scripts/fpga_equiv_probe.sh",
        args = ["--self-test"],
    )

    # The OpenQASM 3 and QIR text that bin/goo writes: the quantum examples are
    # pinned byte for byte, a refusal fixture must fail with its text and write no
    # file, and each QIR file must carry the adaptive_profile attribute. The script
    # defaults to bin/goo, which only the Make build produces, so GOO_BIN names the
    # Bazel compiler. It writes only below mktemp -d.
    goo_script_probe(
        name = "quantum_emit_selftest",
        size = "small",
        script = "//:scripts/quantum_emit_probe.sh",
        args = ["--self-test"],
        data = ["//tests/quantum_emit:fixtures"],
        env = {"GOO_BIN": "$(rootpath //tools/san:goo)"},
    )

    # The main path of quantum-emit-probe. Its --self-test is the paired gate
    # quantum_emit_selftest above.
    goo_script_probe(
        name = "quantum_emit_probe",
        size = "small",
        script = "//:scripts/quantum_emit_probe.sh",
        data = [
            "//goostd:files",
            "//tests/quantum_emit:fixtures",
        ],
        env = {"GOO_BIN": "$(rootpath //tools/san:goo)"},
    )

    # The archive that this gate checks is //src/runtime:goo_runtime_archive. Since
    # the flip (`make lexer` installs the Bazel outputs) the Make gate read that
    # same archive as lib/libgoo_runtime.a. RUNTIME_LIB_PROBE names it, as the two
    # scheduler self-tests in scheduler.bzl do. The script reads the file and writes only the
    # mktemp -d of its informational round trip, which needs ar and ranlib on PATH.
    goo_script_probe(
        name = "archive_determinism_probe",
        size = "small",
        script = "//:scripts/archive_determinism_probe.sh",
        data = ["//src/runtime:goo_runtime_archive"],
        env = {"RUNTIME_LIB_PROBE": "$(rootpath //src/runtime:goo_runtime_archive)"},
        needs_compiler = False,
    )

    # The runtime library is in each compiled program, and the build mode adds no -O.
    goo_script_probe(
        name = "runtime_optimized_probe",
        size = "small",
        script = "//:scripts/runtime_optimized_probe.sh",
        args = [
            "$(rootpath //src/runtime:goo_runtime_archive)",
            "$(rootpath //src/runtime:goo_runtime_sim_archive)",
        ],
        data = [
            "//src/runtime:goo_runtime_archive",
            "//src/runtime:goo_runtime_sim_archive",
        ],
        needs_compiler = False,
    )

    goo_script_probe(
        name = "runtime_optimized_selftest",
        size = "small",
        script = "//:scripts/runtime_optimized_probe.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    # Makefile recipes `comptime-generic-compose-ir-pin` (Makefile:784),
    # `lanes-monomorphize-ir-pin` (Makefile:856) and `lanes-kernel-ir-pin`
    # (Makefile:946) at base dca90a3a, now deleted. Three IR pins: each emits the
    # LLVM IR of one example with --emit-llvm and greps it for symbols, call edges
    # and array types. A pin is a count of `define` lines, a total count and a
    # `call` line, and goo_probe cannot state any of them, so one script holds the
    # three: scripts/ir_pin_probe.sh. The header of the script is the assertion
    # table (C1 to C7, M1 to M5, K1 to K7), and every recipe check keeps its regex,
    # its count and its threshold. The comments of the three recipes moved into the
    # script and the examples. The recipes had no program source to move: they
    # compile examples/*.goo, which the script reads from the runfiles.
    # Red controls, one for each pin: tools/teeth/ir-pin-probe/<gate>.patch (a
    # combined instance is stamped twice, a Partition call looks up the wrong
    # instance, every bounds check also calls goo_bounds_check).
    goo_script_probe(
        name = "comptime_generic_compose_ir_pin",
        script = "//:scripts/ir_pin_probe.sh",
        size = "small",
        args = ["comptime-generic-compose-ir-pin"],
        data = ["//goostd:files"],
    )

    goo_script_probe(
        name = "lanes_monomorphize_ir_pin",
        script = "//:scripts/ir_pin_probe.sh",
        size = "small",
        args = ["lanes-monomorphize-ir-pin"],
        data = ["//goostd:files"],
    )

    goo_script_probe(
        name = "lanes_kernel_ir_pin",
        script = "//:scripts/ir_pin_probe.sh",
        size = "small",
        args = ["lanes-kernel-ir-pin"],
        data = ["//goostd:files"],
    )

    # The --self-test arm of scripts/ir_pin_probe.sh, for all three gates. A stub
    # compiler copies a canned IR file. The control IR stays green, and each of 25
    # mutations breaks one check, must turn the script red, and must name that
    # check in its message. The stub refuses a wrong source or flag (-O2 for the
    # kernel gate only), so the control also proves the command line.
    goo_script_probe(
        name = "ir_pin_selftest",
        script = "//:scripts/ir_pin_probe.sh",
        size = "small",
        args = ["--self-test"],
        data = ["//goostd:files"],
    )
