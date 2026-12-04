/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Text form of a network configuration, as kept in /config/network.conf and typed after `ifconfig`:
 *     dhcp
 *     static IP[/LEN] [GATEWAY [DNS [DNS2]]]        (LEN defaults to 24)
 * Shared by init (applies it at boot), the shell and Settings; portable (host-tested). */
#include <string.h>
#include "include/netconf.h"

static const char *skip_ws(const char *s) { while (*s == ' ' || *s == '\t') s++; return s; }

/* one dotted quad at s; *end gets the first character after it. 0 on success. */
static int quad(const char *s, const char **end, uint32_t *ip_be)
{
    uint8_t b[4];
    for (int i = 0; i < 4; i++) {
        unsigned v = 0, n = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s++ - '0'); if (++n > 3 || v > 255) return -1; }
        if (!n || (i < 3 && *s++ != '.')) return -1;
        b[i] = (uint8_t)v;
    }
    memcpy(ip_be, b, 4);
    *end = s;
    return 0;
}

static int word_end(char c) { return c == 0 || c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

int ntos_netconf_parse(const char *s, struct ntos_net_config *c)
{
    memset(c, 0, sizeof *c);
    s = skip_ws(s);
    if (!strncmp(s, "dhcp", 4) && word_end(s[4])) { c->mode = NTOS_NET_DHCP; return 0; }
    if (strncmp(s, "static", 6) || !word_end(s[6])) return -NTOS_EINVAL;
    s = skip_ws(s + 6);
    const char *e;
    if (quad(s, &e, &c->ip_be)) return -NTOS_EINVAL;
    unsigned len = 24;
    if (*e == '/') {
        len = 0;
        e++;
        if (*e < '0' || *e > '9') return -NTOS_EINVAL;
        while (*e >= '0' && *e <= '9') { len = len * 10 + (unsigned)(*e++ - '0'); if (len > 32) return -NTOS_EINVAL; }
        if (len < 1) return -NTOS_EINVAL;
    }
    if (!word_end(*e)) return -NTOS_EINVAL;
    c->mask_be = __builtin_bswap32(len == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> len));
    uint32_t *more[3] = { &c->gateway_be, &c->dns_be[0], &c->dns_be[1] };
    for (int i = 0; i < 3; i++) {
        s = skip_ws(e);
        if (word_end(*s)) break;
        if (quad(s, &e, more[i]) || !word_end(*e)) return -NTOS_EINVAL;
    }
    s = skip_ws(e);
    if (*s && *s != '\n' && *s != '\r') return -NTOS_EINVAL;
    c->mode = NTOS_NET_STATIC;
    return 0;
}

static char *put_quad(char *o, uint32_t ip_be)
{
    const uint8_t *b = (const uint8_t *)&ip_be;
    for (int i = 0; i < 4; i++) {
        if (b[i] >= 100) *o++ = (char)('0' + b[i] / 100);
        if (b[i] >= 10) *o++ = (char)('0' + b[i] / 10 % 10);
        *o++ = (char)('0' + b[i] % 10);
        if (i < 3) *o++ = '.';
    }
    return o;
}

/* out needs NTOS_NETCONF_MAX bytes */
void ntos_netconf_format(const struct ntos_net_config *c, char *out)
{
    char *o = out;
    if (c->mode != NTOS_NET_STATIC) { memcpy(out, "dhcp\n", 6); return; }
    memcpy(o, "static ", 7); o += 7;
    o = put_quad(o, c->ip_be);
    unsigned m = __builtin_bswap32(c->mask_be), len = 0;
    while (len < 32 && (m & (0x80000000u >> len))) len++;
    *o++ = '/';
    if (len >= 10) *o++ = (char)('0' + len / 10);
    *o++ = (char)('0' + len % 10);
    uint32_t more[3] = { c->gateway_be, c->dns_be[0], c->dns_be[1] };
    int last = c->dns_be[1] ? 3 : c->dns_be[0] ? 2 : c->gateway_be ? 1 : 0;
    for (int i = 0; i < last; i++) { *o++ = ' '; o = put_quad(o, more[i]); }
    *o++ = '\n';
    *o = 0;
}

int ntos_netconf_ip(const char *s, uint32_t *ip_be)
{
    const char *e;
    s = skip_ws(s);
    if (quad(s, &e, ip_be)) return -NTOS_EINVAL;
    return *skip_ws(e) ? -NTOS_EINVAL : 0;
}

void ntos_netconf_ip_text(uint32_t ip_be, char out[16])
{
    *put_quad(out, ip_be) = 0;
}
