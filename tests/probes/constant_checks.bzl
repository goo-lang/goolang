"""The gates of constants and of numeric conversions."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_reject_probe")

def constant_checks_gates():
    """Declares the targets of this subject."""
    # Task 2 (stdlib unblocker): `[]T(expr)` is only supported for []byte(string)
    # in v1 (expression_checker.c's AST_SLICE_CONVERSION case) — any other
    # element type (`[]int("x")`) must reject with the v1-scoped diagnostic,
    # not reach codegen with no lowering.
    goo_reject_probe(
        name = "bytesconv_reject_probe__bytesconv_reject",
        src = "//tests/probes/fixtures:bytesconv-reject-probe/bytesconv_reject.goo",
        stderr_contains = "only supported for",
    )

    native.test_suite(
        name = "bytesconv_reject_probe",
        tests = [
            ":bytesconv_reject_probe__bytesconv_reject",
        ],
    )

    # THE EXAMPLE FIXTURE FAMILY (family 'fixture probe (example)', Task 9, 9-1A) on
    # the compile/run split. Each source is the ONLY copy in examples/. The Make
    # recipes are deleted, so these targets are the only form of the 24 gates.
    #
    # Five gates (cascade-binop-reject-probe, cascade-reject-probe,
    # multivar-reject-probe, variadic-range-reject-probe, variadic-reject-probe)
    # are at the end of the family. The reject mode gives them the two checks that
    # their recipes had: a compile that dies from a signal (exit 128 or more) fails
    # every reject target, and max_error_lines bounds the stderr lines that hold
    # "error".
    #
    # Each comment is the recipe's echo line. A reject target checks: the compile
    # fails, no binary, no LLVM verifier noise, no <poisoned> marker, and the
    # named diagnostic.

    # Rationale, moved from the deleted Make recipe:
    # Final-sweep negative gate: a bare int literal meeting a float operand
    # across `%` (`1 % g`, g float32) must be REJECTED, not silently adapted.
    # Go itself also rejects `1 % g` (mismatched types) — this rejection is
    # Go-conformant. See examples/baremod_reject.goo and the TOKEN_MODULO gate
    # on expression_checker.c's cross-kind adaptation block.
    #
    # baremod-reject-probe: 1 % g bare-literal cross-kind modulo must reject
    goo_fixture(
        name = "baremod_reject_probe",
        src = "//examples:baremod_reject.goo",
        reject = True,
        stderr_contains = "no implicit int/float conversion",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3b negative gate: a CONSTANT conversion whose operand overflows the
    # target must be REJECTED (`b := int8(300)` compiled and printed 44 before
    # this fix) while a runtime-value conversion (`int8(x)`) stays legal
    # truncation — that asymmetry is Go's, and conv_probe.goo's runtime-variable
    # SExt/Trunc lines lock the legal side. Go-conformant (go run rejects with
    # "constant 300 overflows int8"). See examples/constconv_reject.goo and
    # const_range_check_conversion in const_range.c.
    #
    # constconv-reject-probe: b := int8(300) constant conversion must reject (Go-conformant)
    goo_fixture(
        name = "constconv_reject_probe",
        src = "//examples:constconv_reject.goo",
        reject = True,
        stderr_contains = "overflows int8",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3b negative gate: a slice-literal element constant overflowing the
    # declared element type must be REJECTED (`t := []int8{300}` compiled and
    # printed 44 before this fix — check_slice_elements never adapted elements,
    # so the task-3 range check never saw them; array and map-value sinks are
    # hooked by the same fix). Go-conformant (go run rejects with "cannot use
    # 300 ... as int8 value in array or slice literal (overflows)"). See
    # examples/constelem_reject.goo. The boundary ACCEPT side ([]int8{127,-128})
    # lives in const_range_probe.goo.
    #
    # constelem-reject-probe: t := []int8{300} element constant must reject (Go-conformant)
    goo_fixture(
        name = "constelem_reject_probe",
        src = "//examples:constelem_reject.goo",
        reject = True,
        stderr_contains = "overflows int8",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3 negative gate: a float constant that overflows float32's finite
    # range must be REJECTED, not silently rounded to +/-inf (`var f float32 =
    # 1e40` printed +Inf before this fix). Go-conformant (go run rejects with
    # "... overflows float32" too). See examples/constf32_reject.goo and
    # literal_fits_type's float32 arm (float32_is_finite((float)v) after strtod
    # — a raw IEEE-754 bit test, not the <math.h> isfinite macro, which pulls in
    # a `long double` declaration CompCert's ccomp build cannot compile).
    #
    # constf32-reject-probe: var f float32 = 1e40 must reject (Go-conformant)
    goo_fixture(
        name = "constf32_reject_probe",
        src = "//examples:constf32_reject.goo",
        reject = True,
        stderr_contains = "overflows float32",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3 review-fix negative gate: a float constant overflowing float64's
    # finite range must be REJECTED, not silently saturated to +/-inf (`var f
    # float64 = 1e309` compiled and printed inf — the first task-3 commit's
    # errno-based float64 check was dead because the lexer/parser pipeline
    # hands the checker the TEXT "inf", which strtod parses without ERANGE; see
    # examples/constf64_reject.goo and const_range_is_finite's doc comment in
    # const_range.c). Go-conformant (go run rejects with "... overflows
    # float64" too).
    # Since audit item M7 the lexer refuses 1e309 itself ("floating-point constant
    # overflow"), before the checker can print "overflows float64". Go accepts
    # 1e309 as an untyped constant; main printed inf for `const big = 1e309`, so
    # the refusal replaces a wrong value (audit ledger ruling R31).
    #
    # constf64-reject-probe: var f float64 = 1e309 must reject (Go-conformant)
    goo_fixture(
        name = "constf64_reject_probe",
        src = "//examples:constf64_reject.goo",
        reject = True,
        stderr_contains = "floating-point constant overflow",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3 negative gate: a constant that overflows its declared int8 width
    # must be REJECTED, not silently truncated (`var b int8 = 300` printed 44
    # before this fix). Unlike constdiv/constmod/baremod in this file (deliberately
    # STRICTER than Go), this rejection is Go-CONFORMANT — go run rejects the
    # same program with "... overflows int8" too. See examples/constint8_reject.goo
    # and literal_fits_type's doc comment in const_range.c.
    #
    # constint8-reject-probe: var b int8 = 300 must reject (Go-conformant)
    goo_fixture(
        name = "constint8_reject_probe",
        src = "//examples:constint8_reject.goo",
        reject = True,
        stderr_contains = "overflows int8",
    )

    # The value of a whole constant is judged. Before, only its parts were, so `3 - 5` gave
    # 254 in a uint8 with no message.
    goo_reject_probe(
        name = "constexact_reject_probe",
        src = "//examples:constexact_reject.goo",
        stderr_contains = [
            "constant 3 - 5 (-2) overflows uint8",
            "constant -(100 + 100) (-200) overflows int8",
            "constant (100000 * 100000) / 2 (5000000000) overflows int32",
            "constant 100000 * 100000 (10000000000) overflows int32",
            "constant (-(1 << 40) / (1 << 39)) + 1 (-1) overflows uint32",
        ],
    )

    # Rationale, moved from the deleted Make recipe:
    # An int constant with a type in a float context, modulo shape: `(k % 2) * g`
    # with `const k int = 5`. Go rejects it too. The division shape is
    # tests/golden/reject/constdiv-reject-probe.{goo,err.txt}. See
    # examples/constmod_reject.goo.
    #
    # constmod-reject-probe: a typed int modulo in a float context must reject
    goo_fixture(
        name = "constmod_reject_probe",
        src = "//examples:constmod_reject.goo",
        reject = True,
        stderr_contains = "no implicit int/float conversion",
    )

    # Rationale, moved from the deleted Make recipe:
    # var-init-cluster review-fix negative gate: a constant that overflows the
    # BASE type behind a NULLABLE declared type must be REJECTED (`var gz ?int8
    # = 300` compiled and printed 44 before this fix — untyped_const_adapt_initializer
    # bailed on any TYPE_NULLABLE declared type since it isn't itself numeric, so
    # the range check never saw the literal). Go-conformant (go run rejects the
    # unwrapped equivalent with "constant 300 overflows int8" too). See
    # examples/constnul_reject.goo and untyped_const_adapt_initializer's doc comment
    # in expression_checker.c. The accept side (boundary + negation through a
    # nullable declared type) lives in nullable_adapt_probe.goo.
    #
    # constnul-reject-probe: var gz ?int8 = 300 must reject (Go-conformant)
    goo_fixture(
        name = "constnul_reject_probe",
        src = "//examples:constnul_reject.goo",
        reject = True,
        stderr_contains = "overflows int8",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 2 (float-literal-fidelity) negative gate: a CONSTANT integer
    # conversion whose FLOAT operand is not integral must be REJECTED (`a :=
    # int(3.5)` compiled and printed 3 before this fix) while an INTEGRAL float
    # constant (`int(2.0)`, `int32(-4.0)` — see const_range_probe.goo's Task 2
    # lines) and a runtime-value conversion (`int(x)`, x float) both stay
    # legal — that asymmetry is Go's, same shape as constconv-reject-probe's
    # overflow case above. Go-conformant: go run rejects (current toolchain
    # wording differs — "cannot convert 3.5 (untyped float constant) to type
    # int" — Goo's own diagnostic vocabulary continues const_range_check_literal's
    # "constant %s overflows %s" sibling wording instead; see task-2 report).
    # See examples/consttrunc_reject.goo and check_literal_integral /
    # const_range_check_conversion in const_range.c.
    #
    # consttrunc-reject-probe: a := int(3.5) constant conversion must reject (Go-conformant)
    goo_fixture(
        name = "consttrunc_reject_probe",
        src = "//examples:consttrunc_reject.goo",
        reject = True,
        stderr_contains = "truncated to integer",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3 negative gate: a negative constant assigned to an unsigned declared
    # type must be REJECTED, not silently wrapped (`var u uint8 = -1` printed
    # 255 before this fix). Go-conformant (go run rejects with "... overflows
    # uint8" too). See examples/constuint8_reject.goo — the key edge this probe
    # guards is the NEGATION-THREADING itself: literal_fits_type must see
    # negated=true here to reject correctly (a naive unsigned check that ignored
    # the sign would let -1 alias raw magnitude 1, which trivially fits).
    #
    # constuint8-reject-probe: var u uint8 = -1 must reject (Go-conformant)
    goo_fixture(
        name = "constuint8_reject_probe",
        src = "//examples:constuint8_reject.goo",
        reject = True,
        stderr_contains = "overflows uint8",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 1 (checker hygiene) negative gate: `%` on FLOAT operands must be
    # REJECTED at the checker (`g := 2.5; h := g % 2.0` crashed codegen with two
    # opaque errors — "Failed to generate binary operation" then "Failed to
    # generate initializer" — before this fix; type_check_arithmetic_op's float-
    # promotion branch happily returned FLOAT64 for `%`, and codegen's
    # TOKEN_MODULO arm is integer-only). Go-conformant: go run rejects the same
    # program too ("invalid operation: operator % not defined on g (variable of
    # type float64)"). See examples/floatmod_reject.goo and
    # type_check_arithmetic_op's `%` gate in operator_types.c.
    #
    # floatmod-reject-probe: g % 2.0 (g float64) must reject (Go-conformant)
    goo_fixture(
        name = "floatmod_reject_probe",
        src = "//examples:floatmod_reject.goo",
        reject = True,
        stderr_contains = "not defined on float",
    )

    # Rationale, moved from the deleted Make recipe:
    # fix/const-array-length: a genuinely non-constant array length (a plain
    # runtime variable, not a const) must be a clean type error — NOT a silent
    # fallback to the placeholder length, and not a crash. See
    # examples/nonconst_arraylen_reject.goo.
    #
    # nonconst-arraylen-reject-probe: [n]int with a runtime variable n must be rejected
    goo_fixture(
        name = "nonconst_arraylen_reject_probe",
        src = "//examples:nonconst_arraylen_reject.goo",
        reject = True,
        stderr_contains = "array length must be a constant expression",
    )

    # Go rejects a CONSTANT out-of-bounds (or negative) array index at COMPILE time.
    # This probe pins that: arr[5] on a [3]int, a const-identifier OOB, and arr[-1]
    # must all be compile errors (the runtime bounds check covers variable indices).
    goo_reject_probe(
        name = "const_index_reject_probe__cir_neg",
        src = "//tests/probes/fixtures:const-index-reject-probe/cir_neg.goo",
        stderr_contains = "must not be negative",
    )

    goo_fixture(
        name = "const_index_reject_probe__cir_ok",
        src = "//tests/probes/fixtures:const-index-reject-probe/cir_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "const_index_reject_probe__cir_oob",
        src = "//tests/probes/fixtures:const-index-reject-probe/cir_oob.goo",
        stderr_contains = "out of bounds",
    )

    goo_reject_probe(
        name = "const_index_reject_probe__cir_open_index",
        src = "//tests/probes/fixtures:const-index-reject-probe/cir_open_index.goo",
        stderr_contains = "out of bounds",
    )

    goo_reject_probe(
        name = "const_index_reject_probe__cir_open_type",
        src = "//tests/probes/fixtures:const-index-reject-probe/cir_open_type.goo",
        stderr_contains = "unexpected '...'",
    )

    native.test_suite(
        name = "const_index_reject_probe",
        tests = [
            ":const_index_reject_probe__cir_neg",
            ":const_index_reject_probe__cir_ok",
            ":const_index_reject_probe__cir_oob",
            ":const_index_reject_probe__cir_open_index",
            ":const_index_reject_probe__cir_open_type",
        ],
    )

    # Makefile recipe `conv-reject-probe` (Makefile:674 at base 43fd0f8f, now deleted).
    # F2 boundary gate for `T(x)` conversions: the soundness and clean-rejection
    # properties that conv-probe (positive numeric cases) does not guard.
    #  1. cr_shadow: a user `func int` shadows the predeclared type, so `int(5)`
    #     must CALL the function (prints 105), not convert (would print 5).
    #  2. cr_string: `string(byte(66))` converts (prints B). `bool` stays
    #     unsupported and is the clean-rejection exemplar (cr_bool).
    #  3. cr_numok: a plain numeric conversion still compiles and runs (200).
    # cr_shadow, cr_string and cr_numok were generated from the recipe and moved
    # here with it. cr_bool is
    # Makefile:687-690: the compile fails, stderr must NOT hold "Undefined
    # variable" (grep -qiE) and must hold "cannot convert to bool" (grep -qiE).
    # Neither pattern has a metacharacter, so both are fixed strings. The recipe
    # never checks the verifier noise of cr_bool: the target does (stricter).
    goo_reject_probe(
        name = "conv_reject_probe__cr_bool",
        src = "//tests/probes/fixtures:conv-reject-probe/cr_bool.goo",
        stderr_contains = "cannot convert to bool",
        stderr_excludes = "Undefined variable",
        stderr_ignorecase = True,
    )

    native.genrule(
        name = "conv_reject_probe__cr_numok_expected",
        outs = ["conv_reject_probe__cr_numok.expected.txt"],
        cmd = "printf '%s\\n' '200' > $@",
    )

    goo_fixture(
        name = "conv_reject_probe__cr_numok",
        src = "//tests/probes/fixtures:conv-reject-probe/cr_numok.goo",
        expected = ":conv_reject_probe__cr_numok_expected",
    )

    native.genrule(
        name = "conv_reject_probe__cr_shadow_expected",
        outs = ["conv_reject_probe__cr_shadow.expected.txt"],
        cmd = "printf '%s\\n' '105' > $@",
    )

    goo_fixture(
        name = "conv_reject_probe__cr_shadow",
        src = "//tests/probes/fixtures:conv-reject-probe/cr_shadow.goo",
        expected = ":conv_reject_probe__cr_shadow_expected",
    )

    native.genrule(
        name = "conv_reject_probe__cr_string_expected",
        outs = ["conv_reject_probe__cr_string.expected.txt"],
        cmd = "printf '%s\\n' 'B' > $@",
    )

    goo_fixture(
        name = "conv_reject_probe__cr_string",
        src = "//tests/probes/fixtures:conv-reject-probe/cr_string.goo",
        expected = ":conv_reject_probe__cr_string_expected",
    )

    native.test_suite(
        name = "conv_reject_probe",
        tests = [
            ":conv_reject_probe__cr_bool",
            ":conv_reject_probe__cr_numok",
            ":conv_reject_probe__cr_shadow",
            ":conv_reject_probe__cr_string",
        ],
    )

    # Implicit float->int is a silent bit-store, not a conversion: codegen has no
    # narrowing path for this direction, so it reinterprets the float's raw bits
    # as an int (`var i int64 = float32(2.5)` produced 1075838976, not 2). Guards
    # the type_compatible() float->int asymmetry across the four shapes that used
    # to silently accept it (var-decl init, plain assignment, append elem,
    # chan-send — the last added in T4 since type_check_channel_send_op routes
    # through the same type_compatible()), plus a positive control confirming
    # int->float stays permitted (PR #99 probes depend on it: `var y float64 = x`,
    # `[]float64{1, 2.5}`).
    goo_reject_probe(
        name = "floatint_reject_probe__fi_append",
        src = "//tests/probes/fixtures:floatint-reject-probe/fi_append.goo",
        stderr_contains = "append: cannot use float32 as element of []int64",
    )

    goo_reject_probe(
        name = "floatint_reject_probe__fi_assign",
        src = "//tests/probes/fixtures:floatint-reject-probe/fi_assign.goo",
        stderr_contains = "Cannot assign float32 to int64",
    )

    goo_reject_probe(
        name = "floatint_reject_probe__fi_chansend",
        src = "//tests/probes/fixtures:floatint-reject-probe/fi_chansend.goo",
        stderr_contains = "Cannot send float32 to channel of int64",
    )

    native.genrule(
        name = "floatint_reject_probe__fi_int2float_expected",
        outs = ["floatint_reject_probe__fi_int2float.expected.txt"],
        cmd = "printf '%s\\n' '3 1 2.5' > $@",
    )

    goo_fixture(
        name = "floatint_reject_probe__fi_int2float",
        src = "//tests/probes/fixtures:floatint-reject-probe/fi_int2float.goo",
        expected = ":floatint_reject_probe__fi_int2float_expected",
    )

    goo_reject_probe(
        name = "floatint_reject_probe__fi_vardecl",
        src = "//tests/probes/fixtures:floatint-reject-probe/fi_vardecl.goo",
        stderr_contains = "Cannot assign float32 to int64",
    )

    native.test_suite(
        name = "floatint_reject_probe",
        tests = [
            ":floatint_reject_probe__fi_append",
            ":floatint_reject_probe__fi_assign",
            ":floatint_reject_probe__fi_chansend",
            ":floatint_reject_probe__fi_int2float",
            ":floatint_reject_probe__fi_vardecl",
        ],
    )
