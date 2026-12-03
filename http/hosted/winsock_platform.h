/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted (Windows) implementation of struct http_platform over Winsock. Test/tool use only. */
#ifndef NTOS_HTTP_WINSOCK_PLATFORM_H
#define NTOS_HTTP_WINSOCK_PLATFORM_H

#include <stdint.h>
#include "../http.h"

/* Extra knobs for the hosted tools. */
struct winsock_platform {
    struct http_platform base;
    /* If set, connect() uses this IPv4 address (dotted) instead of resolving the host name:
     * the TLS name check still uses the URL host. */
    const char *force_ip;
    /* If nonzero, unix_time() returns this instead of the real clock (certificate date tests). */
    uint64_t fake_time;
    int timeout_ms;
};

void winsock_platform_init(struct winsock_platform *p);

#endif
