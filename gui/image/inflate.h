/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Streaming DEFLATE decoder (RFC 1951). No allocation: the 32 KB window lives in the
 * caller-provided state. Output is delivered through a sink callback in chunks. */
#ifndef NTOS_GUI_INFLATE_H
#define NTOS_GUI_INFLATE_H

#include <stdint.h>
#include <stddef.h>

struct ntos_inflate;
/* Sink: consume n bytes. Return nonzero to stop decoding (success: enough output). */
typedef int (*ntos_inflate_sink)(void *ctx, const uint8_t *buf, uint32_t n);
/* Refill: supply more input by setting z->p / z->end; return 0 if there is no more. */
typedef int (*ntos_inflate_refill)(struct ntos_inflate *z);

struct huff { uint16_t counts[16]; uint16_t syms[288]; };

struct ntos_inflate {
    const uint8_t *p, *end;
    ntos_inflate_refill refill;
    ntos_inflate_sink sink;
    void *ctx;
    uint32_t bits;
    int nbits;
    int err;            /* nonzero = corrupt / truncated input */
    int stopped;        /* sink asked to stop */
    uint32_t pos, flushed;
    struct huff lit, dist;
    uint8_t win[32768];
};

/* Decode a raw deflate stream (z->p/end set, or via refill). Returns 0 on success
 * (end of stream or sink stop), negative on error. For zlib data call ntos_zlib_skip_header first. */
int ntos_inflate(struct ntos_inflate *z);
/* Reset state for a new stream and set the input. */
void ntos_inflate_init(struct ntos_inflate *z, const uint8_t *p, size_t n, ntos_inflate_refill refill,
                       ntos_inflate_sink sink, void *ctx);
/* Consume the 2-byte zlib header; returns 0 if valid (deflate, no preset dictionary). */
int ntos_zlib_header(struct ntos_inflate *z);

#endif
