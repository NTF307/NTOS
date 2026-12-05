/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_JS_FENV_H
#define NTOS_JS_FENV_H
#define FE_INEXACT 0
#define FE_INVALID 0
#define FE_DIVBYZERO 0
#define FE_OVERFLOW 0
#define FE_UNDERFLOW 0
#define FE_ALL_EXCEPT 0
static inline int feclearexcept(int e) { (void)e; return 0; }
static inline int fetestexcept(int e) { (void)e; return 0; }
static inline int feraiseexcept(int e) { (void)e; return 0; }
static inline int fegetround(void) { return 0; }
#define FE_TONEAREST 0
#endif
