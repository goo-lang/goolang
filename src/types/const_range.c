#include "src/types/const_range.h"
#include <errno.h>   // literal_fits_type: ERANGE from strtoull (defensive branch)
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// strtod on a literal's text. errno is cleared before the call and read right
// after it, as MISRA C:2012 22.8 and 22.9 require. `*clamped` reports ERANGE
// and may be NULL when the caller needs only the value, which is the same
// value a bare strtod call returns.
double const_range_parse_float(const char* text, bool* clamped) {
    bool range_error = false;
    errno = 0;
    double v = strtod(text, NULL);
    if (errno == ERANGE) {
        range_error = true;
    }
    if (clamped) {
        *clamped = range_error;
    }
    return v;
}

// Is `f` finite (not +-inf, not NaN)? Equivalent to the standard `isfinite`
// macro for a float, but implemented as a raw IEEE-754 bit test instead of
// calling it: glibc's <math.h> declares isfinite's helper prototypes
// (bits/mathcalls-helper-functions.h) with a `long double` overload
// unconditionally, and CompCert (the verified C compiler, a build target
// of this project until 2026-12-29) rejects `long double` outright, so merely
// including <math.h> for isfinite broke the ccomp build. A float's exponent
// field is all-ones (0xFF) iff it's +-inf or NaN; strtod followed by a
// (float) narrowing cast never produces NaN from finite input, so in
// practice this only ever distinguishes overflow-to-infinity from a finite
// result — exactly what literal_fits_type's float32 arm needs, with the
// same rounding boundary the (float)v cast itself uses (no separate FLT_MAX
// threshold to keep in sync).
static bool float32_is_finite(float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

// 64-bit sibling of float32_is_finite (same ccomp-safe bit-test technique,
// same <math.h> avoidance rationale — see that function's doc comment): a
// double's exponent field is all-ones (0x7FF) iff it's +-inf or NaN.
// Needed because float64 overflow does NOT reach literal_fits_type as an
// out-of-range NUMERIC STRING: the lexer bridge converts every float
// literal to a C double with atof (lexer_bridge.c's TOKEN_FLOAT arm), which
// saturates `1e309` to +inf, and parser.y's FLOAT_LITERAL rule then
// re-serializes that double via snprintf("%f") — so the literal TEXT the
// checker receives is literally "inf", which strtod parses back to +inf
// with NO ERANGE. An errno-based overflow check therefore never fires for
// float64 (it shipped dead in the first task-3 commit); the finiteness of
// the parsed VALUE is the reliable signal. "inf" text can only arise from
// that lexer-side saturation — Goo has no infinity literal syntax — so a
// non-finite parse result here always means the source constant overflowed
// float64.
bool const_range_is_finite(double d) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return (bits & 0x7FF0000000000000ull) != 0x7FF0000000000000ull;
}

// Task 3 (constant representability): does literal `lit`'s value, under
// `negated` (an odd number of enclosing unary MINUS — see
// adapt_untyped_int_operand's doc comment in
// expression_checker.c), fit representably in `target`?
// Pure predicate — emits nothing; const_range_check_literal (below) is the sole
// caller and owns the "constant %s overflows %s" diagnostic, so every
// rejection is worded identically regardless of which call site triggered it.
//
// INT literal: `lit->value` is DECIMALIZED text, never the raw source
// spelling — the lexer bridge parses the source text (including 0x/0o/0b
// prefixes) with strtoull into a long long (lexer_bridge.c's TOKEN_INT arm;
// a magnitude beyond UINT64_MAX clamps there via ERANGE), and parser.y's
// INT_LITERAL rule re-serializes that value with snprintf("%lld"). So by
// the time text reaches this checker: no prefix ever survives (base 0 on
// the strtoull below is kept to mirror codegen_generate_literal's TOKEN_INT
// arm, which shares this parse, and as defense — it never actually sees a
// prefixed string), and the ERANGE branch below cannot fire in practice
// (every %lld-printed value re-parses in range) — it is defensive only, do
// not treat it as live overflow handling. A user-written negative literal
// like `-128` never reaches this text as "-128" either; it arrives as THIS
// SAME node under a unary-MINUS wrapper, with `negated` carrying the sign
// (the one way a leading `-` CAN appear in the text is %lld printing a
// bit-pattern above INT64_MAX, e.g. source 0xFFFFFFFFFFFFFFFF becomes
// "-1" — strtoull's well-defined negation wrap re-parses it to the same
// 64-bit pattern, so the unsigned-max comparisons below still see the
// correct value). An int literal meeting a FLOAT target always fits — Go
// converts a constant integer to float with rounding, never rejecting for
// magnitude (float64 exactly represents any int literal up to 2^53; Go
// itself doesn't reject beyond that either). A signed integer target fits
// iff v <= INT_MAX(target) (!negated), or v <= (uint64_t)INT_MAX(target)+1
// (negated — two's complement has exactly one more negative value than
// positive, which is the whole reason `-128` fits int8 though the raw
// magnitude 128 alone does not: INT8_MAX is 127, but negated allows one
// more). An unsigned target rejects any negation except literal 0 (`-0` is
// vacuously representable as 0), and otherwise fits iff v <= UINT_MAX(target).
//
// FLOAT literal: the text is likewise re-serialized (lexer bridge atof ->
// double -> parser.y's shortest-round-tripping %g loop, task 1), so a
// float64-overflowing source constant like 1e309 arrives as the TEXT "inf"
// (atof saturated it), which strtod parses back to +inf with NO ERANGE —
// see const_range_is_finite's doc comment for why the finiteness of the parsed
// VALUE, not errno, is the overflow signal for both float widths. A
// float64 target fits iff the parsed double is finite. A float32 target
// fits iff the value survives a (float) narrowing cast finite — overflow
// produces +-inf, which is the rejection; underflow-to-zero is NOT an
// error (Go permits a constant that rounds to zero, only overflow
// rejects). `negated` is unused for the two float-target arms (sign is
// irrelevant to over/underflow there).
//
// FLOAT literal into an INTEGER target (task 2, e.g. `int8(200.0)`): this
// is the MAGNITUDE half of the check — does the value fit the target's
// numeric range at all — kept here so "constant 200 overflows int8" uses
// the same diagnostic (const_range_check_literal, below) as every other
// overflow case. The separate INTEGRALITY half (`int(3.5)` — value fits
// but has a fractional part) lives in check_literal_integral, called from
// const_range_check_conversion ONLY after this function accepts, so an
// integral-but-overflowing value like 200.0 into int8 gets the overflow
// message, never the truncation one (Go agrees — see that function's doc
// comment for the ordering rationale). `negated` DOES matter here (unlike
// the float-target arms above): the parsed magnitude is sign-applied
// before the range comparison, mirroring the INT-literal arm above. Every
// bound below is exactly double-representable except the default
// (int64/uint64) case's magnitude limit, which is deliberately pinned at
// +-2^63 (itself exact) rather than the true INT64_MAX (2^63-1, NOT
// exactly representable — it rounds UP to 2^63 in a double, which would
// wrongly admit one out-of-range value) — this is also the exact safety
// margin check_literal_integral's `(long long)` truncation cast needs to
// stay defined (UB outside +-2^63). For UINT64 this is narrower than the
// type's true [0, UINT64_MAX] range (deliberately — same +-2^63 safety
// margin, no wider cast available); a float constant in [2^63, UINT64_MAX]
// is legal Go but is out of scope here, same documented-deviation shape as
// the INT-literal pipeline's LLONG_MAX clamp (task-3 report). No probe
// exercises that extreme.
static bool literal_fits_type(const LiteralNode* lit, const Type* target, bool negated) {
    if (!lit || !target) { return true; }  // defensive; callers only invoke on numeric targets

    if (lit->literal_type == TOKEN_INT) {
        errno = 0;
        unsigned long long v = strtoull(lit->value, NULL, 0);
        if (errno == ERANGE) { return false; }
        if (type_is_float(target)) { return true; }  // int-into-float: never rejected for magnitude
        if (!type_is_integer(target)) { return true; }  // defensive

        if (type_is_signed(target)) {
            unsigned long long max;
            switch (target->kind) {
                case TYPE_INT8:  max = (unsigned long long)INT8_MAX;  break;
                case TYPE_INT16: max = (unsigned long long)INT16_MAX; break;
                case TYPE_INT32: max = (unsigned long long)INT32_MAX; break;
                default:         max = (unsigned long long)INT64_MAX; break; // int / int64
            }
            return negated ? v <= max + 1ULL : v <= max;
        }
        if (negated) {  // "-0" only; any other negative magnitude can't be unsigned
            return v == 0ULL;
        }
        unsigned long long max;
        switch (target->kind) {
            case TYPE_UINT8:  max = (unsigned long long)UINT8_MAX;  break;
            case TYPE_UINT16: max = (unsigned long long)UINT16_MAX; break;
            case TYPE_UINT32: max = (unsigned long long)UINT32_MAX; break;
            default:          max = UINT64_MAX; break; // uint / uint64
        }
        return v <= max;
    }

    if (lit->literal_type == TOKEN_FLOAT) {
        double v = strtod(lit->value, NULL);
        if (target->kind == TYPE_FLOAT32) { return float32_is_finite((float)v); }
        // Finiteness, NOT errno: the actual overflow shape here is the text
        // "inf" (parser-side saturation, no ERANGE) — see const_range_is_finite's
        // doc comment. A hypothetical direct out-of-range numeric string
        // would ALSO land here as strtod's +-HUGE_VAL (= +-inf), so the one
        // test covers both; strtod underflow returns a finite value and is
        // correctly accepted (Go allows constants that round to zero).
        if (target->kind == TYPE_FLOAT64) { return const_range_is_finite(v); }
        if (!type_is_integer(target)) { return true; }  // defensive

        // Task 2: FLOAT literal meeting an INTEGER conversion target — see
        // this function's doc comment above for the magnitude-vs-
        // integrality split and the +-2^63 bound rationale.
        if (!const_range_is_finite(v)) { return false; }  // saturated "inf" fits no integer target
        double signed_v = negated ? -v : v;
        if (type_is_signed(target)) {
            switch (target->kind) {
                case TYPE_INT8:  return signed_v >= (double)INT8_MIN  && signed_v <= (double)INT8_MAX;
                case TYPE_INT16: return signed_v >= (double)INT16_MIN && signed_v <= (double)INT16_MAX;
                case TYPE_INT32: return signed_v >= (double)INT32_MIN && signed_v <= (double)INT32_MAX;
                default: // int / int64 — exact +-2^63 bound (INT64_MAX itself
                         // isn't exactly representable as a double; see the
                         // doc comment above)
                    return signed_v >= (double)INT64_MIN && signed_v < -(double)INT64_MIN;
            }
        }
        // Any strictly negative value can't be unsigned. "-0.0" is fine but
        // never reaches this return: IEEE -0.0 == 0.0, so `-0.0 < 0.0` is
        // false and it falls through to the max comparisons below (contrast
        // the INT-literal arm's `v == 0` check, whose integer negation has
        // no signed zero to exploit).
        if (signed_v < 0.0) { return false; }
        switch (target->kind) {
            case TYPE_UINT8:  return signed_v <= (double)UINT8_MAX;
            case TYPE_UINT16: return signed_v <= (double)UINT16_MAX;
            case TYPE_UINT32: return signed_v <= (double)UINT32_MAX;
            default: // uint / uint64 — deliberately narrower than the true
                     // range; see the doc comment above
                return signed_v < -(double)INT64_MIN;
        }
    }

    return true; // other literal kinds (string/char/bool/nil) never reach this helper
}

// Emits "constant <text> overflows <target>" (mirroring Go's wording; a `-`
// prefix on the literal text when negated, so the message matches the
// actual source spelling — `-128`, not `128`) and returns 0 when
// literal_fits_type rejects; returns 1 (no error) when it fits. The single
// diagnostic site for every adapter/bridge call below, so "constant 300
// overflows int8" reads identically regardless of whether it came from a
// var-decl, a struct field, a call argument, or a binary-expr operand.
int const_range_check_literal(TypeChecker* checker, const LiteralNode* lit,
                                const Type* target, bool negated, Position pos) {
    if (literal_fits_type(lit, target, negated)) { return 1; }
    type_error(checker, pos, "constant %s%s overflows %s",
               negated ? "-" : "", lit->value, type_to_string(target));
    return 0;
}

// Task 2 (float-literal-fidelity): does FLOAT literal `lit`'s value, under
// `negated`, have no fractional part? Pure predicate, sibling to
// literal_fits_type — that function's extended TOKEN_FLOAT-into-integer-
// target arm is the MAGNITUDE half of "does this float constant convert to
// this integer type"; this is the INTEGRALITY half.
// const_range_check_conversion (below) calls this ONLY after
// literal_fits_type has already accepted, so the SIGN-APPLIED value is
// always finite AND within [-2^63, 2^63) here (that function's doc comment
// derives the bound) — which is exactly what makes the `(long long)`
// truncation cast below well-defined (it's UB outside +-2^63). That's why
// `negated` MUST be threaded in and applied before the cast even though
// sign can't change whether a value is integral (-3.5 is exactly as
// non-integral as 3.5): the fits check bounds the SIGN-APPLIED value, and
// at the one asymmetric boundary — `int64(-9223372036854775808.0)`,
// exactly INT64_MIN, which Go accepts — the raw MAGNITUDE is +2^63, one
// past LLONG_MAX, so casting it un-negated would be UB (x86 cvttsd2si
// saturates to LLONG_MAX, failing the round-trip compare and rejecting a
// legal Go program). No <math.h> trunc()/floor() needed either, consistent
// with this file's ccomp <math.h> avoidance (see const_range_is_finite's doc
// comment for why).
static bool literal_is_integral(const LiteralNode* lit, bool negated) {
    double v = strtod(lit->value, NULL);
    double sv = negated ? -v : v;
    return (double)(long long)sv == sv;
}

// Emits "constant <text> truncated to integer" (mirroring Go's own
// rejection of e.g. `int(3.5)`; a `-` prefix on the literal text when
// negated, matching const_range_check_literal's convention) and returns 0 when
// literal_is_integral rejects; returns 1 (no error) when the value is
// integral.
static int check_literal_integral(TypeChecker* checker, const LiteralNode* lit,
                                   bool negated, Position pos) {
    if (literal_is_integral(lit, negated)) { return 1; }
    type_error(checker, pos, "constant %s%s truncated to integer",
               negated ? "-" : "", lit->value);
    return 0;
}

// Task 3b (review follow-up): range-check a CONSTANT conversion operand —
// `int8(300)` must reject ("constant 300 overflows int8", Go-conformant)
// while `int8(x)` (x a runtime value) stays legal truncation; that
// asymmetry is the whole point, and it's why this walks the operand's AST
// SHAPE instead of just asking for its type. Checked shapes: a bare
// INT/FLOAT literal, or one under unary -/+ (negation threading identical
// to adapt_untyped_int_operand's — flipped at MINUS, unchanged at PLUS).
// A `^`-rooted operand is excluded per the task-3 deviation (Go folds `^`
// on the constant; checking the raw literal under it would be wrong, not
// just imprecise). Everything else — identifiers, calls, nested
// conversions, index/selector expressions, and constant BINOPS like
// `int8(0 - 5)` (the append_coerce/elem_coerce goldens' idiom; also
// consistent with the task-3 "no constant folding" per-literal deviation
// for `100 + 100`) — is deliberately not checked: runtime conversions
// truncate legally, and folded expressions are out of this checker's
// stamp-and-compute reach.
//
// CHECK-ONLY, no stamping: unlike the adapters, this never writes
// node_type. Conversion codegen (call_codegen.c's codegen_numeric_convert)
// evaluates the operand at its own stamped type and casts — re-stamping
// the literal to the conversion target here would silently change which
// codegen path emits the constant, for zero benefit (the conversion's
// result type is already carried on the call node itself).
//
// Task 2 (float-literal-fidelity): a FLOAT literal converting to an
// INTEGER target must additionally be INTEGRAL — `int(3.5)` rejects
// ("constant 3.5 truncated to integer", Go-conformant) while `int(2.0)`
// stays legal (integral value) and a runtime `int(x)` (x float) stays
// legal truncation, same asymmetry as the overflow check above. ORDER
// MATTERS: const_range_check_literal (overflow/magnitude) runs FIRST and
// short-circuits on failure, so an integral-but-overflowing value like
// `int8(200.0)` gets the OVERFLOW message, never the truncation one (Go
// agrees) — and it's also what keeps check_literal_integral's `(long
// long)` truncation cast safe (literal_fits_type's extended float arm
// guarantees the SIGN-APPLIED value is within [-2^63, 2^63) by the time
// integrality is tested — the predicate applies `negated` before casting
// for exactly that reason; see both functions' doc comments).
//
// Rounding-boundary carve-out of the "Go-conformant" claim: integrality
// is judged on the lexer-rounded double, not the source decimal. A
// source-non-integral literal that ROUNDS to an integral double —
// `int64(9007199254740993.5)` rounds to 9007199254740994.0 — is accepted
// here where Go (arbitrary-precision constants) rejects it. Pre-existing
// consequence of the atof-at-lex constant pipeline, shared by every
// consumer of the literal text; recorded with the stamp-and-compute
// deviation. An arbitrary-precision-constants task inherits this case.
int const_range_check_conversion(TypeChecker* checker, ASTNode* n,
                                          Type* target, bool negated) {
    if (!n || !target || !type_is_numeric(target)) { return 1; }
    if (n->type == AST_LITERAL) {
        LiteralNode* lit = (LiteralNode*)n;
        if (lit->literal_type == TOKEN_INT || lit->literal_type == TOKEN_FLOAT) {
            // The range check comes before the integral check, and it reports its own error.
            if (!const_range_check_literal(checker, lit, target, negated, n->pos)) { return 0; }
            if (lit->literal_type == TOKEN_FLOAT && type_is_integer(target)) {
                return check_literal_integral(checker, lit, negated, n->pos);
            }
            return 1;
        }
        return 1; // char literal etc. — not range-checked here
    }
    if (n->type == AST_UNARY_EXPR) {
        UnaryExprNode* u = (UnaryExprNode*)n;
        if (u->operator == TOKEN_MINUS) {
            return const_range_check_conversion(checker, u->operand, target, !negated);
        }
        if (u->operator == TOKEN_PLUS) {
            return const_range_check_conversion(checker, u->operand, target, negated);
        }
        return 1; // `^`-rooted excluded (task-3 deviation); other unaries aren't constants
    }
    return 1; // runtime value / binop / nested conversion: legal truncation
}

// Genuinely negative-rooted, per the AST SHAPE, not the fold's sign: is
// `node` a top-level unary MINUS? Sibling to is_untyped_int_const_expr in
// type_checker.c, to const_range_check_conversion above and to the `negated`
// convention of expression_checker.c's adapt_untyped_int_operand,
// but deliberately shallower
// — it does NOT recurse through nested unary or binary structure the way
// those adapters do, because it exists for exactly one purpose: telling
// const_range_int_fits's uint64 arm apart from a same-bit-pattern
// non-negative fold (see that function's doc comment). `-1` (UnaryExprNode
// wrapping the literal) is negated; `0 - 1` (BinaryExprNode) is NOT, even
// though goo_fold_const_int folds both to the identical 64-bit pattern —
// that gap is `const_range_int_fits`'s documented deviation.
int const_range_is_negated(ASTNode* node) {
    return node && node->type == AST_UNARY_EXPR &&
           ((UnaryExprNode*)node)->operator == TOKEN_MINUS;
}

// Is `node` (the ORIGINAL, unfolded expression handed to int_const_fits_
// expected) a bare integer-literal LEAF — no unary negation, no binary
// arithmetic wrapping it? Sibling to const_range_is_negated; feeds
// const_range_int_fits's signed-target bare-huge-literal reject (fix
// round 4, correctness-burndown arc — see that function's doc comment for
// the full rationale). The discriminator has to be this AST-SHAPE check, not
// "folded raw > INT64_MAX" alone: legal constant arithmetic can fold into
// that identical 64-bit range (`0 - 5` -> raw = 0xFFFFFFFFFFFFFFFB, since
// -5's two's-complement encoding also has its top bit set) without being an
// unrepresentable value — Go accepts int8(0 - 5) == -5. Only a literal
// actually WRITTEN >= 2^63 in source (`18446744073709551615`) is
// unrepresentable in every signed width, including int64.
int const_range_is_bare_int(ASTNode* node) {
    return node && node->type == AST_LITERAL &&
           ((LiteralNode*)node)->literal_type == TOKEN_INT;
}

// Go representability rule for return_stmt's int_const_coerce gate: `raw` is
// the constant's folded value (goo_fold_const_int's two's-complement 64-bit
// encoding — decoding it back through int64_t is well-defined on a C23
// two's-complement target, which this project requires). Returns non-zero iff
// that value fits `expected`'s [min,max] range: signed [-2^(w-1), 2^(w-1)-1]
// or unsigned [0, 2^w-1]. Mirrors literal_fits_type above
// (same bounds, same Go-conformant "constant N overflows T" shape) but keyed
// off an already-folded 64-bit value rather than a single literal's text, so
// it also covers constant arithmetic (`1 + 200`) that is_untyped_int_const_expr
// admits but literal_fits_type cannot parse. int64 targets are satisfied by
// every value EXCEPT a bare literal >= 2^63 (see `bare_literal` below and the
// signed case table) — raw is already the exact 64-bit value for anything an
// int64 can hold, but a literal actually written >= 2^63 cannot be held by
// ANY signed width, int64 included. uint64 is NOT unconditionally satisfied
// either — see `negated` below.
//
// `negated` (const_range_is_negated on the ORIGINAL, unfolded return
// expression — see the caller) feeds the uint/uint64 arm's rejection rule
// below: reject iff `sval < 0 && negated` — the fold's sign AND the AST
// shape, a CONJUNCTION, not either alone (fix round 3, correctness-burndown
// arc; round 2 used `negated` alone and over-rejected — see below).
//
// `bare_literal` (const_range_is_bare_int on that same original, unfolded
// expression) feeds the SIGNED arms' rejection rule (fix round 4): reject
// unconditionally iff `bare_literal && raw > INT64_MAX` — see the signed
// case table and const_range_int_fits's body below for the full
// rationale (in short: only a literal actually written >= 2^63 in source is
// unrepresentable in every signed width; arithmetic that folds into that
// same raw range, e.g. `0 - 5`, is legal and must not be caught by this).
//
// Why the conjunction, and why it's safe: goo_fold_const_int is 64-bit
// MODULAR (documented at its definition), so `sval < 0` alone is ambiguous
// ONLY inside [2^63, 2^64) — that's the one region where a legal top-of-range
// uint64 literal (e.g. `18446744073709551615`, MaxUint64) and a genuinely
// negative constant (e.g. `-1`) can share the identical bit pattern
// (0xFFFFFFFFFFFFFFFF) and thus the same negative `sval`. `negated` (a
// top-level-unary-minus AST check) is the one signal that disambiguates
// exactly there. Outside that region (`sval >= 0`) the fold is authoritative
// on its own and the shape check is never consulted — a double or
// parenthesized negation that folds back to non-negative (`- -1`, `-(1 - 2)`,
// both folding to +1) is accepted regardless of its unary-minus shape,
// fixing round 2's over-reject (round 2 checked `negated` alone, so any
// unary-minus-rooted expression rejected even when its fold was positive).
//
// Case table (uint64 target):
//   -1                      -> sval<0, negated     -> REJECT (correct)
//   18446744073709551615    -> sval<0, NOT negated -> ACCEPT (correct; MaxUint64)
//   - -1, -(1 - 2)          -> sval=+1 (>=0)        -> ACCEPT (correct; shape
//                                                      never consulted)
//   -(9223372036854775808)  -> folds to INT64_MIN's bit pattern (negating
//                              2^63 wraps to itself under 64-bit modular
//                              arithmetic), sval<0, negated -> REJECT
//                              (correct: mathematically negative)
//   0 - 1                   -> sval<0, NOT negated -> ACCEPT-and-wraps to
//                              18446744073709551615 — the ONE remaining
//                              documented deviation (under-reject only; Go
//                              would still reject this). Round 2's
//                              over-reject deviation (rejecting `- -1` etc.)
//                              is gone; only this pre-existing under-reject
//                              gap remains.
//
// Case table (SIGNED target, e.g. int8/int64 — fix round 4):
//   18446744073709551615    -> bare literal, raw > INT64_MAX -> REJECT (every
//                              signed width, including int64: no signed type
//                              can hold a value >= 2^63)
//   0 - 5 (-> int8)         -> raw = 0xFFFF...FB (> INT64_MAX!) but NOT a
//                              bare literal (BinaryExprNode) -> skips the new
//                              check, falls through to sval=-5 range test ->
//                              ACCEPT (correct: Go accepts int8(0 - 5) == -5;
//                              same documented-deviation class as the uint64
//                              `0 - 1` row above — arithmetic that folds into
//                              the huge-raw range is not itself huge)
//   -(9223372036854775808)  -> UnaryExprNode, not a bare literal -> skips the
//                              new check; sval=INT64_MIN accepted for int64,
//                              rejected for narrower widths (unchanged)
//
// Documented deviation (same class as this file's existing `^`-rooted
// deviation — see const_range_check_conversion's doc comment):
// `const_range_is_negated` only recognizes a top-level unary minus, so a
// PURE-ARITHMETIC negative result with no such literal minus sign — e.g.
// `return 0 - 1` into a uint64 — is not flagged `negated` and slips through
// as its two's-complement reinterpretation (18446744073709551615), where Go
// would still reject it (goo_fold_const_int's 64-bit-modular fold is what
// produces that reinterpretation). Out of scope for this fix, same as the
// `^`-rooted gap; narrower (uint8/16/32) targets are unaffected since they
// keep the unconditional `sval < 0` rejection below. The SAME class of gap
// exists in reverse for signed targets — a pure-arithmetic expression that
// folds to a value >= 2^63 (there is no such legal Go constant expression at
// this integer width without an explicit huge literal, so this is currently
// unreachable in practice, but is called out here for completeness) would
// likewise not be flagged by `bare_literal` and would fall through to the
// ordinary sval range checks below.
int const_range_int_fits(uint64_t raw, const Type* expected, int negated,
                             int bare_literal) {
    int64_t sval = (int64_t)raw;
    if (type_is_signed(expected)) {
        // A bare literal >= 2^63 as WRITTEN IN SOURCE (e.g.
        // `18446744073709551615`) folds to a negative `sval` under 64-bit
        // modular arithmetic (its top bit is set), which would otherwise
        // slip past every per-width range check below and reinterpret as a
        // small negative number (`return 18446744073709551615` into int8
        // returning -1) — a reject->accept regression vs. base dd11713's old
        // width gate (fix round 4, correctness-burndown arc, fable final
        // review). No signed width, not even int64, can represent a value
        // >= 2^63, so reject unconditionally here — before the per-width
        // switch, since every arm would need the identical guard otherwise.
        // Gated on `bare_literal` (an AST-shape check — see its doc comment)
        // rather than `!negated`, so compound arithmetic that folds into the
        // identical bit-pattern range (`0 - 5`) stays on the ordinary
        // sval-range path below instead of being wrongly rejected — see the
        // case table above.
        if (bare_literal && raw > (uint64_t)INT64_MAX) { return 0; }
        switch (expected->kind) {
            case TYPE_INT8:  return sval >= INT8_MIN  && sval <= INT8_MAX;
            case TYPE_INT16: return sval >= INT16_MIN && sval <= INT16_MAX;
            case TYPE_INT32: return sval >= INT32_MIN && sval <= INT32_MAX;
            default:         return 1; // int / int64
        }
    }
    switch (expected->kind) {
        // A negative constant can never satisfy a NARROWER unsigned target,
        // at any width — Go rejects `var x uint8 = -1` regardless of how the
        // negative value was produced (fold sign is trustworthy here: no
        // narrower unsigned width can ever legitimately reach 2^63+, so
        // there's no same-bit-pattern ambiguity to resolve via `negated`).
        case TYPE_UINT8:  return sval >= 0 && (uint64_t)sval <= UINT8_MAX;
        case TYPE_UINT16: return sval >= 0 && (uint64_t)sval <= UINT16_MAX;
        case TYPE_UINT32: return sval >= 0 && (uint64_t)sval <= UINT32_MAX;
        default:
            // uint / uint64: reject iff BOTH the fold is negative AND the
            // constant is syntactically negative-rooted (`sval < 0 &&
            // negated`) — see the conjunction rationale and case table
            // above. Otherwise the fold is authoritative and the full 64-bit
            // range [0, 2^64-1] is representable, including values >= 2^63
            // like MaxUint64.
            return !(sval < 0 && negated);
    }
}
