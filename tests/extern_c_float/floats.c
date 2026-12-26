// The C half of extern_c_float_probe. The C compiler of the host builds it, so another
// compiler than LLVM selects the registers of each call.
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

// The self-test of the probe gives another type, which the declaration does not have.
#ifndef RATIO
#define RATIO float
#endif

double ten(double a, double b, double c, double d, double e, double f, double g, double h, double i, float j);
double many(int32_t a, double b, int32_t c, double d, int32_t e, double f, int32_t g, double h, int64_t i, double j,
            int32_t k, double l, int32_t m, double n, uint8_t o, float p, int32_t q, double r, int8_t s, float t);
float mixed(int32_t a, float b, int64_t c, double d, const double* e, float f);
RATIO half(RATIO x);
uint64_t bits64(double x);
uint32_t bits32(float x);
double value64(uint64_t bits);
float value32(uint32_t bits);
void fill(double* x, int32_t n, double value);
double weighted(int32_t n, ...);
double cblas_ddot(int32_t n, const double* x, int32_t step_x, const double* y, int32_t step_y);
float cblas_sdot(int32_t n, const float* x, int32_t step_x, const float* y, int32_t step_y);

// More doubles than the registers hold. The weights show an exchange of two arguments.
double ten(double a, double b, double c, double d, double e, double f, double g, double h, double i, float j) {
    return a + 2 * b + 4 * c + 8 * d + 16 * e + 32 * f + 64 * g + 128 * h + 256 * i + 512 * (double)j;
}

// Both register files overflow, and small integers lie between floats on the stack.
double many(int32_t a, double b, int32_t c, double d, int32_t e, double f, int32_t g, double h, int64_t i, double j,
            int32_t k, double l, int32_t m, double n, uint8_t o, float p, int32_t q, double r, int8_t s, float t) {
    const double integers = a + 3.0 * c + 9.0 * e + 27.0 * g + 81.0 * (double)i + 243.0 * k + 729.0 * m + 2187.0 * o +
                            6561.0 * q + 19683.0 * s;
    const double floats = b + 2 * d + 4 * f + 8 * h + 16 * j + 32 * l + 64 * n + 128 * (double)p + 256 * r + 512 * (double)t;
    return integers * 4096 + floats;
}

float mixed(int32_t a, float b, int64_t c, double d, const double* e, float f) {
    return (float)(a + 10 * (double)b + 100 * (double)c + 1000 * d + 10000 * *e + 100000 * (double)f);
}

RATIO half(RATIO x) { return x / 2; }

uint64_t bits64(double x) {
    uint64_t bits;
    memcpy(&bits, &x, sizeof(bits));
    return bits;
}

uint32_t bits32(float x) {
    uint32_t bits;
    memcpy(&bits, &x, sizeof(bits));
    return bits;
}

double value64(uint64_t bits) {
    double x;
    memcpy(&x, &bits, sizeof(x));
    return x;
}

float value32(uint32_t bits) {
    float x;
    memcpy(&x, &bits, sizeof(x));
    return x;
}

void fill(double* x, int32_t n, double value) {
    for (int32_t i = 0; i < n; i++) {
        x[i] = value;
    }
}

// C reads each float of a variable part as a double.
double weighted(int32_t n, ...) {
    va_list values;
    double sum = 0;
    va_start(values, n);
    for (int32_t i = 1; i <= n; i++) {
        sum += i * va_arg(values, double);
    }
    va_end(values);
    return sum;
}

// The signatures of BLAS, for positive steps.
double cblas_ddot(int32_t n, const double* x, int32_t step_x, const double* y, int32_t step_y) {
    double sum = 0;
    for (int32_t i = 0; i < n; i++) {
        sum += x[(int64_t)i * step_x] * y[(int64_t)i * step_y];
    }
    return sum;
}

float cblas_sdot(int32_t n, const float* x, int32_t step_x, const float* y, int32_t step_y) {
    float sum = 0;
    for (int32_t i = 0; i < n; i++) {
        sum += x[(int64_t)i * step_x] * y[(int64_t)i * step_y];
    }
    return sum;
}
