// The print functions of the runtime: each byte of the text reaches the descriptor.
//
// Each row runs the print calls in a child process whose stdout is a pipe or a file that the
// row selects, because the functions write to the real stdout.

#include "runtime.h"
#include "../goo_check.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static char g_label[320];
static const char* label(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_label, sizeof g_label, fmt, ap);
    va_end(ap);
    return g_label;
}

static goo_string_t text_of(const char* data, size_t length) {
    return (goo_string_t){ .data = (char*)data, .length = length };
}

// Starts a child that runs `print` with `out` as its stdout. The parent closes `out`.
static pid_t start(void (*print)(void), int out) {
    fflush(NULL);
    const pid_t child = fork();
    if (child == 0) {
        dup2(out, STDOUT_FILENO);
        print();
        exit(0);  // flushes stdout, so text that stays in its buffer shows as a wrong order
    }
    close(out);
    return child;
}

static int exit_status(pid_t child) {
    int status = 0;
    if ((waitpid(child, &status, 0) != child) || !WIFEXITED(status)) { return -1; }
    return WEXITSTATUS(status);
}

static size_t read_all(int fd, char* buf, size_t cap) {
    size_t got = 0;
    for (;;) {
        const ssize_t n = read(fd, buf + got, cap - got);
        if (n <= 0) { return got; }
        got += (size_t)n;
    }
}

static void print_zero_bytes(void) {
    goo_print_string(text_of("a\0b", 3));
    goo_print_string(text_of("\0", 1));
    goo_println_string(text_of("c\0", 2));
    goo_print_string(text_of("0123456789", 3));
    goo_print_string(text_of(NULL, 0));
}

// Text that C code printed, with no flush, comes before the next print of Goo.
static void print_after_stdio(void) {
    printf("one ");
    goo_print_string(text_of("two ", 4));
    printf("three ");
    goo_print("four ");
    printf("five ");
    goo_print_int(-6);
    printf(" ");
    goo_print_uint(UINT64_MAX);
    printf(" ");
    goo_print_bool(1);
    printf(" ");
    goo_print_float(0.5, 64);
    printf(" ");
    goo_println("end");
    goo_println_int(7);
    goo_println_uint(8);
    goo_println_bool(0);
    goo_println_float(0.25);
    goo_println(NULL);
}

enum { LARGE = 1000000 };
static char g_large[LARGE];

static void print_large(void) {
    goo_print_string(text_of(g_large, LARGE));
    goo_print_int(42);
    goo_println("");
}

int main(void) {
    goo_check_expect(4);

    static char got[LARGE + 64];
    int ends[2];

    goo_check_row(0, "a zero byte does not end the text, and the length does (issue #709)");
    {
        goo_check(pipe(ends) == 0, "pipe");
        const pid_t child = start(print_zero_bytes, ends[1]);
        const size_t n = read_all(ends[0], got, sizeof got);
        close(ends[0]);
        const char want[] = "a\0b\0c\0\n012";
        goo_check(n == sizeof want - 1, label("%zu bytes, want %zu", n, sizeof want - 1));
        goo_check(memcmp(got, want, sizeof want - 1) == 0, "the bytes are equal");
        goo_check(exit_status(child) == 0, "the child ended with 0");
    }

    goo_check_row(1, "the order with text of stdio stays");
    {
        goo_check(pipe(ends) == 0, "pipe");
        const pid_t child = start(print_after_stdio, ends[1]);
        const size_t n = read_all(ends[0], got, sizeof got - 1);
        got[n] = '\0';
        close(ends[0]);
        const char want[] = "one two three four five -6 18446744073709551615 true 0.5 end\n"
                            "7\n8\nfalse\n0.25\n\n";
        goo_check(strcmp(got, want) == 0, label("printed \"%s\"", got));
        goo_check(exit_status(child) == 0, "the child ended with 0");
    }

    goo_check_row(2, "a full non-blocking pipe loses no byte");
    {
        for (size_t i = 0; i < LARGE; i++) { g_large[i] = (char)('a' + (i % 26)); }
        goo_check(pipe(ends) == 0, "pipe");
        goo_check(fcntl(ends[1], F_SETFL, O_NONBLOCK) == 0, "O_NONBLOCK");
        const int capacity = fcntl(ends[1], F_GETPIPE_SZ);
        goo_check((capacity > 0) && (capacity < LARGE), label("the pipe holds %d bytes", capacity));
        const pid_t child = start(print_large, ends[1]);
        // The first read waits until the pipe is full, so the child always meets a full pipe.
        // The limit is for a child that lost its text and ended.
        int waiting = 0;
        for (int i = 0; (i < 2000) && (waiting < capacity); i++) {
            usleep(1000);
            goo_check(ioctl(ends[0], FIONREAD, &waiting) == 0, "FIONREAD");
        }
        const size_t n = read_all(ends[0], got, sizeof got);
        close(ends[0]);
        goo_check(n == LARGE + 3, label("%zu bytes, want %d", n, LARGE + 3));
        goo_check(memcmp(got, g_large, LARGE) == 0, "the large text is equal");
        goo_check(memcmp(got + LARGE, "42\n", 3) == 0, "the text after it is equal");
        goo_check(exit_status(child) == 0, "the child ended with 0");
    }

    goo_check_row(3, "a write error does not stop the program, as in Go when it ignores the result");
    {
        const int full = open("/dev/full", O_WRONLY);
        goo_check(full >= 0, "open /dev/full");
        goo_check(exit_status(start(print_large, full)) == 0, "the child ended with 0");
    }

    return goo_check_done("print");
}
