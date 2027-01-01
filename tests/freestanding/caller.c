// The C half of the freestanding probe: a Linux program with no libc. It calls
// each function of frames.goo, and it supplies the five hooks. HOOK_LENGTH is int64_t.
// The self-test sets it to size_t to show that the probe sees a wrong contract.
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#ifdef HOOK_LENGTH
#define goo_bounds_fail goo_bounds_fail_of_the_contract
#endif
#include "goo_freestanding.h"
#include "linux.h"
#undef goo_bounds_fail
#ifndef HOOK_LENGTH
#define HOOK_LENGTH int64_t
#endif

typedef struct Task {
    uint8_t id;
    uint64_t ticks;
    struct { const char *data; int64_t length; } name;
    struct Task *next;
} Task;

extern uint32_t frames_free;
extern int8_t signed_byte;
extern int8_t level;
extern uint64_t page_size;
extern uint32_t page_mask;
extern int64_t lowest;
extern uint64_t above;
extern int32_t offsets[4];
extern int32_t str;
extern int32_t slice_lit;
void frames_init(void);
uint32_t frame_alloc(void);
bool frame_release(uint32_t addr);
uint32_t primes_sum(void);
uint32_t none_sum(void);
int64_t tables_sum(void);
int32_t bits_own(void);
void devices_init(void);
uint32_t device_read(int32_t index, uint32_t port);
bool low_bit(uint8_t x);
uint32_t primes_part(int32_t low, int32_t high);
void primes_clear(void);
int64_t widths(int8_t a, uint8_t b, int16_t c, uint16_t d, int64_t e);
int8_t low_byte(int32_t x);
uint8_t low_unsigned(int32_t x);
uint32_t low_word(uint64_t x);
bool is_even(int32_t x);
Task *task_setup(uint8_t id, uint64_t ticks);
bool task_older(Task *t, uint64_t than);
uint32_t large_local(int32_t i);
uint32_t bitmap_at(int32_t i);
uint8_t task_id(Task *t);
uint32_t divide(uint32_t a, uint32_t b);
void call_c(int32_t x, uint64_t y);
int64_t results_c(int32_t x);
uint32_t cell_c(void);
uint64_t size_of_c(uint64_t n);
uint64_t size_constant(void);
int32_t triple(int32_t x);
bool same_label(int32_t id);
uint64_t label_size(int32_t id);
int32_t compare_bytes(const uint8_t *a, const uint8_t *b, uint64_t n);
void stop(int32_t code);
#ifdef CALL_SLICE
uint32_t sum(uint32_t *data, int64_t length, int64_t capacity);
#endif

static void text(const char *s) {
    int n = 0;
    while (s[n] != '\0') { n++; }
    (void)sys(SYS_WRITE, 1, s, n);
}

static void hex(uint64_t v) {
    char out[17];
    int i = 16;
    out[i] = '\0';
    do { out[--i] = "0123456789abcdef"[v & 15U]; v >>= 4; } while (v != 0U);
    text(&out[i]);
}

static void show(const char *name, uint64_t v) { text(name); text(" "); hex(v); text("\n"); }

// ---- What frames.goo calls with extern "C" ----

static void signed_show(const char *name, int64_t v) { show(name, (uint64_t)v); }

// The parameters have the small types, and the body prints all 64 bits of each. A
// processor that passes them in registers trusts the caller to extend them.
void c_small(int8_t a, uint8_t b, int16_t c, uint16_t d, bool e);
void c_small(int8_t a, uint8_t b, int16_t c, uint16_t d, bool e) {
    signed_show("c int8", a);
    show("c uint8", b);
    signed_show("c int16", c);
    show("c uint16", d);
    show("c bool", e);
}

void c_wide(int32_t a, uint32_t b, int64_t c, uint32_t *p, const char *s);
void c_wide(int32_t a, uint32_t b, int64_t c, uint32_t *p, const char *s) {
    signed_show("c int32", a);
    show("c uint32", b);
    signed_show("c int64", c);
    show("c pointer", *p);
    text(s); text("\n");
}

// One letter of `kinds` for each argument.
void c_variadic(const char *kinds, ...);
void c_variadic(const char *kinds, ...) {
    va_list args;
    va_start(args, kinds);
    for (; *kinds != '\0'; kinds++) {
        switch (*kinds) {
            case 'i': signed_show("va int", va_arg(args, int)); break;
            case 'u': show("va unsigned", va_arg(args, unsigned)); break;
            case 'l': signed_show("va long long", va_arg(args, long long)); break;
            case 'p': show("va pointer", *va_arg(args, uint32_t *)); break;
            default: text(va_arg(args, const char *)); text("\n"); break;
        }
    }
    va_end(args);
}

int memcmp(const void *a, const void *b, size_t n);
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) { return x[i] - y[i]; }
    }
    return 0;
}

int8_t c_int8(int32_t x);
uint8_t c_uint8(int32_t x);
int16_t c_int16(int32_t x);
uint16_t c_uint16(int32_t x);
bool c_bool(int32_t x);
int32_t c_int32(int32_t x);
uint32_t c_uint32(int32_t x);
int64_t c_int64(int32_t x);
uint32_t *c_cell(void);
size_t c_size(size_t n);
int32_t c_triple(int32_t x);
int8_t c_int8(int32_t x) { return (int8_t)x; }
uint8_t c_uint8(int32_t x) { return (uint8_t)x; }
int16_t c_int16(int32_t x) { return (int16_t)x; }
uint16_t c_uint16(int32_t x) { return (uint16_t)x; }
bool c_bool(int32_t x) { return x < 0; }
int32_t c_int32(int32_t x) { return x; }
uint32_t c_uint32(int32_t x) { return (uint32_t)x; }
int64_t c_int64(int32_t x) { return (int64_t)x * 0x100000000; }
static uint32_t cell = 41;
uint32_t *c_cell(void) { return &cell; }
size_t c_size(size_t n) { return n + 1U; }
int32_t c_triple(int32_t x) { return x * 3; }

// The message of the last goo_panic. `quiet` stops the hook from printing it.
static const char *last_panic;
static bool quiet;

static bool same_text(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) { a++; b++; }
    return *a == *b;
}

// Each hook reports its arguments and goes back to `probe`, because it must not return.
static Mark back;

static const char *base_name(const char *path) {
    const char *base = path;
    for (; *path != '\0'; path++) { if (*path == '/') { base = path + 1; } }
    return base;
}

_Noreturn static void leave(const char *file) {
    if (file != 0) { text(" in "); text(base_name(file)); }
    text("\n");
    go_back(&back);
}

void goo_panic(const char *message) {
    last_panic = message;
    if (quiet) { go_back(&back); }
    text("panic: "); text(message); leave(0);
}
void goo_panic_n(const char *message, int64_t length) {
    text("panic: "); (void)sys(SYS_WRITE, 1, message, (long)length); leave(0);
}
_Noreturn void goo_bounds_fail(HOOK_LENGTH index, HOOK_LENGTH length, const char *file, int32_t line) {
    text("index "); hex((uint64_t)index); text(" of "); hex((uint64_t)length);
    (void)line; leave(sizeof(HOOK_LENGTH) == 8U ? file : 0);
}
void goo_slice_bounds_fail(int64_t low, int64_t high, int64_t max, const char *file, int32_t line) {
    text("slice "); hex((uint64_t)low); text(":"); hex((uint64_t)high); text(" of "); hex((uint64_t)max);
    (void)line; leave(file);
}
void goo_nil_deref_fail(const char *file, int32_t line) { text("nil pointer"); (void)line; leave(file); }

#define probe(call) do { if (set_mark(&back) == 0) { (void)(call); text("no failure: " #call "\n"); } } while (0)

// A size_t of 32 bits cannot hold the value, so the Goo side must panic before the call.
// With 64 bits the value arrives. Either is correct here, and nothing else is.
static bool large_size(void) {
    quiet = true;
    if (set_mark(&back) == 0) {
        const uint64_t result = size_of_c(0x100000000);
        quiet = false;
        return sizeof(size_t) == 8U && result == 0x100000001;
    }
    quiet = false;
    return sizeof(size_t) == 4U && same_text(last_panic, "a size does not fit size_t");
}

_Noreturn void run(void);

_Noreturn void run(void) {
    frames_init();
    show("free", frames_free);
    uint32_t first = frame_alloc();
    uint32_t second = frame_alloc();
    show("first", first);
    show("second", second);
    show("bitmap", bitmap_at(0));
    show("primes", primes_sum());
    show("part", primes_part(1, 3));
    show("none", none_sum());
    signed_show("level", level);
    show("page size", page_size);
    show("page mask", page_mask);
    signed_show("lowest", lowest);
    show("above", above);
    signed_show("offset", offsets[0]);
    signed_show("tables", tables_sum());
    signed_show("tables again", tables_sum());
    show("low bit", low_bit(0xff));
    show("own", (uint64_t)bits_own());
    devices_init();
    show("uart", device_read(0, 5));
    device_read(1, 7);
    show("clock", device_read(1, 7));
    show("release", frame_release(first));
    show("release again", frame_release(first));
    show("free", frames_free);
    show("widths", (uint64_t)widths(-1, 255, -300, 65535, 0x100000000));
    show("low byte", (uint64_t)(int64_t)low_byte(0x7fffff80));
    show("low unsigned", low_unsigned(0x7fffff80));
    // A riscv64 caller trusts that the function extended bit 31 to the upper half.
    show("low word", low_word(0x1234567880000000) == 0x80000000U);
    show("even", is_even(0x7ffffffe));
    show("odd", is_even(0x7fffffff));
    show("variable", (uint64_t)(int64_t)signed_byte);
    show("str", (uint64_t)str);
    show("slice_lit", (uint64_t)slice_lit);
    Task *t = task_setup(3, 0x123456789a);
    show("ticks", t->ticks);
    show("name length", (uint64_t)t->name.length);
    show("next is the first", t->next == t - 3);
    show("older", task_older(t, 0x1234567899));
    show("not older", task_older(t, 0x123456789a));
    call_c(0x7fff7f81, 0x1234567880000001);
    call_c(-2, 7);
    signed_show("results", results_c(-32639));
    show("cell", cell_c());
    show("cell again", cell_c());
    show("size", size_of_c(100));
    show("largest size", size_of_c(0xfffffffe));
    show("constant size", size_constant());
    show("large size", large_size());
    signed_show("triple", triple(-5));
    show("same label", same_label(1));
    show("other label", same_label(2));
    show("label size", label_size(1));
    show("other label size", label_size(2));
    show("equal bytes", (uint64_t)compare_bytes((const uint8_t *)"abc", (const uint8_t *)"abd", 2));
    show("other bytes", compare_bytes((const uint8_t *)"abc", (const uint8_t *)"abd", 3) < 0);
    show("large local", large_local(599));
    show("divide", divide(100, 7));
    probe(bitmap_at(32));
    probe(primes_part(3, 40));
    primes_clear();
    show("cleared", primes_sum());
    probe(task_id(0));
    probe(divide(1, 0));
    probe((stop(1), 0));
#ifdef CALL_SLICE
    show("slice", sum(&first, 1, 1));
#endif
    text("end\n");
    (void)sys(SYS_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
