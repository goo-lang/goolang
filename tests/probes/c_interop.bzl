"""The gates of extern 'C'."""

load("//tools:goo_probe.bzl", "goo_reject_probe")

def c_interop_gates():
    """Declares the targets of this subject."""
    native.test_suite(
        name = "extern_c_float_probe",
        tests = [
            ":extern_c_float_run",
            ":extern_c_float_selftest",
            ":extern_c_float_sim",
        ],
    )

    # extern "C": each form that cannot cross a C call is refused with its reason.
    goo_reject_probe(
        name = "extern_c_reject_probe__argument_count",
        src = "//tests/probes/fixtures:extern-c-reject-probe/argument_count.goo",
        stderr_contains = "wrong number of arguments to 'f': want 1, got 2",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__argument_int",
        src = "//tests/probes/fixtures:extern-c-reject-probe/argument_int.goo",
        stderr_contains = "argument 1 has type int64, and the parameter has type int32",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__argument_overflow",
        src = "//tests/probes/fixtures:extern-c-reject-probe/argument_overflow.goo",
        stderr_contains = "overflows int8",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__argument_pointer",
        src = "//tests/probes/fixtures:extern-c-reject-probe/argument_pointer.goo",
        stderr_contains = "argument 1 has type *int32, and the parameter has type *uint8",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__builtin_name",
        src = "//tests/probes/fixtures:extern-c-reject-probe/builtin_name.goo",
        stderr_contains = "cannot have the name 'println'",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__declared_twice",
        src = "//tests/probes/fixtures:extern-c-reject-probe/declared_twice.goo",
        stderr_contains = "'f' already declared",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__defer_statement",
        src = "//tests/probes/fixtures:extern-c-reject-probe/defer_statement.goo",
        stderr_contains = "defer cannot run 'f'",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__float_argument",
        src = "//tests/probes/fixtures:extern-c-reject-probe/float_argument.goo",
        stderr_contains = "argument 1 has type float32, and the parameter has type float64",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__float_int_argument",
        src = "//tests/probes/fixtures:extern-c-reject-probe/float_int_argument.goo",
        stderr_contains = "argument 1 has type int64, and the parameter has type float64",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__float_overflow",
        src = "//tests/probes/fixtures:extern-c-reject-probe/float_overflow.goo",
        stderr_contains = "constant 1e+300 overflows float32",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__float_to_integer",
        src = "//tests/probes/fixtures:extern-c-reject-probe/float_to_integer.goo",
        stderr_contains = "argument 1 has type float64, and the parameter has type int32",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__func_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/func_param.goo",
        stderr_contains = "cannot cross a C call",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__function_value",
        src = "//tests/probes/fixtures:extern-c-reject-probe/function_value.goo",
        stderr_contains = "'f' can only be called",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__go_statement",
        src = "//tests/probes/fixtures:extern-c-reject-probe/go_statement.goo",
        stderr_contains = "go cannot run 'f'",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__int_named",
        src = "//tests/probes/fixtures:extern-c-reject-probe/int_named.goo",
        stderr_contains = "parameter 'n' has type int, and C int has 32 bits",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__int_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/int_param.goo",
        stderr_contains = "extern \"C\": parameter 'n' has type int, and C int has 32 bits. Use int32 or int64.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__int_pointer",
        src = "//tests/probes/fixtures:extern-c-reject-probe/int_pointer.goo",
        stderr_contains = "parameter 'fds' points to int, and C int has 32 bits. Use *int32 or *int64.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__int_pointer_named",
        src = "//tests/probes/fixtures:extern-c-reject-probe/int_pointer_named.goo",
        stderr_contains = "parameter 'argv' points to uint, and C unsigned int has 32 bits. Use *uint32 or *uint64.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__int_pointer_result",
        src = "//tests/probes/fixtures:extern-c-reject-probe/int_pointer_result.goo",
        stderr_contains = "the result points to int, and C int has 32 bits. Use *int32 or *int64.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__int_result",
        src = "//tests/probes/fixtures:extern-c-reject-probe/int_result.goo",
        stderr_contains = "the result has type int, and C int has 32 bits",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__interface_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/interface_param.goo",
        stderr_contains = "cannot cross a C call",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__main_name",
        src = "//tests/probes/fixtures:extern-c-reject-probe/main_name.goo",
        stderr_contains = "cannot have the name 'init'",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__map_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/map_param.goo",
        stderr_contains = "parameter 'm' has type map",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__other_abi",
        src = "//tests/probes/fixtures:extern-c-reject-probe/other_abi.goo",
        stderr_contains = "the only ABI that extern knows is \"C\"",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__other_word",
        src = "//tests/probes/fixtures:extern-c-reject-probe/other_word.goo",
        stderr_contains = "a declaration cannot start with a name",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__reserved_name",
        src = "//tests/probes/fixtures:extern-c-reject-probe/reserved_name.goo",
        stderr_contains = "the name 'goo_alloc' is reserved",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__slice_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/slice_param.goo",
        stderr_contains = "parameter 's' has type []uint8, which cannot cross a C call",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__spread",
        src = "//tests/probes/fixtures:extern-c-reject-probe/spread.goo",
        stderr_contains = "a C function cannot take a spread slice",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__string_nul",
        src = "//tests/probes/fixtures:extern-c-reject-probe/string_nul.goo",
        stderr_contains = "argument 1 contains a NUL byte",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__string_result",
        src = "//tests/probes/fixtures:extern-c-reject-probe/string_result.goo",
        stderr_contains = "the result has type string, which cannot cross a C call",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__string_variable",
        src = "//tests/probes/fixtures:extern-c-reject-probe/string_variable.goo",
        stderr_contains = "argument 1 must be a constant string, because C needs a NUL at the end. Use *uint8 for a buffer.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__struct_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/struct_param.goo",
        stderr_contains = "parameter 'p' has type P, which cannot cross a C call",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__two_results",
        src = "//tests/probes/fixtures:extern-c-reject-probe/two_results.goo",
        stderr_contains = "a C function has one result or none",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__uint_param",
        src = "//tests/probes/fixtures:extern-c-reject-probe/uint_param.goo",
        stderr_contains = "parameter 'n' has type uint, and C unsigned int has 32 bits. Use uint32 or uint64.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_alone",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_alone.goo",
        stderr_contains = "a variadic C function needs a parameter before ...any",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_huge_part",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_huge_part.goo",
        stderr_contains = "a constant in the variable part has 32 bits",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_int",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_int.goo",
        stderr_contains = "argument 2 has type int or int64, which are one type. Write int32(x) for 32 bits or int64(x) for 64 bits.",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_large_constant",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_large_constant.goo",
        stderr_contains = "a constant in the variable part has 32 bits",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_other_type",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_other_type.goo",
        stderr_contains = "a variadic C function has ...any, and no other ...T",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_slice",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_slice.goo",
        stderr_contains = "argument 2 has type []int32, which cannot cross a C call",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_string_variable",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_string_variable.goo",
        stderr_contains = "argument 2 must be a constant string",
    )

    goo_reject_probe(
        name = "extern_c_reject_probe__variadic_uint",
        src = "//tests/probes/fixtures:extern-c-reject-probe/variadic_uint.goo",
        stderr_contains = "argument 2 has type uint or uint64",
    )

    native.test_suite(
        name = "extern_c_reject_probe",
        tests = [
            ":extern_c_reject_probe__argument_count",
            ":extern_c_reject_probe__argument_int",
            ":extern_c_reject_probe__argument_overflow",
            ":extern_c_reject_probe__argument_pointer",
            ":extern_c_reject_probe__builtin_name",
            ":extern_c_reject_probe__declared_twice",
            ":extern_c_reject_probe__defer_statement",
            ":extern_c_reject_probe__float_argument",
            ":extern_c_reject_probe__float_int_argument",
            ":extern_c_reject_probe__float_overflow",
            ":extern_c_reject_probe__float_to_integer",
            ":extern_c_reject_probe__func_param",
            ":extern_c_reject_probe__function_value",
            ":extern_c_reject_probe__go_statement",
            ":extern_c_reject_probe__int_named",
            ":extern_c_reject_probe__int_param",
            ":extern_c_reject_probe__int_pointer",
            ":extern_c_reject_probe__int_pointer_named",
            ":extern_c_reject_probe__int_pointer_result",
            ":extern_c_reject_probe__int_result",
            ":extern_c_reject_probe__interface_param",
            ":extern_c_reject_probe__main_name",
            ":extern_c_reject_probe__map_param",
            ":extern_c_reject_probe__other_abi",
            ":extern_c_reject_probe__other_word",
            ":extern_c_reject_probe__reserved_name",
            ":extern_c_reject_probe__slice_param",
            ":extern_c_reject_probe__spread",
            ":extern_c_reject_probe__string_nul",
            ":extern_c_reject_probe__string_result",
            ":extern_c_reject_probe__string_variable",
            ":extern_c_reject_probe__struct_param",
            ":extern_c_reject_probe__two_results",
            ":extern_c_reject_probe__uint_param",
            ":extern_c_reject_probe__variadic_alone",
            ":extern_c_reject_probe__variadic_huge_part",
            ":extern_c_reject_probe__variadic_int",
            ":extern_c_reject_probe__variadic_large_constant",
            ":extern_c_reject_probe__variadic_other_type",
            ":extern_c_reject_probe__variadic_slice",
            ":extern_c_reject_probe__variadic_string_variable",
            ":extern_c_reject_probe__variadic_uint",
        ],
    )
