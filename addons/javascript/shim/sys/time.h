/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_JS_SYS_TIME_H
#define NTOS_JS_SYS_TIME_H
#include <time.h>
struct timeval { time_t tv_sec; long tv_usec; };
int gettimeofday(struct timeval *tv, void *tz);
#endif
