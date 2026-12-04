#ifndef QJS_MATH_H
#define QJS_MATH_H
#include <stdint.h>
typedef double double_t;
typedef float float_t;
#define FLT_EVAL_METHOD 0
#define HUGE_VAL (1.0/0.0)
#define HUGE_VALF (1.0f/0.0f)
#define INFINITY (1.0/0.0)
#define NAN (0.0/0.0)
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#define M_E 2.7182818284590452354
#define M_PI 3.14159265358979323846
#define M_PI_2 1.57079632679489661923
#define M_PI_4 0.78539816339744830962
#define M_1_PI 0.31830988618379067154
#define M_2_PI 0.63661977236758134308
#define M_SQRT2 1.41421356237309504880
#define M_SQRT1_2 0.70710678118654752440
#define MATH_ERRNO 1
#define MATH_ERREXCEPT 2
#define math_errhandling MATH_ERRNO
static inline int __qjs_fpclassify(double x) {
    union { double f; uint64_t i; } u = { x };
    int e = (int)((u.i >> 52) & 0x7ff);
    if (e == 0x7ff) return (u.i & 0xfffffffffffffULL) ? FP_NAN : FP_INFINITE;
    if (e == 0) return (u.i & 0xfffffffffffffULL) ? FP_SUBNORMAL : FP_ZERO;
    return FP_NORMAL;
}
static inline int __qjs_fpclassifyf(float x) {
    union { float f; uint32_t i; } u = { x };
    int e = (int)((u.i >> 23) & 0xff);
    if (e == 0xff) return (u.i & 0x7fffffU) ? FP_NAN : FP_INFINITE;
    if (e == 0) return (u.i & 0x7fffffU) ? FP_SUBNORMAL : FP_ZERO;
    return FP_NORMAL;
}
#define fpclassify(x) __qjs_fpclassify(x)
#define isnan(x) (__qjs_fpclassify(x) == FP_NAN)
#define isinf(x) (__qjs_fpclassify(x) == FP_INFINITE)
#define isfinite(x) (__qjs_fpclassify(x) == FP_NORMAL || __qjs_fpclassify(x) == FP_SUBNORMAL || __qjs_fpclassify(x) == FP_ZERO)
#define isnormal(x) (__qjs_fpclassify(x) == FP_NORMAL)
#define signbit(x) ((int)((union { double f; uint64_t i; }){x}.i >> 63))
double fabs(double x); float fabsf(float x);
double floor(double x); float floorf(float x);
double ceil(double x); float ceilf(float x);
double round(double x); float roundf(float x);
double trunc(double x); float truncf(float x);
double rint(double x); float rintf(float x);
double nearbyint(double x);
double exp(double x); float expf(float x);
double expm1(double x); float expm1f(float x);
double exp2(double x);
double log(double x); float logf(float x);
double log1p(double x); float log1pf(float x);
double log2(double x); float log2f(float x);
double log10(double x); float log10f(float x);
double pow(double x, double y); float powf(float x, float y);
double sqrt(double x); float sqrtf(float x);
double cbrt(double x);
double hypot(double x, double y); float hypotf(float x, float y);
double sin(double x); float sinf(float x);
double cos(double x); float cosf(float x);
double tan(double x); float tanf(float x);
double asin(double x); float asinf(float x);
double acos(double x); float acosf(float x);
double atan(double x); float atanf(float x);
double atan2(double y, double x); float atan2f(float y, float x);
double sinh(double x); float sinhf(float x);
double cosh(double x); float coshf(float x);
double tanh(double x); float tanhf(float x);
double asinh(double x);
double acosh(double x);
double atanh(double x);
double fmod(double x, double y); float fmodf(float x, float y);
double remainder(double x, double y);
double ldexp(double x, int e); float ldexpf(float x, int e);
double frexp(double x, int *e); float frexpf(float x, int *e);
double modf(double x, double *ip); float modff(float x, float *ip);
double copysign(double x, double y); float copysignf(float x, float y);
double scalbn(double x, int n);
double nextafter(double x, double y);
double fmax(double x, double y);
double fmin(double x, double y);
long lrint(double x);
long long llrint(double x);
long lround(double x);
long long llround(double x);
#endif
