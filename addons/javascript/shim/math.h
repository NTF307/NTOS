/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* just enough libm for QuickJS (js_math.c) */
#ifndef NTOS_JS_MATH_H
#define NTOS_JS_MATH_H
typedef double double_t;
typedef float float_t;
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, x)
long lrint(double);
#define M_PI 3.14159265358979323846
#define M_E 2.7182818284590452354
#define HUGE_VAL (__builtin_huge_val())
#define INFINITY (__builtin_inff())
#define NAN (__builtin_nanf(""))
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
#define fabs(x) __builtin_fabs(x)
#define sqrt(x) __builtin_sqrt(x)
double floor(double), ceil(double), trunc(double), round(double), fmod(double, double), pow(double, double), exp(double), expm1(double),
       log(double), log2(double), log10(double), log1p(double), sin(double), cos(double), tan(double), asin(double), acos(double),
       atan(double), atan2(double, double), sinh(double), cosh(double), tanh(double), asinh(double), acosh(double), atanh(double),
       cbrt(double), hypot(double, double), ldexp(double, int), frexp(double, int *), copysign(double, double), scalbn(double, int), rint(double), nearbyint(double), fmax(double, double), fmin(double, double);
float fabsf(float);
long lround(double);
#endif
