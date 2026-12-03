/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Socket layer: the non-blocking API that mirrors SYS_SOCKET..SYS_POLL. */
#include "net_priv.h"

int sock_alloc(struct net_stack *n, int type)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *s = &n->socks[i];
        if (s->used) continue;
        memset(s, 0, sizeof *s);
        if (type == NET_SOCK_UDP) {
            s->uq = (struct udp_dgram *)net_alloc(n, sizeof(struct udp_dgram) * NET_UDP_QUEUE);
            if (!s->uq) return -NTOS_ENOMEM;
        }
        s->used = 1; s->type = (uint8_t)type; s->parent = -1; s->state = TCPS_CLOSED;
        return i;
    }
    return -NTOS_EMFILE;
}

void sock_release(struct net_stack *n, struct net_sock *s)
{
    tcp_free_bufs(n, s);
    net_free(n, s->uq);
    memset(s, 0, sizeof *s);
    net_changed(n);
}

uint16_t sock_ephemeral(struct net_stack *n, uint8_t type)
{
    (void)type;
    for (int tries = 0; tries < 20000; tries++) {
        uint16_t p = n->next_port++;
        if (n->next_port < 49152) n->next_port = 49152;
        if (p < 49152) continue;
        bool used = false;
        for (int i = 0; i < NET_MAX_SOCKETS && !used; i++)
            if (n->socks[i].used && n->socks[i].lport == p) used = true;
        for (int i = 0; i < NET_DNS_QUERIES && !used; i++)
            if (n->dq[i].used == 1 && n->dq[i].sport == p) used = true;
        if (!used) return p;
    }
    return 0;
}

static struct net_sock *get(net_t *n, int fd)
{
    if (fd < 0 || fd >= NET_MAX_SOCKETS) return 0;
    struct net_sock *s = &n->socks[fd];
    if (!s->used || (s->flags & (SF_USER_CLOSED | SF_ACCEPTQ))) return 0;
    return s;
}

int net_socket(net_t *n, int type)
{
    if (type != NET_SOCK_TCP && type != NET_SOCK_UDP) return -NTOS_EINVAL;
    return sock_alloc(n, type);
}

int net_bind(net_t *n, int fd, uint32_t ip_be, uint16_t port)
{
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    if (s->flags & SF_BOUND) return -NTOS_EINVAL;
    uint32_t ip = ip_from_be(ip_be);
    if (ip && !net_is_local(n, ip)) return -NTOS_EINVAL;
    if (port == 0) { port = sock_ephemeral(n, s->type); if (!port) return -NTOS_EADDRINUSE; }
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *o = &n->socks[i];
        if (o == s || !o->used || o->type != s->type || o->lport != port) continue;
        if (o->lip && ip && o->lip != ip) continue;
        if (s->type == NET_SOCK_UDP || o->state == TCPS_LISTEN) return -NTOS_EADDRINUSE;
    }
    s->lip = ip; s->lport = port; s->flags |= SF_BOUND;
    return 0;
}

static int autobind(net_t *n, int fd, struct net_sock *s)
{
    return (s->flags & SF_BOUND) ? 0 : net_bind(n, fd, 0, 0);
}

int net_connect(net_t *n, int fd, uint32_t ip_be, uint16_t port)
{
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    if (s->type == NET_SOCK_UDP) {
        if (!n->configured) return -NTOS_EHOSTUNREACH;
        int r = autobind(n, fd, s);
        if (r) return r;
        s->rip = ip_from_be(ip_be); s->rport = port;
        if (!s->lip) s->lip = n->ip;
        return 0;
    }
    if (s->connecting) {
        if (s->err) { int e = s->err; s->err = 0; return -e; }
        if (s->state >= TCPS_ESTABLISHED) return 0;
        return s->state == TCPS_CLOSED ? -NTOS_ECONNREFUSED : -NTOS_EAGAIN;
    }
    if (s->state != TCPS_CLOSED) return -NTOS_EISCONN;
    if (!n->configured) return -NTOS_EHOSTUNREACH;
    if (ip_from_be(ip_be) == 0 || port == 0) return -NTOS_EINVAL;
    int r = autobind(n, fd, s);
    if (r) return r;
    s->lip = n->ip; s->rip = ip_from_be(ip_be); s->rport = port;
    s->connecting = true;
    r = tcp_connect(n, s);
    if (r) { s->connecting = false; return r; }
    return -NTOS_EAGAIN;
}

int net_listen(net_t *n, int fd, int backlog)
{
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    if (s->type != NET_SOCK_TCP || s->state != TCPS_CLOSED || s->connecting) return -NTOS_EINVAL;
    int r = autobind(n, fd, s);
    if (r) return r;
    return tcp_listen(n, s, backlog);
}

int net_accept(net_t *n, int fd, uint32_t *ip_be, uint16_t *port)
{
    struct net_sock *l = get(n, fd);
    if (!l) return -NTOS_EBADF;
    if (l->state != TCPS_LISTEN) return -NTOS_EINVAL;
    struct net_sock *best = 0;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *c = &n->socks[i];
        if (!c->used || c->parent != fd || !(c->flags & SF_ACCEPTQ)) continue;
        if (c->state == TCPS_SYN_RCVD) continue;
        if (!best || (int32_t)(c->acc_seq - best->acc_seq) < 0) best = c;
    }
    if (!best) return -NTOS_EAGAIN;
    best->flags &= (uint8_t)~SF_ACCEPTQ; best->parent = -1;
    if (ip_be) *ip_be = ip_to_be(best->rip);
    if (port) *port = best->rport;
    return (int)(best - n->socks);
}

static ssize_t take_err(struct net_sock *s)
{
    int e = s->err; s->err = 0; return -(ssize_t)e;
}

ssize_t net_sendto(net_t *n, int fd, const void *buf, size_t len, int flags, uint32_t ip_be, uint16_t port)
{
    (void)flags;
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    if (s->type == NET_SOCK_TCP) {
        if (s->err) return take_err(s);
        return tcp_send(n, s, (const uint8_t *)buf, len);
    }
    uint32_t dip = ip_from_be(ip_be); uint16_t dp = port;
    if (!dip && !port) { dip = s->rip; dp = s->rport; }
    if (!dip || !dp) return -NTOS_ENOTCONN;
    if (!n->configured) return -NTOS_EHOSTUNREACH;
    if (s->err) return take_err(s);
    int r = autobind(n, fd, s);
    if (r) return r;
    r = udp_send(n, s->lip, s->lport, dip, dp, buf, len);
    return r < 0 ? r : (ssize_t)len;
}
ssize_t net_send(net_t *n, int fd, const void *buf, size_t len, int flags)
{
    return net_sendto(n, fd, buf, len, flags, 0, 0);
}

ssize_t net_recvfrom(net_t *n, int fd, void *buf, size_t len, int flags, uint32_t *ip_be, uint16_t *port)
{
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    bool peek = (flags & 2) != 0;                       /* MSG_PEEK = 2 */
    if (s->type == NET_SOCK_TCP) {
        ssize_t r = tcp_recv(n, s, (uint8_t *)buf, len, peek);
        if (r >= 0 && ip_be) *ip_be = ip_to_be(s->rip);
        if (r >= 0 && port) *port = s->rport;
        return r;
    }
    if (s->uq_cnt == 0) return s->err ? take_err(s) : -NTOS_EAGAIN;
    struct udp_dgram *g = &s->uq[s->uq_head];
    size_t c = len < g->len ? len : g->len;
    memcpy(buf, g->data, c);
    if (ip_be) *ip_be = ip_to_be(g->ip);
    if (port) *port = g->port;
    if (!peek) { s->uq_head = (uint8_t)((s->uq_head + 1) % NET_UDP_QUEUE); s->uq_cnt--; }
    return (ssize_t)c;
}
ssize_t net_recv(net_t *n, int fd, void *buf, size_t len, int flags)
{
    return net_recvfrom(n, fd, buf, len, flags, 0, 0);
}

int net_shutdown(net_t *n, int fd, int how)
{
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    if (s->type != NET_SOCK_TCP) return -NTOS_EINVAL;
    if (s->state < TCPS_ESTABLISHED && s->state != TCPS_CLOSE_WAIT) return -NTOS_ENOTCONN;
    if (how == NTOS_SHUT_RD || how == NTOS_SHUT_RDWR) s->flags |= SF_RD_SHUT;
    if (how == NTOS_SHUT_WR || how == NTOS_SHUT_RDWR) tcp_shutdown_wr(n, s);
    return 0;
}

int net_close(net_t *n, int fd)
{
    struct net_sock *s = get(n, fd);
    if (!s) return -NTOS_EBADF;
    if (s->type == NET_SOCK_UDP) { sock_release(n, s); return 0; }
    tcp_close(n, s);
    return 0;
}

int net_poll_fds(net_t *n, struct ntos_pollfd *fds, int nfds)
{
    int ready = 0;
    for (int i = 0; i < nfds; i++) {
        struct net_sock *s = get(n, fds[i].fd);
        int16_t ev = fds[i].events, r = 0;
        if (!s) { fds[i].revents = NTOS_POLLERR; ready++; continue; }
        if (s->err) r |= NTOS_POLLERR;
        if (s->type == NET_SOCK_UDP) {
            if (s->uq_cnt) r |= NTOS_POLLIN;
            r |= NTOS_POLLOUT;
        } else if (s->state == TCPS_LISTEN) {
            for (int k = 0; k < NET_MAX_SOCKETS; k++) {
                struct net_sock *c = &n->socks[k];
                if (c->used && c->parent == fds[i].fd && (c->flags & SF_ACCEPTQ) && c->state != TCPS_SYN_RCVD) { r |= NTOS_POLLIN; break; }
            }
        } else {
            if (s->rx_len || (s->flags & SF_RCVD_FIN)) r |= NTOS_POLLIN;
            if ((s->state == TCPS_ESTABLISHED || s->state == TCPS_CLOSE_WAIT) &&
                !(s->flags & SF_FIN_QUEUED) && s->tx_len < s->tx_size) r |= NTOS_POLLOUT;
            if (s->state == TCPS_CLOSED && s->connecting) r |= NTOS_POLLHUP | NTOS_POLLIN | NTOS_POLLOUT;
            if ((s->flags & SF_RCVD_FIN) && (s->flags & SF_FIN_QUEUED)) r |= NTOS_POLLHUP;
        }
        r &= (int16_t)(ev | NTOS_POLLERR | NTOS_POLLHUP);
        fds[i].revents = r;
        if (r) ready++;
    }
    return ready;
}

int net_tcp_state(net_t *n, int fd)
{
    if (fd < 0 || fd >= NET_MAX_SOCKETS || !n->socks[fd].used) return -NTOS_EBADF;
    return n->socks[fd].state;
}
int net_tcp_wscale(net_t *n, int fd)
{
    if (fd < 0 || fd >= NET_MAX_SOCKETS || !n->socks[fd].used) return -NTOS_EBADF;
    return n->socks[fd].ws_ok ? n->socks[fd].snd_ws : -1;
}
int net_sockets_in_use(const net_t *n)
{
    int c = 0;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) c += n->socks[i].used;
    return c;
}
