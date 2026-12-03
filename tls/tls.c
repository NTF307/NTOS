/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* TLS 1.2 client wrapper over BearSSL: see tls.h. */
#include <string.h>
#include "tls.h"
#include "tls_trust.h"

/* Days between 0000-01-01 and 1970-01-01 in BearSSL's day numbering. */
#define DAYS_TO_UNIX_EPOCH 719528u

static int low_read(void *ctx, unsigned char *buf, size_t len)
{
    struct tls_conn *c = ctx;
    int r = c->plat->recv(c->plat->ctx, buf, len);
    if (r == 0) { c->eof = 1; return -1; }
    if (r < 0) { c->io_failed = 1; return -1; }
    return r;
}

static int low_write(void *ctx, const unsigned char *buf, size_t len)
{
    struct tls_conn *c = ctx;
    int r = c->plat->send(c->plat->ctx, buf, len);
    if (r <= 0) { c->io_failed = 1; return -1; }
    return r;
}

static const char *err_name(int e)
{
    switch (e) {
    case BR_ERR_BAD_PARAM: return "bad parameter";
    case BR_ERR_BAD_STATE: return "bad state";
    case BR_ERR_UNSUPPORTED_VERSION: return "unsupported TLS version (server needs TLS 1.3 only?)";
    case BR_ERR_BAD_VERSION: return "bad protocol version";
    case BR_ERR_BAD_LENGTH: return "bad record length";
    case BR_ERR_TOO_LARGE: return "record too large";
    case BR_ERR_BAD_MAC: return "bad record MAC";
    case BR_ERR_NO_RANDOM: return "no random source";
    case BR_ERR_UNKNOWN_TYPE: return "unknown record type";
    case BR_ERR_UNEXPECTED: return "unexpected message";
    case BR_ERR_BAD_CCS: return "bad ChangeCipherSpec";
    case BR_ERR_BAD_ALERT: return "bad alert";
    case BR_ERR_BAD_HANDSHAKE: return "bad handshake message";
    case BR_ERR_OVERSIZED_ID: return "oversized session id";
    case BR_ERR_BAD_CIPHER_SUITE: return "server chose an unsupported cipher suite";
    case BR_ERR_BAD_COMPRESSION: return "bad compression";
    case BR_ERR_BAD_FRAGLEN: return "bad fragment length";
    case BR_ERR_BAD_SECRENEG: return "bad secure renegotiation";
    case BR_ERR_EXTRA_EXTENSION: return "unexpected extension";
    case BR_ERR_BAD_SNI: return "bad SNI";
    case BR_ERR_BAD_HELLO_DONE: return "bad ServerHelloDone";
    case BR_ERR_LIMIT_EXCEEDED: return "limit exceeded";
    case BR_ERR_BAD_FINISHED: return "bad Finished";
    case BR_ERR_RESUME_MISMATCH: return "session resumption mismatch";
    case BR_ERR_INVALID_ALGORITHM: return "invalid signature algorithm";
    case BR_ERR_BAD_SIGNATURE: return "bad server signature";
    case BR_ERR_WRONG_KEY_USAGE: return "wrong key usage";
    case BR_ERR_NO_CLIENT_AUTH: return "no client authentication";
    case BR_ERR_IO: return "I/O error or connection closed without close_notify";
    case BR_ERR_X509_INVALID_VALUE: return "certificate: invalid value";
    case BR_ERR_X509_TRUNCATED: return "certificate: truncated";
    case BR_ERR_X509_EMPTY_CHAIN: return "certificate: empty chain";
    case BR_ERR_X509_INNER_TRUNC: return "certificate: inner truncation";
    case BR_ERR_X509_BAD_TAG_CLASS: return "certificate: bad tag class";
    case BR_ERR_X509_BAD_TAG_VALUE: return "certificate: bad tag value";
    case BR_ERR_X509_INDEFINITE_LENGTH: return "certificate: indefinite length";
    case BR_ERR_X509_EXTRA_ELEMENT: return "certificate: extra element";
    case BR_ERR_X509_UNEXPECTED: return "certificate: unexpected element";
    case BR_ERR_X509_NOT_CONSTRUCTED: return "certificate: not constructed";
    case BR_ERR_X509_NOT_PRIMITIVE: return "certificate: not primitive";
    case BR_ERR_X509_PARTIAL_BYTE: return "certificate: partial byte";
    case BR_ERR_X509_BAD_BOOLEAN: return "certificate: bad boolean";
    case BR_ERR_X509_OVERFLOW: return "certificate: overflow";
    case BR_ERR_X509_BAD_DN: return "certificate: bad distinguished name";
    case BR_ERR_X509_BAD_TIME: return "certificate: bad time";
    case BR_ERR_X509_UNSUPPORTED: return "certificate: unsupported feature";
    case BR_ERR_X509_LIMIT_EXCEEDED: return "certificate: limit exceeded";
    case BR_ERR_X509_BAD_SIGNATURE: return "certificate: bad signature";
    case BR_ERR_X509_TIME_UNKNOWN: return "certificate: current time unknown";
    case BR_ERR_X509_EXPIRED: return "certificate expired or not yet valid";
    case BR_ERR_X509_DN_MISMATCH: return "certificate: issuer/subject name mismatch";
    case BR_ERR_X509_BAD_SERVER_NAME: return "certificate does not match the host name";
    case BR_ERR_X509_CRITICAL_EXTENSION: return "certificate: unsupported critical extension";
    case BR_ERR_X509_NOT_CA: return "certificate: issuer is not a CA";
    case BR_ERR_X509_FORBIDDEN_KEY_USAGE: return "certificate: forbidden key usage";
    case BR_ERR_X509_WEAK_PUBLIC_KEY: return "certificate: weak public key";
    case BR_ERR_X509_NOT_TRUSTED: return "certificate chain does not end in a trusted root";
    default: return 0;
    }
}

static void put_num(char *dst, size_t cap, const char *prefix, int v)
{
    size_t n = strlen(prefix);
    if (n + 12 > cap) n = 0;
    memcpy(dst, prefix, n);
    char tmp[12]; int t = 0; unsigned u = (unsigned)v;
    do { tmp[t++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (t) dst[n++] = tmp[--t];
    dst[n] = 0;
}

static void set_error(struct tls_conn *c, const char *msg)
{
    size_t n = strlen(msg);
    if (n >= sizeof c->errbuf) n = sizeof c->errbuf - 1;
    memcpy(c->errbuf, msg, n);
    c->errbuf[n] = 0;
}

/* Called whenever an operation fails: derive the message from the engine state. */
static void note_failure(struct tls_conn *c)
{
    int e = br_ssl_engine_last_error(&c->sc.eng);
    const char *m;
    if (e == 0) {
        set_error(c, c->io_failed ? "transport error" : c->eof ? "connection closed" : "TLS engine closed");
    } else if (e == BR_ERR_IO && c->io_failed) {
        set_error(c, "transport error");
    } else if (e >= BR_ERR_SEND_FATAL_ALERT && e < BR_ERR_SEND_FATAL_ALERT + 256) {
        put_num(c->errbuf, sizeof c->errbuf, "we sent TLS alert ", e - BR_ERR_SEND_FATAL_ALERT);
    } else if (e >= BR_ERR_RECV_FATAL_ALERT && e < BR_ERR_RECV_FATAL_ALERT + 256) {
        put_num(c->errbuf, sizeof c->errbuf, "server sent TLS alert ", e - BR_ERR_RECV_FATAL_ALERT);
    } else if ((m = err_name(e)) != 0) {
        set_error(c, m);
    } else {
        put_num(c->errbuf, sizeof c->errbuf, "TLS error ", e);
    }
}

int tls_connect_anchors(struct tls_conn *c, const struct tls_platform *plat, const char *hostname,
                        const br_x509_trust_anchor *anchors, size_t num_anchors)
{
    static const uint16_t suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    };
    memset(c, 0, sizeof *c);
    c->plat = plat;
    br_ssl_client_context *cc = &c->sc;
    br_x509_minimal_context *xc = &c->xc;

    br_ssl_client_zero(cc);
    br_ssl_engine_set_versions(&cc->eng, BR_TLS12, BR_TLS12);
    br_x509_minimal_init(xc, &br_sha256_vtable, anchors, num_anchors);
    br_ssl_engine_set_suites(&cc->eng, suites, sizeof suites / sizeof suites[0]);

    /* Public-key code: i31 bignums; P-256 / X25519 fast paths, generic P-384 */
    br_ssl_engine_set_rsavrfy(&cc->eng, &br_rsa_i31_pkcs1_vrfy);
    br_ssl_engine_set_ec(&cc->eng, &br_ec_all_m31);
    br_ssl_engine_set_ecdsa(&cc->eng, &br_ecdsa_i31_vrfy_asn1);
    br_x509_minimal_set_rsa(xc, &br_rsa_i31_pkcs1_vrfy);
    br_x509_minimal_set_ecdsa(xc, &br_ec_all_m31, &br_ecdsa_i31_vrfy_asn1);

    /* Hashes: SHA-256/384 for the PRF and signatures, SHA-512 for chain signatures. */
    br_ssl_engine_set_hash(&cc->eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_hash(&cc->eng, br_sha384_ID, &br_sha384_vtable);
    br_x509_minimal_set_hash(xc, br_sha256_ID, &br_sha256_vtable);
    br_x509_minimal_set_hash(xc, br_sha384_ID, &br_sha384_vtable);
    br_x509_minimal_set_hash(xc, br_sha512_ID, &br_sha512_vtable);
    br_ssl_engine_set_x509(&cc->eng, &xc->vtable);

    br_ssl_engine_set_prf_sha256(&cc->eng, &br_tls12_sha256_prf);
    br_ssl_engine_set_prf_sha384(&cc->eng, &br_tls12_sha384_prf);

    /* Constant-time symmetric crypto (no table lookups indexed by secrets). */
    br_ssl_engine_set_aes_ctr(&cc->eng, &br_aes_ct_ctr_vtable);
    br_ssl_engine_set_ghash(&cc->eng, &br_ghash_ctmul);
    br_ssl_engine_set_gcm(&cc->eng, &br_sslrec_in_gcm_vtable, &br_sslrec_out_gcm_vtable);
    br_ssl_engine_set_chapol(&cc->eng, &br_sslrec_in_chapol_vtable, &br_sslrec_out_chapol_vtable);
    br_ssl_engine_set_chacha20(&cc->eng, &br_chacha20_ct_run);
    br_ssl_engine_set_poly1305(&cc->eng, &br_poly1305_ctmul_run);

    br_ssl_engine_set_buffer(&cc->eng, c->iobuf, sizeof c->iobuf, 1);

    unsigned char seed[48];
    if (!plat->random || plat->random(plat->ctx, seed, sizeof seed) != 0) {
        set_error(c, "no entropy source");
        return -1;
    }
    br_ssl_engine_inject_entropy(&cc->eng, seed, sizeof seed);
    memset(seed, 0, sizeof seed);

    uint64_t now = plat->unix_time ? plat->unix_time(plat->ctx) : 0;
    if (now == 0) { set_error(c, "no wall clock: cannot validate certificate dates"); return -1; }
    br_x509_minimal_set_time(xc, (uint32_t)(DAYS_TO_UNIX_EPOCH + now / 86400), (uint32_t)(now % 86400));

    if (!br_ssl_client_reset(cc, hostname, 0)) { note_failure(c); return -1; }
    br_sslio_init(&c->ioc, &cc->eng, low_read, c, low_write, c);

    /* Drive the handshake to completion by flushing: the engine sends ClientHello, reads
     * the server flight, validates the chain, and returns once application data may flow. */
    if (br_sslio_flush(&c->ioc) < 0) { note_failure(c); return -1; }
    c->open = 1;
    return 0;
}

int tls_connect(struct tls_conn *c, const struct tls_platform *plat, const char *hostname)
{
    return tls_connect_anchors(c, plat, hostname, ntos_tls_anchors, ntos_tls_anchors_num);
}

long tls_write(struct tls_conn *c, const void *buf, size_t len)
{
    if (!c->open) return -1;
    if (len && br_sslio_write_all(&c->ioc, buf, len) < 0) { note_failure(c); c->open = 0; return -1; }
    if (br_sslio_flush(&c->ioc) < 0) { note_failure(c); c->open = 0; return -1; }
    return (long)len;
}

int tls_flush(struct tls_conn *c)
{
    if (!c->open) return -1;
    if (br_sslio_flush(&c->ioc) < 0) { note_failure(c); c->open = 0; return -1; }
    return 0;
}

long tls_read(struct tls_conn *c, void *buf, size_t len)
{
    if (!c->open) return 0;
    int r = br_sslio_read(&c->ioc, buf, len);
    if (r > 0) return r;
    c->open = 0;
    int e = br_ssl_engine_last_error(&c->sc.eng);
    if (e == BR_ERR_OK) return 0;                       /* close_notify */
    if (c->eof && e == BR_ERR_IO) { set_error(c, "connection closed without close_notify"); return 0; }
    note_failure(c);
    return -1;
}

void tls_close(struct tls_conn *c)
{
    if (c->open) br_sslio_close(&c->ioc);
    c->open = 0;
}

const char *tls_error(const struct tls_conn *c) { return c->errbuf; }

const char *tls_version(const struct tls_conn *c)
{
    br_ssl_session_parameters sp;
    br_ssl_engine_get_session_parameters(&c->sc.eng, &sp);
    return sp.version == BR_TLS12 ? "TLSv1.2" : "unknown";
}

const char *tls_cipher_name(const struct tls_conn *c)
{
    br_ssl_session_parameters sp;
    br_ssl_engine_get_session_parameters(&c->sc.eng, &sp);
    switch (sp.cipher_suite) {
    case BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256: return "ECDHE-ECDSA-CHACHA20-POLY1305";
    case BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256:   return "ECDHE-RSA-CHACHA20-POLY1305";
    case BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256:       return "ECDHE-ECDSA-AES128-GCM-SHA256";
    case BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256:         return "ECDHE-RSA-AES128-GCM-SHA256";
    case BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384:       return "ECDHE-ECDSA-AES256-GCM-SHA384";
    case BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384:         return "ECDHE-RSA-AES256-GCM-SHA384";
    default: return "unknown";
    }
}
