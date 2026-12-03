/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted GUI tests link http/http.c only for its SSE parser; TLS is never used there. */
#include "../tls/tls.h"

int tls_connect(struct tls_conn *c, const struct tls_platform *plat, const char *hostname) { (void)c; (void)plat; (void)hostname; return -1; }
long tls_read(struct tls_conn *c, void *buf, size_t len) { (void)c; (void)buf; (void)len; return -1; }
long tls_write(struct tls_conn *c, const void *buf, size_t len) { (void)c; (void)buf; (void)len; return -1; }
void tls_close(struct tls_conn *c) { (void)c; }
const char *tls_error(const struct tls_conn *c) { (void)c; return "tls not available in this build"; }
