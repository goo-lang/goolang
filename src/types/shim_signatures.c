#include "shim_signatures.h"
#include <stdlib.h>
#include <string.h>

// See shim_signatures.h for the full design rationale. This file is the
// single declarative table (plus the two lookups over it) — no control
// flow beyond "find the row, build the Type(s)".

typedef struct {
    const char* pkg;
    const char* name;
    ShimRetKind ret;
    const ShimParamKind* params; // the FIXED-prefix params, never including
                                  // the variadic tail (see is_variadic below)
    size_t param_count;
    int is_variadic;

    // ARC / escape analysis: does this shim provably NOT retain a pointer
    // argument past the call, AND provably NOT return a value that aliases
    // one? Both halves are required, because escape_core.c's `whitelisted`
    // branch uses this one bit for both — it skips marking the arguments
    // escaping AND gives the call result an empty taint.
    //
    // SOUNDNESS: 1 is a TRUST assertion. If a row marked 1 actually retained
    // an argument, an arena value passed to it would be freed while still
    // referenced, and under ARC a released value would be freed while the
    // callee still held it. This bit only ever REDUCES escaping, so a wrong 1
    // is the one direction that can dangle a pointer. 0 is always safe.
    //
    // Every 1 below is justified against the runtime C body that implements
    // it, named in the row's comment. Adding a 1 needs the same proof.
    int non_retaining;

    // ARC element ownership: does the SLICE this shim returns own the values
    // sitting in its element slots? True only when the runtime body allocates
    // every element freshly, so nothing outside the returned slice points at
    // one and the slice is their single owner.
    //
    // SEPARATE FROM non_retaining, and neither implies the other. non_retaining
    // is about the slice VALUE — does the result alias an argument. This is
    // about what is INSIDE it. strings.Split is 1 for both; a hypothetical shim
    // returning a fresh slice of borrowed strings would be 1 and 0.
    //
    // SOUNDNESS: 1 is a TRUST assertion, exactly as non_retaining is. A wrong 1
    // makes goo_slice_release_elems free memory another owner still holds. 0 is
    // always safe.
    //
    // EVERY ROW SPELLS IT, and that is deliberate rather than stylistic. C
    // would zero-fill a short initializer, which is the safe answer, but the
    // build runs -Wextra and -Wmissing-field-initializers turns each omission
    // into a warning. Spelling the column keeps the build clean AND forces the
    // author of a new row to type an answer rather than inherit one.
    //
    // The RETURN KIND IS THE BOUNDARY, enforced in the accessor rather than
    // trusted here: shim_signature_returns_owned_elems refuses any row whose
    // ret is not SHIM_RET_STRING_SLICE, so a 1 on a row that returns no slice
    // is inert rather than dangerous.
    int returns_owned_elems;
} ShimSignature;

static const ShimParamKind PARAMS_STRING[]              = { SHIM_PARAM_STRING };
static const ShimParamKind PARAMS_STRING_STRING[]        = { SHIM_PARAM_STRING, SHIM_PARAM_STRING };
static const ShimParamKind PARAMS_STRING_BYTES_INT64[]   = { SHIM_PARAM_STRING, SHIM_PARAM_BYTE_SLICE, SHIM_PARAM_INT64 };
static const ShimParamKind PARAMS_INT64_STRING_BYTES[]   = { SHIM_PARAM_INT64, SHIM_PARAM_STRING, SHIM_PARAM_BYTE_SLICE };
static const ShimParamKind PARAMS_STRING_INT64[]         = { SHIM_PARAM_STRING, SHIM_PARAM_INT64 };
static const ShimParamKind PARAMS_STRING_INT64_INT64[]   = { SHIM_PARAM_STRING, SHIM_PARAM_INT64, SHIM_PARAM_INT64 };
static const ShimParamKind PARAMS_INT64_STRING[]         = { SHIM_PARAM_INT64, SHIM_PARAM_STRING };
static const ShimParamKind PARAMS_INT64_STRING_INT64[]   = { SHIM_PARAM_INT64, SHIM_PARAM_STRING, SHIM_PARAM_INT64 };
static const ShimParamKind PARAMS_INT64_STRING_BYTES_INT64[] = { SHIM_PARAM_INT64, SHIM_PARAM_STRING, SHIM_PARAM_BYTE_SLICE, SHIM_PARAM_INT64 };
static const ShimParamKind PARAMS_STRING_SLICE_STRING[]  = { SHIM_PARAM_STRING_SLICE, SHIM_PARAM_STRING };
static const ShimParamKind PARAMS_INT64[]                = { SHIM_PARAM_INT64 };
static const ShimParamKind PARAMS_FLOAT64[]              = { SHIM_PARAM_FLOAT64 };
static const ShimParamKind PARAMS_FLOAT64_FLOAT64[]      = { SHIM_PARAM_FLOAT64, SHIM_PARAM_FLOAT64 };
static const ShimParamKind PARAMS_FLOAT32[]              = { SHIM_PARAM_FLOAT32 };
static const ShimParamKind PARAMS_UINT32[]               = { SHIM_PARAM_UINT32 };
static const ShimParamKind PARAMS_UINT64[]               = { SHIM_PARAM_UINT64 };
static const ShimParamKind PARAMS_ERROR[]                = { SHIM_PARAM_ERROR };
// errors.Is(err, target): both operands are errors.
static const ShimParamKind PARAMS_ERROR_ERROR[]          = { SHIM_PARAM_ERROR, SHIM_PARAM_ERROR };
static const ShimParamKind PARAMS_INT64_FLOAT64[]        = { SHIM_PARAM_INT64, SHIM_PARAM_FLOAT64 };
static const ShimParamKind PARAMS_INT64_INT64[]          = { SHIM_PARAM_INT64, SHIM_PARAM_INT64 };
// qsim.Gate(h, op, a, b, theta).
static const ShimParamKind PARAMS_QSIM_GATE[]            = { SHIM_PARAM_INT64, SHIM_PARAM_INT64, SHIM_PARAM_INT64, SHIM_PARAM_INT64, SHIM_PARAM_FLOAT64 };
// qir (Phase 7 M1): linear Qubit and classical Result handle parameter lists.
static const ShimParamKind PARAMS_QUBIT[]                = { SHIM_PARAM_QUBIT };
static const ShimParamKind PARAMS_QUBIT_QUBIT[]          = { SHIM_PARAM_QUBIT, SHIM_PARAM_QUBIT };
static const ShimParamKind PARAMS_QUBIT_QUBIT_QUBIT[]    = { SHIM_PARAM_QUBIT, SHIM_PARAM_QUBIT, SHIM_PARAM_QUBIT };
static const ShimParamKind PARAMS_FLOAT64_QUBIT[]        = { SHIM_PARAM_FLOAT64, SHIM_PARAM_QUBIT };
static const ShimParamKind PARAMS_QUBIT_QRESULT[]        = { SHIM_PARAM_QUBIT, SHIM_PARAM_QRESULT };
static const ShimParamKind PARAMS_QRESULT[]              = { SHIM_PARAM_QRESULT };

#define NPARAMS(arr) (sizeof(arr) / sizeof((arr)[0]))

// Ground truth for every row: the codegen arm that lowers the call
// (call_codegen.c) and, beneath it, the runtime C prototype (runtime.h) —
// see shim_signatures.h's doc comment. Value members (math.Pi, os.Args)
// are deliberately absent; stdlib_package_lookup keeps handling those.
static const ShimSignature SHIM_TABLE[] = {
    // fmt: Println/Print/Sprint/Sprintln are variadic-any with ZERO fixed
    // params — param_count=0, params=NULL below builds a Type with
    // param_types=NULL, which the call checker's existing
    // skip_variadic_builtin path already leaves fully unchecked (no new
    // hook needed for these four). Printf/Sprintf/Errorf require a real
    // first string param, checked, then an unchecked "any" tail.
    { "fmt", "Println",  SHIM_RET_VOID,   NULL,          0, 1, 1, 0 },
    { "fmt", "Print",    SHIM_RET_VOID,   NULL,          0, 1, 1, 0 },
    { "fmt", "Sprint",   SHIM_RET_STRING, NULL,          0, 1, 1, 0 },
    { "fmt", "Sprintln", SHIM_RET_STRING, NULL,          0, 1, 1, 0 },
    { "fmt", "Printf",   SHIM_RET_VOID,   PARAMS_STRING, NPARAMS(PARAMS_STRING), 1, 1, 0 },
    { "fmt", "Sprintf",  SHIM_RET_STRING, PARAMS_STRING, NPARAMS(PARAMS_STRING), 1, 1, 0 },
    { "fmt", "Errorf",   SHIM_RET_ERROR,  PARAMS_STRING, NPARAMS(PARAMS_STRING), 1, 0, 0 },
    // The Fprint family: the same formatting as their unprefixed siblings,
    // written to a chosen stream. The writer is an io.Writer, so ANY value
    // implementing Write is accepted — this used to be an int64 file
    // descriptor with a CHECKER rule restricting the argument to the two
    // os selectors, because no io.Writer existed to type the slot.
    //
    // ZERO fixed params here, exactly like Println above, and for the same
    // reason: ShimParamKind is a closed enum of scalar kinds with no way to
    // spell an interface. The writer is therefore validated by the checker's
    // own arm (check_fprint_writer_arg, expression_checker.c), which runs a
    // real io.Writer satisfaction test rather than a syntactic name match.
    // Fprintf's format string is checked there too, since dropping the fixed
    // params drops the generic check that used to cover it.
    { "fmt", "Fprint",   SHIM_RET_VOID,   NULL, 0, 1, 0, 0 },
    { "fmt", "Fprintln", SHIM_RET_VOID,   NULL, 0, 1, 0, 0 },
    { "fmt", "Fprintf",  SHIM_RET_VOID,   NULL, 0, 1, 0, 0 },
    // os. Args is a value member (skip, per doc comment above).
    //
    // NON-RETAINING: Exit, WriteFile and ReadFile (ReadFile audited below).
    // Exit takes an int64 and does not return, so no pointer argument exists
    // to retain. WriteFile is audited against goo_os_write_file (os_file.c): it
    // copies the path (goo_os_name_copy) and frees the copy before it
    // returns, reads the slice's bytes and keeps no pointer to either,
    // and its error is a fresh goo_error. Every
    // other os row stays 0: their runtime bodies were not audited for
    // retention, and 0 is the safe answer.
    { "os", "Exit",      SHIM_RET_VOID,  PARAMS_INT64,        NPARAMS(PARAMS_INT64), 0, 1, 0 },
    { "os", "Getenv",    SHIM_RET_STRING, PARAMS_STRING,      NPARAMS(PARAMS_STRING), 0, 0, 0 },
    // WriteFile(name string, data []byte, perm int) error. perm is an os.FileMode in Go.
    // It stays an int here: as a function of goostd/os/file.go, WriteFile would keep the
    // bytes for ARC, because a call of a package function does not ask for its summary.
    { "os", "WriteFile", SHIM_RET_ERROR, PARAMS_STRING_BYTES_INT64, NPARAMS(PARAMS_STRING_BYTES_INT64), 0, 1, 0 },
    // A name with a small letter is for goostd/os only. No function of
    // src/runtime/os_file.c keeps a pointer to a name or to the bytes: an error has a
    // copy of the name.
    { "os", "fileOpen",     SHIM_RET_INT64_ERROR, PARAMS_STRING_INT64_INT64, NPARAMS(PARAMS_STRING_INT64_INT64), 0, 1, 0 },
    { "os", "fileWrite",    SHIM_RET_INT64_ERROR, PARAMS_INT64_STRING_BYTES, NPARAMS(PARAMS_INT64_STRING_BYTES), 0, 1, 0 },
    { "os", "fileReadAt",   SHIM_RET_INT64_ERROR, PARAMS_INT64_STRING_BYTES_INT64, NPARAMS(PARAMS_INT64_STRING_BYTES_INT64), 0, 1, 0 },
    { "os", "fileWriteAt",  SHIM_RET_INT64_ERROR, PARAMS_INT64_STRING_BYTES_INT64, NPARAMS(PARAMS_INT64_STRING_BYTES_INT64), 0, 1, 0 },
    { "os", "fileTruncate", SHIM_RET_ERROR, PARAMS_INT64_STRING_INT64, NPARAMS(PARAMS_INT64_STRING_INT64), 0, 1, 0 },
    { "os", "fileSync",     SHIM_RET_ERROR, PARAMS_INT64_STRING, NPARAMS(PARAMS_INT64_STRING), 0, 1, 0 },
    { "os", "fileClose",    SHIM_RET_ERROR, PARAMS_INT64_STRING, NPARAMS(PARAMS_INT64_STRING), 0, 1, 0 },
    { "os", "Rename",       SHIM_RET_ERROR, PARAMS_STRING_STRING, NPARAMS(PARAMS_STRING_STRING), 0, 1, 0 },
    // For goostd/testing/crash only. confirmed.c copies the name.
    { "testing/crash", "confirm",     SHIM_RET_VOID,  PARAMS_STRING_INT64, NPARAMS(PARAMS_STRING_INT64), 0, 1, 0 },
    { "testing/crash", "confirmed",   SHIM_RET_INT64, PARAMS_STRING,       NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "testing/crash", "isConfirmed", SHIM_RET_BOOL,  PARAMS_STRING,       NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "os", "ReadByte",  SHIM_RET_INT32, PARAMS_STRING_INT64, NPARAMS(PARAMS_STRING_INT64), 0, 0, 0 },
    { "os", "FileSize",  SHIM_RET_INT64, PARAMS_STRING,       NPARAMS(PARAMS_STRING), 0, 0, 0 },
    // P4.8: os.ReadFile(string) ![]byte, os.ReadLine() !string — see the
    // ShimRetKind doc comment in shim_signatures.h.
    //
    // NON-RETAINING: ReadFile, audited against goo_os_read_file (io.c). It
    // copies the path (goo_os_name_copy), reads the copy (open, and snprintf
    // into an error message), frees it before it returns, and keeps no
    // pointer to the argument. Each result is fresh: the byte buffer is a goo_alloc
    // block that only the result slice holds, and each error message comes
    // from goo_os_io_error, also goo_alloc. Without this bit `data, err :=
    // os.ReadFile(p)` read RELEASE_NO_NOT_OWNED and both leaked on every
    // call (examples/arc_release_readfile_probe.goo). ReadLine stays 0: its
    // EOF message is a static C string with no ARC header.
    { "os", "ReadFile",  SHIM_RET_BYTES_RESULT,  PARAMS_STRING, NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "os", "ReadLine",  SHIM_RET_STRING_RESULT, NULL,          0, 0, 0, 0 },
    // math. Pi is a value member (skip, per doc comment above).
    //
    // NON-RETAINING, every math row, trivially: every parameter and every
    // result is a number. There is no pointer for the callee to keep.
    { "math", "Sqrt", SHIM_RET_FLOAT64, PARAMS_FLOAT64,         NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    { "math", "Pow",  SHIM_RET_FLOAT64, PARAMS_FLOAT64_FLOAT64, NPARAMS(PARAMS_FLOAT64_FLOAT64), 0, 1, 0 },
    { "math", "Abs",  SHIM_RET_FLOAT64, PARAMS_FLOAT64,         NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    { "math", "Exp",  SHIM_RET_FLOAT64, PARAMS_FLOAT64,         NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    { "math", "Log",  SHIM_RET_FLOAT64, PARAMS_FLOAT64,         NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    { "math", "Sin",  SHIM_RET_FLOAT64, PARAMS_FLOAT64,         NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    { "math", "Cos",  SHIM_RET_FLOAT64, PARAMS_FLOAT64,         NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    // These four have no runtime function: codegen emits one LLVM bitcast
    // (generate_float_bits_call in library_call_codegen.c).
    { "math", "Float64bits",     SHIM_RET_UINT64,  PARAMS_FLOAT64, NPARAMS(PARAMS_FLOAT64), 0, 1, 0 },
    { "math", "Float64frombits", SHIM_RET_FLOAT64, PARAMS_UINT64,  NPARAMS(PARAMS_UINT64),  0, 1, 0 },
    { "math", "Float32bits",     SHIM_RET_UINT32,  PARAMS_FLOAT32, NPARAMS(PARAMS_FLOAT32), 0, 1, 0 },
    { "math", "Float32frombits", SHIM_RET_FLOAT32, PARAMS_UINT32,  NPARAMS(PARAMS_UINT32),  0, 1, 0 },
    // qsim (include/qsim.h). NON-RETAINING, all seven: every parameter and
    // every result is an int or a float64, so there is no pointer to keep.
    { "qsim", "New",     SHIM_RET_INT64,   PARAMS_INT64,       NPARAMS(PARAMS_INT64),       0, 1, 0 },
    { "qsim", "Free",    SHIM_RET_VOID,    PARAMS_INT64,       NPARAMS(PARAMS_INT64),       0, 1, 0 },
    { "qsim", "Gate",    SHIM_RET_VOID,    PARAMS_QSIM_GATE,   NPARAMS(PARAMS_QSIM_GATE),   0, 1, 0 },
    { "qsim", "Sample",  SHIM_RET_INT64,   PARAMS_INT64_INT64, NPARAMS(PARAMS_INT64_INT64), 0, 1, 0 },
    { "qsim", "Outcome", SHIM_RET_INT64,   PARAMS_INT64_INT64, NPARAMS(PARAMS_INT64_INT64), 0, 1, 0 },
    { "qsim", "Count",   SHIM_RET_INT64,   PARAMS_INT64_INT64, NPARAMS(PARAMS_INT64_INT64), 0, 1, 0 },
    { "qsim", "Prob",    SHIM_RET_FLOAT64, PARAMS_INT64_INT64, NPARAMS(PARAMS_INT64_INT64), 0, 1, 0 },
    // strings: Contains/ToUpper/ToLower/Split/Join stay in this table as
    // the FALLBACK below source exports (goostd/strings) — see
    // type_checker_is_shim_import (type_checker.c): `strings` is not in it, so it walks
    // as a source package while still routing some symbols through here.
    //
    // NON-RETAINING, all six, and each one COPIES into a fresh goo_alloc
    // buffer, so no result aliases an argument either (src/runtime/runtime.c):
    // Every string argument reaches these functions as (pointer, length), and
    // none calls strlen on one: a substring has no NUL after it (issue #529).
    //   Contains  -> goo_strings_contains: goo_mem_find (memchr + memcmp over
    //                the lengths), returns bool, stores nothing
    //   ToUpper   -> goo_strings_map_case: goo_alloc + per-byte write
    //   ToLower   -> goo_strings_map_case, same body
    //   TrimSpace -> goo_strings_trim_space: goo_alloc + memcpy. NOTE this is
    //                a COPY where Go's strings.TrimSpace returns a SLICE of
    //                its argument. The shim's behaviour is what is asserted
    //                here, not Go's.
    //   Split     -> goo_strings_split: goo_alloc for the goo_string_t array,
    //                then goo_string_new_with_length per part, which copies
    //   Join      -> goo_strings_join: goo_alloc + memcpy. Reads the parts
    //                slice, stores neither it nor its elements.
    //
    // RETURNS_OWNED_ELEMS: Split only, and it is the only row that CAN hold it
    // — every other row here returns a bool or a string, and the accessor
    // refuses anything that is not SHIM_RET_STRING_SLICE.
    //
    // The proof, against goo_strings_split (src/runtime/runtime.c:958):
    //   - the goo_string_t array itself is one goo_alloc (line 982), which is
    //     the BUFFER and is already released today via non_retaining;
    //   - each interior part is goo_string_new_with_length(start, len) at line
    //     987, which goo_allocs and memcpys — it does not point into `s`;
    //   - the final part is goo_string_new_with_length at line 990, same COPY;
    //   - the empty-separator early return (lines 968-972) allocates one
    //     element the same way.
    // So every element slot holds memory this call created, and no other name
    // holds it. Measured on bench/daemon/daemon.goo at 2,000 requests, before
    // the length change (the earlier line numbers were 811 and 814):
    // 235,982 bytes at the interior-part site plus 38,000 at the final-part
    // site = 273,982, and the array buffer appears in NO leak record, which is
    // what "already released" looks like from the outside.
    { "strings", "Contains",   SHIM_RET_BOOL,        PARAMS_STRING_STRING,       NPARAMS(PARAMS_STRING_STRING), 0, 1, 0 },
    { "strings", "ToUpper",    SHIM_RET_STRING,       PARAMS_STRING,             NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "strings", "ToLower",    SHIM_RET_STRING,       PARAMS_STRING,             NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "strings", "TrimSpace",  SHIM_RET_STRING,       PARAMS_STRING,             NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "strings", "Split",      SHIM_RET_STRING_SLICE, PARAMS_STRING_STRING,      NPARAMS(PARAMS_STRING_STRING), 0, 1, 1 },
    { "strings", "Join",       SHIM_RET_STRING,       PARAMS_STRING_SLICE_STRING, NPARAMS(PARAMS_STRING_SLICE_STRING), 0, 1, 0 },
    // NON-RETAINING, both:
    //   Itoa -> goo_int_to_string: goo_alloc + memcpy of a stack buffer. The
    //           argument is an int64 anyway.
    //   Atoi -> reads the string and writes an int64 out-param. Its ERROR
    //           branch builds the COMPILE-TIME literal "strconv.Atoi: invalid
    //           syntax" (call_codegen.c, LLVMBuildGlobalStringPtr), so the
    //           returned error does not alias the argument.
    { "strconv", "Itoa", SHIM_RET_STRING,       PARAMS_INT64,  NPARAMS(PARAMS_INT64), 0, 1, 0 },
    { "strconv", "Atoi", SHIM_RET_ATOI_RESULT,  PARAMS_STRING, NPARAMS(PARAMS_STRING), 0, 1, 0 },
    // NON-RETAINING: New and Is only.
    //   New -> goo_error_from_string -> goo_error_wrap, which does
    //          goo_alloc(len+1) + memcpy of the message. The returned error
    //          owns a COPY and does not alias the argument.
    //   Is  -> walks the %w chain comparing pointer identity. Stores nothing.
    //
    // Unwrap is 0 and MUST stay 0: goo_error_unwrap returns `e->cause`
    // (runtime.c), a pointer INTO the argument's own structure. Its result
    // aliases its argument, which is exactly what this bit must not claim.
    { "errors", "New",    SHIM_RET_ERROR, PARAMS_STRING, NPARAMS(PARAMS_STRING), 0, 1, 0 },
    { "errors", "Unwrap", SHIM_RET_ERROR, PARAMS_ERROR,  NPARAMS(PARAMS_ERROR), 0, 0, 0 },
    // errors.Is walks the %w chain comparing identity. errors.As is
    // deliberately absent and is VACUOUS rather than merely hard: `error` is a
    // concrete type in v1 (pinned by custom_error_type_reject), so there are
    // no distinct concrete error types for it to recover.
    { "errors", "Is",     SHIM_RET_BOOL,  PARAMS_ERROR_ERROR, NPARAMS(PARAMS_ERROR_ERROR), 0, 1, 0 },
    // far (M2-B1): far-transport shims, runtime side src/runtime/far_transport.c.
    // Listen/Dial reuse the !int construction ATOI_RESULT already builds;
    // RecvF64 needs the new !float64 tag. Error spellings are API (see
    // far_transport.h).
    { "far", "Listen",  SHIM_RET_ATOI_RESULT, PARAMS_STRING,        NPARAMS(PARAMS_STRING), 0, 0, 0 },
    { "far", "Dial",    SHIM_RET_ATOI_RESULT, PARAMS_STRING,        NPARAMS(PARAMS_STRING), 0, 0, 0 },
    { "far", "SendF64", SHIM_RET_VOID,        PARAMS_INT64_FLOAT64, NPARAMS(PARAMS_INT64_FLOAT64), 0, 0, 0 },
    { "far", "RecvF64", SHIM_RET_F64_RESULT,  PARAMS_INT64,         NPARAMS(PARAMS_INT64), 0, 0, 0 },
    { "far", "Close",   SHIM_RET_VOID,        PARAMS_INT64,         NPARAMS(PARAMS_INT64), 0, 0, 0 },
    { "far", "CloseAfterPeer", SHIM_RET_VOID, PARAMS_INT64,         NPARAMS(PARAMS_INT64), 0, 0, 0 },
    // qir (Phase 7 M1): Quantum Intermediate Representation (QIR 1.0 Adaptive Profile)
    // intrinsics. Every row is NON-RETAINING (1): Qubit and Result handles are
    // non-ARC opaque hardware/simulator tokens, and scalar args (int64, float64)
    // carry no heap pointer.
    { "qir", "Alloc",        SHIM_RET_QUBIT,   NULL,                     0,                             0, 1, 0 },
    { "qir", "QubitAt",      SHIM_RET_QUBIT,   PARAMS_INT64,             NPARAMS(PARAMS_INT64),         0, 1, 0 },
    { "qir", "ResultAt",     SHIM_RET_QRESULT, PARAMS_INT64,             NPARAMS(PARAMS_INT64),         0, 1, 0 },
    { "qir", "FreeZero",     SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "MeasureReset", SHIM_RET_BOOL,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "H",            SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "X",            SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "Y",            SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "Z",            SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "S",            SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "SAdj",         SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "T",            SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "TAdj",         SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "Rx",           SHIM_RET_VOID,    PARAMS_FLOAT64_QUBIT,     NPARAMS(PARAMS_FLOAT64_QUBIT), 0, 1, 0 },
    { "qir", "Ry",           SHIM_RET_VOID,    PARAMS_FLOAT64_QUBIT,     NPARAMS(PARAMS_FLOAT64_QUBIT), 0, 1, 0 },
    { "qir", "Rz",           SHIM_RET_VOID,    PARAMS_FLOAT64_QUBIT,     NPARAMS(PARAMS_FLOAT64_QUBIT), 0, 1, 0 },
    { "qir", "CX",           SHIM_RET_VOID,    PARAMS_QUBIT_QUBIT,       NPARAMS(PARAMS_QUBIT_QUBIT),   0, 1, 0 },
    { "qir", "CZ",           SHIM_RET_VOID,    PARAMS_QUBIT_QUBIT,       NPARAMS(PARAMS_QUBIT_QUBIT),   0, 1, 0 },
    { "qir", "Swap",         SHIM_RET_VOID,    PARAMS_QUBIT_QUBIT,       NPARAMS(PARAMS_QUBIT_QUBIT),   0, 1, 0 },
    { "qir", "CCX",          SHIM_RET_VOID,    PARAMS_QUBIT_QUBIT_QUBIT, NPARAMS(PARAMS_QUBIT_QUBIT_QUBIT), 0, 1, 0 },
    { "qir", "Mz",           SHIM_RET_VOID,    PARAMS_QUBIT_QRESULT,     NPARAMS(PARAMS_QUBIT_QRESULT), 0, 1, 0 },
    { "qir", "Reset",        SHIM_RET_VOID,    PARAMS_QUBIT,             NPARAMS(PARAMS_QUBIT),         0, 1, 0 },
    { "qir", "ReadResult",   SHIM_RET_BOOL,    PARAMS_QRESULT,           NPARAMS(PARAMS_QRESULT),       0, 1, 0 },
};
#define SHIM_TABLE_COUNT (sizeof(SHIM_TABLE) / sizeof(SHIM_TABLE[0]))

static const ShimSignature* shim_signature_find(const char* package, const char* name) {
    if (!package || !name) return NULL;
    for (size_t i = 0; i < SHIM_TABLE_COUNT; i++) {
        if (strcmp(SHIM_TABLE[i].pkg, package) == 0 && strcmp(SHIM_TABLE[i].name, name) == 0) {
            return &SHIM_TABLE[i];
        }
    }
    return NULL;
}

int shim_signature_is_known_call(const char* package, const char* name) {
    return shim_signature_find(package, name) != NULL;
}

int shim_signature_has_package(const char* package) {
    for (size_t i = 0; package && i < SHIM_TABLE_COUNT; i++) {
        if (strcmp(SHIM_TABLE[i].pkg, package) == 0) { return 1; }
    }
    return 0;
}

int shim_signature_is_non_retaining(const char* package, const char* name) {
    const ShimSignature* row = shim_signature_find(package, name);
    // An unknown pair is not a shim at all, so it gets the conservative answer
    // — the same answer every unaudited row carries.
    return row ? row->non_retaining : 0;
}

int shim_signature_returns_owned_elems(const char* package, const char* name) {
    const ShimSignature* row = shim_signature_find(package, name);
    if (!row) return 0;   // unknown pair: conservative, as above

    // THE RETURN KIND IS A GUARD, NOT A COMMENT. A caller acts on this bit by
    // walking the returned slice's buffer and releasing each element, so a 1 on
    // a row that returns a string would make it walk a `{i8*, i64}` as if it
    // were a slice. Refusing here makes such a row INERT: the only way to get a
    // true is to be a slice-returning row that also spells the bit.
    //
    // SHIM_RET_STRING_SLICE is the only kind that returns a slice of OWNED
    // elements. SHIM_RET_BYTES_RESULT's []byte holds bytes, which own
    // nothing. Another kind must be listed here deliberately, with its own
    // proof — an omission costs reclamation and never safety.
    if (row->ret != SHIM_RET_STRING_SLICE) return 0;

    return row->returns_owned_elems;
}

// Fresh "any" = the empty interface (Go 1.18+ predeclared `any`). Mirrors
// type_checker.c's static type_checker_any_type() exactly (same
// construction, same "fresh Type built on every call is safe" rationale —
// codegen never keys anything off this Type's pointer identity, only its
// empty method list and the vtable's string name) — duplicated rather than
// exposed from type_checker.c because that helper is itself a private,
// file-scoped piece of the AST_INTERFACE_TYPE evaluator, not a general
// public constructor.
static Type* shim_any_type(void) {
    Type* result = type_new(TYPE_INTERFACE);
    if (!result) return NULL;
    result->data.interface.methods = NULL;
    result->data.interface.method_count = 0;
    result->data.interface.name = NULL;
    result->data.interface.is_synthesized = 0;
    result->data.interface.source_concept = NULL;
    return result;
}

static Type* shim_qir_exported_type(TypeChecker* checker, const char* type_name) {
    Package* qir_pkg = type_checker_find_package(checker, "qir");
    if (!qir_pkg || !qir_pkg->exports) {
        return NULL;
    }
    const Variable* tv = scope_lookup_variable(qir_pkg->exports, type_name);
    return tv ? tv->type : NULL;
}

static Type* shim_param_type(TypeChecker* checker, ShimParamKind kind) {
    switch (kind) {
        case SHIM_PARAM_STRING:       return type_checker_get_builtin(checker, TYPE_STRING);
        case SHIM_PARAM_INT64:        return type_checker_get_builtin(checker, TYPE_INT64);
        case SHIM_PARAM_FLOAT64:      return type_checker_get_builtin(checker, TYPE_FLOAT64);
        case SHIM_PARAM_STRING_SLICE: return type_slice(type_checker_get_builtin(checker, TYPE_STRING));
        case SHIM_PARAM_ERROR:        return type_checker_error_type(checker);
        case SHIM_PARAM_QUBIT:        return shim_qir_exported_type(checker, "Qubit");
        case SHIM_PARAM_QRESULT:      return shim_qir_exported_type(checker, "Result");
        case SHIM_PARAM_BYTE_SLICE:   return type_slice(type_checker_get_builtin(checker, TYPE_UINT8));
        case SHIM_PARAM_FLOAT32:      return type_checker_get_builtin(checker, TYPE_FLOAT32);
        case SHIM_PARAM_UINT32:       return type_checker_get_builtin(checker, TYPE_UINT32);
        case SHIM_PARAM_UINT64:       return type_checker_get_builtin(checker, TYPE_UINT64);
    }
    return NULL;
}

// The results (int, error), as declare_function_signature builds them for a function in
// Goo source.
static Type* int_and_error(const TypeChecker* checker) {
    Type* results = type_new(TYPE_STRUCT);
    StructField* fields = xcalloc(2, sizeof(StructField));
    fields[0] = (StructField){ .name = xstrdup("_0"), .type = type_checker_get_builtin(checker, TYPE_INT64) };
    fields[1] = (StructField){ .name = xstrdup("_1"), .type = type_checker_error_type(checker) };
    results->data.struct_type.fields = fields;
    results->data.struct_type.field_count = 2;
    results->data.struct_type.is_result_list = true;
    return results;
}

static Type* shim_ret_type(TypeChecker* checker, ShimRetKind kind) {
    switch (kind) {
        case SHIM_RET_VOID:         return type_checker_get_builtin(checker, TYPE_VOID);
        case SHIM_RET_STRING:       return type_checker_get_builtin(checker, TYPE_STRING);
        case SHIM_RET_FLOAT64:      return type_checker_get_builtin(checker, TYPE_FLOAT64);
        case SHIM_RET_INT32:        return type_checker_get_builtin(checker, TYPE_INT32);
        case SHIM_RET_INT64:        return type_checker_get_builtin(checker, TYPE_INT64);
        case SHIM_RET_FLOAT32:      return type_checker_get_builtin(checker, TYPE_FLOAT32);
        case SHIM_RET_UINT32:       return type_checker_get_builtin(checker, TYPE_UINT32);
        case SHIM_RET_UINT64:       return type_checker_get_builtin(checker, TYPE_UINT64);
        case SHIM_RET_BOOL:         return type_checker_get_builtin(checker, TYPE_BOOL);
        case SHIM_RET_STRING_SLICE: return type_slice(type_checker_get_builtin(checker, TYPE_STRING));
        case SHIM_RET_ERROR:        return type_checker_error_type(checker);
        case SHIM_RET_INT64_ERROR:  return int_and_error(checker);
        case SHIM_RET_QUBIT:        return shim_qir_exported_type(checker, "Qubit");
        case SHIM_RET_QRESULT:      return shim_qir_exported_type(checker, "Result");
        case SHIM_RET_ATOI_RESULT: {
            // strconv.Atoi(string) -> !int: success=int64 ("int"), error=string
            // — identical to the pre-existing checker stub this replaces
            // (expression_checker.c's old strconv.Atoi arm), byte-for-byte.
            Type* int_t = type_checker_get_builtin(checker, TYPE_INT64);
            Type* err_t = type_checker_get_builtin(checker, TYPE_STRING);
            return type_error_union(int_t, err_t);
        }
        case SHIM_RET_STRING_RESULT:
        case SHIM_RET_BYTES_RESULT: {
            // os.ReadLine (P4.8) -> !string, and os.ReadFile -> ![]byte as Go's
            // ReadFile returns, so `data, err := os.ReadFile(p)` ports
            // unchanged. Both carry a string error. One case, one return.
            Type* err_t = type_checker_get_builtin(checker, TYPE_STRING);
            Type* val_t = (kind == SHIM_RET_BYTES_RESULT)
                ? type_slice(type_checker_get_builtin(checker, TYPE_UINT8))
                : type_checker_get_builtin(checker, TYPE_STRING);
            return type_error_union(val_t, err_t);
        }
        case SHIM_RET_F64_RESULT: {
            // far.RecvF64 (M2-B1) -> !float64: success=float64, error=string
            // — same shape as SHIM_RET_ATOI_RESULT above, float64 in place
            // of int64.
            Type* f64_t = type_checker_get_builtin(checker, TYPE_FLOAT64);
            Type* err_t = type_checker_get_builtin(checker, TYPE_STRING);
            return type_error_union(f64_t, err_t);
        }
    }
    return NULL;
}

Type* shim_signature_lookup(TypeChecker* checker, const char* package, const char* name) {
    if (!checker) return NULL;
    const ShimSignature* sig = shim_signature_find(package, name);
    if (!sig) return NULL;

    Type* ret = shim_ret_type(checker, sig->ret);
    if (!ret) return NULL;

    if (sig->param_count == 0 && sig->is_variadic) {
        // Println/Print/Sprint/Sprintln: param_types=NULL, param_count=0,
        // is_variadic=1 — see this function's doc comment in the header for
        // why this needs no separate checking hook.
        Type* fn = type_function(NULL, 0, ret);
        if (fn) fn->data.function.is_variadic = 1;
        return fn;
    }

    // Fixed prefix params, built from the table; a variadic entry appends
    // one more slot: a slice of the empty-interface "any" type, standing in
    // for the unchecked variadic tail (Printf/Sprintf/Errorf).
    const size_t total = sig->param_count + (sig->is_variadic ? 1U : 0U);
    Type** params = xcalloc(sig->param_count + 1U, sizeof(Type*));
    for (size_t i = 0; i < sig->param_count; i++) {
        params[i] = shim_param_type(checker, sig->params[i]);
        if (!params[i]) { free(params); return NULL; }
    }
    if (sig->is_variadic) {
        Type* any_t = shim_any_type();
        Type* any_slice = any_t ? type_slice(any_t) : NULL;
        if (!any_slice) { free(params); return NULL; }
        params[sig->param_count] = any_slice;
    }

    Type* fn = type_function(params, total, ret);
    free(params); // type_function copies the array (types.c: malloc+memcpy)
    if (fn) fn->data.function.is_variadic = sig->is_variadic;
    return fn;
}

// Each symbol is a struct goo_fixed_error of the runtime (include/runtime.h).
static const struct {
    const char* package;
    const char* name;
    const char* symbol;
} ERROR_VALUES[] = {
    { "io", "EOF", "goo_io_eof" },
    { "os", "ErrInvalid", "goo_os_err_invalid" },
    { "os", "ErrPermission", "goo_os_err_permission" },
    { "os", "ErrExist", "goo_os_err_exist" },
    { "os", "ErrNotExist", "goo_os_err_not_exist" },
    { "os", "ErrClosed", "goo_os_err_closed" },
};

const char* shim_error_value_symbol(const char* package, const char* name) {
    if (!package || !name) { return NULL; }
    for (size_t i = 0; i < sizeof(ERROR_VALUES) / sizeof(ERROR_VALUES[0]); i++) {
        if (strcmp(ERROR_VALUES[i].package, package) == 0 && strcmp(ERROR_VALUES[i].name, name) == 0) {
            return ERROR_VALUES[i].symbol;
        }
    }
    return NULL;
}
