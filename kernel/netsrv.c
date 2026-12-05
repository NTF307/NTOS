/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Kernel side of networking: the netdev registry (drivers -> stack), the network thread, one mutex around
 * the TCP/IP stack, and SYS_SOCKET..SYS_SHUTDOWN. Socket fds live in the process fd table as struct file
 * with `sock` set, so read/write/close work on them too. Blocking follows net.h: sleep until
 * net_generation() changes, then retry the non-blocking call. */
#include "proc.h"
#include "vfs.h"
#include "../net/net.h"

#define MAXDEV   4
#define RXSLOTS  128
#define MAXPOLL  64

struct rxslot { uint16_t len; uint8_t d[NTOS_ETH_FRAME_MAX + 8]; };

static struct ntos_netdev *devs[MAXDEV];
static int ndevs;
static struct ntos_netdev *active;               /* the NIC the stack runs on */
static net_t *stack;
static struct mutex ping_mx = MUTEX_INIT;
static struct mutex net_mx = MUTEX_INIT;         /* guards the stack: rx, timers, socket API */
static struct waitq netq = WAITQ_INIT;           /* wakes the network thread (frames, link, kick); also guards the ring */
static struct waitq gen_wq = WAITQ_INIT;         /* socket callers sleeping on net_generation */
static struct rxslot ring[RXSLOTS];
static uint32_t rx_head, rx_tail;
static volatile int kick;
static volatile uint32_t rx_overflow;
static int announced;
static int net_started;

/* ---- driver side ---------------------------------------------------------------------------------------- */
int netdev_register(struct ntos_netdev *dev)
{
    spin_lock(&netq.lock);
    int idx = 0;
    while (idx < ndevs && devs[idx]) idx++;                                  /* a slot freed by netdev_unregister, or the next one */
    if (idx >= MAXDEV) { spin_unlock(&netq.lock); return -NTOS_ENOSPC; }
    devs[idx] = dev;
    if (idx == ndevs) ndevs++;
    spin_unlock(&netq.lock);
    dev->name[0] = 'e'; dev->name[1] = 't'; dev->name[2] = 'h'; dev->name[3] = (char)('0' + idx); dev->name[4] = 0;
    kprintf("NTOS: net: %s mac=%02x:%02x:%02x:%02x:%02x:%02x link=%s\n", dev->name, dev->mac[0], dev->mac[1], dev->mac[2],
            dev->mac[3], dev->mac[4], dev->mac[5], dev->link_up ? "up" : "down");
    spin_lock(&netq.lock);
    kick = 1;
    waitq_wake_one(&netq);
    spin_unlock(&netq.lock);
    return 0;
}

void netdev_rx(struct ntos_netdev *dev, const void *frame, size_t len)
{
    if (len == 0 || len > NTOS_ETH_FRAME_MAX + 4) { dev->rx_dropped++; return; }
    spin_lock(&netq.lock);
    int reg = 0;
    for (int i = 0; i < ndevs && !reg; i++) reg = devs[i] == dev;
    if (!reg) { spin_unlock(&netq.lock); return; }                           /* unregistered (unplugged): ignore */
    if (dev != active || rx_head - rx_tail >= RXSLOTS) {
        if (dev == active) rx_overflow++;
        dev->rx_dropped++;
        spin_unlock(&netq.lock);
        return;
    }
    struct rxslot *s = &ring[rx_head % RXSLOTS];
    s->len = (uint16_t)len;
    memcpy(s->d, frame, len);
    rx_head++;
    dev->rx_packets++;
    waitq_wake_one(&netq);
    spin_unlock(&netq.lock);
}

/* What the stack is bound to while no NIC is usable (after the active one was unplugged): every frame is refused. */
static int null_xmit(struct ntos_netdev *dev, const void *frame, size_t len) { (void)frame; (void)len; dev->tx_dropped++; return -NTOS_EAGAIN; }
static const struct ntos_netdev_ops null_ops = { null_xmit, 0 };
static struct ntos_netdev null_dev = { "none", { 0 }, NTOS_ETH_MTU, false, 0, &null_ops, 0, 0, 0, 0, 0, 0 };
void netdev_link_changed(struct ntos_netdev *dev, bool up, uint32_t speed_mbps)
{
    dev->link_up = up;
    dev->speed_mbps = speed_mbps;
    spin_lock(&netq.lock);
    kick = 1;
    waitq_wake_one(&netq);
    spin_unlock(&netq.lock);
}

void netdev_unregister(struct ntos_netdev *dev)
{
    mutex_lock(&net_mx);                          /* every call into the stack (rx, xmit, timers) runs under net_mx: none is in flight now */
    spin_lock(&netq.lock);
    for (int i = 0; i < ndevs; i++) if (devs[i] == dev) devs[i] = 0;
    while (ndevs && !devs[ndevs - 1]) ndevs--;
    int was_active = active == dev;
    if (was_active) active = 0;                   /* netdev_rx ignores it from here on */
    spin_unlock(&netq.lock);
    if (was_active && stack) { net_set_dev(stack, &null_dev); announced = 0; }
    mutex_unlock(&net_mx);
    kprintf("NTOS: net: %s removed\n", dev->name);
    spin_lock(&netq.lock);
    kick = 1;
    waitq_wake_one(&netq);                        /* the network thread picks the next NIC with link up */
    spin_unlock(&netq.lock);
}

/* ---- backend for the stack -------------------------------------------------------------------------------- */
static void *be_alloc(void *c, size_t n) { (void)c; return kmalloc(n); }
static void be_free(void *c, void *p) { (void)c; kfree(p); }
static uint64_t be_now(void *c) { (void)c; return time_ms(); }
static uint32_t be_random(void *c) { (void)c; uint32_t v; random_bytes(&v, sizeof v); return v; }
static volatile uint32_t poll_seq;               /* bumped on any network or pipe state change; SYS_POLL sleeps on it */
static struct waitq poll_wq = WAITQ_INIT;

void poll_wake(void)
{
    spin_lock(&poll_wq.lock);
    poll_seq++;
    waitq_wake_all(&poll_wq);
    spin_unlock(&poll_wq.lock);
}

static void be_wake(void *c)
{
    (void)c;
    spin_lock(&gen_wq.lock);
    waitq_wake_all(&gen_wq);
    spin_unlock(&gen_wq.lock);
    poll_wake();
}
static const struct net_backend backend = { 0, be_alloc, be_free, be_now, be_random, be_wake };

static void ip_str(char *o, uint32_t ip_be)
{
    const uint8_t *b = (const uint8_t *)&ip_be;
    for (int i = 0; i < 4; i++) {
        if (b[i] >= 100) *o++ = (char)('0' + b[i] / 100);
        if (b[i] >= 10) *o++ = (char)('0' + b[i] / 10 % 10);
        *o++ = (char)('0' + b[i] % 10);
        if (i < 3) *o++ = '.';
    }
    *o = 0;
}

/* ---- the network thread ------------------------------------------------------------------------------------ */
static uint8_t tmpframe[NTOS_ETH_FRAME_MAX + 8];
static struct ntos_net_config want_cfg;          /* SYS_NET_CONFIG: applied now, and to a stack created later */

/* Bind the stack to the first NIC with link up: create it on first use, move it when the previous NIC was unplugged. */
static void pick_device(void)
{
    if (stack && active) return;
    struct ntos_netdev *d = 0;
    spin_lock(&netq.lock);
    for (int i = 0; i < ndevs && !d; i++) if (devs[i] && devs[i]->link_up) d = devs[i];
    spin_unlock(&netq.lock);
    if (!d) return;
    int moving = stack != 0;
    if (!moving) {
        struct net_config cfg = { 0 };
        stack = net_create(&backend, d, &cfg);
        if (!stack) { kprintf("NTOS: net: out of memory creating the stack\n"); return; }
    } else {
        net_set_dev(stack, d);
        announced = 0;
    }
    spin_lock(&netq.lock);
    active = d;
    spin_unlock(&netq.lock);
    if (want_cfg.mode == NTOS_NET_STATIC) {
        kprintf("NTOS: net: using %s, static address\n", d->name);
        net_set_static(stack, want_cfg.ip_be, want_cfg.mask_be, want_cfg.gateway_be, want_cfg.dns_be[0], want_cfg.dns_be[1]);
    } else {
        kprintf("NTOS: net: using %s, starting DHCP\n", d->name);
        if (moving) net_use_dhcp(stack); else net_up(stack);
    }
}

static int net_config_set(uint64_t uaddr)
{
    struct ntos_net_config c;
    if (copy_from_user(&c, (const void *)uaddr, sizeof c)) return -NTOS_EFAULT;
    if (c.mode == NTOS_NET_STATIC) {
        uint32_t m = __builtin_bswap32(c.mask_be);                     /* host order: ones then zeros */
        if (!c.ip_be || !m || ((~m + 1) & ~m)) return -NTOS_EINVAL;
    } else if (c.mode != NTOS_NET_DHCP) {
        return -NTOS_EINVAL;
    } else {
        memset(&c, 0, sizeof c);
    }
    mutex_lock(&net_mx);
    want_cfg = c;
    if (stack) {
        if (c.mode == NTOS_NET_STATIC) net_set_static(stack, c.ip_be, c.mask_be, c.gateway_be, c.dns_be[0], c.dns_be[1]);
        else net_use_dhcp(stack);
        announced = 0;
    }
    mutex_unlock(&net_mx);
    kprintf("NTOS: net: config %s\n", c.mode == NTOS_NET_STATIC ? "static" : "dhcp");
    spin_lock(&netq.lock);                                              /* let the thread run the new timers now */
    kick = 1;
    waitq_wake_one(&netq);
    spin_unlock(&netq.lock);
    return 0;
}

static void net_thread(void *arg)
{
    (void)arg;
    for (;;) {
        mutex_lock(&net_mx);
        pick_device();
        for (;;) {
            spin_lock(&netq.lock);
            if (rx_tail == rx_head) { spin_unlock(&netq.lock); break; }
            struct rxslot *s = &ring[rx_tail % RXSLOTS];
            size_t len = s->len;
            memcpy(tmpframe, s->d, len);
            rx_tail++;
            spin_unlock(&netq.lock);
            if (stack) net_rx(stack, tmpframe, len);
        }
        uint32_t t = 0xFFFFFFFFu;
        if (stack) {
            if (net_next_timer(stack) == 0) net_poll(stack);
            t = net_next_timer(stack);
            struct ntos_net_info ni;
            if (!announced && net_info_get(stack, &ni) == 0 && ni.configured) {
                char a[16], g[16], d[16];
                ip_str(a, ni.ip_be); ip_str(g, ni.gateway_be); ip_str(d, ni.dns_be[0]);
                kprintf("NTOS: net ok ip=%s gw=%s dns=%s\n", a, g, d);
                announced = 1;
            }
        }
        mutex_unlock(&net_mx);
        spin_lock(&netq.lock);
        if (rx_tail == rx_head && !kick) {
            uint64_t ms = (t == 0xFFFFFFFFu || t > 500) ? 500 : (t ? t : 1);
            waitq_wait_timeout(&netq, ms);
        }
        kick = 0;
        spin_unlock(&netq.lock);
    }
}

void net_start(void)
{
    if (net_started) return;
    net_started = 1;
    thread_create("net", net_thread, 0);
}

/* ---- blocking helpers -------------------------------------------------------------------------------------- */
static inline uint32_t gen_now(void) { return net_generation(stack); }

/* Sleeps until the generation moves off `gen`, the timeout (ms, 0 = none) or a kill. Returns 1 on timeout. */
static int wait_gen(struct proc *p, uint32_t gen, uint64_t ms)
{
    int to = 0;
    spin_lock(&gen_wq.lock);
    if (gen_now() == gen && !p->killed) to = proc_wait_on(&gen_wq, ms);
    spin_unlock(&gen_wq.lock);
    return to;
}

/* run `expr` (a call into the stack) under the mutex until it stops returning -EAGAIN */
#define NET_BLOCK(p, r, expr)                                                       \
    do {                                                                            \
        for (;;) {                                                                  \
            mutex_lock(&net_mx);                                                    \
            (r) = (expr);                                                           \
            uint32_t gen_ = gen_now();                                              \
            mutex_unlock(&net_mx);                                                  \
            if ((r) != -NTOS_EAGAIN) break;                                         \
            if ((p)->killed) break;                                                 \
            wait_gen((p), gen_, 0);                                                 \
        }                                                                           \
    } while (0)

/* ---- socket files ------------------------------------------------------------------------------------------ */
static int sock_file_new(struct proc *p, int sock)
{
    struct file *f = kzalloc(sizeof *f);
    if (!f) return -NTOS_ENOMEM;
    f->refs = 1;
    f->flags = NTOS_O_READ | NTOS_O_WRITE;
    f->sock = sock + 1;
    int fd = fd_alloc(p, f);
    if (fd < 0) { mutex_lock(&net_mx); net_close(stack, sock); mutex_unlock(&net_mx); kfree(f); }
    return fd;
}

static int sock_of(struct proc *p, int fd, struct file **fp)
{
    struct file *f = fd_get(p, fd);
    if (!f) return -NTOS_EBADF;
    if (!f->sock) { file_unref(f); return -NTOS_EBADF; }
    *fp = f;
    return f->sock - 1;
}

void netfile_close(int sock)
{
    if (!stack) return;
    mutex_lock(&net_mx);
    net_close(stack, sock);
    mutex_unlock(&net_mx);
}

static ssize_t sock_send(struct proc *p, int sock, const void *ubuf, size_t n, int user)
{
    uint8_t tmp[1460];
    size_t done = 0;
    while (done < n || n == 0) {
        size_t c = n - done < sizeof tmp ? n - done : sizeof tmp;
        if (user ? copy_from_user(tmp, (const uint8_t *)ubuf + done, c) : (memcpy(tmp, (const uint8_t *)ubuf + done, c), 0))
            return done ? (ssize_t)done : -NTOS_EFAULT;
        ssize_t r;
        NET_BLOCK(p, r, net_send(stack, sock, tmp, c, 0));
        if (r < 0) return done ? (ssize_t)done : r;
        done += (size_t)r;
        if (n == 0 || (size_t)r < c) break;
    }
    return (ssize_t)done;
}

static ssize_t sock_recv(struct proc *p, int sock, void *ubuf, size_t n, int user)
{
    uint8_t tmp[1460];
    if (n > sizeof tmp) n = sizeof tmp;
    ssize_t r;
    NET_BLOCK(p, r, net_recv(stack, sock, tmp, n, 0));
    if (r > 0 && (user ? copy_to_user(ubuf, tmp, (size_t)r) : (memcpy(ubuf, tmp, (size_t)r), 0))) return -NTOS_EFAULT;
    return r;
}

ssize_t netfile_read(struct file *f, void *buf, size_t n, int user)
{
    if (!stack) return -NTOS_EBADF;
    return sock_recv(current()->proc, f->sock - 1, buf, n, user);
}

ssize_t netfile_write(struct file *f, const void *buf, size_t n, int user)
{
    if (!stack) return -NTOS_EBADF;
    return sock_send(current()->proc, f->sock - 1, buf, n, user);
}

/* ---- system calls ------------------------------------------------------------------------------------------ */
static int64_t sys_poll(struct proc *p, uint64_t upfds, int nfds, int64_t timeout_ms)
{
    struct ntos_pollfd pf[MAXPOLL], sp[MAXPOLL];
    struct file *files[MAXPOLL];
    int map[MAXPOLL], nsock = 0;
    if (nfds < 0 || nfds > MAXPOLL) return -NTOS_EINVAL;
    if (nfds && copy_from_user(pf, (const void *)upfds, (size_t)nfds * sizeof pf[0])) return -NTOS_EFAULT;
    for (int i = 0; i < nfds; i++) {
        files[i] = fd_get(p, pf[i].fd);
        if (files[i] && files[i]->sock) { sp[nsock] = pf[i]; sp[nsock].fd = files[i]->sock - 1; map[nsock++] = i; }
    }
    uint64_t t0 = time_ms();
    int64_t r = 0;
    for (;;) {
        spin_lock(&poll_wq.lock);
        uint32_t seq = poll_seq;                          /* read before looking: a later change wakes us */
        spin_unlock(&poll_wq.lock);
        int cnt = 0;
        for (int i = 0; i < nfds; i++) {
            struct file *f = files[i];
            pf[i].revents = 0;
            if (!f) pf[i].revents = NTOS_POLLERR;
            else if (f->sock) continue;
            else if (f->pipe) pf[i].revents = (int16_t)pipe_revents(f, pf[i].events);
            else pf[i].revents = (int16_t)(pf[i].events & (NTOS_POLLIN | NTOS_POLLOUT));       /* plain files are always ready */
            if (pf[i].revents) cnt++;
        }
        if (nsock && stack) {
            mutex_lock(&net_mx);
            cnt += net_poll_fds(stack, sp, nsock);
            mutex_unlock(&net_mx);
            for (int k = 0; k < nsock; k++) pf[map[k]].revents = sp[k].revents;
        }
        if (cnt > 0) { r = cnt; break; }
        if (timeout_ms == 0 || p->killed) break;
        uint64_t left = 0;
        if (timeout_ms > 0) {
            uint64_t el = time_ms() - t0;
            if (el >= (uint64_t)timeout_ms) break;
            left = (uint64_t)timeout_ms - el;
        }
        spin_lock(&poll_wq.lock);
        if (poll_seq == seq && !p->killed) proc_wait_on(&poll_wq, left);
        spin_unlock(&poll_wq.lock);
    }
    for (int i = 0; i < nfds; i++) if (files[i]) file_unref(files[i]);
    if (nfds && copy_to_user((void *)upfds, pf, (size_t)nfds * sizeof pf[0])) return -NTOS_EFAULT;
    return r;
}

int64_t net_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    if (nr == SYS_NET_CONFIG) return net_config_set(a0);
    if (nr == SYS_SOCKET && a0 != NET_SOCK_TCP && a0 != NET_SOCK_UDP) return -NTOS_EINVAL;   /* bad args first, even with no NIC */
    if (!stack) {
        if (nr == SYS_NET_INFO) {
            struct ntos_net_info z;
            memset(&z, 0, sizeof z);
            if (active) memcpy(z.mac, active->mac, 6);
            return copy_to_user((void *)a0, &z, sizeof z) ? -NTOS_EFAULT : 0;
        }
        if (nr == SYS_POLL) return sys_poll(p, a0, (int)a1, (int64_t)a2);
        return -NTOS_ENOENT;                                           /* no network device */
    }
    struct file *f = 0;
    int s, r;
    switch (nr) {
    case SYS_SOCKET:
        if (a0 != NET_SOCK_TCP && a0 != NET_SOCK_UDP) return -NTOS_EINVAL;
        mutex_lock(&net_mx);
        r = net_socket(stack, (int)a0);
        mutex_unlock(&net_mx);
        return r < 0 ? r : sock_file_new(p, r);
    case SYS_CONNECT:
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        NET_BLOCK(p, r, net_connect(stack, s, (uint32_t)a1, (uint16_t)a2));
        file_unref(f);
        return r;
    case SYS_BIND:
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        mutex_lock(&net_mx);
        r = net_bind(stack, s, (uint32_t)a1, (uint16_t)a2);
        mutex_unlock(&net_mx);
        file_unref(f);
        return r;
    case SYS_LISTEN:
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        mutex_lock(&net_mx);
        r = net_listen(stack, s, (int)a1);
        mutex_unlock(&net_mx);
        file_unref(f);
        return r;
    case SYS_ACCEPT: {                                       /* (fd, uint32 *ip_be, uint16 *port) -> new fd */
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        uint32_t ip = 0;
        uint16_t port = 0;
        NET_BLOCK(p, r, net_accept(stack, s, &ip, &port));
        file_unref(f);
        if (r < 0) return r;
        if ((a1 && copy_to_user((void *)a1, &ip, 4)) || (a2 && copy_to_user((void *)a2, &port, 2))) {
            netfile_close(r);
            return -NTOS_EFAULT;
        }
        return sock_file_new(p, r);
    }
    case SYS_SEND: {
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        ssize_t n = sock_send(p, s, (const void *)a1, a2, 1);
        file_unref(f);
        return n;
    }
    case SYS_RECV: {
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        ssize_t n = sock_recv(p, s, (void *)a1, a2, 1);
        file_unref(f);
        return n;
    }
    case SYS_SENDTO: {                                       /* (fd, buf, len, flags, ip_be, port) */
        uint8_t tmp[1472];
        if (a2 > sizeof tmp) return -NTOS_EINVAL;
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        ssize_t n;
        if (copy_from_user(tmp, (const void *)a1, a2)) n = -NTOS_EFAULT;
        else NET_BLOCK(p, n, net_sendto(stack, s, tmp, a2, (int)a3, (uint32_t)a4, (uint16_t)a5));
        file_unref(f);
        return n;
    }
    case SYS_RECVFROM: {                                     /* (fd, buf, len, flags, uint32 *ip_be, uint16 *port) */
        uint8_t tmp[1472];
        uint32_t ip = 0;
        uint16_t port = 0;
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        size_t cap = a2 < sizeof tmp ? a2 : sizeof tmp;
        ssize_t n;
        NET_BLOCK(p, n, net_recvfrom(stack, s, tmp, cap, (int)a3, &ip, &port));
        file_unref(f);
        if (n < 0) return n;
        if (copy_to_user((void *)a1, tmp, (size_t)n) || (a4 && copy_to_user((void *)a4, &ip, 4)) ||
            (a5 && copy_to_user((void *)a5, &port, 2)))
            return -NTOS_EFAULT;
        return n;
    }
    case SYS_SHUTDOWN:
        if ((s = sock_of(p, (int)a0, &f)) < 0) return s;
        mutex_lock(&net_mx);
        r = net_shutdown(stack, s, (int)a1);
        mutex_unlock(&net_mx);
        file_unref(f);
        return r;
    case SYS_DNS_RESOLVE: {                                  /* (const char *host, uint32 *ip_be) */
        char host[256];
        int len = strncpy_from_user(host, (const char *)a0, sizeof host);
        if (len < 0) return len;
        uint32_t ip = 0;
        NET_BLOCK(p, r, net_dns_resolve(stack, host, &ip));
        if (r) return r;
        return copy_to_user((void *)a1, &ip, 4) ? -NTOS_EFAULT : 0;
    }
    case SYS_NET_INFO: {
        struct ntos_net_info ni;
        mutex_lock(&net_mx);
        r = net_info_get(stack, &ni);
        mutex_unlock(&net_mx);
        if (r) return r;
        return copy_to_user((void *)a0, &ni, sizeof ni) ? -NTOS_EFAULT : 0;
    }
    case SYS_POLL: return sys_poll(p, a0, (int)a1, (int64_t)a2);
    case SYS_PING: {                                         /* (ip_be, seq << 16 | payload_len, timeout_ms, uint32 *rtt_ms) */
        uint16_t seq = (uint16_t)(a1 >> 16), plen = (uint16_t)a1 ? (uint16_t)a1 : 32;
        uint32_t rtt = 0;
        mutex_lock(&ping_mx);                                /* the stack tracks one outstanding echo request */
        uint64_t t0 = time_ms(), tmo = a2 ? a2 : 3000;
        for (;;) {                                            /* -EAGAIN: ARP for the next hop is in flight, resend shortly */
            mutex_lock(&net_mx);
            r = net_ping_send(stack, (uint32_t)a0, seq, plen);
            uint32_t gen0 = gen_now();
            mutex_unlock(&net_mx);
            if (r != -NTOS_EAGAIN) break;
            if (p->killed) break;
            if (time_ms() - t0 >= tmo) { r = -NTOS_ETIMEDOUT; break; }
            wait_gen(p, gen0, 50);
        }
        while (r == 0) {                                      /* request is out: wait for the reply */
            uint16_t rs = 0;
            uint32_t from;
            mutex_lock(&net_mx);
            int q = net_ping_result(stack, &rs, &rtt, &from);
            uint32_t gen = gen_now();
            mutex_unlock(&net_mx);
            if (q == 0 && rs == seq) break;                   /* reply */
            if (q != -NTOS_EAGAIN && q != 0) { r = q; break; }
            if (p->killed) { r = -NTOS_EAGAIN; break; }
            if (time_ms() - t0 >= tmo) { r = -NTOS_ETIMEDOUT; break; }
            wait_gen(p, gen, 100);
        }
        mutex_unlock(&ping_mx);
        if (r == 0 && a3 && copy_to_user((void *)a3, &rtt, 4)) return -NTOS_EFAULT;
        return r;
    }
    }
    return -NTOS_ENOSYS;
}
