/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS TLS 1.2 client (BearSSL under the hood). Userspace library, freestanding:
 * no malloc, no libc beyond memcpy/memmove/memset/memcmp/strlen. The caller owns the
 * struct tls_conn (about 60 KB; static, stack of a big thread, or mmap'd).
 *
 * Transport, randomness and time come from struct tls_platform, so the same code runs
 * over SYS_SEND/SYS_RECV in NTOS apps and over Winsock in the hosted tests.
 *
 * Security: TLS 1.2 only; ECDHE_{ECDSA,RSA} with AES-GCM (128/256) or ChaCha20-Poly1305;
 * the certificate chain is validated against the compiled-in roots (tls/trust_anchors.c),
 * the validity dates against platform->unix_time(), and the name against `hostname`.
 *
 * Blocking API. One thread per connection; tls_read and tls_write may be called from
 * different threads only if the platform callbacks are safe for that (the engine buffers
 * are bidirectional but the state machine is not locked).
 */
#ifndef NTOS_TLS_H
#define NTOS_TLS_H

#include <stddef.h>
#include <stdint.h>
#include "bearssl.h"

struct tls_platform {
    void *ctx;
    /* Blocking receive: >0 bytes read, 0 = peer closed, <0 = error. */
    int      (*recv)(void *ctx, void *buf, size_t len);
    /* Blocking send: >0 bytes written, <=0 = error. */
    int      (*send)(void *ctx, const void *buf, size_t len);
    /* Wall clock, seconds since 1970-01-01 (SYS_RTC_TIME). Used for certificate validity. */
    uint64_t (*unix_time)(void *ctx);
    /* Fill buf with unpredictable bytes (SYS_RANDOM / BCryptGenRandom). 0 = ok. */
    int      (*random)(void *ctx, void *buf, size_t len);
};

struct tls_conn {
    br_ssl_client_context sc;
    br_x509_minimal_context xc;
    br_sslio_context ioc;
    const struct tls_platform *plat;
    int  io_failed;                 /* transport error / EOF seen by the callbacks */
    int  eof;                       /* transport EOF */
    int  open;
    char errbuf[96];
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
};

/* Handshake. Returns 0 on success, -1 on failure (see tls_error). `hostname` is both the
 * SNI name and the name the certificate must match. */
int  tls_connect(struct tls_conn *c, const struct tls_platform *plat, const char *hostname);
/* Same, with a caller-supplied trust store (tests, private CAs). */
int  tls_connect_anchors(struct tls_conn *c, const struct tls_platform *plat, const char *hostname,
                         const br_x509_trust_anchor *anchors, size_t num_anchors);
/* >0 bytes, 0 = clean close (close_notify or transport EOF after it), -1 = error. */
long tls_read(struct tls_conn *c, void *buf, size_t len);
/* Writes all `len` bytes (and flushes). Returns len, or -1. */
long tls_write(struct tls_conn *c, const void *buf, size_t len);
int  tls_flush(struct tls_conn *c);
/* Sends close_notify. Does not close the transport. */
void tls_close(struct tls_conn *c);
/* Human readable reason for the last failure ("" if none). */
const char *tls_error(const struct tls_conn *c);
/* After a successful handshake: "TLSv1.2" and e.g. "ECDHE-ECDSA-AES128-GCM-SHA256". */
const char *tls_version(const struct tls_conn *c);
const char *tls_cipher_name(const struct tls_conn *c);

#endif
