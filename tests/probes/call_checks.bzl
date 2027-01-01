"""The gates of the checks on calls and returns."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_reject_probe")

def call_checks_gates():
    """Declares the targets of this subject."""
    # P2-2: a user-function call with the wrong number of arguments must be
    # rejected at type-check with a clean source-located diagnostic, NOT reach
    # the LLVM verifier ("Incorrect number of arguments passed to called
    # function!"). Covers too-few and too-many; the OK fixture (correct arity,
    # a method call, and variadic builtins) must still compile so we don't
    # over-reject.
    goo_reject_probe(
        name = "call_arity_probe__ca_few",
        src = "//tests/probes/fixtures:call-arity-probe/ca_few.goo",
        stderr_contains = "wrong number of arguments",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "call_arity_probe__ca_many",
        src = "//tests/probes/fixtures:call-arity-probe/ca_many.goo",
        stderr_contains = "wrong number of arguments",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "call_arity_probe__ca_method",
        src = "//tests/probes/fixtures:call-arity-probe/ca_method.goo",
        stderr_contains = "wrong number of arguments",
        stderr_ignorecase = True,
    )

    goo_fixture(
        name = "call_arity_probe__ca_ok",
        src = "//tests/probes/fixtures:call-arity-probe/ca_ok.goo",
        accept = True,
    )

    native.test_suite(
        name = "call_arity_probe",
        tests = [
            ":call_arity_probe__ca_few",
            ":call_arity_probe__ca_many",
            ":call_arity_probe__ca_method",
            ":call_arity_probe__ca_ok",
        ],
    )

    # P1-1: error(msg) builtin — recognition + string-arg type-check. The bad forms
    # error() (wrong arity) and error(5) (non-string arg) must each be rejected by
    # the type checker's `error` special-case with its OWN diagnostic, and must NOT
    # reach the LLVM verifier (no invalid-IR crash).
    #
    # The assertions key on the special-case's specific messages ("expects exactly
    # one string argument" / "argument must be a string"), not just the substring
    # "error". This is deliberate: that special-case only fires when the predeclared
    # `error` builtin resolves in scope (registered in type_checker.c). If the
    # registration is removed, `error(...)` instead falls through to ordinary
    # identifier resolution and fails with "Undefined variable 'error'" — which would
    # NOT match these patterns, turning this probe RED. So the probe genuinely
    # exercises the builtin registration, not just the pre-existing name match.
    goo_reject_probe(
        name = "error_arity_probe__error_arity_intarg",
        src = "//tests/probes/fixtures:error-arity-probe/error_arity_intarg.goo",
        stderr_contains = "argument must be a string",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "error_arity_probe__error_arity_noargs",
        src = "//tests/probes/fixtures:error-arity-probe/error_arity_noargs.goo",
        stderr_contains = "error expects exactly one string argument",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "error_arity_probe",
        tests = [
            ":error_arity_probe__error_arity_intarg",
            ":error_arity_probe__error_arity_noargs",
        ],
    )

    # P3-5: a bare `return` from an UNNAMED multi-result function `func f()
    # (int, int)` is invalid in Go and MUST be rejected at type-check with a
    # clean diagnostic — NOT silently miscompiled to a zeroed (0,0) aggregate.
    # This is the negative guard for the P3-5 type-checker rule; the positive
    # named-result behavior (incl. the aggregate single-result ABI) is covered
    # by examples/named_return_probe.goo under test-golden. Two positive cases
    # here also assert NO over-rejection: a NAMED multi-result and an aggregate
    # single named result (`(s string)`) must still compile.
    goo_fixture(
        name = "named_return_reject_probe__nrr_aggr_ok",
        src = "//tests/probes/fixtures:named-return-reject-probe/nrr_aggr_ok.goo",
        accept = True,
    )

    goo_fixture(
        name = "named_return_reject_probe__nrr_named_ok",
        src = "//tests/probes/fixtures:named-return-reject-probe/nrr_named_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "named_return_reject_probe__nrr_unnamed",
        src = "//tests/probes/fixtures:named-return-reject-probe/nrr_unnamed.goo",
        stderr_contains = "bare return is only allowed when the function has named results",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "named_return_reject_probe",
        tests = [
            ":named_return_reject_probe__nrr_aggr_ok",
            ":named_return_reject_probe__nrr_named_ok",
            ":named_return_reject_probe__nrr_unnamed",
        ],
    )

    # P2-1: a `return <value>` is type-checked against a NON-error-union function
    # signature. Before Phase 2 the return stub only validated the `!T` case, so
    # `func f() int { return "str" }` was silently accepted and then crashed the
    # LLVM verifier ("Function return type does not match operand type of return
    # inst!"). Now it is a clean type error here, before codegen. The probe also
    # rejects returning a value from a void function, and guards against
    # over-rejection: scalar, string, nullable, and multi-return functions must all
    # still compile.
    goo_reject_probe(
        name = "return_mismatch_probe__rt_mm_float",
        src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_float.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "return_mismatch_probe__rt_mm_narrow",
        src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_narrow.goo",
        stderr_contains = "overflows",
        stderr_ignorecase = True,
    )

    goo_fixture(
        name = "return_mismatch_probe__rt_mm_ok",
        src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "return_mismatch_probe__rt_mm_str",
        src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_str.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "return_mismatch_probe__rt_mm_void",
        src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_void.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "return_mismatch_probe__rt_mm_width",
        src = "//tests/probes/fixtures:return-mismatch-probe/rt_mm_width.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "return_mismatch_probe",
        tests = [
            ":return_mismatch_probe__rt_mm_float",
            ":return_mismatch_probe__rt_mm_narrow",
            ":return_mismatch_probe__rt_mm_ok",
            ":return_mismatch_probe__rt_mm_str",
            ":return_mismatch_probe__rt_mm_void",
            ":return_mismatch_probe__rt_mm_width",
        ],
    )

    # P1-3: type-check `return` against the declared !T value type. Inside a function
    # returning !T, a `return <expr>` is valid iff <expr> is an error(...) construction
    # (or the SAME !T forwarded whole) OR its type is compatible with T. A plain value
    # of an incompatible type — e.g. `return "str"` from an !int function — must be a
    # clean type error, NOT silently accepted (today the return stub accepts anything)
    # and NOT an LLVM-verifier crash. A MISMATCHED error union forwarded whole — e.g.
    # `return s()` where s() is !string inside an !int function — must likewise be a
    # clean type error, not an "any error union accepted" pass that crashes the
    # verifier with a return-operand type mismatch. The probe also guards against
    # over-rejection: `return 42` and `return error("x")` from an !int function, and a
    # matching !int forwarded whole, must all still compile.
    goo_reject_probe(
        name = "return_type_erru_probe__rt_erru_bad",
        src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_bad.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "return_type_erru_probe__rt_erru_bare",
        src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_bare.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    goo_fixture(
        name = "return_type_erru_probe__rt_erru_ok",
        src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "return_type_erru_probe__rt_erru_xfwd",
        src = "//tests/probes/fixtures:return-type-erru-probe/rt_erru_xfwd.goo",
        stderr_contains = "return type mismatch",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "return_type_erru_probe",
        tests = [
            ":return_type_erru_probe__rt_erru_bad",
            ":return_type_erru_probe__rt_erru_bare",
            ":return_type_erru_probe__rt_erru_ok",
            ":return_type_erru_probe__rt_erru_xfwd",
        ],
    )

    # P1-5: `try` propagates the real error in an !T function; reject `try` whose
    # enclosing function does NOT return an error union. Before Phase 1 a `try` in a
    # non-!T function silently emitted `unreachable` (no diagnostic, garbage IR);
    # now the type checker rejects it with a clean diagnostic, NOT an LLVM-verifier
    # crash. The probe also guards against over-rejection: a `try` inside an !T
    # function (the legitimate propagation form) must still compile.
    goo_fixture(
        name = "try_nonerru_probe__try_crossval",
        src = "//tests/probes/fixtures:try-nonerru-probe/try_crossval.goo",
        accept = True,
    )

    goo_fixture(
        name = "try_nonerru_probe__try_erru_ok",
        src = "//tests/probes/fixtures:try-nonerru-probe/try_erru_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "try_nonerru_probe__try_nonerru_int",
        src = "//tests/probes/fixtures:try-nonerru-probe/try_nonerru_int.goo",
        stderr_contains = "try requires the enclosing function to return an error union",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "try_nonerru_probe__try_nonerru_void",
        src = "//tests/probes/fixtures:try-nonerru-probe/try_nonerru_void.goo",
        stderr_contains = "try requires the enclosing function to return an error union",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "try_nonerru_probe",
        tests = [
            ":try_nonerru_probe__try_crossval",
            ":try_nonerru_probe__try_erru_ok",
            ":try_nonerru_probe__try_nonerru_int",
            ":try_nonerru_probe__try_nonerru_void",
        ],
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 2 (variadic ...T params): the #102 narrow-integer range-check net must
    # fire for a variadic ELEMENT type at the call-site PACK, not just for an
    # ordinary fixed parameter. `small(300)` into `func small(bs ...int8)` routes
    # through the same untyped_const_is_int_rooted/untyped_const_adapt_int path a
    # non-variadic int8 param already uses (expression_checker.c's call-arg
    # loop, keyed off the variadic param's element type once the fixed prefix is
    # exhausted) — this is what proves that reuse actually happened instead of
    # the pack site silently truncating 300 to whatever int8 that bit pattern
    # aliases.
    #
    # variadic-range-reject-probe: narrow variadic element overflow must reject
    goo_fixture(
        name = "variadic_range_reject_probe",
        src = "//examples:variadic_range_reject.goo",
        reject = True,
        stderr_contains = "overflows int8",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 2 (variadic ...T params): a variadic parameter must be the FINAL
    # parameter (Go: "can only use ... with final parameter in list"). Guards
    # declare_function_signature's must-be-last check, which fires at signature-
    # build time (before the body is even checked) so `func f(a ...int, b int)`
    # gets a clean, specific rejection instead of a confusing downstream error
    # from treating `b` as part of the (already-consumed) variadic slot.
    #
    # variadic-reject-probe: non-final variadic parameter must reject
    goo_fixture(
        name = "variadic_reject_probe",
        src = "//examples:variadic_reject.goo",
        reject = True,
        stderr_contains = "variadic parameter must be the final parameter",
    )

    # Task 8 part 2: three printf gates whose recipe checks ONE source's diagnostic
    # with a regex, which tools/gen_probe_targets.py refuses (its stderr_contains is
    # a fixed string). Each regex source has a target pinned to the compiler's
    # actual message. A fixed string that matches implies the recipe's regex
    # matches, and it is case-sensitive where the recipe used grep -i, so the
    # target asserts at least what the recipe did. The recipes are deleted: the
    # other targets moved here from generated.bzl, and the sources live in
    # fixtures/. Each gate's comment is its recipe's.

    # P2-2: a user-function call whose argument type is incompatible with the
    # declared parameter must be rejected at type-check with a clean,
    # position-named diagnostic, NOT reach the LLVM verifier ("Call parameter
    # type does not match function signature!").
    goo_reject_probe(
        name = "call_argtype_probe__cat_method",
        src = "//tests/probes/fixtures:call-argtype-probe/cat_method.goo",
        stderr_contains = "cannot use string as int",
        stderr_ignorecase = True,
    )

    goo_fixture(
        name = "call_argtype_probe__cat_ok",
        src = "//tests/probes/fixtures:call-argtype-probe/cat_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "call_argtype_probe__cat_str",
        src = "//tests/probes/fixtures:call-argtype-probe/cat_str.goo",
        stderr_contains = "cannot use string as int",
        stderr_ignorecase = True,
    )

    # call-argtype-probe, source cat_int: the recipe greps -qiE "cannot use .* as string".
    goo_reject_probe(
        name = "call_argtype_probe__cat_int",
        src = "//tests/probes/fixtures:call-argtype-probe/cat_int.goo",
        stderr_contains = "cannot use int64 as string",
    )

    native.test_suite(
        name = "call_argtype_probe",
        tests = [
            ":call_argtype_probe__cat_int",
            ":call_argtype_probe__cat_method",
            ":call_argtype_probe__cat_ok",
            ":call_argtype_probe__cat_str",
        ],
    )

    # P2-1: a value-producing catch handler (final statement is a non-void
    # expression) recovers with that expression's value, so its type must be
    # assignable to the error union's value type T. A string handler over an !int
    # union is rejected here with a clean type error, NOT an LLVM-verifier crash.
    # Over-rejection guard: a void trailing handler (fmt.Println) and an int-typed
    # value handler over !int must both still compile.
    goo_fixture(
        name = "erru_catch_type_reject_probe__catch_type_ok",
        src = "//tests/probes/fixtures:erru-catch-type-reject-probe/catch_type_ok.goo",
        accept = True,
    )

    goo_fixture(
        name = "erru_catch_type_reject_probe__catch_type_void",
        src = "//tests/probes/fixtures:erru-catch-type-reject-probe/catch_type_void.goo",
        accept = True,
    )

    # erru-catch-type-reject-probe, source catch_type_bad: the recipe greps -qiE "catch handler value of type .* is not assignable".
    goo_reject_probe(
        name = "erru_catch_type_reject_probe__catch_type_bad",
        src = "//tests/probes/fixtures:erru-catch-type-reject-probe/catch_type_bad.goo",
        stderr_contains = "catch handler value of type string is not assignable",
    )

    native.test_suite(
        name = "erru_catch_type_reject_probe",
        tests = [
            ":erru_catch_type_reject_probe__catch_type_bad",
            ":erru_catch_type_reject_probe__catch_type_ok",
            ":erru_catch_type_reject_probe__catch_type_void",
        ],
    )

    # Makefile recipe `spread-reject-probe` (Makefile:2087 at base 43fd0f8f, now deleted).
    # Task 3 (spread `f(s...)`): four distinct reject shapes, each with its own
    # diagnostic (expression_checker.c's has_spread block): spread on a
    # non-variadic callee, a spread element-type mismatch (no coercion, even
    # though int32->int64 is otherwise a permitted numeric widening), a spread
    # call missing a required fixed argument, and the same element-type mismatch
    # reached through a function-valued struct field callee (`o.Sum(s...)`).
    # spread_missingfixed and spread_nonvariadic were generated from the recipe
    # and moved here with it.
    # spread_elemmismatch (Makefile:2099-2102) and spread_fieldelemmismatch
    # (Makefile:2107-2110) grep without -F, and their pattern holds `...`, which a
    # BRE reads as three wildcards. Ruling D3: the dots are literal characters, so
    # each target holds a fixed string. That is stricter than the recipe.
    goo_reject_probe(
        name = "spread_reject_probe__spread_elemmismatch",
        src = "//tests/probes/fixtures:spread-reject-probe/spread_elemmismatch.goo",
        stderr_contains = "cannot spread []int32 into variadic parameter ...int64",
    )

    goo_reject_probe(
        name = "spread_reject_probe__spread_fieldelemmismatch",
        src = "//tests/probes/fixtures:spread-reject-probe/spread_fieldelemmismatch.goo",
        stderr_contains = "cannot spread []int32 into variadic parameter ...int64",
    )

    goo_reject_probe(
        name = "spread_reject_probe__spread_missingfixed",
        src = "//tests/probes/fixtures:spread-reject-probe/spread_missingfixed.goo",
        stderr_contains = "spread call must supply exactly the fixed arguments then one slice",
    )

    goo_reject_probe(
        name = "spread_reject_probe__spread_nonvariadic",
        src = "//tests/probes/fixtures:spread-reject-probe/spread_nonvariadic.goo",
        stderr_contains = "spread argument requires a variadic function",
    )

    native.test_suite(
        name = "spread_reject_probe",
        tests = [
            ":spread_reject_probe__spread_elemmismatch",
            ":spread_reject_probe__spread_fieldelemmismatch",
            ":spread_reject_probe__spread_missingfixed",
            ":spread_reject_probe__spread_nonvariadic",
        ],
    )
