/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "wm_client.h"

static int  d_create(void *c, const struct ntos_win_desc *d) { return wm_create(c, d); }
static void d_destroy(void *c, int id) { wm_destroy(c, id); }
static int  d_surface(void *c, int id, struct ntos_surface *o) { return wm_surface(c, id, o); }
static int  d_present(void *c, int id, const struct ntos_rect *r, int n) { return wm_present(c, id, r, n); }
static int  d_next(void *c, int id, struct ntos_event *e) { return wm_next_event(c, id, e); }
static int  d_set(void *c, int id, int p, uint64_t v) { return wm_set(c, id, p, v); }
static void d_screen(void *c, struct ntos_screen_info *o) { wm_screen_info(c, o); }
static int  d_list(void *c, struct wm_win_info *o, int m) { return wm_list(c, o, m); }
static void d_activate(void *c, int id) { wm_activate(c, id); }
static void d_minimize(void *c, int id) { wm_minimize(c, id); }
static void d_close(void *c, int id) { wm_request_close(c, id); }
static void d_work(void *c, const struct ntos_rect *r) { wm_set_work_area(c, r); }

static uint32_t d_get_theme(void *c) { return wm_theme_code(c); }
static void d_set_theme(void *c, uint32_t code) { wm_set_theme_code(c, code); }

void wm_client_direct(struct ntos_wm_client *c, struct wm *wm)
{
    c->ctx = wm;
    c->create = d_create; c->destroy = d_destroy; c->surface = d_surface; c->present = d_present;
    c->next_event = d_next; c->set = d_set; c->screen_info = d_screen; c->list = d_list;
    c->activate = d_activate; c->minimize = d_minimize; c->request_close = d_close; c->set_work_area = d_work;
    c->get_theme = d_get_theme; c->set_theme = d_set_theme;
}
