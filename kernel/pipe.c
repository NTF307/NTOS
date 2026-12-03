/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Anonymous pipes (SYS_PIPE): a 4 KiB ring, one read end and one write end, each a struct file so they are
 * inherited, dup'ed by SYS_SPAWN_EX and closed by file_unref/process exit like any other fd. EOF once the write
 * end is gone; writing without a reader is -EPIPE. Waiters sleep on the pipe's waitq and on the shared poll
 * sequence (SYS_POLL). */
#include "proc.h"
#include "vfs.h"

#define PIPE_BUF_SZ 4096

struct kpipe {
    struct waitq wq;                 /* guards everything below */
    uint8_t buf[PIPE_BUF_SZ];
    uint32_t head, count;
    int readers, writers, refs;
};

int pipe_create(struct file **rd, struct file **wr)
{
    struct kpipe *k = kzalloc(sizeof *k);
    struct file *r = kzalloc(sizeof *r), *w = kzalloc(sizeof *w);
    if (!k || !r || !w) { kfree(k); kfree(r); kfree(w); return -NTOS_ENOMEM; }
    k->wq = (struct waitq)WAITQ_INIT;
    k->readers = k->writers = 1;
    k->refs = 2;
    r->refs = w->refs = 1;
    r->flags = NTOS_O_READ;  w->flags = NTOS_O_WRITE;
    r->pipe = w->pipe = k;
    r->pipe_w = 0; w->pipe_w = 1;
    *rd = r; *wr = w;
    return 0;
}

/* last reference to an end is gone (called from file_unref after the struct file is freed) */
void pipe_end_closed(struct kpipe *k, int is_write)
{
    spin_lock(&k->wq.lock);
    if (is_write) k->writers--; else k->readers--;
    waitq_wake_all(&k->wq);
    int last = --k->refs == 0;
    spin_unlock(&k->wq.lock);
    poll_wake();
    if (last) kfree(k);
}

ssize_t pipe_read(struct file *f, void *ubuf, size_t n, int user)
{
    struct kpipe *k = f->pipe;
    struct proc *p = current()->proc;
    uint8_t tmp[256];
    size_t done = 0;
    if (f->pipe_w) return -NTOS_EBADF;
    while (done < n) {
        size_t c = 0;
        spin_lock(&k->wq.lock);
        for (;;) {
            if (k->count) {
                c = k->count < sizeof tmp ? k->count : sizeof tmp;
                if (c > n - done) c = n - done;
                for (size_t i = 0; i < c; i++) tmp[i] = k->buf[(k->head + i) % PIPE_BUF_SZ];
                k->head = (k->head + (uint32_t)c) % PIPE_BUF_SZ;
                k->count -= (uint32_t)c;
                waitq_wake_all(&k->wq);
                break;
            }
            if (!k->writers || done || (p && p->killed)) break;     /* EOF, or return what we have */
            proc_wait_on(&k->wq, 0);
        }
        int killed = p && p->killed;
        spin_unlock(&k->wq.lock);
        if (!c) { if (!done && killed) return -NTOS_EAGAIN; break; }
        poll_wake();
        if (user ? copy_to_user((uint8_t *)ubuf + done, tmp, c) : (memcpy((uint8_t *)ubuf + done, tmp, c), 0))
            return done ? (ssize_t)done : -NTOS_EFAULT;
        done += c;
    }
    return (ssize_t)done;
}

ssize_t pipe_write(struct file *f, const void *ubuf, size_t n, int user)
{
    struct kpipe *k = f->pipe;
    struct proc *p = current()->proc;
    uint8_t tmp[256];
    size_t done = 0;
    if (!f->pipe_w) return -NTOS_EBADF;
    while (done < n) {
        size_t c = n - done < sizeof tmp ? n - done : sizeof tmp, off = 0;
        if (user ? copy_from_user(tmp, (const uint8_t *)ubuf + done, c) : (memcpy(tmp, (const uint8_t *)ubuf + done, c), 0))
            return done ? (ssize_t)done : -NTOS_EFAULT;
        while (off < c) {
            spin_lock(&k->wq.lock);
            if (!k->readers) { spin_unlock(&k->wq.lock); return done + off ? (ssize_t)(done + off) : -NTOS_EPIPE; }
            size_t space = PIPE_BUF_SZ - k->count;
            if (!space) {
                if (p && p->killed) { spin_unlock(&k->wq.lock); return done + off ? (ssize_t)(done + off) : -NTOS_EAGAIN; }
                proc_wait_on(&k->wq, 0);
                spin_unlock(&k->wq.lock);
                continue;
            }
            size_t m = c - off < space ? c - off : space;
            for (size_t i = 0; i < m; i++) k->buf[(k->head + k->count + i) % PIPE_BUF_SZ] = tmp[off + i];
            k->count += (uint32_t)m;
            off += m;
            waitq_wake_all(&k->wq);
            spin_unlock(&k->wq.lock);
            poll_wake();
        }
        done += c;
    }
    return (ssize_t)done;
}

/* SYS_POLL readiness of one end */
int pipe_revents(struct file *f, int events)
{
    struct kpipe *k = f->pipe;
    int r = 0;
    spin_lock(&k->wq.lock);
    if (!f->pipe_w) {
        if (k->count) r |= NTOS_POLLIN;
        if (!k->writers) r |= NTOS_POLLHUP | NTOS_POLLIN;           /* EOF is readable */
    } else {
        if (!k->readers) r |= NTOS_POLLERR;
        else if (k->count < PIPE_BUF_SZ) r |= NTOS_POLLOUT;
    }
    spin_unlock(&k->wq.lock);
    return r & (events | NTOS_POLLERR | NTOS_POLLHUP);
}
