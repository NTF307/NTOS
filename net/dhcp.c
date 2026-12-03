/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* DHCP client (RFC 2131): DISCOVER/OFFER/REQUEST/ACK, renew (T1), rebind (T2), lease expiry. */
#include "net_priv.h"

enum { D_OFF, D_SELECTING, D_REQUESTING, D_BOUND, D_RENEWING, D_REBINDING };
enum { DHCPDISCOVER = 1, DHCPOFFER, DHCPREQUEST, DHCPDECLINE, DHCPACK, DHCPNAK, DHCPRELEASE };
#define DHCP_MAGIC 0x63825363u

static void send_msg(struct net_stack *n, int type)
{
    uint8_t m[300];
    memset(m, 0, sizeof m);
    m[0] = 1; m[1] = 1; m[2] = 6;
    wr32(m + 4, n->dhcp_xid);
    bool have_ip = n->dhcp_state == D_RENEWING || n->dhcp_state == D_REBINDING;
    wr16(m + 10, have_ip ? 0 : 0x8000);               /* broadcast flag until we own an address */
    if (have_ip) wr32(m + 12, n->ip);                  /* ciaddr */
    memcpy(m + 28, n->dev->mac, 6);
    wr32(m + 236, DHCP_MAGIC);
    uint8_t *o = m + 240;
    *o++ = 53; *o++ = 1; *o++ = (uint8_t)type;
    if (type == DHCPREQUEST && !have_ip) {
        *o++ = 50; *o++ = 4; wr32(o, n->dhcp_offer); o += 4;
        *o++ = 54; *o++ = 4; wr32(o, n->dhcp_server); o += 4;
    }
    *o++ = 55; *o++ = 4; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51;
    *o++ = 255;
    size_t len = (size_t)(o - m);
    if (len < 300) len = 300;
    uint32_t dst = 0xFFFFFFFFu; bool bc = true;
    if (n->dhcp_state == D_RENEWING) { dst = n->dhcp_server; bc = false; }
    udp_send_ex(n, have_ip ? n->ip : 0, 68, dst, 67, m, len, bc);
    n->st.dhcp_msgs++;
}

static void arm(struct net_stack *n, uint32_t ms) { n->dhcp_deadline = net_now(n) + ms; }

static void restart(struct net_stack *n)
{
    n->dhcp_state = D_SELECTING;
    n->dhcp_xid = net_rand(n);
    n->dhcp_tries = 0;
    send_msg(n, DHCPDISCOVER);
    arm(n, 2000);
}

void dhcp_start(struct net_stack *n)
{
    if (n->configured) return;
    restart(n);
}

void dhcp_input(struct net_stack *n, const uint8_t *p, size_t len)
{
    if (len < 240 || p[0] != 2 || rd32(p + 4) != n->dhcp_xid || rd32(p + 236) != DHCP_MAGIC) return;
    if (memcmp(p + 28, n->dev->mac, 6) != 0) return;
    uint32_t yi = rd32(p + 16), mask = 0, gw = 0, lease = 0, t1 = 0, t2 = 0, srv = 0, dns[2] = {0, 0};
    int type = 0;
    for (size_t i = 240; i < len;) {
        uint8_t c = p[i++];
        if (c == 255) break;
        if (c == 0) continue;
        if (i >= len) break;
        size_t l = p[i++];
        if (i + l > len) break;
        const uint8_t *v = p + i;
        switch (c) {
        case 53: if (l == 1) type = v[0]; break;
        case 1:  if (l == 4) mask = rd32(v); break;
        case 3:  if (l >= 4) gw = rd32(v); break;
        case 6:  if (l >= 4) { dns[0] = rd32(v); if (l >= 8) dns[1] = rd32(v + 4); } break;
        case 51: if (l == 4) lease = rd32(v); break;
        case 58: if (l == 4) t1 = rd32(v); break;
        case 59: if (l == 4) t2 = rd32(v); break;
        case 54: if (l == 4) srv = rd32(v); break;
        default: break;
        }
        i += l;
    }
    if (type == DHCPOFFER && n->dhcp_state == D_SELECTING && yi) {
        n->dhcp_offer = yi; n->dhcp_server = srv;
        n->dhcp_state = D_REQUESTING; n->dhcp_tries = 0;
        send_msg(n, DHCPREQUEST); arm(n, 2000);
    } else if (type == DHCPACK && (n->dhcp_state == D_REQUESTING || n->dhcp_state >= D_RENEWING) && yi) {
        if (!lease) lease = 3600;
        if (n->dhcp_state == D_REQUESTING && srv) n->dhcp_server = srv;
        n->ip = yi; n->mask = mask ? mask : 0xFFFFFF00u; n->gw = gw;
        if (dns[0] || n->dhcp_state == D_REQUESTING) { n->dns[0] = dns[0]; n->dns[1] = dns[1]; }
        n->configured = true; n->from_dhcp = true;
        n->dhcp_lease_s = lease;
        n->dhcp_t1_s = t1 && t1 < lease ? t1 : lease / 2;
        n->dhcp_t2_s = t2 && t2 > n->dhcp_t1_s && t2 < lease ? t2 : (uint32_t)((uint64_t)lease * 7 / 8);
        n->dhcp_bound_at = net_now(n);
        n->dhcp_state = D_BOUND;
        n->dhcp_deadline = n->dhcp_bound_at + (uint64_t)n->dhcp_t1_s * 1000;
        net_changed(n);
    } else if (type == DHCPNAK && n->dhcp_state != D_SELECTING) {
        net_deconfigure(n);
        restart(n);
    }
}

void dhcp_poll(struct net_stack *n, uint64_t now)
{
    if (n->dhcp_state == D_OFF || n->dhcp_deadline > now) return;
    uint64_t el = now - n->dhcp_bound_at;
    switch (n->dhcp_state) {
    case D_SELECTING: {
        uint32_t back = 2000u << (n->dhcp_tries < 4 ? n->dhcp_tries : 4);
        n->dhcp_tries++;
        send_msg(n, DHCPDISCOVER); arm(n, back);
        break;
    }
    case D_REQUESTING:
        if (++n->dhcp_tries > 3) restart(n);
        else { send_msg(n, DHCPREQUEST); arm(n, 2000u << n->dhcp_tries); }
        break;
    case D_BOUND:
        n->dhcp_state = D_RENEWING;
        n->dhcp_xid = net_rand(n);
        send_msg(n, DHCPREQUEST);
        { uint64_t rem = (uint64_t)n->dhcp_t2_s * 1000 - el; arm(n, (uint32_t)umax((uint32_t)(rem / 2), 1000)); }
        break;
    case D_RENEWING:
    case D_REBINDING: {
        uint64_t t2 = (uint64_t)n->dhcp_t2_s * 1000, le = (uint64_t)n->dhcp_lease_s * 1000;
        if (el >= le) { net_deconfigure(n); restart(n); break; }
        if (el >= t2) n->dhcp_state = D_REBINDING;
        send_msg(n, DHCPREQUEST);
        uint64_t rem = (el >= t2 ? le : t2) - el;
        arm(n, (uint32_t)umax((uint32_t)(rem / 2), 1000));
        break;
    }
    default: break;
    }
}

uint64_t dhcp_next(struct net_stack *n)
{
    return n->dhcp_state == D_OFF ? ~0ull : n->dhcp_deadline;
}
