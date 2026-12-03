/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * TCP (RFC 793/9293 state machine, RFC 7323 window scale, RFC 6298 RTO, RFC 5681/6582
 * NewReno congestion control, RFC 5961 style RST/SYN handling).
 *
 * Sequence bookkeeping:
 *   snd_una .. snd_nxt .. snd_max     oldest unacked / next to send / highest ever sent
 *   tx ring holds bytes from seq tx_base (== snd_una once the SYN is acked) onward
 *   rx ring holds in-order unread bytes [rx_head, rx_head+rx_len); out-of-order
 *   segments are written ahead of rcv_nxt inside the same ring and tracked in ooo[].
 *   After an RTO snd_nxt is rewound to snd_una (go-back-N on top of slow start).
 * Pure ACKs outside the receive window are still processed (but never answered) so a
 * rewound snd_nxt can never wedge the connection.
 */
#include "net_priv.h"

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

static uint32_t lmss(const struct net_stack *n) { return (uint32_t)n->dev->mtu - IP_HLEN - 20; }
static uint32_t rx_free(const struct net_sock *s) { return s->rx_size - s->rx_len; }
static uint32_t flight(const struct net_sock *s) { return s->snd_nxt - s->snd_una; }

int tcp_alloc_bufs(struct net_stack *n, struct net_sock *s)
{
    s->rx_size = n->cfg.tcp_rcvbuf; s->tx_size = n->cfg.tcp_sndbuf;
    s->rxb = (uint8_t *)net_alloc(n, s->rx_size);
    s->txb = (uint8_t *)net_alloc(n, s->tx_size);
    if (!s->rxb || !s->txb) { tcp_free_bufs(n, s); return -NTOS_ENOMEM; }
    s->rx_head = s->rx_len = s->tx_head = s->tx_len = 0;
    s->rcv_ws = 0;
    while ((s->rx_size >> s->rcv_ws) > 65535 && s->rcv_ws < 14) s->rcv_ws++;
    return 0;
}
void tcp_free_bufs(struct net_stack *n, struct net_sock *s)
{
    net_free(n, s->rxb); net_free(n, s->txb);
    s->rxb = s->txb = 0; s->rx_size = s->tx_size = 0; s->rx_head = s->rx_len = s->tx_head = s->tx_len = 0;
}

/* ------------------------------------------------------------------ segment output */
static uint16_t rcv_win_field(struct net_stack *n, struct net_sock *s)
{
    uint32_t edge = s->rcv_nxt + rx_free(s);
    if (SEQ_GT(edge, s->rcv_adv) && (edge - s->rcv_adv) >= umin(s->rx_size / 2, lmss(n)))
        s->rcv_adv = edge;
    uint32_t w = s->rcv_adv - s->rcv_nxt;
    if (w > 0x7FFFFFFF) w = 0;
    w >>= s->rcv_ws;
    return (uint16_t)(w > 65535 ? 65535 : w);
}

static void tcp_xmit(struct net_stack *n, struct net_sock *s, uint8_t flags, uint32_t seq, uint32_t off, uint32_t len)
{
    uint8_t *t = TX_PAYLOAD(n);
    size_t hl = 20;
    wr16(t, s->lport); wr16(t + 2, s->rport); wr32(t + 4, seq);
    wr32(t + 8, (flags & TH_ACK) ? s->rcv_nxt : 0);
    t[13] = flags; wr16(t + 16, 0); wr16(t + 18, 0);
    if (flags & TH_SYN) {
        t[20] = 2; t[21] = 4; wr16(t + 22, (uint16_t)lmss(n)); hl = 24;
        if (s->state == TCPS_SYN_SENT || s->ws_ok) { t[24] = 1; t[25] = 3; t[26] = 3; t[27] = s->rcv_ws; hl = 28; }
        wr16(t + 14, (uint16_t)umin(s->rx_size, 65535));
    } else {
        wr16(t + 14, rcv_win_field(n, s));
    }
    t[12] = (uint8_t)((hl / 4) << 4);
    if (len) {
        uint32_t pos = (s->tx_head + off) % s->tx_size, first = umin(len, s->tx_size - pos);
        memcpy(t + hl, s->txb + pos, first);
        if (first < len) memcpy(t + hl + first, s->txb, len - first);
    }
    wr16(t + 16, net_l4_csum(s->lip, s->rip, IPPROTO_TCP, t, hl + len));
    ip_output(n, IPPROTO_TCP, s->rip, hl + len);
    n->st.tcp_tx_segs++;
    if (flags & TH_ACK) { s->flags &= (uint8_t)~SF_ACKNOW; s->t_delack = 0; s->unacked_segs = 0; }
}

static void send_ack(struct net_stack *n, struct net_sock *s) { tcp_xmit(n, s, TH_ACK, s->snd_nxt, 0, 0); }

static void tcp_rst_reply(struct net_stack *n, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                          uint32_t seq, uint32_t ack, uint8_t flags)
{
    uint8_t *t = TX_PAYLOAD(n);
    wr16(t, dport); wr16(t + 2, sport); wr32(t + 4, seq); wr32(t + 8, ack);
    t[12] = 5 << 4; t[13] = flags; wr16(t + 14, 0); wr16(t + 16, 0); wr16(t + 18, 0);
    wr16(t + 16, net_l4_csum(dst, src, IPPROTO_TCP, t, 20));
    ip_output(n, IPPROTO_TCP, src, 20);
    n->st.tcp_rst_sent++;
}

static void arm_rexmit(struct net_stack *n, struct net_sock *s) { s->t_rexmit = net_now(n) + s->rto; }

/* Transmit the oldest unacknowledged segment (data, FIN or nothing if only SYN outstanding). */
static void retransmit_one(struct net_stack *n, struct net_sock *s)
{
    uint32_t len = umin(s->tx_len, s->mss);
    uint8_t fl = TH_ACK;
    if ((s->flags & SF_FIN_QUEUED) && s->tx_base + len == s->fin_seq) fl |= TH_FIN;
    if (len == 0 && !(fl & TH_FIN)) return;
    tcp_xmit(n, s, fl, s->tx_base, 0, len);
    n->st.tcp_rexmit++;
    s->rtt_active = false;            /* Karn */
}

static void tcp_output(struct net_stack *n, struct net_sock *s)
{
    switch (s->state) {
    case TCPS_ESTABLISHED: case TCPS_CLOSE_WAIT: case TCPS_FIN_WAIT1: case TCPS_CLOSING: case TCPS_LAST_ACK: break;
    default: return;
    }
    uint64_t now = net_now(n);
    for (;;) {
        uint32_t fl = flight(s), wnd = umin(s->cwnd, s->snd_wnd);
        uint32_t sent = s->snd_nxt - s->tx_base;
        if (sent > s->tx_len) sent = s->tx_len;
        uint32_t avail = s->tx_len - sent;
        uint32_t room = wnd > fl ? wnd - fl : 0;
        uint32_t len = umin(umin(avail, room), s->mss);
        bool fin = (s->flags & SF_FIN_QUEUED) && SEQ_LEQ(s->snd_nxt, s->fin_seq) && s->snd_nxt + len == s->fin_seq;
        if (len == 0 && !fin) break;
        if (len > 0 && len < s->mss && len < avail && fl != 0 && len < s->snd_wnd_max / 2) break;   /* SWS */
        uint8_t fg = TH_ACK;
        if (len && len == avail) fg |= TH_PSH;
        if (fin) fg |= TH_FIN;
        uint32_t seq = s->snd_nxt;
        bool is_new = SEQ_GEQ(seq, s->snd_max);
        tcp_xmit(n, s, fg, seq, seq - s->tx_base, len);
        s->snd_nxt += len + (fin ? 1 : 0);
        if (fin) s->flags |= SF_FIN_SENT;
        if (SEQ_GT(s->snd_nxt, s->snd_max)) s->snd_max = s->snd_nxt;
        if (!is_new) { n->st.tcp_rexmit++; }
        else if (len && !s->rtt_active) { s->rtt_active = true; s->rtt_seq = s->snd_nxt; s->rtt_time = now; }
        if (!s->t_rexmit) arm_rexmit(n, s);
        if (fin) break;
    }
    /* zero-window persist */
    uint32_t sent = s->snd_nxt - s->tx_base;
    if (sent > s->tx_len) sent = s->tx_len;
    if (s->snd_wnd == 0 && flight(s) == 0 && !s->t_rexmit &&
        (s->tx_len > sent || ((s->flags & SF_FIN_QUEUED) && s->snd_nxt == s->fin_seq))) {
        s->rexmits = 0;
        s->t_rexmit = now + umax(s->rto, TCP_PERSIST_MIN);
    }
}

static void tcp_clear_timers(struct net_sock *s) { s->t_rexmit = s->t_delack = s->t_2msl = 0; }

void tcp_abort(struct net_stack *n, struct net_sock *s, bool send_rst)
{
    bool was_synrcvd_child = (s->flags & SF_ACCEPTQ) && s->state == TCPS_SYN_RCVD;
    if (send_rst && s->state >= TCPS_SYN_RCVD && s->state != TCPS_TIME_WAIT)
        tcp_xmit(n, s, TH_RST | TH_ACK, s->snd_nxt, 0, 0), n->st.tcp_rst_sent++;
    s->state = TCPS_CLOSED;
    tcp_clear_timers(s);
    if ((s->flags & SF_USER_CLOSED) || was_synrcvd_child) { sock_release(n, s); return; }
    net_changed(n);
}

static void enter_time_wait(struct net_stack *n, struct net_sock *s)
{
    s->state = TCPS_TIME_WAIT;
    tcp_clear_timers(s);
    s->t_2msl = net_now(n) + n->cfg.time_wait_ms;
    if (s->flags & SF_USER_CLOSED) { net_free(n, s->rxb); net_free(n, s->txb); s->rxb = s->txb = 0; s->rx_len = s->tx_len = 0; }
    net_changed(n);
}

static void init_cc(struct net_stack *n, struct net_sock *s)
{
    (void)n;
    s->cwnd = 10 * (uint32_t)s->mss; s->ssthresh = 0x3FFFFFFF;
    s->in_recovery = false; s->dupacks = 0;
}

static void update_rto(struct net_sock *s, uint32_t m)
{
    if (!s->have_rtt) { s->srtt = m; s->rttvar = m / 2; s->have_rtt = true; }
    else {
        uint32_t d = m > s->srtt ? m - s->srtt : s->srtt - m;
        s->rttvar = (3 * s->rttvar + d) / 4;
        s->srtt = (7 * s->srtt + m) / 8;
    }
    uint32_t r = s->srtt + umax(4 * s->rttvar, 10);
    s->rto = r < TCP_RTO_MIN ? TCP_RTO_MIN : r > TCP_RTO_MAX ? TCP_RTO_MAX : r;
}

/* ------------------------------------------------------------------ active/passive open */
static void parse_opts(const uint8_t *o, size_t len, uint32_t *mss, int *ws)
{
    *mss = 536; *ws = -1;
    for (size_t i = 0; i < len;) {
        uint8_t k = o[i];
        if (k == 0) break;
        if (k == 1) { i++; continue; }
        if (i + 1 >= len || o[i + 1] < 2 || i + o[i + 1] > len) break;
        uint8_t l = o[i + 1];
        if (k == 2 && l == 4) { uint32_t m = rd16(o + i + 2); *mss = m ? m : 536; }
        else if (k == 3 && l == 3) *ws = o[i + 2] > 14 ? 14 : o[i + 2];
        i += l;
    }
}

static void tcp_init_conn(struct net_stack *n, struct net_sock *s)
{
    s->iss = net_rand(n); s->snd_una = s->iss; s->snd_nxt = s->iss + 1; s->snd_max = s->snd_nxt;
    s->tx_base = s->iss + 1; s->rto = TCP_RTO_INIT; s->rexmits = 0;
    s->have_rtt = false; s->rtt_active = false;
    s->mss = (uint16_t)lmss(n);
}

int tcp_connect(struct net_stack *n, struct net_sock *s)
{
    int r = tcp_alloc_bufs(n, s);
    if (r) return r;
    tcp_init_conn(n, s);
    s->state = TCPS_SYN_SENT;
    init_cc(n, s);
    s->snd_wnd = s->snd_wnd_max = 0;
    tcp_xmit(n, s, TH_SYN, s->iss, 0, 0);
    arm_rexmit(n, s);
    net_changed(n);
    return 0;
}

int tcp_listen(struct net_stack *n, struct net_sock *s, int backlog)
{
    (void)n;
    s->backlog = (uint16_t)(backlog < 1 ? 1 : backlog > 16 ? 16 : backlog);
    s->state = TCPS_LISTEN;
    return 0;
}

static void handle_syn(struct net_stack *n, int li, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                       uint32_t seq, uint16_t win, const uint8_t *opts, size_t olen)
{
    struct net_sock *l = &n->socks[li];
    int pending = 0;
    for (int i = 0; i < NET_MAX_SOCKETS; i++)
        if (n->socks[i].used && n->socks[i].parent == li && (n->socks[i].flags & SF_ACCEPTQ)) pending++;
    if (pending >= l->backlog) return;
    int ci = sock_alloc(n, NET_SOCK_TCP);
    if (ci < 0) return;
    struct net_sock *c = &n->socks[ci];
    if (tcp_alloc_bufs(n, c)) { sock_release(n, c); return; }
    c->lip = dst; c->lport = dport; c->rip = src; c->rport = sport;
    c->flags = SF_BOUND | SF_ACCEPTQ; c->parent = (int16_t)li; c->acc_seq = n->acc_ctr++;
    uint32_t pm; int ws;
    parse_opts(opts, olen, &pm, &ws);
    tcp_init_conn(n, c);
    c->peer_mss = (uint16_t)pm;
    c->mss = (uint16_t)umin(pm, lmss(n));
    if (ws >= 0) { c->ws_ok = true; c->snd_ws = (uint8_t)ws; } else { c->ws_ok = false; c->rcv_ws = 0; }
    c->irs = seq; c->rcv_nxt = seq + 1;
    c->rcv_adv = c->rcv_nxt + umin(c->rx_size, 65535);
    c->snd_wnd = c->snd_wnd_max = win;                 /* unscaled in SYN */
    c->state = TCPS_SYN_RCVD;
    init_cc(n, c);
    tcp_xmit(n, c, TH_SYN | TH_ACK, c->iss, 0, 0);
    arm_rexmit(n, c);
}

/* ------------------------------------------------------------------ receive helpers */
static void rx_put(struct net_sock *s, uint32_t off, const uint8_t *d, uint32_t len)
{
    uint32_t pos = (s->rx_head + s->rx_len + off) % s->rx_size, first = umin(len, s->rx_size - pos);
    memcpy(s->rxb + pos, d, first);
    if (first < len) memcpy(s->rxb, d + first, len - first);
}

static void ooo_add(struct net_sock *s, uint32_t a, uint32_t len)
{
    uint32_t b = a + len;
    for (int i = 0; i < NET_OOO_RANGES; i++) {
        struct ooo_range *r = &s->ooo[i];
        if (!r->len) continue;
        uint32_t re = r->seq + r->len;
        if (SEQ_LEQ(r->seq, b) && SEQ_LEQ(a, re)) {
            if (SEQ_LT(r->seq, a)) a = r->seq;
            if (SEQ_GT(re, b)) b = re;
            r->len = 0; i = -1;                  /* restart: merged range may touch others */
        }
    }
    for (int i = 0; i < NET_OOO_RANGES; i++)
        if (!s->ooo[i].len) { s->ooo[i].seq = a; s->ooo[i].len = b - a; return; }
}

/* Absorb out-of-order ranges that became contiguous. Returns true if anything moved. */
static bool ooo_merge(struct net_sock *s)
{
    bool any = false, again = true;
    while (again) {
        again = false;
        for (int i = 0; i < NET_OOO_RANGES; i++) {
            struct ooo_range *r = &s->ooo[i];
            if (!r->len || SEQ_GT(r->seq, s->rcv_nxt)) continue;
            uint32_t end = r->seq + r->len;
            if (SEQ_GT(end, s->rcv_nxt)) {
                uint32_t k = end - s->rcv_nxt;
                s->rx_len += k; s->rcv_nxt += k; any = true;
            }
            r->len = 0; again = true;
        }
    }
    return any;
}

static void process_fin(struct net_stack *n, struct net_sock *s)
{
    s->rcv_nxt++; s->flags |= SF_RCVD_FIN | SF_ACKNOW; s->ofin_valid = false;
    switch (s->state) {
    case TCPS_ESTABLISHED: s->state = TCPS_CLOSE_WAIT; break;
    case TCPS_FIN_WAIT1:   s->state = TCPS_CLOSING; break;
    case TCPS_FIN_WAIT2:   send_ack(n, s); enter_time_wait(n, s); break;
    default: break;
    }
    net_changed(n);
}

/* ------------------------------------------------------------------ ACK processing */
/* returns false if the segment must be dropped */
static bool process_ack(struct net_stack *n, struct net_sock *s, uint32_t seq, uint32_t ack, uint16_t win, bool payload)
{
    if (SEQ_GT(ack, s->snd_max)) { send_ack(n, s); return false; }
    if (SEQ_LT(ack, s->snd_una)) return true;
    uint32_t wnd_new = (uint32_t)win << s->snd_ws;
    bool dup = ack == s->snd_una && !payload && wnd_new == s->snd_wnd && s->snd_una != s->snd_max;
    if (SEQ_LT(s->snd_wl1, seq) || (s->snd_wl1 == seq && SEQ_LEQ(s->snd_wl2, ack))) {
        if (wnd_new != s->snd_wnd) net_changed(n);
        s->snd_wnd = wnd_new; s->snd_wl1 = seq; s->snd_wl2 = ack;
        if (wnd_new > s->snd_wnd_max) s->snd_wnd_max = wnd_new;
    }
    if (ack == s->snd_una) {
        if (!dup) { s->dupacks = 0; return true; }
        s->dupacks++;
        if (s->dupacks == 3 && !s->in_recovery) {
            s->ssthresh = umax(flight(s) / 2, 2u * s->mss);
            s->recover = s->snd_max; s->in_recovery = true;
            s->cwnd = s->ssthresh + 3u * s->mss;
            retransmit_one(n, s);
            n->st.tcp_fast_rexmit++;
        } else if (s->dupacks > 3 && s->in_recovery) {
            s->cwnd += s->mss;
        }
        return true;
    }
    /* new data acknowledged */
    uint32_t acked = ack - s->snd_una;
    uint32_t dack = SEQ_GT(ack, s->tx_base) ? ack - s->tx_base : 0;
    if (dack > s->tx_len) dack = s->tx_len;
    s->tx_head = (s->tx_head + dack) % (s->tx_size ? s->tx_size : 1);
    s->tx_len -= dack; s->tx_base += dack;
    s->snd_una = ack;
    if (SEQ_LT(s->snd_nxt, s->snd_una)) s->snd_nxt = s->snd_una;
    s->rexmits = 0;
    if (s->rtt_active && SEQ_GEQ(ack, s->rtt_seq)) {
        update_rto(s, (uint32_t)(net_now(n) - s->rtt_time));
        s->rtt_active = false;
    }
    if (s->in_recovery) {
        if (SEQ_GEQ(ack, s->recover)) { s->in_recovery = false; s->cwnd = s->ssthresh; s->dupacks = 0; }
        else {
            retransmit_one(n, s);
            s->cwnd = s->cwnd > acked ? s->cwnd - acked : s->mss;
            if (acked >= s->mss) s->cwnd += s->mss;
        }
    } else {
        s->dupacks = 0;
        if (s->cwnd < s->ssthresh) s->cwnd += umin(acked, s->mss);
        else s->cwnd += umax(1, (uint32_t)((uint64_t)s->mss * s->mss / s->cwnd));
        if (s->cwnd > (1u << 30)) s->cwnd = 1u << 30;
    }
    if (s->snd_una == s->snd_max) s->t_rexmit = 0; else arm_rexmit(n, s);
    net_changed(n);
    return true;
}

/* ------------------------------------------------------------------ main segment handler */
static void tcp_segment(struct net_stack *n, struct net_sock *s, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t fl, uint16_t win,
                        const uint8_t *opts, size_t olen, const uint8_t *data, uint32_t dlen)
{
    (void)src; (void)dst; (void)sport; (void)dport;
    n->st.tcp_rx_segs++;
    if (s->state == TCPS_SYN_SENT) {
        if (fl & TH_ACK) {
            if (ack != s->iss + 1) { if (!(fl & TH_RST)) tcp_rst_reply(n, s->rip, s->lip, s->rport, s->lport, ack, 0, TH_RST); return; }
        }
        if (fl & TH_RST) {
            if (fl & TH_ACK) { s->err = NTOS_ECONNREFUSED; tcp_abort(n, s, false); }
            return;
        }
        if (!(fl & TH_SYN)) return;
        uint32_t pm; int ws;
        parse_opts(opts, olen, &pm, &ws);
        s->irs = seq; s->rcv_nxt = seq + 1; s->peer_mss = (uint16_t)pm;
        s->mss = (uint16_t)umin(pm, lmss(n));
        if (ws >= 0) { s->ws_ok = true; s->snd_ws = (uint8_t)ws; } else { s->ws_ok = false; s->snd_ws = 0; s->rcv_ws = 0; }
        s->rcv_adv = s->rcv_nxt + umin(s->rx_size, 65535);
        s->snd_wnd = s->snd_wnd_max = win;
        s->snd_wl1 = seq; s->snd_wl2 = ack;
        s->cwnd = 10u * s->mss;
        if (fl & TH_ACK) {
            s->snd_una = ack; s->t_rexmit = 0; s->rexmits = 0;
            if (s->rtt_active) { update_rto(s, (uint32_t)(net_now(n) - s->rtt_time)); s->rtt_active = false; }
            s->state = TCPS_ESTABLISHED;
            send_ack(n, s);
            net_changed(n);
            tcp_output(n, s);
        } else {                                   /* simultaneous open */
            s->state = TCPS_SYN_RCVD;
            tcp_xmit(n, s, TH_SYN | TH_ACK, s->iss, 0, 0);
        }
        return;
    }

    if (s->state == TCPS_SYN_RCVD) {
        if (fl & TH_RST) { if (seq == s->rcv_nxt) tcp_abort(n, s, false); return; }
        if ((fl & TH_SYN) && seq == s->irs) { tcp_xmit(n, s, TH_SYN | TH_ACK, s->iss, 0, 0); return; }
        if (!(fl & TH_ACK)) return;
        if (ack != s->iss + 1) { tcp_rst_reply(n, s->rip, s->lip, s->rport, s->lport, ack, 0, TH_RST); return; }
        s->snd_una = ack; s->t_rexmit = 0; s->rexmits = 0;
        s->snd_wnd = (uint32_t)win << s->snd_ws; s->snd_wnd_max = s->snd_wnd; s->snd_wl1 = seq; s->snd_wl2 = ack;
        s->state = TCPS_ESTABLISHED;
        net_changed(n);
        fl &= (uint8_t)~TH_SYN;
        /* fall through to normal processing of any data / FIN piggybacked on the ACK */
    }

    if (s->state == TCPS_TIME_WAIT) {
        if (fl & TH_RST) return;
        if (fl & TH_FIN) { send_ack(n, s); s->t_2msl = net_now(n) + n->cfg.time_wait_ms; }
        return;
    }

    bool fin = (fl & TH_FIN) != 0;
    uint32_t slen = dlen + (fin ? 1 : 0) + ((fl & TH_SYN) ? 1 : 0);
    uint32_t wnd = s->rcv_adv - s->rcv_nxt;
    if (wnd > 0x7FFFFFFF) wnd = 0;
    bool ok;
    if (slen == 0) ok = wnd == 0 ? seq == s->rcv_nxt : (SEQ_GEQ(seq, s->rcv_nxt) && SEQ_LT(seq, s->rcv_nxt + wnd));
    else ok = wnd != 0 && SEQ_LT(seq, s->rcv_nxt + wnd) && SEQ_GT(seq + slen, s->rcv_nxt);

    if (fl & TH_RST) {
        if (!ok) return;
        if (seq == s->rcv_nxt) {
            s->err = (s->state == TCPS_CLOSE_WAIT) ? NTOS_EPIPE : NTOS_ECONNRESET;
            if (s->state == TCPS_LAST_ACK || s->state == TCPS_CLOSING) s->err = 0;
            tcp_abort(n, s, false);
        } else send_ack(n, s);                  /* challenge ACK */
        return;
    }
    if (!ok && slen > 0) { send_ack(n, s); return; }
    if ((fl & TH_SYN) && ok) { send_ack(n, s); return; }   /* challenge ACK */
    if (!(fl & TH_ACK)) return;
    if (!ok) { dlen = 0; fin = false; }          /* lenient pure ACK: ack/window only */

    bool had_unacked_fin = (s->flags & SF_FIN_QUEUED) && SEQ_LEQ(s->snd_una, s->fin_seq);
    if (!process_ack(n, s, seq, ack, win, dlen > 0 || fin)) return;
    if (s->state == TCPS_CLOSED) return;
    bool fin_acked = had_unacked_fin && SEQ_GT(s->snd_una, s->fin_seq);
    if (fin_acked) {
        if (s->state == TCPS_FIN_WAIT1) {
            s->state = TCPS_FIN_WAIT2;
            if (s->flags & SF_USER_CLOSED) { s->t_rexmit = 0; s->t_2msl = net_now(n) + TCP_FINWAIT2_MS; }
            net_changed(n);
        } else if (s->state == TCPS_CLOSING) { enter_time_wait(n, s); return; }
        else if (s->state == TCPS_LAST_ACK) { tcp_abort(n, s, false); return; }
    }

    if (ok && (dlen > 0 || fin) && (s->state == TCPS_ESTABLISHED || s->state == TCPS_FIN_WAIT1 || s->state == TCPS_FIN_WAIT2)) {
        if (dlen > 0 && (s->flags & SF_USER_CLOSED)) { tcp_abort(n, s, true); return; }   /* data after close() */
        if (SEQ_LT(seq, s->rcv_nxt)) {
            uint32_t skip = s->rcv_nxt - seq;
            if (skip >= dlen) { data += dlen; dlen = 0; } else { data += skip; dlen -= skip; }
            seq = s->rcv_nxt;
        }
        if (SEQ_GT(seq + dlen, s->rcv_adv)) { dlen = s->rcv_adv - seq; fin = false; }
        else if (fin && SEQ_GT(seq + dlen + 1, s->rcv_adv)) fin = false;
        bool in_order = seq == s->rcv_nxt;
        if (s->flags & SF_RD_SHUT) {
            if (in_order) { s->rcv_nxt += dlen; s->flags |= SF_ACKNOW; }
        } else if (in_order) {
            bool had_ooo = false;
            for (int i = 0; i < NET_OOO_RANGES; i++) had_ooo |= s->ooo[i].len != 0;
            if (dlen) {
                rx_put(s, 0, data, dlen);
                s->rx_len += dlen; s->rcv_nxt += dlen;
                s->unacked_segs++;
            }
            bool merged = had_ooo && ooo_merge(s);
            if (merged || s->unacked_segs >= 2 || (had_ooo && dlen)) s->flags |= SF_ACKNOW;
            else if (dlen && !s->t_delack) s->t_delack = net_now(n) + TCP_DELACK_MS;
            if (dlen || merged) net_changed(n);
            if (fin && seq + dlen == s->rcv_nxt) process_fin(n, s);
            else if (s->ofin_valid && s->rcv_nxt == s->ofin_seq) process_fin(n, s);
        } else {
            n->st.tcp_rx_ooo++;
            if (dlen) { rx_put(s, seq - s->rcv_nxt, data, dlen); ooo_add(s, seq, dlen); }
            if (fin) { s->ofin_seq = seq + dlen; s->ofin_valid = true; }
            s->flags |= SF_ACKNOW;
        }
    } else if (ok && slen > 0) {
        s->flags |= SF_ACKNOW;
    }
    if (fin_acked && s->state == TCPS_FIN_WAIT2 && !(s->flags & SF_RCVD_FIN)) { /* nothing */ }
    tcp_output(n, s);
    if (s->used && s->state != TCPS_CLOSED && (s->flags & SF_ACKNOW)) send_ack(n, s);
}

void tcp_input(struct net_stack *n, uint32_t src, uint32_t dst, const uint8_t *p, size_t len)
{
    if (len < 20) { n->st.rx_bad++; return; }
    size_t doff = (size_t)(p[12] >> 4) * 4;
    if (doff < 20 || doff > len) { n->st.rx_bad++; return; }
    uint32_t ps = (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + IPPROTO_TCP + (uint32_t)len;
    if (net_csum(p, len, ps) != 0xFFFF) { n->st.rx_bad++; return; }
    uint16_t sport = rd16(p), dport = rd16(p + 2), win = rd16(p + 14);
    uint32_t seq = rd32(p + 4), ack = rd32(p + 8);
    uint8_t fl = p[13];
    const uint8_t *data = p + doff;
    uint32_t dlen = (uint32_t)(len - doff);

    int found = -1, lis = -1;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *s = &n->socks[i];
        if (!s->used || s->type != NET_SOCK_TCP || s->lport != dport) continue;
        if (s->state == TCPS_LISTEN) { if (s->lip == 0 || s->lip == dst) lis = i; }
        else if (s->state != TCPS_CLOSED && s->rport == sport && s->rip == src && s->lip == dst) { found = i; break; }
    }
    if (found >= 0) {
        struct net_sock *s = &n->socks[found];
        if (s->state == TCPS_TIME_WAIT && (fl & TH_SYN) && !(fl & (TH_ACK | TH_RST)) && SEQ_GT(seq, s->rcv_nxt) && lis >= 0) {
            sock_release(n, s);                  /* RFC 1122: new connection may reuse the tuple */
            found = -1;
        } else {
            tcp_segment(n, s, src, dst, sport, dport, seq, ack, fl, win, p + 20, doff - 20, data, dlen);
            return;
        }
    }
    if (fl & TH_RST) return;
    if (lis >= 0) {
        if (fl & TH_ACK) { tcp_rst_reply(n, src, dst, sport, dport, ack, 0, TH_RST); return; }
        if (fl & TH_SYN) handle_syn(n, lis, src, dst, sport, dport, seq, win, p + 20, doff - 20);
        return;
    }
    if (fl & TH_ACK) tcp_rst_reply(n, src, dst, sport, dport, ack, 0, TH_RST);
    else tcp_rst_reply(n, src, dst, sport, dport, 0, seq + dlen + ((fl & TH_SYN) ? 1 : 0) + ((fl & TH_FIN) ? 1 : 0), TH_RST | TH_ACK);
}

/* ------------------------------------------------------------------ user operations */
ssize_t tcp_send(struct net_stack *n, struct net_sock *s, const uint8_t *buf, size_t len)
{
    switch (s->state) {
    case TCPS_ESTABLISHED: case TCPS_CLOSE_WAIT: break;
    case TCPS_SYN_SENT: case TCPS_SYN_RCVD: return -NTOS_EAGAIN;
    case TCPS_CLOSED: return s->err ? -(ssize_t)s->err : -NTOS_ENOTCONN;
    default: return -NTOS_EPIPE;
    }
    if (s->flags & SF_FIN_QUEUED) return -NTOS_EPIPE;
    if (len == 0) return 0;
    uint32_t space = s->tx_size - s->tx_len;
    if (space == 0) return -NTOS_EAGAIN;
    uint32_t c = (uint32_t)(len < space ? len : space);
    uint32_t pos = (s->tx_head + s->tx_len) % s->tx_size, first = umin(c, s->tx_size - pos);
    memcpy(s->txb + pos, buf, first);
    if (first < c) memcpy(s->txb, buf + first, c - first);
    s->tx_len += c;
    tcp_output(n, s);
    return c;
}

ssize_t tcp_recv(struct net_stack *n, struct net_sock *s, uint8_t *buf, size_t len, bool peek)
{
    if (s->state == TCPS_LISTEN) return -NTOS_EINVAL;
    if (s->rx_len > 0) {
        uint32_t c = (uint32_t)(len < s->rx_len ? len : s->rx_len);
        uint32_t first = umin(c, s->rx_size - s->rx_head);
        memcpy(buf, s->rxb + s->rx_head, first);
        if (first < c) memcpy(buf + first, s->rxb, c - first);
        if (!peek) {
            s->rx_head = (s->rx_head + c) % s->rx_size; s->rx_len -= c;
            if (s->state != TCPS_CLOSED && s->state != TCPS_TIME_WAIT) {
                uint32_t edge = s->rcv_nxt + rx_free(s);
                if (SEQ_GEQ(edge - s->rcv_adv, umin(s->rx_size / 2, 2 * lmss(n))) && SEQ_GT(edge, s->rcv_adv)) send_ack(n, s);
            }
        }
        return c;
    }
    if (len == 0) return 0;
    if (s->err) { int e = s->err; s->err = 0; return -(ssize_t)e; }
    if ((s->flags & (SF_RCVD_FIN | SF_RD_SHUT)) || s->state == TCPS_TIME_WAIT) return 0;
    if (s->state == TCPS_CLOSED) return s->connecting ? 0 : -NTOS_ENOTCONN;
    return -NTOS_EAGAIN;
}

void tcp_shutdown_wr(struct net_stack *n, struct net_sock *s)
{
    if (s->flags & SF_FIN_QUEUED) return;
    if (s->state == TCPS_ESTABLISHED) s->state = TCPS_FIN_WAIT1;
    else if (s->state == TCPS_CLOSE_WAIT) s->state = TCPS_LAST_ACK;
    else return;
    s->flags |= SF_FIN_QUEUED;
    s->fin_seq = s->tx_base + s->tx_len;
    tcp_output(n, s);
    net_changed(n);
}

void tcp_close(struct net_stack *n, struct net_sock *s)
{
    int idx = (int)(s - n->socks);
    s->flags |= SF_USER_CLOSED;
    switch (s->state) {
    case TCPS_LISTEN:
        for (int i = 0; i < NET_MAX_SOCKETS; i++)
            if (n->socks[i].used && n->socks[i].parent == idx) { n->socks[i].flags |= SF_USER_CLOSED; n->socks[i].parent = -1; tcp_abort(n, &n->socks[i], true); }
        sock_release(n, s);
        break;
    case TCPS_CLOSED: case TCPS_SYN_SENT: sock_release(n, s); break;
    case TCPS_SYN_RCVD: tcp_abort(n, s, true); break;
    case TCPS_ESTABLISHED: case TCPS_CLOSE_WAIT:
        if (s->rx_len > 0) tcp_abort(n, s, true);
        else tcp_shutdown_wr(n, s);
        break;
    case TCPS_FIN_WAIT2:
        s->t_2msl = net_now(n) + TCP_FINWAIT2_MS; break;
    case TCPS_TIME_WAIT:
        net_free(n, s->rxb); net_free(n, s->txb); s->rxb = s->txb = 0; s->rx_len = s->tx_len = 0; break;
    default: break;
    }
}

/* ------------------------------------------------------------------ timers */
void tcp_poll(struct net_stack *n, uint64_t now)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *s = &n->socks[i];
        if (!s->used || s->type != NET_SOCK_TCP || s->state == TCPS_CLOSED || s->state == TCPS_LISTEN) continue;
        if (s->t_2msl && s->t_2msl <= now) {
            s->t_2msl = 0;
            if (s->state == TCPS_FIN_WAIT2) tcp_abort(n, s, false); else tcp_abort(n, s, false);
            continue;
        }
        if (s->t_delack && s->t_delack <= now) send_ack(n, s);
        if (s->t_rexmit && s->t_rexmit <= now) {
            s->t_rexmit = 0;
            if (s->state == TCPS_SYN_SENT || s->state == TCPS_SYN_RCVD) {
                if (++s->rexmits > TCP_SYN_RETRIES) { s->err = NTOS_ETIMEDOUT; tcp_abort(n, s, false); continue; }
                s->rto = umin(s->rto * 2, TCP_RTO_MAX);
                tcp_xmit(n, s, s->state == TCPS_SYN_SENT ? TH_SYN : (TH_SYN | TH_ACK), s->iss, 0, 0);
                n->st.tcp_rexmit++;
                arm_rexmit(n, s);
                continue;
            }
            if (s->snd_una == s->snd_max && !(s->snd_wnd == 0 && (s->tx_len > 0 || (s->flags & SF_FIN_QUEUED)))) continue;
            if (s->snd_wnd == 0) {              /* zero-window probe, no congestion reaction */
                s->rexmits = s->rexmits < 8 ? s->rexmits + 1 : 8;
                if (s->tx_len > 0 && s->snd_una == s->tx_base) {
                    tcp_xmit(n, s, TH_ACK, s->snd_una, 0, 1);
                    if (s->snd_nxt == s->snd_una) { s->snd_nxt++; if (SEQ_GT(s->snd_nxt, s->snd_max)) s->snd_max = s->snd_nxt; }
                } else send_ack(n, s);
                s->t_rexmit = now + umin((uint32_t)umax(s->rto, TCP_PERSIST_MIN) << s->rexmits, 60000);
                continue;
            }
            if (++s->rexmits > TCP_MAX_RETRIES) { s->err = NTOS_ETIMEDOUT; tcp_abort(n, s, true); continue; }
            s->ssthresh = umax(flight(s) / 2, 2u * s->mss);
            s->cwnd = s->mss; s->in_recovery = false; s->dupacks = 0;
            s->rto = umin(s->rto * 2, TCP_RTO_MAX);
            s->rtt_active = false;
            s->snd_nxt = s->snd_una;
            tcp_output(n, s);
            if (!s->t_rexmit) arm_rexmit(n, s);
        }
    }
}

uint64_t tcp_next(struct net_stack *n)
{
    uint64_t m = ~0ull;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *s = &n->socks[i];
        if (!s->used || s->type != NET_SOCK_TCP) continue;
        if (s->t_rexmit && s->t_rexmit < m) m = s->t_rexmit;
        if (s->t_delack && s->t_delack < m) m = s->t_delack;
        if (s->t_2msl && s->t_2msl < m) m = s->t_2msl;
    }
    return m;
}
