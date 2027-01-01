"""The gates of the checks on expressions and statements."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_reject_probe")

def type_checks_gates():
    """Declares the targets of this subject."""
    # Generic map values: Go's map values are NOT addressable. &m[k] and partial
    # writes through a STRUCT or ARRAY map value (m[k].F = v, m[k][i] = v) must
    # reject at compile time — without the guard the lvalue path would silently
    # mutate a private box nobody reads back. Sibling of map_value_write_probe
    # (examples/), which pins the two partial-write forms that ARE legal Go and
    # must NOT reject: m[k][i] = v on a SLICE-valued map (the slice header aliases
    # its backing array) and m[k].F = v on a POINTER-valued map (auto-deref).
    goo_reject_probe(
        name = "map_addr_reject_probe__map_addr_reject",
        src = "//tests/probes/fixtures:map-addr-reject-probe/map_addr_reject.goo",
        stderr_contains = "cannot take the address of a map value",
    )

    goo_reject_probe(
        name = "map_addr_reject_probe__map_array_reject",
        src = "//tests/probes/fixtures:map-addr-reject-probe/map_array_reject.goo",
        stderr_contains = "cannot assign through a map value",
    )

    goo_reject_probe(
        name = "map_addr_reject_probe__map_field_reject",
        src = "//tests/probes/fixtures:map-addr-reject-probe/map_field_reject.goo",
        stderr_contains = "cannot assign through a map value",
    )

    native.test_suite(
        name = "map_addr_reject_probe",
        tests = [
            ":map_addr_reject_probe__map_addr_reject",
            ":map_addr_reject_probe__map_array_reject",
            ":map_addr_reject_probe__map_field_reject",
        ],
    )

    # Non-string map keys (Task 3, AST_MAP_TYPE comparability gate in
    # type_checker.c): a key type is admitted if it's string, an integer/uint
    # width, bool, rune/byte (both integer kinds), or a pointer — anything else
    # rejects with one of two distinct messages. (a) a key type that's
    # comparable in Go but not yet wired into the v1 slot runtime (float, struct,
    # interface, array) gets the "not yet supported in v1" deferred message.
    # (b) a key type that's never comparable in Go (slice, map, func) gets the
    # "not comparable" message. (c) once a map's key type is fixed, indexing it
    # with a mismatched key type (a string literal against map[int]int) must
    # still reject — the type_check_index_expr TYPE_MAP case, exercised
    # separately from the type-declaration gate above.
    goo_reject_probe(
        name = "mapkey_reject_probe__mapkey_float",
        src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_float.goo",
        stderr_contains = "not yet supported in v1",
    )

    goo_reject_probe(
        name = "mapkey_reject_probe__mapkey_slice",
        src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_slice.goo",
        stderr_contains = "not comparable",
    )

    goo_reject_probe(
        name = "mapkey_reject_probe__mapkey_wrongindex",
        src = "//tests/probes/fixtures:mapkey-reject-probe/mapkey_wrongindex.goo",
        stderr_contains = "Map key type mismatch",
    )

    native.test_suite(
        name = "mapkey_reject_probe",
        tests = [
            ":mapkey_reject_probe__mapkey_float",
            ":mapkey_reject_probe__mapkey_slice",
            ":mapkey_reject_probe__mapkey_wrongindex",
        ],
    )

    # P2-4: printing an AGGREGATE nullable (?T) or error-union (!T) value must be a
    # clean, source-located compile error, NOT invalid IR that crashes the LLVM
    # verifier. P0-3 already rejects these at the fmt.Println unsupported-argument
    # check (only string/integer/bool/float print in v1); this probe is a permanent
    # regression gate so a future change can't silently start lowering an aggregate
    # ?T/!T into a print and emit invalid IR. Covers both kinds; asserts non-zero
    # exit, the clean diagnostic, and the ABSENCE of "Module verification failed".
    #
    # P2.8 T4.3: the !int case used to go through an intermediate `x := f()`
    # binding, which this task now rejects EARLIER, at the binding itself
    # ("error union must be handled: use try, catch, or v, err := destructuring")
    # — a strictly better diagnostic (source of the mistake, not just its first
    # symptom), but no longer this probe's target print-time message. Call
    # fmt.Println(f()) directly (no intermediate binding) so this probe keeps
    # exercising the print-time "unsupported argument type" path it was written
    # for; the var-decl path has its own dedicated golden
    # (erru_unhandled_bind_reject).
    goo_reject_probe(
        name = "print_aggregate_probe__print_agg_erru",
        src = "//tests/probes/fixtures:print-aggregate-probe/print_agg_erru.goo",
        stderr_contains = "unsupported argument type",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "print_aggregate_probe__print_agg_null",
        src = "//tests/probes/fixtures:print-aggregate-probe/print_agg_null.goo",
        stderr_contains = "unsupported argument type",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "print_aggregate_probe",
        tests = [
            ":print_aggregate_probe__print_agg_erru",
            ":print_aggregate_probe__print_agg_null",
        ],
    )

    # Select comms are now type-checked — sending the wrong element type must be
    # a clean compile error, not silent slot-machinery corruption at runtime.
    goo_reject_probe(
        name = "selectsend_reject_probe__selectsend_reject",
        src = "//tests/probes/fixtures:selectsend-reject-probe/selectsend_reject.goo",
        stderr_contains = "select send",
    )

    native.test_suite(
        name = "selectsend_reject_probe",
        tests = [
            ":selectsend_reject_probe__selectsend_reject",
        ],
    )

    # Stdlib table enabler A, negative gate: strings are immutable, so `s[i] = x`
    # must be REJECTED (rc != 0, no binary), not silently write into the string's
    # backing bytes. Guards that adding the read-side TYPE_STRING index case did
    # not open a write hole (codegen_emit_lvalue_address has no string case).
    goo_reject_probe(
        name = "strindex_reject_probe__strindex_reject",
        src = "//tests/probes/fixtures:strindex-reject-probe/strindex_reject.goo",
        stderr_contains = "error",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "strindex_reject_probe",
        tests = [
            ":strindex_reject_probe__strindex_reject",
        ],
    )

    # Rationale, moved from the deleted Make recipe:
    # Closures Task 2 fix: capturing a LOOP VARIABLE in a closure must be a clean
    # checker error. Modern Go (1.22+) ACCEPTS examples/loopcapture_reject.goo and
    # prints 3 (per-iteration loopvar semantics); Goo's one-slot-per-declaration
    # promotion model would silently compute the pre-1.22 shared-slot answer (9),
    # so it rejects instead (the #101 reject-rather-than-silently-deviate
    # precedent; per-iteration slots are the recorded follow-up). The `i := i`
    # body-local-copy workaround is the positive control in closure_probe.goo
    # (golden suite), expected 3.
    #
    # loopcapture-reject-probe: closure capturing a loop variable must reject
    goo_fixture(
        name = "loopcapture_reject_probe",
        src = "//examples:loopcapture_reject.goo",
        reject = True,
        stderr_contains = "cannot capture loop variable",
    )

    # Rationale, moved from the deleted Make recipe:
    # P2.8 T4.2: the `:=`-chain residual cascade-reject-probe's own comment
    # flagged as uncovered ("a failed `:=` RHS has no type to fall back on, so
    # `c := <bad-rhs>` still cascades"). `x := undefinedFn(); y := x + 1;
    # println(y)` produced FIVE errors before this fix (the real undefined-
    # function error, plus "Undefined variable 'x'", "Invalid initializer
    # expression" x2, and "Undefined variable 'y'") — see
    # examples/cascade_binop_reject.goo for the full before/after account. Fix:
    # register a TYPE_POISON marker in scope instead of nothing on a `:=`
    # initializer failure, propagate it silently through
    # type_check_binary_expr, and skip the generic wrapper diagnostic once the
    # specific cause already reported. Unlike cascade-reject-probe's <=2
    # headroom, this asserts the count EXACTLY — the recon's acceptance bar for
    # this probe shape is precisely one diagnostic, not "fewer than before".
    #
    # cascade-binop-reject-probe: a failed := decl must not cascade through later uses.
    # The recipe wanted exactly 1 line with "error". The compile stderr of this
    # source has one such line, and it holds the diagnostic (measured, R62), so
    # max_error_lines = 1 plus the diagnostic is the same check.
    goo_fixture(
        name = "cascade_binop_reject_probe",
        src = "//examples:cascade_binop_reject.goo",
        max_error_lines = 1,
        reject = True,
        stderr_contains = "Undefined variable 'undefinedFn'",
    )

    # Rationale, moved from the deleted Make recipe:
    # Task 3 (checker hygiene): a rejected declaration must not cascade into a
    # pile of spurious "Undefined variable" errors for every later use of the
    # name. Before this fix, `var b int8 = 300; fmt.Println(int(b)); c := b;
    # fmt.Println(int(c))` produced FIVE errors (the real overflow, plus
    # "Undefined variable 'b'" x2, "Invalid initializer expression", and
    # "Undefined variable 'c'") — go run reports exactly ONE. Root cause:
    # type_check_var_decl skipped scope registration on every initializer-
    # failure path, so `b` was never bound and every downstream reference
    # looked undefined. Fix: on a failed initializer where the declaration
    # carries an EXPLICIT type, register the name(s) with that declared type
    # before returning failure (see register_declared_names_after_failure in
    # type_checker.c) — compilation still fails, only the checker's scope
    # state recovers so it stops manufacturing new errors. Today's count with
    # the fix applied is 1 (down from 5); the assertion below allows up to 2
    # to leave headroom without re-tightening the probe. See
    # examples/cascade_reject.goo and the task-3 report for the `:=`-chain
    # residual this fix does NOT cover (a failed `:=` RHS has no type to fall
    # back on, so `c := <bad-rhs>` still cascades).
    #
    # cascade-reject-probe: one rejected decl must not cascade into spurious errors (at most 2 error lines)
    goo_fixture(
        name = "cascade_reject_probe",
        src = "//examples:cascade_reject.goo",
        max_error_lines = 2,
        reject = True,
        stderr_contains = "overflows int8",
    )

    # Rationale, moved from the deleted Make recipe:
    # decl-surface breadth task 1: `var a, b int = 1` — an arity-mismatched
    # initializer (2 names, 1 value) on the multi-name var-decl form. The
    # no-initializer form (`var a, b int`) shipped this task; the initializer
    # form (`var a, b int = 1, 2`) did not (needs codegen changes to walk a
    # values chain in lockstep with names — out of this task's file set, see
    # the task-1 report). Consequently this shape is GRAMMAR-rejected (a parse
    # error, mirroring the parser.y explicit-production arity: the 2-name
    # production has no `= expr` continuation at all), not checker-rejected —
    # unlike cascade-reject-probe above, which asserts a checker diagnostic.
    # Go itself rejects this with "assignment mismatch: 2 variables but 1
    # value" (see the task-1 report's go build comparison); either rejection
    # reason satisfies the must-not-compile bar the brief sets.
    #
    # multivar-reject-probe: var a, b int = 1 (arity mismatch) must reject.
    # The recipe used grep -qi, so the match ignores case (R64).
    goo_fixture(
        name = "multivar_reject_probe",
        src = "//examples:multivar_reject.goo",
        reject = True,
        stderr_contains = "syntax error",
        stderr_ignorecase = True,
    )

    # Task 4 (copy builtin): two distinct reject shapes, each with its own
    # diagnostic (expression_checker.c's copy() arm) — an element-type mismatch
    # ([]string source into a []int destination, neither identical-elem nor the
    # byte/string special case) and a non-slice destination (a string passed as
    # dst, which Go also rejects: only src may be a string).
    goo_reject_probe(
        name = "copy_reject_probe__copy_elemmismatch",
        src = "//tests/probes/fixtures:copy-reject-probe/copy_elemmismatch.goo",
        stderr_contains = "copy: cannot copy []string into []int64",
    )

    goo_reject_probe(
        name = "copy_reject_probe__copy_stringdst",
        src = "//tests/probes/fixtures:copy-reject-probe/copy_stringdst.goo",
        stderr_contains = "copy: destination must be a slice",
    )

    native.test_suite(
        name = "copy_reject_probe",
        tests = [
            ":copy_reject_probe__copy_elemmismatch",
            ":copy_reject_probe__copy_stringdst",
        ],
    )

    # Task 8 batch 3: six printf gates with a source that no generator rule reads.
    # Four recipes name no diagnostic (they assert a non-zero exit, and the
    # genb_op recipe also asserts no verifier noise), so those sources use
    # reject_only with a reason (ruling R142: a signal exit also fails, which is
    # stricter than the recipe). Two recipes compile a source that must stay legal
    # and compare the output with a literal: the target also checks exit 0 (D3).
    # Each comment below names the Makefile recipe that the target came from.

    # Makefile recipe `blank-read-reject-probe` (Makefile:791 at base c1f580e5, now deleted).
    # Blank identifier `_` is a discard, never a binding: it may repeat across `:=`
    # in one scope, but it can NEVER be read back as a value (Go: "cannot use _ as
    # value"). This probe pins the reject side — reading `_` must be a compile error.
    goo_reject_probe(
        name = "blank_read_reject_probe__blank_read",
        src = "//tests/probes/fixtures:blank-read-reject-probe/blank_read.goo",
        reject_only = True,
        reason = "Makefile:791 asserts only that the compile fails, and names no diagnostic",
    )

    native.test_suite(
        name = "blank_read_reject_probe",
        tests = [
            ":blank_read_reject_probe__blank_read",
        ],
    )

    # Makefile recipe `if-init-scope-reject-probe` (Makefile:1682 at base c1f580e5, now deleted).
    # Papercut batch Task 3 (if-init guard): `if init; cond { }` desugars to a
    # wrapping block `{ init; if cond {...} }` (parser.y if_stmt) so the init
    # var's scope is naturally bounded to that wrapper — it must NOT be visible
    # after the if, matching Go's scoping rule. Compile-must-fail.
    goo_reject_probe(
        name = "if_init_scope_reject_probe__ifscope",
        src = "//tests/probes/fixtures:if-init-scope-reject-probe/ifscope.goo",
        reject_only = True,
        reason = "Makefile:1682 asserts only that the compile fails, and names no diagnostic",
    )

    native.test_suite(
        name = "if_init_scope_reject_probe",
        tests = [
            ":if_init_scope_reject_probe__ifscope",
        ],
    )

    # Makefile recipe `println-badtype-probe` (Makefile:1879 at base 43fd0f8f, now deleted).
    # P0-3: printing an unsupported type must be a clean compile error, not invalid IR.
    # Was []int (slice) until P3.8 (2026-07-10) added TYPE_SLICE/TYPE_ARRAY arms
    # to codegen_emit_fmt_value, making that a green compile: map stays
    # genuinely unsupported (no TYPE_MAP arm), so it keeps this probe honest.
    # Recipe pattern (grep -qiE): "unsupported|cannot print|Println". STRICTER here,
    # by owner ruling (2026-12-09): the diagnostic begins "fmt.Println: ..." and the
    # snippet prints the source line, so the alternative "Println" matched any error
    # and the recipe never checked the text. The target pins the phrase of the real
    # diagnostic (print_codegen.c), which the source line does not hold. A control
    # that rewords it (println-badtype-probe-text.patch) turns the target red; the
    # recipe regex stayed green under it.
    goo_reject_probe(
        name = "println_badtype_probe__println_bad",
        src = "//tests/probes/fixtures:println-badtype-probe/println_bad.goo",
        stderr_contains = "unsupported argument type",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "println_badtype_probe",
        tests = [
            ":println_badtype_probe__println_bad",
        ],
    )

    # Makefile recipe `struct-map-key-reject-probe` (Makefile:2038 at base 43fd0f8f, now deleted).
    # Struct-typed map keys (Task 3, struct_is_comparable_key in type_checker.c):
    # a struct key is admitted only if every field is recursively comparable.
    # (a) a slice field is never comparable in Go (permanently rejected).
    # (b) an array field IS comparable in Go but the v1 synthesized comparator has
    # no per-element loop yet (deferred, "not yet supported in v1").
    # struct_mapkey_slice: Makefile:2041-2047, regex (grep -qE, case sensitive):
    # "not comparable|invalid map key type". struct_mapkey_array was generated
    # from the recipe and moved here with it.
    goo_reject_probe(
        name = "struct_map_key_reject_probe__struct_mapkey_slice",
        src = "//tests/probes/fixtures:struct-map-key-reject-probe/struct_mapkey_slice.goo",
        stderr_regex = "not comparable|invalid map key type",
    )

    goo_reject_probe(
        name = "struct_map_key_reject_probe__struct_mapkey_array",
        src = "//tests/probes/fixtures:struct-map-key-reject-probe/struct_mapkey_array.goo",
        stderr_contains = "not yet supported in v1",
    )

    native.test_suite(
        name = "struct_map_key_reject_probe",
        tests = [
            ":struct_map_key_reject_probe__struct_mapkey_array",
            ":struct_map_key_reject_probe__struct_mapkey_slice",
        ],
    )

    # Task 9 group A1: six printf gates that moved from Make to Bazel. Each comment
    # below names the Makefile recipe that the target came from. The recipe checks
    # are listed beside each target. A target may be stricter than its recipe, and
    # each passes on the plain tree.

    # Makefile recipe `composite-literal-reject-probe` (Makefile:1784 at base 445f45eb, now deleted).
    # P3-1: Go-standard composite literals (`[]T{...}` / `map[K]V{...}`). This is
    # the NEGATIVE/boundary gate for the type-check + lowering rules; the positive
    # construction+indexing cases live in examples/composite_{slice,map}_probe.goo
    # under test-golden. Four rejections + a no-over-rejection group:
    #   REJECT (clean type error, never a silent miscompile or LLVM-verifier crash):
    #     * element/value type mismatch — the DECLARED element/key/value type is
    #       honored over first-element inference ([]string{1}, []int{1,"two"},
    #       map[string]int{"a":"notint"}). This is the core of fix d242a56.
    #     * non-i32-width typed slice ([]int64{...}) — codegen lowers the typed form
    #       with i32 element constants laid out against the declared width, so wider
    #       widths SILENTLY MISCOMPILE (e.g. []int64{100,200,300} -> 858993459300,0).
    #       Until P3-2 lowers these, the type-checker rejects them with a clear
    #       "not yet supported" error instead of emitting garbage.
    #   ACCEPT (no over-rejection): []int / []string (incl. empty {}), the native
    #     untyped [1,2,3] form, and the bare empty `[]` literal followed on the NEXT
    #     line by an identifier-led statement (the lexer's same-line `[]` lookahead
    #     must not swallow it as the slice element type).
    # Five of the six targets (clr_slice_elem, clr_slice_mix, clr_map_val, clr_ok and
    # clr_empty_ok) come from tools/gen_probe_targets.py and moved here from
    # generated.bzl with the recipe. clr_slice_width is a hand target, because the
    # recipe asserts three things on it:
    #   - compile exit 0                       -> the runner fails a non-zero compile
    #   - compile stderr holds no verifier text (grep -qiE "Module verification
    #     failed|LLVM ERROR": two plain words) -> compile_stderr_excludes, with -i
    #   - program output == "100 300" ($(...) drops trailing newlines)
    #                                          -> stdout_equals (exact, stricter)
    # It is stricter in one more way: the program must exit 0.
    # The five targets that the generator made, as it made them (the sources moved
    # from the extracted copies to tests/probes/fixtures). The two accept cases compare
    # the stdout with `diff -u`, byte exact, which is stricter than the recipe.
    native.genrule(
        name = "composite_literal_reject_probe__clr_empty_ok_expected",
        outs = ["composite_literal_reject_probe__clr_empty_ok.expected.txt"],
        cmd = "printf '%s\\n' '0' > $@",
    )

    goo_fixture(
        name = "composite_literal_reject_probe__clr_empty_ok",
        src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_empty_ok.goo",
        expected = ":composite_literal_reject_probe__clr_empty_ok_expected",
    )

    goo_reject_probe(
        name = "composite_literal_reject_probe__clr_map_val",
        src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_map_val.goo",
        stderr_contains = "not compatible with declared value type",
        stderr_ignorecase = True,
    )

    native.genrule(
        name = "composite_literal_reject_probe__clr_ok_expected",
        outs = ["composite_literal_reject_probe__clr_ok.expected.txt"],
        cmd = "printf '%s\\n' '1 6 lang 0 0' > $@",
    )

    goo_fixture(
        name = "composite_literal_reject_probe__clr_ok",
        src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_ok.goo",
        expected = ":composite_literal_reject_probe__clr_ok_expected",
    )

    goo_reject_probe(
        name = "composite_literal_reject_probe__clr_slice_elem",
        src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_slice_elem.goo",
        stderr_contains = "not compatible with declared element type",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "composite_literal_reject_probe__clr_slice_mix",
        src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_slice_mix.goo",
        stderr_contains = "not compatible with declared element type",
        stderr_ignorecase = True,
    )

    goo_expect_probe(
        name = "composite_literal_reject_probe__clr_slice_width",
        src = "//tests/probes/fixtures:composite-literal-reject-probe/clr_slice_width.goo",
        exit_code = 0,
        stdout_equals = "100 300",
        compile_stderr_excludes = [
            "Module verification failed",
            "LLVM ERROR",
        ],
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "composite_literal_reject_probe",
        tests = [
            ":composite_literal_reject_probe__clr_empty_ok",
            ":composite_literal_reject_probe__clr_map_val",
            ":composite_literal_reject_probe__clr_ok",
            ":composite_literal_reject_probe__clr_slice_elem",
            ":composite_literal_reject_probe__clr_slice_mix",
            ":composite_literal_reject_probe__clr_slice_width",
        ],
    )
