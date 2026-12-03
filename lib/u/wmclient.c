/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* struct ntos_wm_client over system calls. SYS_WIN_EVENT returns the next event of ANY window of the
 * process, while the client table asks per window: events for other windows are parked in a small
 * stash until their window asks. */
#include <ntos.h>
#include <string.h>
#include "ntos_wm.h"

#define STASH 64
static struct ntos_event stash[STASH];
static int nstash;

static void stash_push(const struct ntos_event *e)
{
    if (nstash == STASH) { memmove(stash, stash + 1, (STASH - 1) * sizeof stash[0]); nstash--; }
    stash[nstash++] = *e;
}

static int c_create(void *c, const struct ntos_win_desc *d) { (void)c; return (int)sys_call6(SYS_WIN_CREATE, (long)d, 0, 0, 0, 0, 0); }
static void c_destroy(void *c, int id) { (void)c; sys_call6(SYS_WIN_DESTROY, id, 0, 0, 0, 0, 0); }
static int c_surface(void *c, int id, struct ntos_surface *o) { (void)c; return (int)sys_call6(SYS_WIN_SURFACE, id, (long)o, 0, 0, 0, 0); }
static int c_present(void *c, int id, const struct ntos_rect *r, int n) { (void)c; return (int)sys_call6(SYS_WIN_PRESENT, id, (long)r, n, 0, 0, 0); }
static int c_set(void *c, int id, int prop, uint64_t v) { (void)c; return (int)sys_call6(SYS_WIN_SET, id, prop, (long)v, 0, 0, 0); }
static void c_screen(void *c, struct ntos_screen_info *o) { (void)c; sys_call6(SYS_SCREEN_INFO, (long)o, 0, 0, 0, 0, 0); }
static int c_list(void *c, struct wm_win_info *o, int max) { (void)c; return (int)sys_call6(SYS_WIN_LIST, (long)o, max, 0, 0, 0, 0); }
static void c_activate(void *c, int id) { (void)c; sys_call6(SYS_WIN_ACTIVATE, id, 0, 0, 0, 0, 0); }
static void c_minimize(void *c, int id) { (void)c; sys_call6(SYS_WIN_MINIMIZE, id, 0, 0, 0, 0, 0); }
static void c_close(void *c, int id) { (void)c; sys_call6(SYS_WIN_CLOSE_REQ, id, 0, 0, 0, 0, 0); }
static void c_work(void *c, const struct ntos_rect *r) { (void)c; sys_call6(SYS_WIN_WORK_AREA, (long)r, 0, 0, 0, 0, 0); }

static int c_next(void *c, int id, struct ntos_event *ev)
{
    (void)c;
    for (;;) {
        for (int i = 0; i < nstash; i++)
            if (stash[i].window == id) {
                *ev = stash[i];
                memmove(stash + i, stash + i + 1, (size_t)(nstash - i - 1) * sizeof stash[0]);
                nstash--;
                return 1;
            }
        struct ntos_event e;
        if (sys_call6(SYS_WIN_EVENT, (long)&e, 0, 0, 0, 0, 0) != 1) return 0;
        stash_push(&e);
    }
}

int ntos_wm_wait(uint64_t timeout_ms)
{
    if (nstash) return 1;
    struct ntos_event e;
    if (sys_call6(SYS_WIN_EVENT, (long)&e, (long)timeout_ms, 0, 0, 0, 0) != 1) return 0;
    stash_push(&e);
    return 1;
}

void ntos_wm_client_sys(struct ntos_wm_client *c)
{
    memset(c, 0, sizeof *c);
    c->create = c_create; c->destroy = c_destroy; c->surface = c_surface; c->present = c_present;
    c->next_event = c_next; c->set = c_set; c->screen_info = c_screen; c->list = c_list;
    c->activate = c_activate; c->minimize = c_minimize; c->request_close = c_close; c->set_work_area = c_work;
}
