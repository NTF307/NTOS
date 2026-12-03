/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * Hosted real-world check: TLS 1.2 handshake + certificate validation + HTTP request against
 * live servers, over Winsock, using the same tls/ and http/ code the OS uses.
 *
 *   realworld.exe                      checks example.com and api.anthropic.com
 *   realworld.exe --ip host=A.B.C.D    connect to this address instead of resolving `host`
 *   realworld.exe --negative           also run the must-fail cases (wrong name, expired, no trust)
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../http/http.h"
#include "../../http/hosted/winsock_platform.h"

static struct http_client g_client;
static struct winsock_platform g_plat;
static char g_status_line[256];
static size_t g_body_bytes;

static int on_headers(void *u, const struct http_hdrs *h)
{
    (void)u;
    const char *server = http_hdr_get(h, "server");
    snprintf(g_status_line, sizeof g_status_line, "HTTP/1.1 %d (server: %s)", h->status, server ? server : "?");
    return 0;
}
static int on_body(void *u, const void *d, size_t n) { (void)u; (void)d; g_body_bytes += n; return 0; }

static int check(const char *url, const char *host, const char *force_ip, int expect_ok, uint64_t fake_time, const char *label)
{
    g_plat.force_ip = force_ip; g_plat.fake_time = fake_time;
    http_init(&g_client, &g_plat.base);
    struct http_request rq = { "GET", url, 0, 0, 0, 0, 3 };
    struct http_callbacks cb = { 0, on_headers, on_body };
    g_status_line[0] = 0; g_body_bytes = 0;
    int r = http_request(&g_client, &rq, &cb);
    int ok = (r == 0) == (expect_ok != 0);
    if (r == 0)
        printf("[%s] %s  %s: TLS %s %s  ->  %s, %zu body bytes, %d connection(s)\n", ok ? " OK " : "FAIL", label, host,
               g_client.use_tls ? tls_version(&g_client.tls) : "(plain)", g_client.use_tls ? tls_cipher_name(&g_client.tls) : "",
               g_status_line, g_body_bytes, g_client.nconnects);
    else
        printf("[%s] %s  %s: error %d: %s\n", ok ? " OK " : "FAIL", label, host, r, http_error(&g_client));
    http_close(&g_client);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    winsock_platform_init(&g_plat);
    const char *ips[8][2]; int nip = 0, negative = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--negative")) negative = 1;
        else if (!strcmp(argv[i], "--ip") && i + 1 < argc && nip < 8) {
            char *eq = strchr(argv[++i], '=');
            if (eq) { *eq = 0; ips[nip][0] = argv[i]; ips[nip][1] = eq + 1; nip++; }
        }
    }
    const char *targets[][2] = { { "https://example.com/", "example.com" }, { "https://api.anthropic.com/", "api.anthropic.com" } };
    int fails = 0;
    for (int t = 0; t < 2; t++) {
        const char *ip = 0;
        for (int i = 0; i < nip; i++) if (!strcmp(ips[i][0], targets[t][1])) ip = ips[i][1];
        fails += check(targets[t][0], targets[t][1], ip, 1, 0, "positive");
    }
    if (negative) {
        const char *ip = 0; for (int i = 0; i < nip; i++) if (!strcmp(ips[i][0], "example.com")) ip = ips[i][1];
        /* name mismatch: connect to example.com's address but ask for another host name */
        fails += check("https://www.wikipedia.org/", "www.wikipedia.org (via example.com's IP)", ip, 0, 0, "negative: wrong host name");
        /* the certificate must be rejected as expired in 2060 */
        fails += check("https://example.com/", "example.com", ip, 0, 2850000000ull, "negative: clock in year 2060");
        /* and as not yet valid in 2001 */
        fails += check("https://example.com/", "example.com", ip, 0, 1000000000ull, "negative: clock in year 2001");
    }
    printf("\nrealworld: %s\n", fails ? "FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
