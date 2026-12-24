// What caller.c needs from the processor: a start, a system call, and a jump back from a
// hook, which must not return. The programs run on Linux with no libc: i386 directly, and
// ARM and riscv64 in the user mode of QEMU.
#ifndef LINUX_H
#define LINUX_H

#include <stdint.h>

#if defined(__i386__)

// Linux gives a stack with the alignment 16, and _start has no return address.
__asm__(".globl _start\n_start: andl $-16, %esp\n call run\n");
enum { SYS_WRITE = 4, SYS_EXIT = 1 };

static long sys(long number, long a, const void *b, long c) {
    long result;
    __asm__ volatile("int $0x80" : "=a"(result) : "a"(number), "b"(a), "c"(b), "d"(c) : "memory");
    return result;
}

#elif defined(__arm__)

__asm__(".globl _start\n_start: bl run\n");
enum { SYS_WRITE = 4, SYS_EXIT = 1 };

static long sys(long number, long a, const void *b, long c) {
    register long r7 __asm__("r7") = number;
    register long r0 __asm__("r0") = a;
    register const void *r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory");
    return r0;
}

// The ARM926EJ-S has no divide instruction. A kernel takes these functions from libgcc.
// The second one returns the remainder in r1.
uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b);
uint32_t __aeabi_uidiv(uint32_t a, uint32_t b);

uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b) {
    uint32_t quotient = 0;
    uint32_t rest = 0;
    for (int i = 31; i >= 0; i--) {
        const uint32_t carry = rest >> 31;
        rest = (rest << 1) | ((a >> i) & 1U);
        if ((carry != 0U) || (rest >= b)) {
            rest -= b;
            quotient |= 1U << i;
        }
    }
    return ((uint64_t)rest << 32) | quotient;
}

uint32_t __aeabi_uidiv(uint32_t a, uint32_t b) { return (uint32_t)__aeabi_uidivmod(a, b); }

#elif defined(__riscv) && (__riscv_xlen == 64)

__asm__(".globl _start\n_start: call run\n");
enum { SYS_WRITE = 64, SYS_EXIT = 93 };

static long sys(long number, long a, const void *b, long c) {
    register long a7 __asm__("a7") = number;
    register long a0 __asm__("a0") = a;
    register const void *a1 __asm__("a1") = b;
    register long a2 __asm__("a2") = c;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7), "r"(a1), "r"(a2) : "memory");
    return a0;
}

#else
#error "tests/freestanding/linux.h has no code for this processor"
#endif

#if defined(__riscv)
// clang has no __builtin_setjmp for riscv64.
typedef struct { uint64_t registers[14]; } Mark;
int set_mark(Mark *mark) __attribute__((returns_twice));
_Noreturn void go_back(Mark *mark);
#define EACH(op) op " ra, 0(a0)\n" op " sp, 8(a0)\n" op " s0, 16(a0)\n" op " s1, 24(a0)\n" op " s2, 32(a0)\n" \
    op " s3, 40(a0)\n" op " s4, 48(a0)\n" op " s5, 56(a0)\n" op " s6, 64(a0)\n" op " s7, 72(a0)\n"            \
    op " s8, 80(a0)\n" op " s9, 88(a0)\n" op " s10, 96(a0)\n" op " s11, 104(a0)\n"
__asm__(".globl set_mark\nset_mark:\n" EACH("sd") "li a0, 0\nret\n"
        ".globl go_back\ngo_back:\n" EACH("ld") "li a0, 1\nret\n");
#else
typedef struct { void *registers[5]; } Mark;
#define set_mark(mark) __builtin_setjmp((mark)->registers)
#define go_back(mark) __builtin_longjmp((mark)->registers, 1)
#endif

#endif
