/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* HTTP Content-Encoding: gzip and deflate over the existing gui/image/inflate.c decoder. The 36 KB decoder state and the
 * output buffer come from the caller's allocator, never from the stack. */
#ifndef BROWSER_ENCODING_H
#define BROWSER_ENCODING_H

#include "mem.h"

enum { B_ENC_IDENTITY = 0, B_ENC_GZIP, B_ENC_DEFLATE, B_ENC_UNKNOWN };
enum { B_ENC_OK = 0, B_ENC_CORRUPT = -1, B_ENC_TOO_BIG = -2, B_ENC_NOMEM = -3 };

/* Content-Encoding header value ("gzip", "x-gzip", "deflate", "identity", "") to B_ENC_*. */
int b_encoding_parse(const char *value);

/* Decode a body. For B_ENC_IDENTITY the input is copied. gzip: RFC 1952 with CRC-32 and length check (first member only).
 * deflate: zlib-wrapped (Adler-32 checked) or raw, detected from the header. max_out bounds the decoded size (0 = 16 MiB).
 * On success *out is allocated with mem->alloc (free with mem->free) and NUL-terminated one byte past *outn. */
int b_decode_body(const struct b_mem *mem, const uint8_t *in, size_t n, int enc, size_t max_out, uint8_t **out, size_t *outn);

uint32_t b_crc32(uint32_t crc, const uint8_t *p, size_t n);
uint32_t b_adler32(uint32_t adler, const uint8_t *p, size_t n);

#endif
