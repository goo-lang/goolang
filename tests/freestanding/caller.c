// The C half of the freestanding probe: a program for i386 Linux with no libc. It calls
// each function of frames.goo, and it supplies the five hooks. HOOK_LENGTH is int64_t.
// The self-test sets it to size_t to show that the probe sees a wrong contract.
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#ifdef HOOK_LENGTH
#define goo_bounds_fail goo_bounds_fail_of_the_contract
#endif
#include "goo_freestanding.h"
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
extern int32_t str;
extern int32_t slice_lit;
void frames_init(void);
uint32_t frame_alloc(void);
bool frame_release(uint32_t addr);
uint32_t primes_sum(void);
uint32_t none_sum(void);
int32_t bits_own(void);
void devices_init(void);
uint32_t device_read(int32_t index, uint32_t port);
bool low_bit(uint8_t x);
uint32_t primes_part(int32_t low, int32_t high);
void primes_clear(void);
int64_t widths(int8_t a, uint8_t b, int16_t c, uint16_t d, int64_t e);
int8_t low_byte(int32_t x);
uint8_t low_unsigned(int32_t x);
bool is_even(int32_t x);
Task *task_setup(uint8_t id, uint64_t ticks);
bool task_older(Task *t, uint64_t than);
uint32_t large_local(int32_t i);
uint32_t bitmap_at(int32_t i);
uint8_t task_id(Task *t);
uint32_t divide(uint32_t a, uint32_t b);
void stop(int32_t code);
#ifdef CALL_SLICE
uint32_t sum(uint32_t *data, int64_t length, int64_t capacity);
#endif

static int sys(int number, int a, const void *b, int c) {
    int result;
    __asm__ volatile("int $0x80" : "=a"(result) : "a"(number), "b"(a), "c"(b), "d"(c) : "memory");
    return result;
}

static void text(const char *s) {
    int n = 0;
    while (s[n] != '\0') { n++; }
    (void)sys(4, 1, s, n);
}

static void hex(uint64_t v) {
    char out[17];
    int i = 16;
    out[i] = '\0';
    do { out[--i] = "0123456789abcdef"[v & 15U]; v >>= 4; } while (v != 0U);
    text(&out[i]);
}

static void show(const char *name, uint64_t v) { text(name); text(" "); hex(v); text("\n"); }

// Each hook reports its arguments and goes back to `probe`, because it must not return.
static void *back[5];

static const char *base_name(const char *path) {
    const char *base = path;
    for (; *path != '\0'; path++) { if (*path == '/') { base = path + 1; } }
    return base;
}

_Noreturn static void leave(const char *file) {
    if (file != 0) { text(" in "); text(base_name(file)); }
    text("\n");
    __builtin_longjmp(back, 1);
}

void goo_panic(const char *message) { text("panic: "); text(message); leave(0); }
void goo_panic_n(const char *message, int64_t length) {
    text("panic: "); (void)sys(4, 1, message, (int)length); leave(0);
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

#define probe(call) do { if (__builtin_setjmp(back) == 0) { (void)(call); text("no failure: " #call "\n"); } } while (0)

static void run(void) {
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
}

_Noreturn void _start(void) {
    // Linux gives a stack with the alignment 16, and _start has no return address.
    __asm__ volatile("andl $-16, %%esp" ::: "memory");
    run();
    (void)sys(1, 0, 0, 0);
    __builtin_unreachable();
}
