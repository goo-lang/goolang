#include "src/codegen/no_heap.h"
#include "src/codegen/extern_symbols.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    LLVMValueRef function;
    const char* name;  // borrowed from the declaration
    Position pos;
} MarkedFunction;

struct NoHeapFunctions {
    MarkedFunction* items;
    size_t count;
    size_t capacity;
};

// The functions of the runtime that never allocate and never release. tools/no_heap_list.py
// reads this list, and follows each of them in the object code of the runtime.
static const char* const k_no_heap[] = {
    "goo_error_is", "goo_error_message", "goo_error_unwrap", "goo_hash_bytes", "goo_hash_word",
    "goo_iface_convert", "goo_map_len_sv", "goo_math_abs", "goo_math_cos", "goo_math_exp",
    "goo_math_log", "goo_math_pow", "goo_math_sin", "goo_math_sqrt", "goo_os_args_init",
    "goo_slice_copy_raw", "goo_string_cmp", "goo_string_eq", "goo_time_unix_ns", "goo_utf8_decode",
    "memcmp",
};

// These end the program, so what they do with the heap has no effect on the function.
static const char* const k_ends_program[] = {
    "goo_bounds_fail", "goo_exit", "goo_nil_deref_fail", "goo_panic", "goo_panic_iface_conversion",
    "goo_panic_iface_notimpl", "goo_panic_makeslice_cap", "goo_panic_makeslice_len", "goo_panic_n",
    "goo_slice_bounds_fail",
};

// Why a function of the runtime uses the heap, in the words of the program. A prefix is
// sufficient, and the first row that fits counts.
static const struct {
    const char* prefix;
    const char* reason;
} k_reasons[] = {
    {"goo_alloc", "a value is on the heap"},
    {"goo_arena_", "an arena allocates"},
    {"goo_defer_", "the compiler cannot follow the calls of a defer"},
    {"goo_free", "it releases memory"},
    {"goo_go", "a goroutine needs a stack from the heap"},
    {"goo_make_chan", "a new channel allocates"},
    {"goo_map_new", "a new map allocates"},
    {"goo_map_set", "a write to a map can allocate"},
    {"goo_release", "it releases memory"},
    {"goo_slice_alloc", "a new slice allocates"},
    {"goo_slice_append", "append can allocate"},
    {"goo_string_concat", "+ on two strings allocates"},
};

// ---- The notes, written while codegen emits a marked function ----

static const char k_line_note[] = "goo.noheap.line";
static const char k_local_note[] = "goo.noheap.local";

static unsigned note_kind(const CodeGenerator* codegen, const char* note) {
    return LLVMGetMDKindIDInContext(codegen->context, note, (unsigned)strlen(note));
}

static bool is_marked_function(const CodeGenerator* codegen) {
    const struct NoHeapFunctions* marked = codegen->no_heap;
    // The last one is sufficient: codegen ends one named function before it starts the next.
    return marked && (marked->items[marked->count - 1U].function == codegen->current_function);
}

// The marked functions of this program, empty at the first call.
static struct NoHeapFunctions* marked_functions(CodeGenerator* codegen) {
    if (!codegen->no_heap) { codegen->no_heap = xcalloc(1, sizeof(struct NoHeapFunctions)); }
    return codegen->no_heap;
}

void no_heap_mark_function(CodeGenerator* codegen, const FuncDeclNode* decl) {
    struct NoHeapFunctions* marked = marked_functions(codegen);
    if (marked->count == marked->capacity) {
        marked->capacity = marked->capacity ? (marked->capacity * 2U) : 8U;
        marked->items = xrealloc(marked->items, marked->capacity * sizeof(*marked->items));
    }
    marked->items[marked->count] = (MarkedFunction){codegen->current_function, decl->name, decl->base.pos};
    marked->count++;
}

void no_heap_note_position(CodeGenerator* codegen, Position pos) {
    if (!is_marked_function(codegen)) { return; }
    const unsigned kind = note_kind(codegen, k_line_note);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMMetadataRef parts[] = {LLVMValueAsMetadata(LLVMConstInt(i32, (unsigned)pos.line, 0)),
                               LLVMValueAsMetadata(LLVMConstInt(i32, (unsigned)pos.column, 0))};
    LLVMValueRef note = LLVMMetadataAsValue(codegen->context, LLVMMDNodeInContext2(codegen->context, parts, 2));
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(codegen->current_function); block;
         block = LLVMGetNextBasicBlock(block)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(block); i; i = LLVMGetNextInstruction(i)) {
            if (LLVMIsACallInst(i) && !LLVMGetMetadata(i, kind)) { LLVMSetMetadata(i, kind, note); }
        }
    }
}

void no_heap_note_local(CodeGenerator* codegen, LLVMValueRef allocation, const char* name) {
    if (!is_marked_function(codegen) || !LLVMIsACallInst(allocation)) { return; }
    LLVMMetadataRef text = LLVMMDStringInContext2(codegen->context, name, strlen(name));
    LLVMSetMetadata(allocation, note_kind(codegen, k_local_note),
                    LLVMMetadataAsValue(codegen->context, LLVMMDNodeInContext2(codegen->context, &text, 1)));
}

void no_heap_free(CodeGenerator* codegen) {
    if (codegen->no_heap) { free(codegen->no_heap->items); }
    free(codegen->no_heap);
    codegen->no_heap = NULL;
}

// ---- The proof ----

typedef struct {
    const CodeGenerator* codegen;
    LLVMValueRef* clean;  // functions that were read to their end, or are being read
    size_t clean_count;
    size_t clean_capacity;
    char why[512];        // after a failure: the calls on the way, and the reason
} Proof;

static bool is_in(const char* const* names, size_t count, const char* name) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(names[i], name) == 0) { return true; }
    }
    return false;
}

// Writes the name that the program uses for a symbol: goo_main.f is f, Ring__push is Ring.push.
static void write_name(char* out, size_t size, const char* symbol) {
    static const char* const prefixes[] = {"goo_main.", "goo_pkg__"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (strncmp(symbol, prefixes[i], strlen(prefixes[i])) == 0) { symbol += strlen(prefixes[i]); }
    }
    size_t n = 0;
    while (*symbol && ((n + 1U) < size)) {
        const bool separator = (symbol[0] == '_') && (symbol[1] == '_') && (n > 0U) && symbol[2];
        out[n++] = separator ? '.' : *symbol;
        symbol += separator ? 2 : 1;
    }
    out[n] = '\0';
}

static void explain_declaration(Proof* proof, LLVMValueRef call, const char* symbol) {
    LLVMValueRef local = LLVMGetMetadata(call, note_kind(proof->codegen, k_local_note));
    if (local) {
        LLVMValueRef name = NULL;
        LLVMGetMDNodeOperands(local, &name);
        unsigned length = 0;
        const char* text = LLVMGetMDString(name, &length);
        (void)snprintf(proof->why, sizeof(proof->why),
                       "'%.*s' is on the heap, because the compiler cannot prove that it stays in the function",
                       (int)length, text);
        return;
    }
    if (codegen_is_extern_name(proof->codegen, symbol)) {
        (void)snprintf(proof->why, sizeof(proof->why), "the compiler cannot see what the C function %s does", symbol);
        return;
    }
    for (size_t i = 0; i < sizeof(k_reasons) / sizeof(k_reasons[0]); i++) {
        if (strncmp(symbol, k_reasons[i].prefix, strlen(k_reasons[i].prefix)) == 0) {
            (void)snprintf(proof->why, sizeof(proof->why), "%s", k_reasons[i].reason);
            return;
        }
    }
    (void)snprintf(proof->why, sizeof(proof->why),
                   "the runtime function %s is not in the list of functions that use no heap", symbol);
}

static bool is_clean_function(Proof* proof, LLVMValueRef function);

static bool is_clean_call(Proof* proof, LLVMValueRef call) {
    LLVMValueRef callee = LLVMGetCalledValue(call);
    if (!LLVMIsAFunction(callee)) {
        (void)snprintf(proof->why, sizeof(proof->why),
                       "the compiler cannot follow a call of a function value or of an interface method");
        return false;
    }
    if (LLVMGetIntrinsicID(callee) != 0U) { return true; }
    size_t length = 0;
    const char* symbol = LLVMGetValueName2(callee, &length);
    if (LLVMIsDeclaration(callee)) {
        // A C function can have the name of a runtime function, and then it is a C function.
        const bool listed = is_in(k_no_heap, sizeof(k_no_heap) / sizeof(k_no_heap[0]), symbol) ||
                            is_in(k_ends_program, sizeof(k_ends_program) / sizeof(k_ends_program[0]), symbol);
        if (listed && !codegen_is_extern_name(proof->codegen, symbol)) { return true; }
        explain_declaration(proof, call, symbol);
        return false;
    }
    if (is_clean_function(proof, callee)) { return true; }

    // The reason of the callee stands after the first name: "it calls f, which calls g, where R".
    char name[128];
    write_name(name, sizeof(name), symbol);
    char rest[sizeof(proof->why)];
    memcpy(rest, proof->why, sizeof(rest));
    static const char k_calls[] = "it calls ";
    const bool chain = strncmp(rest, k_calls, strlen(k_calls)) == 0;
    (void)snprintf(proof->why, sizeof(proof->why), "%s%s, %s%.300s", k_calls, name,
                   chain ? "which calls " : "where ", chain ? (rest + strlen(k_calls)) : rest);
    return false;
}

static bool is_clean_function(Proof* proof, LLVMValueRef function) {
    for (size_t i = 0; i < proof->clean_count; i++) {
        if (proof->clean[i] == function) { return true; }
    }
    const size_t before = proof->clean_count;
    if (proof->clean_count == proof->clean_capacity) {
        proof->clean_capacity = proof->clean_capacity ? (proof->clean_capacity * 2U) : 32U;
        proof->clean = xrealloc(proof->clean, proof->clean_capacity * sizeof(LLVMValueRef));
    }
    proof->clean[proof->clean_count++] = function;  // now, so that a recursive function ends
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block; block = LLVMGetNextBasicBlock(block)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(block); i; i = LLVMGetNextInstruction(i)) {
            if (LLVMIsACallInst(i) && !is_clean_call(proof, i)) {
                // A function that was read after this one can be clean only because this one was
                // believed to be clean.
                proof->clean_count = before;
                return false;
            }
        }
    }
    return true;
}

static Position call_position(const CodeGenerator* codegen, LLVMValueRef call, const MarkedFunction* marked) {
    Position pos = marked->pos;
    LLVMValueRef note = LLVMGetMetadata(call, note_kind(codegen, k_line_note));
    if (note) {
        LLVMValueRef parts[2] = {NULL, NULL};
        LLVMGetMDNodeOperands(note, parts);
        pos.line = (int)LLVMConstIntGetZExtValue(parts[0]);
        pos.column = (int)LLVMConstIntGetZExtValue(parts[1]);
    }
    return pos;
}

// Reads the calls of one marked function, with an error for each statement that can use the heap.
static bool check_marked(CodeGenerator* codegen, Proof* proof, const MarkedFunction* marked) {
    bool ok = true;
    Position last = {0};
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(marked->function); block;
         block = LLVMGetNextBasicBlock(block)) {
        for (LLVMValueRef i = LLVMGetFirstInstruction(block); i; i = LLVMGetNextInstruction(i)) {
            if (!LLVMIsACallInst(i) || is_clean_call(proof, i)) { continue; }
            const Position pos = call_position(codegen, i, marked);
            const bool same_statement = !ok && (pos.line == last.line) && (pos.column == last.column);
            if (!same_statement) {
                codegen_error(codegen, pos, "'%s' is marked //goo:noheap, but %s", marked->name, proof->why);
            }
            last = pos;
            ok = false;
        }
    }
    return ok;
}

bool no_heap_check(CodeGenerator* codegen) {
    const struct NoHeapFunctions* marked = codegen->no_heap;
    if (!marked) { return true; }
    Proof proof = {.codegen = codegen};
    bool ok = true;
    for (size_t i = 0; i < marked->count; i++) {
        ok = check_marked(codegen, &proof, &marked->items[i]) && ok;
    }
    free(proof.clean);
    return ok;
}
