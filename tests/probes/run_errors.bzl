"""The gates of a run-time error that stops a program."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_script_probe")

def run_errors_gates():
    """Declares the targets of this subject."""
    goo_script_probe(
        name = "nil_deref_probe",
        script = "//:scripts/nil_deref_probe.sh",
    )

    # The 25 printf fixture gates (family 'fixture probe (generated source:
    # reject/abort/behaviour)', Task 8). They were generated from the Makefile
    # recipes by tools/gen_probe_targets.py; the recipes are deleted, so the
    # targets live here and the sources under fixtures/ are the only copy.
    # Each gate's comment is its Makefile recipe's, kept with it.

    # Index-bounds-checking Task 2: array-index READ and WRITE (arr[i], arr[i]=x)
    # out of range must abort (non-zero exit + "bounds check failed"), not access
    # past the fixed array. Uses a VARIABLE index — a constant OOB array index is
    # a Go compile error and would not exercise the runtime check.
    goo_expect_probe(
        name = "array_bounds_probe__arb_oob",
        src = "//tests/probes/fixtures:array-bounds-probe/arb_oob.goo",
        exit_code = 2,
        stderr_contains = "bounds check failed",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "array_bounds_probe__awb_oob",
        src = "//tests/probes/fixtures:array-bounds-probe/awb_oob.goo",
        exit_code = 2,
        stderr_contains = "bounds check failed",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "array_bounds_probe",
        tests = [
            ":array_bounds_probe__arb_oob",
            ":array_bounds_probe__awb_oob",
        ],
    )

    # math/bits Div panics on divide-by-zero (y==0) and overflow (y<=hi). Guards
    # that both taken panics exit 2 (Go-conformant per Task 6; GOO_PANIC_ABORT=1
    # restores the old abort()/134 for debugging) with the runtime-error message
    # (the non-panic paths are in bits_div_probe).
    goo_expect_probe(
        name = "bits_div_abort_probe__div_dz",
        src = "//tests/probes/fixtures:bits-div-abort-probe/div_dz.goo",
        exit_code = 2,
        stderr_contains = "integer divide by zero",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "bits_div_abort_probe__div_of",
        src = "//tests/probes/fixtures:bits-div-abort-probe/div_of.goo",
        exit_code = 2,
        stderr_contains = "integer overflow",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "bits_div_abort_probe",
        tests = [
            ":bits_div_abort_probe__div_dz",
            ":bits_div_abort_probe__div_of",
        ],
    )

    # Task 2 (generic map values): calling a MISSING dispatch-table entry must
    # hit the existing nil-func panic (zero-guard unbox yields the {NULL,NULL}
    # fat pointer), not segfault. Mirrors funcnil-abort-probe's structure — same
    # panic mechanism (call_codegen.c's indirect-call guard), same assertions
    # (exit 2, Go-conformant per Task 6, GOO_PANIC_ABORT=1 restores the old
    # abort()/134 for debugging + "nil function" on stderr) — with the func
    # value read out of a map lookup instead of a bare zero-valued var.
    goo_expect_probe(
        name = "map_nilfunc_abort_probe__map_nilfunc_abort",
        src = "//tests/probes/fixtures:map-nilfunc-abort-probe/map_nilfunc_abort.goo",
        exit_code = 2,
        stderr_contains = "nil function",
    )

    native.test_suite(
        name = "map_nilfunc_abort_probe",
        tests = [
            ":map_nilfunc_abort_probe__map_nilfunc_abort",
        ],
    )

    # panic(v) builtin: a taken panic must exit 2 (Go-conformant per Task 6;
    # GOO_PANIC_ABORT=1 restores the old abort()/134 for debugging) and print
    # "panic: <msg>" to stderr. Guards the runtime behavior that panic_probe
    # (untaken branch) cannot.
    goo_expect_probe(
        name = "panic_abort_probe__panic_abort",
        src = "//tests/probes/fixtures:panic-abort-probe/panic_abort.goo",
        exit_code = 2,
        stderr_contains = "panic: boom",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "panic_abort_probe",
        tests = [
            ":panic_abort_probe__panic_abort",
        ],
    )

    # F5 follow-up: slice/substring EXPRESSIONS `base[low:high]` out of range must
    # abort (non-zero exit + "slice bounds out of range"), not silently alias
    # memory past the backing buffer/capacity. Sibling of bounds-probe (which
    # covers single-element index reads) and slice-write-bounds-probe (single-
    # element writes) — this one covers the two-bound slice-expression form.
    # Covers: high>cap, low>high, negative low, and a string (no cap, so max=len).
    goo_expect_probe(
        name = "slice_expr_bounds_probe__sebp_highcap",
        src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_highcap.goo",
        exit_code = 2,
        stderr_contains = "slice bounds out of range",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "slice_expr_bounds_probe__sebp_lowhigh",
        src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_lowhigh.goo",
        exit_code = 2,
        stderr_contains = "slice bounds out of range",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "slice_expr_bounds_probe__sebp_neg",
        src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_neg.goo",
        exit_code = 2,
        stderr_contains = "slice bounds out of range",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "slice_expr_bounds_probe__sebp_str",
        src = "//tests/probes/fixtures:slice-expr-bounds-probe/sebp_str.goo",
        exit_code = 2,
        stderr_contains = "slice bounds out of range",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "slice_expr_bounds_probe",
        tests = [
            ":slice_expr_bounds_probe__sebp_highcap",
            ":slice_expr_bounds_probe__sebp_lowhigh",
            ":slice_expr_bounds_probe__sebp_neg",
            ":slice_expr_bounds_probe__sebp_str",
        ],
    )

    # Index-bounds-checking Task 1: a slice-index WRITE (s[i]=x) out of range must
    # abort (non-zero exit + "bounds check failed"), not write past the backing
    # buffer. Covers both the too-large index and the negative-index case.
    goo_expect_probe(
        name = "slice_write_bounds_probe__swb_neg",
        src = "//tests/probes/fixtures:slice-write-bounds-probe/swb_neg.goo",
        exit_code = 2,
        stderr_contains = "bounds check failed",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "slice_write_bounds_probe__swb_oob",
        src = "//tests/probes/fixtures:slice-write-bounds-probe/swb_oob.goo",
        exit_code = 2,
        stderr_contains = "bounds check failed",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "slice_write_bounds_probe",
        tests = [
            ":slice_write_bounds_probe__swb_neg",
            ":slice_write_bounds_probe__swb_oob",
        ],
    )

    # arc-17 soundness fix: the TYPE_STRING single-byte-read arm in
    # codegen_generate_index_expr had NO bounds check at all (unlike its
    # TYPE_ARRAY/TYPE_SLICE siblings, both of which called
    # codegen_emit_bounds_check before their GEP) — an out-of-range `s[i]`
    # silently read past the string's backing buffer instead of aborting.
    # Sibling of array-bounds-probe/slice-write-bounds-probe (variable index,
    # printf-generated program, same rc==2 + "bounds check failed" contract).
    goo_expect_probe(
        name = "string_bounds_probe__sbp_oob",
        src = "//tests/probes/fixtures:string-bounds-probe/sbp_oob.goo",
        exit_code = 2,
        stderr_contains = "bounds check failed",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "string_bounds_probe",
        tests = [
            ":string_bounds_probe__sbp_oob",
        ],
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3 (func-values): calling a nil function value must abort cleanly
    # (Go: "invalid memory address or nil pointer dereference"-class panic),
    # not jump to a NULL instruction pointer. `var f func(int) int` zero-values
    # to the fat pointer {NULL, NULL}. Mirrors bits-div-abort-probe/divzero-
    # probe's runtime-abort pattern: compiles cleanly (rc=0), the RUN exits 2
    # (Go-conformant per Task 6; GOO_PANIC_ABORT=1 restores the old abort()/134
    # for debugging), and the panic message is grepped.
    #
    # funcnil-abort-probe: nil func value call must abort with 'nil function' (exit 2)
    goo_fixture(
        name = "funcnil_abort_probe",
        src = "//examples:funcnil_abort.goo",
        exit_code = 2,
        stderr_contains = "nil function",
    )

    # Rationale, moved from the deleted Make recipe:
    # queue #3 (funcval == nil): a function value compares to nil. A zero-valued
    # `var f func(int) int` is the {NULL,NULL} fat pointer, so `f == nil` reads
    # its fn-ptr word and is true; after `f = dbl` it is false and `f != nil` is
    # true, and the assigned value still calls. Exercises the typecheck exception
    # (operator_types.c) and the codegen fn-ptr compare (operator_codegen.c).
    # The probe panics on any wrong answer, so a clean rc=0 is the pass signal.
    #
    # funcval-nilcmp-probe: funcval == nil / != nil must be correct (exit 0)
    goo_fixture(
        name = "funcval_nilcmp_probe",
        src = "//examples:funcval_nilcmp.goo",
        exit_code = 0,
    )

    # Rationale, moved from the deleted Make recipe:
    # Interface-type-descriptor plan, Task 4: a failed `x.(T)` panic must name
    # the DYNAMIC (actually held) type — read from the interface value's vtable
    # slot 0 -> descriptor field 1 at RUNTIME (goo_panic_iface_conversion,
    # runtime.c) — not just the static interface/target names the old message
    # was limited to. examples/iface_assert_dynname_probe.goo holds a bool and
    # asserts to string; mirrors typeassert-abort-probe's compile/run/grep shape.
    # exit 2 is Go-conformant per Task 6 (GOO_PANIC_ABORT=1 restores the old
    # abort()/134 for debugging).
    #
    # iface-assert-dynname-probe: failed x.(T) names the dynamic type (exit 2, 'is bool, not string')
    goo_fixture(
        name = "iface_assert_dynname_probe",
        src = "//examples:iface_assert_dynname_probe.goo",
        exit_code = 2,
        stderr_contains = "is bool, not string",
    )

    # Rationale, moved from the deleted Make recipe:
    # Interface-target RTTI plan, Task 1: a failed single-return `x.(I)` where I
    # is an INTERFACE target (not a concrete type) must panic cleanly, naming the
    # dynamic type via Go's own "is not" wording for this shape
    # (goo_panic_iface_notimpl, runtime.c — distinct from goo_panic_iface_conversion's
    # concrete-target "X is Y, not Z"). examples/iface_target_assert_abort_probe.goo
    # boxes an int (Goo names it "int64") that does not implement Speaker; mirrors
    # typeassert-abort-probe's compile/run/grep shape. exit 2 is Go-conformant
    # per Task 6 (GOO_PANIC_ABORT=1 restores the old abort()/134 for debugging).
    #
    # iface-target-assert-abort-probe: failed x.(I) on an interface target must panic (exit 2, 'is not Speaker')
    goo_fixture(
        name = "iface_target_assert_abort_probe",
        src = "//examples:iface_target_assert_abort_probe.goo",
        exit_code = 2,
        stderr_contains = "is not Speaker",
    )

    # Makefile recipe `const-array-bounds-probe` (Makefile:799 at base 43fd0f8f, now deleted).
    # fix/const-array-length: an array-type length written as a const identifier
    # (`[N]int`) or a const expression (`[N+1]int`) used to silently fall back to
    # a fixed placeholder length of 10, which made bounds checks meaningless. This
    # probe pins the LENGTH resolution: arr[i]=x with i out of range against the
    # real const-resolved length (3, not 10) must abort.
    # cabp_oob: Makefile:799-808. The compile must succeed, the run must exit 2,
    # and stderr must hold "bounds check failed" (grep -qi, case insensitive) AND
    # "length 3" (grep -q, case sensitive). One flag sets the case mode of every
    # stderr_* value, so the first pattern is a regex with a character class for
    # each letter: that is exactly a case-insensitive match, and "length 3" stays
    # case sensitive. cabp_expr was generated from the recipe ("length 5") and
    # moved here with it.
    # Red controls of cabp_oob, each through one assertion only:
    #   tools/teeth/fixture-probe-generated-source/const-array-bounds-probe-cabp_oob.patch
    #     rewords "bounds check failed" (both lines) and keeps exit 2 and "length 3":
    #     the target fails on the regex ("wanted a match of '[Bb][Oo]...'").
    #   tools/teeth/fixture-probe-generated-source/const-array-bounds-probe-cabp_oob-case.patch
    #     prints the phrase in capitals (the regex must accept it) and "LENGTH 3":
    #     the target fails on "length 3", which proves the match is case sensitive.
    # NOT proved by them: that every letter class is spelled right. The capitals
    # alone keep the target green (measured 2026-12-09), which shows that a letter
    # class accepts both cases, but a typo in one class that no program text meets
    # would stay unseen.
    goo_expect_probe(
        name = "const_array_bounds_probe__cabp_oob",
        src = "//tests/probes/fixtures:const-array-bounds-probe/cabp_oob.goo",
        exit_code = 2,
        stderr_regex = "[Bb][Oo][Uu][Nn][Dd][Ss] [Cc][Hh][Ee][Cc][Kk] [Ff][Aa][Ii][Ll][Ee][Dd]",
        stderr_contains = "length 3",
    )

    goo_expect_probe(
        name = "const_array_bounds_probe__cabp_expr",
        src = "//tests/probes/fixtures:const-array-bounds-probe/cabp_expr.goo",
        exit_code = 2,
        stderr_contains = "length 5",
    )

    native.test_suite(
        name = "const_array_bounds_probe",
        tests = [
            ":const_array_bounds_probe__cabp_expr",
            ":const_array_bounds_probe__cabp_oob",
        ],
    )

    # Makefile recipe `iface-map-key-uncomparable-probe` (Makefile:2068 at base 43fd0f8f, now deleted).
    # Interface-typed map keys (Task 3, uncomparable dynamic key): the map's static
    # key type (`any`) is always comparable, so `map[any]int{}` and `m[k] = v` must
    # COMPILE even when k's dynamic value is a slice. The first `m[k] = 1` inserts,
    # and the second `m[k] = 2` must panic at run time while it probes for an
    # existing entry (goo_iface_equal in runtime.c), as Go does.
    # An uncomparable dynamic key must compile and then panic at run time. The
    # recipe asserts a run exit that is not 0 (any code) and the message
    # "comparing uncomparable" (grep -qi). exit_nonzero also refuses 124 and 128 or
    # more (a hang or a signal), which is stricter than the recipe.
    goo_expect_probe(
        name = "iface_map_key_uncomparable_probe__imk_unc",
        src = "//tests/probes/fixtures:iface-map-key-uncomparable-probe/imk_unc.goo",
        exit_nonzero = True,
        stderr_contains = "comparing uncomparable",
        stderr_ignorecase = True,
    )

    # `==` on two interface values uses the same comparison, and the panic names the type.
    # The type is a field of a struct here, so the compiler cannot refuse the program.
    goo_expect_probe(
        name = "iface_map_key_uncomparable_probe__eq",
        src = "//tests/probes/fixtures:iface-map-key-uncomparable-probe/eq.goo",
        exit_nonzero = True,
        stderr_contains = "runtime error: comparing uncomparable type map[string]",
    )

    native.test_suite(
        name = "iface_map_key_uncomparable_probe",
        tests = [
            ":iface_map_key_uncomparable_probe__imk_unc",
            ":iface_map_key_uncomparable_probe__eq",
        ],
    )

    # Receiver-kind soundness, RTTI sweep (arc 18): iface-recv-kind-probe (Bazel)
    # covers the checker-level gate (type_interface_satisfied) at a direct
    # variable declaration — a statically-known concrete type boxed into a
    # statically-known interface. It does NOT reach the closed-world RTTI path
    # (codegen_interface_target_match, interface_codegen.c) that backs `x.(I)` /
    # `case I:` when the OPERAND's static type is a wider interface
    # (`interface{}`) and the target `I` is itself an interface — that path
    # enumerates known implementers at compile time and matches by runtime
    # descriptor identity, entirely independent of type_interface_satisfied's
    # direct-assignment gate. Before this fixture existed, that RTTI path built
    # a value-form vtable for T unconditionally whenever *T (the superset)
    # satisfied I, so a value-boxed `T{...}` wrongly matched `x.(I)` even when
    # I's method has a pointer receiver — this probe pins the single-result
    # panic; examples/iface_target_recvkind_probe.goo (test-golden) pins the
    # comma-ok and type-switch shapes plus the pointer-boxed over-reject guard.
    goo_expect_probe(
        name = "iface_recv_kind_rtti_probe__recvkind_rtti_abort",
        src = "//tests/probes/fixtures:iface-recv-kind-rtti-probe/recvkind_rtti_abort.goo",
        exit_code = 2,
        stderr_contains = "is not Counter",
    )

    native.test_suite(
        name = "iface_recv_kind_rtti_probe",
        tests = [
            ":iface_recv_kind_rtti_probe__recvkind_rtti_abort",
        ],
    )

    # RTTI concrete-type-switch plan, Task 1: a failed `x.(T)` assert on the
    # empty interface (no comma-ok to absorb the miss) must still panic cleanly
    # now that the empty-interface guard is lifted — mirrors typeassert-abort-probe
    # but with an `interface{}` operand instead of a method-bearing interface.
    # exit 2 is Go-conformant per Task 6 (GOO_PANIC_ABORT=1 restores the old
    # abort()/134 for debugging).
    goo_expect_probe(
        name = "rtti_assert_panic_probe__rtti_panic",
        src = "//tests/probes/fixtures:rtti-assert-panic-probe/rtti_panic.goo",
        exit_code = 2,
    )

    native.test_suite(
        name = "rtti_assert_panic_probe",
        tests = [
            ":rtti_assert_panic_probe__rtti_panic",
        ],
    )
