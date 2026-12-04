/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* claude-gui: OS glue for the Claude chat window (claude_gui.c). Reuses the console client's config file and
 * tool executors (claude_shared.h); the HTTP/TLS client is the same one, with a receive that polls in 50 ms slices
 * and pumps the window so the UI stays alive while the reply streams, and can abort for Stop.
 *
 *   claude-gui [--base-url=URL] [--key=KEY] [--model=M] [--effort=E]
 * The key comes from /config/claude.conf (saved to the boot disk with the rest of /config); it is never printed or logged. */
#include <ntos.h>
#include <ntos_net.h>
#include <stdio.h>
#include <string.h>
#include "claude_shared.h"
#include "claude_gui.h"
#include "../../gui/app/ntos_app.h"

#define RECV_TIMEOUT_MS 60000

static struct http_client client;                       /* ~65 KB */
static struct http_platform plat;

struct gp { struct cg_stream *st; int aborted; };
static struct gp GP;

static long gp_recv(void *ctx, int h, void *buf, size_t len)
{
    struct gp *g = ctx;
    uint64_t t0 = sys_time_ms();
    for (;;) {
        if (g->st && g->st->pump && g->st->pump(g->st->user)) { g->aborted = 1; return -NTOS_EIO; }
        struct ntos_pollfd p = { h, NTOS_POLLIN, 0 };
        int r = sys_poll(&p, 1, 50);
        if (r < 0) return r;
        if (r > 0) return sys_recv(h, buf, len, 0);
        if (sys_time_ms() - t0 >= RECV_TIMEOUT_MS) return -NTOS_ETIMEDOUT;
    }
}

static void be_conf_load(void *ctx, struct cg_conf *c)
{
    (void)ctx;
    snprintf(c->key, sizeof c->key, "%s", S.key);
    if (S.model[0]) snprintf(c->model, sizeof c->model, "%s", S.model);
    if (S.effort[0]) snprintf(c->effort, sizeof c->effort, "%s", S.effort);
    if (S.base[0]) snprintf(c->base, sizeof c->base, "%s", S.base);
}

static int be_conf_save(void *ctx, const struct cg_conf *c)
{
    (void)ctx;
    snprintf(S.key, sizeof S.key, "%s", c->key);
    snprintf(S.model, sizeof S.model, "%s", c->model);
    snprintf(S.effort, sizeof S.effort, "%s", c->effort);
    conf_save();
    return 0;
}

static int be_net_ready(void *ctx) { (void)ctx; return wait_for_network(); }

static int be_hdrs(void *u, const struct http_hdrs *h) { struct cg_stream *st = u; return st->on_status(st->user, h->status); }
static int be_body(void *u, const void *d, size_t n) { struct cg_stream *st = u; return st->on_data(st->user, d, n); }

static int be_request(void *ctx, const struct cg_conf *c, const char *body, size_t len, struct cg_stream *st, char *err, size_t errcap)
{
    (void)ctx;
    static char url[256];
    snprintf(url, sizeof url, "%s/v1/messages", c->base[0] ? c->base : "https://api.anthropic.com");
    struct http_header hdr[4] = {
        { "x-api-key", c->key }, { "anthropic-version", CL_API_VERSION },
        { "content-type", "application/json" }, { "accept", "text/event-stream" },
    };
    struct http_request rq = { "POST", url, hdr, 4, body, len, -1 };
    GP.st = st; GP.aborted = 0;
    plat = *ntos_http_platform();
    plat.ctx = &GP;
    plat.recv = gp_recv;
    struct http_callbacks cb = { st, be_hdrs, be_body };
    http_init(&client, &plat);
    int r = http_request(&client, &rq, &cb);
    http_close(&client);                                  /* closes the TLS session and the socket */
    if (GP.aborted || r == HTTP_E_ABORT) return -2;
    if (r != HTTP_OK && client.status == 0) {
        snprintf(err, errcap, "%s", http_error(&client) ? http_error(&client) : "connection failed");
        return -1;
    }
    return 0;
}

/* run_command for the window: the same shell invocation as the console client, but the wait is polled in 50 ms slices
 * and the window is pumped between them, so the UI stays live; Stop (pump returns nonzero) kills the child. */
static size_t run_command_live(const char *cmd, long long timeout_ms, int *err, int (*pump)(void *), void *pu)
{
    char *out = claude_out_buf;
    int pf[2];
    if (sys_pipe(pf) < 0) { *err = 1; return (size_t)snprintf(out, CL_TOOL_OUT_MAX, "cannot create a pipe"); }
    const char *argv[4] = { "/sys/bin/sh", "-c", cmd, 0 };
    int cfds[3] = { -1, pf[1], pf[1] };
    int pid = sys_spawn_ex("/sys/bin/sh", argv, cfds);
    sys_close(pf[1]);
    if (pid < 0) { sys_close(pf[0]); *err = 1; return (size_t)snprintf(out, CL_TOOL_OUT_MAX, "cannot start the shell (error %d)", pid); }
    uint64_t t0 = sys_time_ms();
    size_t n = 0;
    int timed_out = 0, stopped = 0, reaped = 0, st = 0;
    for (;;) {
        long long left = timeout_ms - (long long)(sys_time_ms() - t0);
        if (left <= 0) { timed_out = 1; break; }
        if (pump && pump(pu)) { stopped = 1; break; }
        struct ntos_pollfd pl = { pf[0], NTOS_POLLIN, 0 };
        int r = sys_poll(&pl, 1, left < 50 ? left : 50);
        if (r <= 0) {
            if (sys_wait_ex(pid, &st, 0) > 0) {                      /* sh has exited; a grandchild may still hold the pipe open */
                reaped = 1;
                for (;;) {                                           /* take what is already in the pipe, then stop */
                    struct ntos_pollfd p2 = { pf[0], NTOS_POLLIN, 0 };
                    if (sys_poll(&p2, 1, 0) <= 0) break;
                    char tmp[512];
                    long k = sys_read(pf[0], tmp, sizeof tmp);
                    if (k <= 0) break;
                    if (n < CL_TOOL_OUT_MAX + 1) {
                        size_t take = (size_t)k;
                        if (take > CL_TOOL_OUT_MAX + 1 - n) take = CL_TOOL_OUT_MAX + 1 - n;
                        memcpy(out + n, tmp, take);
                        n += take;
                    }
                }
                break;
            }
            continue;
        }
        char tmp[512];
        long k = sys_read(pf[0], tmp, sizeof tmp);
        if (k <= 0) break;                                          /* EOF: every writer closed */
        if (n < CL_TOOL_OUT_MAX + 1) {
            size_t take = (size_t)k;
            if (take > CL_TOOL_OUT_MAX + 1 - n) take = CL_TOOL_OUT_MAX + 1 - n;
            memcpy(out + n, tmp, take);
            n += take;
        }
    }
    sys_close(pf[0]);
    if (timed_out || stopped) {
        sys_kill(pid);
        sys_wait_ex(pid, &st, NTOS_TIMEOUT_INFINITE);
        *err = 1;
        if (n > CL_TOOL_OUT_MAX) n = CL_TOOL_OUT_MAX;
        if (stopped) n += (size_t)snprintf(out + n, 128, "\n[command stopped by the user and killed]");
        else n += (size_t)snprintf(out + n, 128, "\n[command timed out after %lld ms and was killed]", timeout_ms);
        return n;
    }
    if (!reaped) sys_wait_ex(pid, &st, NTOS_TIMEOUT_INFINITE);
    if (st != 0) {
        *err = 1;
        if (n > CL_TOOL_OUT_MAX) n = CL_TOOL_OUT_MAX;
        n += (size_t)snprintf(out + n, 64, "\n[exit status %d]", st);
    }
    return n;
}

static size_t be_run_tool(void *ctx, const struct cl_call *c, char *out, size_t cap, int *is_err, int (*pump)(void *), void *pu)
{
    (void)ctx;
    size_t n;
    *is_err = 0;
    switch (c->tool) {
    case CL_T_READ_FILE: n = tool_read_file(c->path, is_err); break;
    case CL_T_WRITE_FILE: n = tool_write_file(c->path, c->content, is_err); break;
    case CL_T_LIST_DIR: n = tool_list_dir(c->path, is_err); break;
    default: n = run_command_live(c->command, c->timeout_ms, is_err, pump, pu); break;
    }
    if (n > cap) n = cap;
    memcpy(out, claude_out_buf, n);
    out[n] = 0;
    return n;
}

static void be_log(void *ctx, const char *m) { (void)ctx; sys_debug_log(m); }

static const struct cg_backend BE = { 0, be_conf_load, be_conf_save, be_net_ready, be_request, be_run_tool, be_log };

int claude_gui_main(int argc, char **argv)
{
    snprintf(S.model, sizeof S.model, "%s", CL_DEFAULT_MODEL);
    conf_load();                                          /* the file first, then the command line */
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--base-url=", 11)) snprintf(S.base, sizeof S.base, "%s", argv[i] + 11);
        else if (!strncmp(argv[i], "--key=", 6)) snprintf(S.key, sizeof S.key, "%s", argv[i] + 6);
        else if (!strncmp(argv[i], "--model=", 8)) snprintf(S.model, sizeof S.model, "%s", argv[i] + 8);
        else if (!strncmp(argv[i], "--effort=", 9)) snprintf(S.effort, sizeof S.effort, "%s", argv[i] + 9);
    }
    cg_backend = &BE;
    char *av[2] = { argv[0], 0 };                        /* the app framework takes argv[1] as a file to open */
    return ntos_app_main(&app_claude, 1, av);
}
