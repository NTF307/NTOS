/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* fetch [-o file] [-q] <url>: HTTP/1.1 and HTTPS (TLS 1.2) GET. Prints the status line and response headers,
 * saves the body to a file (default: last path segment, else index.html, in the current directory) and
 * ends with "fetch: saved <n> bytes to <file> crc32=<hex>". Waits up to 20 s for the network to come up. */
#include <ntos.h>
#include <ntos_net.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static struct http_client client;       /* ~65 KB: static, not on the 128 KiB stack */

struct ctx { int fd; uint64_t bytes; uint32_t crc; int quiet; int werr; };

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

static int on_headers(void *u, const struct http_hdrs *h)
{
    struct ctx *c = u;
    if (c->quiet) return 0;
    printf("HTTP %d\n", h->status);
    for (int i = 0; i < h->count; i++) printf("%s: %s\n", h->h[i].name, h->h[i].value);
    printf("\n");
    return 0;
}

static int on_body(void *u, const void *data, size_t len)
{
    struct ctx *c = u;
    c->bytes += len;
    c->crc = crc32_update(c->crc, data, len);
    const uint8_t *p = data;
    while (len) {
        long n = sys_write(c->fd, p, len);
        if (n <= 0) { c->werr = 1; return 1; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int wait_for_network(void)
{
    for (int i = 0; i < 200; i++) {
        struct ntos_net_info ni;
        if (sys_net_info(&ni) == 0 && ni.configured) return 0;
        sys_sleep_ms(100);
    }
    return -1;
}

int fetch_main(int argc, char **argv)
{
    const char *url = 0, *out = 0;
    int quiet = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-q")) quiet = 1;
        else url = argv[i];
    }
    if (!url) { printf("usage: fetch [-o file] [-q] <http[s]://host[:port]/path>\n"); return 2; }
    char name[96];
    if (!out) {
        const char *s = strrchr(url, '/');
        if (s && s[1] && !strchr(s + 1, '?') && s > url + 8 - 1 && strncmp(s - 1, "//", 2) != 0) snprintf(name, sizeof name, "%s", s + 1);
        else snprintf(name, sizeof name, "index.html");
        out = name;
    }
    if (wait_for_network() < 0) {
        printf("fetch: network is not configured\n");
        sys_debug_log("NTOS: fetch FAIL no network");
        return 1;
    }
    struct ctx c = { sys_open(out, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC), 0, 0, quiet, 0 };
    if (c.fd < 0) { printf("fetch: cannot create %s (%d)\n", out, c.fd); return 1; }
    http_init(&client, ntos_http_platform());
    struct http_request rq = { "GET", url, 0, 0, 0, 0, 0 };
    struct http_callbacks cb = { &c, on_headers, on_body };
    int rc = http_request(&client, &rq, &cb);
    sys_close(c.fd);
    char msg[160];
    if (rc != HTTP_OK || c.werr) {
        printf("fetch: failed (%d): %s\n", rc, http_error(&client) ? http_error(&client) : "");
        snprintf(msg, sizeof msg, "NTOS: fetch FAIL rc=%d %s", rc, http_error(&client) ? http_error(&client) : "");
        sys_debug_log(msg);
        return 1;
    }
    printf("fetch: saved %llu bytes to %s crc32=%08x\n", (unsigned long long)c.bytes, out, c.crc);
    snprintf(msg, sizeof msg, "NTOS: fetch ok status=%d bytes=%llu crc32=%08x", client.status, (unsigned long long)c.bytes, c.crc);
    sys_debug_log(msg);
    http_close(&client);
    return 0;
}
