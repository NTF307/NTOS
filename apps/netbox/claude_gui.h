/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Claude chat window (portable GUI front end). All I/O goes through struct cg_backend, which the OS glue
 * (claude_gui_os.c) fills with the real HTTP/TLS client, tools and config file, and the hosted tests fill with
 * recorded SSE streams. The Messages API logic is apps/claude/src (cl_api, cl_json). */
#ifndef NTOS_CLAUDE_GUI_H
#define NTOS_CLAUDE_GUI_H

#include <stddef.h>
#include <stdint.h>
#include "../../gui/app/app.h"
#include "../claude/src/cl_api.h"

struct cg_conf {
    char key[256], model[64], effort[16], base[200];
};

/* Response sink for one streaming request. pump() is called between network reads; nonzero = abort. */
struct cg_stream {
    void *user;
    int (*on_status)(void *user, int status);
    int (*on_data)(void *user, const void *data, size_t n);        /* nonzero = abort */
    int (*pump)(void *user);
};

struct cg_backend {
    void *ctx;
    void (*conf_load)(void *ctx, struct cg_conf *c);
    int  (*conf_save)(void *ctx, const struct cg_conf *c);        /* 0 or < 0 */
    int  (*net_ready)(void *ctx);                                 /* 0 when the network is up */
    /* POST body to <base>/v1/messages and stream the reply. Returns 0 when a response was received
     * (status reported through on_status), -1 on transport failure (message in err), -2 when aborted. */
    int  (*request)(void *ctx, const struct cg_conf *c, const char *body, size_t len, struct cg_stream *st, char *err, size_t errcap);
    /* Runs a validated tool call; output in out (cap bytes, NUL terminated); returns the length. */
    /* pump() keeps the window alive while a command runs; when it returns nonzero the tool should stop (and be killed) */
    size_t (*run_tool)(void *ctx, const struct cl_call *call, char *out, size_t cap, int *is_err, int (*pump)(void *user), void *user);
    void (*log)(void *ctx, const char *msg);
};

/* The hosted tests and the OS glue set this before the app is created. */
extern const struct cg_backend *cg_backend;
extern const struct app_def app_claude;

/* Introspection for tests */
struct cg_info {
    int nitems, busy, awaiting, tool_cards, thinking_rows, auto_all, sheet_open;
    int last_status;                       /* HTTP status of the last request */
    char last_stop[32];
    struct ntos_rect approve[3], send, settings, newchat;   /* button rects in window-client coordinates */
    int scroll, content_h, view_h;
};
void cg_info(struct app *a, struct cg_info *out);
/* Plain text of everything in the transcript (user text, assistant text, notes, tool names and results) */
/* Position of item i in window-client coordinates (valid after a paint); returns 0 if i is out of range */
int cg_item_pos(struct app *a, int i, int *kind, int *y, int *h);
size_t cg_transcript(struct app *a, char *out, size_t cap);

#endif
