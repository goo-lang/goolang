"""The gates of methods, interfaces, embedding and generics."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_reject_probe")

def method_checks_gates():
    """Declares the targets of this subject."""
    # Embedding: duplicate member names (Base twice, or Base + field Base) reject.
    goo_reject_probe(
        name = "embed_dup_reject_probe__embed_dup_reject",
        src = "//tests/probes/fixtures:embed-dup-reject-probe/embed_dup_reject.goo",
        stderr_contains = "duplicate field name 'Base'",
    )

    native.test_suite(
        name = "embed_dup_reject_probe",
        tests = [
            ":embed_dup_reject_probe__embed_dup_reject",
        ],
    )

    # Embedding: enum variant bodies share struct_field_list; embedding there is out of scope.
    goo_reject_probe(
        name = "embed_enum_reject_probe__embed_enum_reject",
        src = "//tests/probes/fixtures:embed-enum-reject-probe/embed_enum_reject.goo",
        stderr_contains = "embedded fields are not supported in enum variants",
    )

    native.test_suite(
        name = "embed_enum_reject_probe",
        tests = [
            ":embed_enum_reject_probe__embed_enum_reject",
        ],
    )

    # Receiver-kind soundness (Go method-set rule): a pointer-receiver method is in
    # the method set of *T only, not value T. So a VALUE concrete must NOT satisfy an
    # interface whose method has a pointer receiver — reject it here (not an
    # LLVM-verifier crash). Embedding composes: a value outer embedding a VALUE field
    # whose method has a pointer receiver is likewise rejected (the promoted method
    # needs an addressable owner). Over-rejection guards: a POINTER concrete, and a
    # value outer embedding a value field with a VALUE-receiver method, must compile.
    goo_reject_probe(
        name = "iface_recv_kind_probe__recvkind_direct",
        src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_direct.goo",
        stderr_contains = "does not implement",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "iface_recv_kind_probe__recvkind_embed",
        src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_embed.goo",
        stderr_contains = "does not implement",
        stderr_ignorecase = True,
    )

    goo_fixture(
        name = "iface_recv_kind_probe__recvkind_ptr_ok",
        src = "//tests/probes/fixtures:iface-recv-kind-probe/recvkind_ptr_ok.goo",
        accept = True,
    )

    native.test_suite(
        name = "iface_recv_kind_probe",
        tests = [
            ":iface_recv_kind_probe__recvkind_direct",
            ":iface_recv_kind_probe__recvkind_embed",
            ":iface_recv_kind_probe__recvkind_ptr_ok",
        ],
    )

    # P2-3 (follow-up): a pointer-receiver method called on a NON-addressable
    # value (e.g. a composite literal `Counter{...}.inc()`) has no storage to take
    # the address of. The method-dispatch auto-address-of branch must reject this
    # cleanly in codegen — a source-located diagnostic, non-zero exit — and must
    # NOT degrade to a struct-value-into-pointer-param LLVM verifier crash.
    #
    # This is the negative counterpart to the ptr_recv_probe golden (which gates
    # the four *valid* receiver/value dispatch branches). Together they regression-
    # gate the whole method-dispatch path added in method_call_codegen.c.
    goo_reject_probe(
        name = "ptr_recv_nonaddr_probe__ptr_recv_nonaddr",
        src = "//tests/probes/fixtures:ptr-recv-nonaddr-probe/ptr_recv_nonaddr.goo",
        stderr_contains = "non-addressable",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "ptr_recv_nonaddr_probe",
        tests = [
            ":ptr_recv_nonaddr_probe__ptr_recv_nonaddr",
        ],
    )

    # Task 4 (type assertions/switches — reject-probe sweep): two static
    # `x.(T)` rejections bundled into one probe (mirrors floatint-reject-probe's
    # multi-sub-check-per-target shape): (a) operand isn't an interface at all;
    # (b) target concrete type doesn't implement the operand's interface
    # (type_interface_satisfied miss). Both diagnostics live in
    # expression_checker.c / type_checker.c.
    #
    # A third sub-check used to live here: COMMA-OK assert-to-an-interface-
    # target, narrowed by the interface-target RTTI plan's Task 1 (which lifted
    # the rejection for the SINGLE-return form only — `_ = a.(Named)`, see
    # examples/iface_target_assert.goo). Task 2 wired the comma-ok codegen
    # primitive too (`n, ok := a.(Named)` now compiles and runs — see
    # examples/iface_target_commaok.goo), so that sub-check no longer describes
    # a rejection and was removed; the positive case is covered by the golden
    # above instead.
    goo_reject_probe(
        name = "typeassert_reject_probe__ta_impossible",
        src = "//tests/probes/fixtures:typeassert-reject-probe/ta_impossible.goo",
        stderr_contains = "impossible type assertion",
    )

    goo_reject_probe(
        name = "typeassert_reject_probe__ta_noniface",
        src = "//tests/probes/fixtures:typeassert-reject-probe/ta_noniface.goo",
        stderr_contains = "not an interface type",
    )

    native.test_suite(
        name = "typeassert_reject_probe",
        tests = [
            ":typeassert_reject_probe__ta_impossible",
            ":typeassert_reject_probe__ta_noniface",
        ],
    )

    # Task 4 (type assertions/switches — reject-probe sweep): two static
    # `switch x.(type)` rejections bundled into one probe: (a) the same case
    # type appearing twice across the whole switch (not just one clause); (b)
    # more than one `default` clause. Both diagnostics live in
    # type_check_type_switch_stmt (type_checker.c).
    goo_reject_probe(
        name = "typeswitch_reject_probe__ts_dupcase",
        src = "//tests/probes/fixtures:typeswitch-reject-probe/ts_dupcase.goo",
        stderr_contains = "duplicate case type",
    )

    goo_reject_probe(
        name = "typeswitch_reject_probe__ts_multidefault",
        src = "//tests/probes/fixtures:typeswitch-reject-probe/ts_multidefault.goo",
        stderr_contains = "multiple defaults",
    )

    native.test_suite(
        name = "typeswitch_reject_probe",
        tests = [
            ":typeswitch_reject_probe__ts_dupcase",
            ":typeswitch_reject_probe__ts_multidefault",
        ],
    )

    # P4-3/P4-4: interface satisfaction + method-call type checking. A non-implementer
    # assigned to an interface is rejected ("does not implement"); a signature
    # mismatch is rejected; an unknown interface method and a wrong-arity call are
    # rejected. A genuine implementer passes the type checker and reaches the clean
    # P4-5 "not yet implemented" codegen boundary (NOT a verifier crash). No invalid
    # IR may escape in any case.
    goo_reject_probe(
        name = "iface_satisfaction_probe__iface_missing",
        src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_missing.goo",
        stderr_contains = "does not implement",
        stderr_ignorecase = True,
    )

    goo_fixture(
        name = "iface_satisfaction_probe__iface_ok",
        src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_ok.goo",
        accept = True,
    )

    goo_reject_probe(
        name = "iface_satisfaction_probe__iface_unknownm",
        src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_unknownm.goo",
        stderr_contains = "has no method",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "iface_satisfaction_probe__iface_wrongargs",
        src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_wrongargs.goo",
        stderr_contains = "wrong number of arguments",
        stderr_ignorecase = True,
    )

    # iface-satisfaction-probe, source iface_mm: the recipe greps -qiE "does not implement|signature mismatch".
    goo_reject_probe(
        name = "iface_satisfaction_probe__iface_mm",
        src = "//tests/probes/fixtures:iface-satisfaction-probe/iface_mm.goo",
        stderr_contains = "does not implement Shape (signature mismatch",
    )

    native.test_suite(
        name = "iface_satisfaction_probe",
        tests = [
            ":iface_satisfaction_probe__iface_missing",
            ":iface_satisfaction_probe__iface_mm",
            ":iface_satisfaction_probe__iface_ok",
            ":iface_satisfaction_probe__iface_unknownm",
            ":iface_satisfaction_probe__iface_wrongargs",
        ],
    )

    # Makefile recipe `embed-badtype-reject-probe` (Makefile:2094 at base c1f580e5, now deleted).
    # Embedding: two structs that hold each other by value have no size. The recipe
    # accepted ANY refusal, so the gate was green because of a defect: the compiler
    # refused to embed a struct that is declared after its use. The gate names the
    # diagnostic now, and it refuses the message of that defect. The rule for a type that
    # is not a named type has its own fixture, tests/golden/reject/embed_enum_type_reject.goo.
    goo_reject_probe(
        name = "embed_badtype_reject_probe__embed_badtype_reject",
        src = "//tests/probes/fixtures:embed-badtype-reject-probe/embed_badtype_reject.goo",
        stderr_contains = "invalid recursive type 'B'",
        stderr_excludes = "must be a named type",
    )

    native.test_suite(
        name = "embed_badtype_reject_probe",
        tests = [
            ":embed_badtype_reject_probe__embed_badtype_reject",
        ],
    )

    # Makefile recipe `generics-bound-reject-probe` (Makefile:1963 at base c1f580e5, now deleted).
    # Function generics Tier B Task 1: a type constraint must be an interface
    # (named interface, or `any` the 0-method interface). A non-interface bound
    # (e.g. `[T int]`) is rejected here with a dedicated diagnostic.
    # genb_nomethod, genb_noniface, genb_notsat and genb_sigmismatch were generated
    # from the recipe, and moved here with it (their diagnostics are the recipe's,
    # matched case-insensitively as `grep -qi`). genb_op is the fifth: its recipe
    # block asserts a non-zero exit and no verifier noise (Makefile:1979-1982) and
    # names no diagnostic.
    goo_reject_probe(
        name = "generics_bound_reject_probe__genb_nomethod",
        src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_nomethod.goo",
        stderr_contains = "has no method",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "generics_bound_reject_probe__genb_noniface",
        src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_noniface.goo",
        stderr_contains = "constraint must be an interface",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "generics_bound_reject_probe__genb_notsat",
        src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_notsat.goo",
        stderr_contains = "does not implement",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "generics_bound_reject_probe__genb_sigmismatch",
        src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_sigmismatch.goo",
        stderr_contains = "does not satisfy",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "generics_bound_reject_probe__genb_op",
        src = "//tests/probes/fixtures:generics-bound-reject-probe/genb_op.goo",
        reject_only = True,
        reason = "Makefile:1979 asserts a non-zero exit and no verifier noise, and names no diagnostic",
    )

    native.test_suite(
        name = "generics_bound_reject_probe",
        tests = [
            ":generics_bound_reject_probe__genb_nomethod",
            ":generics_bound_reject_probe__genb_noniface",
            ":generics_bound_reject_probe__genb_notsat",
            ":generics_bound_reject_probe__genb_op",
            ":generics_bound_reject_probe__genb_sigmismatch",
        ],
    )

    # Makefile recipe `embed-literal-reject-probe` (Makefile:2122 at base c1f580e5, now deleted).
    # Embedding: promoted names are NOT valid composite-literal keys (Go rule) —
    # only the embedded type's own name is. Pins the literal checker's flat scan.
    # embed_lit_reject: Makefile:2125-2129, a non-zero exit and no diagnostic.
    # embed_lit_ok: Makefile:2130-2134, the keyed embedded-type name stays LEGAL
    # and prints 7.
    goo_reject_probe(
        name = "embed_literal_reject_probe__embed_lit_reject",
        src = "//tests/probes/fixtures:embed-literal-reject-probe/embed_lit_reject.goo",
        reject_only = True,
        reason = "Makefile:2125 asserts only that the compile fails, and names no diagnostic",
    )

    goo_expect_probe(
        name = "embed_literal_reject_probe__embed_lit_ok",
        src = "//tests/probes/fixtures:embed-literal-reject-probe/embed_lit_ok.goo",
        stdout_equals = "7",
    )

    native.test_suite(
        name = "embed_literal_reject_probe",
        tests = [
            ":embed_literal_reject_probe__embed_lit_ok",
            ":embed_literal_reject_probe__embed_lit_reject",
        ],
    )

    # Makefile recipe `embed-ambiguous-reject-probe` (Makefile:2105 at base c1f580e5, now deleted).
    # Embedding: same-depth collision is an error only when the BARE name is used.
    # embed_ambig_reject was generated from the recipe (it names "ambiguous
    # selector 'X'") and moved here with it.
    # embed_ambig_ok: Makefile:2114-2118, declaring the ambiguous struct stays
    # LEGAL, and the explicit path s.A.X prints 4.
    goo_reject_probe(
        name = "embed_ambiguous_reject_probe__embed_ambig_reject",
        src = "//tests/probes/fixtures:embed-ambiguous-reject-probe/embed_ambig_reject.goo",
        stderr_contains = "ambiguous selector 'X'",
    )

    goo_expect_probe(
        name = "embed_ambiguous_reject_probe__embed_ambig_ok",
        src = "//tests/probes/fixtures:embed-ambiguous-reject-probe/embed_ambig_ok.goo",
        stdout_equals = "4",
    )

    native.test_suite(
        name = "embed_ambiguous_reject_probe",
        tests = [
            ":embed_ambiguous_reject_probe__embed_ambig_ok",
            ":embed_ambiguous_reject_probe__embed_ambig_reject",
        ],
    )

    # Makefile recipe `generics-reject-probe` (Makefile:1908 at base 43fd0f8f, now deleted).
    # Function generics Task 4: generic-declaration invariants. An un-inferable
    # type param (never appears in a parameter type) is rejected; a non-interface
    # type constraint is rejected (Tier B: interface bounds incl. named
    # interfaces are legal, see :generics_bound_reject_probe for the
    # interface-vs-non-interface boundary); arithmetic on an opaque type param is
    # rejected. No invalid IR may escape in any case.
    # gen_conflict was generated from the recipe ("conflicting types", grep -qi)
    # and moved here with it. The other three are hand targets:
    # gen_uninferable: Makefile:1915-1918, regex (grep -qiE).
    # gen_badconstraint: Makefile:1919-1921, regex (grep -qiE)
    # `constraint must be an interface|constraint`. That check could not fail: the
    # second alternative also matches the fixture PATH, which holds
    # "badconstraint", so the compile line of ANY error in this file satisfied it,
    # and a reworded diagnostic left it green (measured 2026-12-09). Tightened
    # (R141, and the owner's println-badtype ruling of 2026-12-09) to the first
    # alternative, case-insensitive as the recipe had it. Red control:
    # tools/teeth/fixture-probe-generated-source/generics-reject-probe-gen_badconstraint.patch,
    # which rewords the diagnostic and keeps its position.
    # gen_opaque_op: Makefile:1922-1924, a non-zero exit and no verifier noise, and
    # no diagnostic.
    goo_reject_probe(
        name = "generics_reject_probe__gen_uninferable",
        src = "//tests/probes/fixtures:generics-reject-probe/gen_uninferable.goo",
        stderr_regex = "never used in a parameter|cannot be inferred",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "generics_reject_probe__gen_badconstraint",
        src = "//tests/probes/fixtures:generics-reject-probe/gen_badconstraint.goo",
        stderr_contains = "constraint must be an interface",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "generics_reject_probe__gen_opaque_op",
        src = "//tests/probes/fixtures:generics-reject-probe/gen_opaque_op.goo",
        reject_only = True,
        reason = "Makefile:1922 asserts a non-zero exit and no verifier noise, and names no diagnostic",
    )

    goo_reject_probe(
        name = "generics_reject_probe__gen_conflict",
        src = "//tests/probes/fixtures:generics-reject-probe/gen_conflict.goo",
        stderr_contains = "conflicting types",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "generics_reject_probe",
        tests = [
            ":generics_reject_probe__gen_badconstraint",
            ":generics_reject_probe__gen_conflict",
            ":generics_reject_probe__gen_opaque_op",
            ":generics_reject_probe__gen_uninferable",
        ],
    )

    # Makefile recipe `embed-iface-probe` (Makefile:1828 at base 445f45eb, now deleted).
    # Embedding: an interface embedded in a struct promotes its method set.
    #
    # POLARITY FLIPPED. This target used to assert the REJECTION ("embedded
    # interface types are not yet supported"), because the feature was deferred.
    # It now asserts the feature works. The slot is kept rather than deleted so
    # the gate count does not silently shrink, and so the flip is visible in the
    # diff instead of looking like a removed test.
    #
    # Deliberately minimal: promotion through the embedded interface, dispatched
    # to the concrete stored in the field. The thorough shapes (shadowing by an
    # outer method, two-hop promotion, value vs pointer outer, satisfaction of
    # the interface by the outer VALUE) live in the golden fixture
    # examples/iface_embed_probe.goo, whose expected output came from go run.
    # The recipe checks: compile exit 0, then `./embed_iface | tr '\n' ' '` ==
    # "7 7 " (the promoted call s.M() prints 7, and the boxed call i.M() prints 7).
    # The target compares stdout exactly ("7\n7" plus one newline) and also needs
    # program exit 0. Both are stricter (the pipe hid the program exit, and the tr
    # made newline and space the same).
    goo_expect_probe(
        name = "embed_iface_probe",
        src = "//tests/probes/fixtures:embed-iface-probe/embed_iface.goo",
        exit_code = 0,
        stdout_equals = "7\n7",
    )

    # Makefile recipe `globalcall-init-probe` (Makefile:579 at base 445f45eb, now deleted).
    # A call (including a builtin like append) in a package-level var initializer
    # used to SIGSEGV: codegen_generate_var_decl's global path had no positioned
    # LLVM builder (codegen->current_function is NULL), but builtin codegen
    # issues LLVMBuildXxx calls unconditionally, dereferencing a null insert
    # block before the "requires constant initializer" backstop was ever reached.
    # An early AST_CALL_EXPR check used to reject this cleanly instead of
    # crashing. Task 2 (var-init cluster) replaced that guard: a call — including
    # a builtin — in a global initializer is now DEFERRED to a synthesized
    # goo.start(), evaluated (with a real positioned builder) before user
    # main, so it compiles AND runs correctly instead of being rejected. This
    # probe now asserts the new behavior; the rc!=139 assertion stays as the
    # regression guard for the original crash.
    # The recipe checks: compile exit is not 139 and is 0; a binary exists; output ==
    # "2\n1\n2" ($(...) drops the final newline). The runner fails any non-zero
    # compile exit (139 included) and runs the binary, so a missing binary fails.
    # The target compares stdout exactly ("2\n1\n2" plus one newline, stricter) and
    # needs program exit 0 (stricter).
    goo_expect_probe(
        name = "globalcall_init_probe",
        src = "//tests/probes/fixtures:globalcall-init-probe/globalcall_init.goo",
        exit_code = 0,
        stdout_equals = "2\n1\n2",
    )
