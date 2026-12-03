/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS freestanding <string.h>: only what the kernel/loaders need.
 * Standard names and signatures, so portable code also builds against a
 * hosted libc (hosted builds simply do not use -Ilib/include). */
#ifndef NTOS_LIB_STRING_H
#define NTOS_LIB_STRING_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void  *memcpy(void *dst, const void *src, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
void  *memset(void *dst, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *dst, const char *src);
size_t strnlen(const char *s, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strncpy(char *dst, const char *src, size_t n);
char  *strcat(char *dst, const char *src);
char  *strncat(char *dst, const char *src, size_t n);
void  *memchr(const void *p, int c, size_t n);
char  *strstr(const char *h, const char *n);

#ifdef __cplusplus
}
#endif
#endif
