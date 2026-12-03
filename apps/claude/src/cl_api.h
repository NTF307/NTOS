/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Claude Messages API client logic, portable: request building, SSE event handling, conversation history
 * (assistant turns kept exactly as received, including thinking blocks and signatures), tool-input validation,
 * tool_result messages. No I/O: the app feeds SSE events in and gets text/tool callbacks out. */
#ifndef CL_API_H
#define CL_API_H

#include <stddef.h>
#include <stdint.h>
#include "cl_json.h"

#define CL_API_VERSION   "2026-10-21"
#define CL_DEFAULT_MODEL "claude-opus-5-5"
#define CL_MAX_TOKENS    16000
#define CL_TOOL_OUT_MAX  32768        /* bytes of tool output sent back */
#define CL_MAX_BLOCKS    64

/* ---- configuration of one request ---- */
struct cl_cfg {
    const char *model;                /* default CL_DEFAULT_MODEL */
    const char *effort;               /* "low" | "medium" | "high"; NULL/"" = omit (server default: medium) */
    int         max_tokens;           /* default CL_MAX_TOKENS */
    const char *system;               /* system prompt; sent as one block with cache_control ephemeral */
};

/* ---- conversation history: the "messages" array contents, already serialised ---- */
struct cl_hist { struct cj_buf msgs; int n; };
void cl_hist_free(struct cl_hist *h);
void cl_hist_clear(struct cl_hist *h);
void cl_hist_add_user_text(struct cl_hist *h, const char *text);

/* ---- a streamed assistant turn ---- */
enum { CLB_TEXT = 1, CLB_THINKING, CLB_REDACTED, CLB_TOOL_USE, CLB_OTHER };

struct cl_block {
    int type;
    int closed;                       /* content_block_stop seen */
    char *id, *name;                  /* tool_use */
    struct cj_buf text;               /* text / thinking text / tool_use accumulated partial_json */
    struct cj_buf sig;                /* thinking signature */
    char *raw;                        /* redacted_thinking / unknown block: the block object as received */
};

struct cl_events {
    void *user;
    void (*text)(void *user, const char *s, size_t n);          /* live text */
    void (*thinking)(void *user, const char *s, size_t n);      /* optional */
    void (*tool_begin)(void *user, const char *name);           /* a tool_use block started streaming */
    void (*notice)(void *user, const char *msg);                /* warnings (unknown event, bad data) */
};

struct cl_turn {
    const struct cl_events *ev;
    struct cl_block *blocks; int nblocks;
    char stop_reason[32];
    int started, done;                /* message_start / message_stop seen */
    int errored; char err_type[64], err_msg[512];
    unsigned long in_tokens, out_tokens, cache_read, cache_create;
};
void cl_turn_init(struct cl_turn *t, const struct cl_events *ev);
void cl_turn_free(struct cl_turn *t);
/* One SSE event (name may be "" or NULL: the data's "type" is used). Returns 0, or -1 if data was not valid JSON. */
int  cl_turn_event(struct cl_turn *t, const char *name, const char *data, size_t len);
/* A tool_use block whose input JSON parses completely and is an object */
int  cl_block_input_complete(const struct cl_block *b);

/* Append the assistant turn to the history exactly as received. With `drop_incomplete`, tool_use blocks whose
 * JSON is incomplete (and blocks never closed) are left out. Returns the number of blocks stored. */
int  cl_hist_add_assistant(struct cl_hist *h, const struct cl_turn *t, int drop_incomplete);

/* ---- tools ---- */
enum { CL_T_READ_FILE, CL_T_WRITE_FILE, CL_T_LIST_DIR, CL_T_RUN_COMMAND, CL_T_COUNT };
const char *cl_tool_name(int tool);
int cl_tool_by_name(const char *name);                     /* -1 if unknown */
int cl_tool_needs_approval(int tool);                      /* write_file, run_command */

struct cl_call { int tool; char *path, *content, *command; long long timeout_ms; };
/* Validate a tool_use input (JSON text) against the tool's schema. 0 and *out filled (free with
 * cl_call_free), or a negative value with a short message in err. */
int  cl_call_parse(const char *name, const char *json, size_t len, struct cl_call *out, char *err, size_t errcap);
void cl_call_free(struct cl_call *c);

struct cl_result { const char *tool_use_id; const char *content; size_t content_len; int is_error; };
/* One user message carrying every tool_result */
void cl_hist_add_tool_results(struct cl_hist *h, const struct cl_result *r, int n);
/* Truncate tool output to CL_TOOL_OUT_MAX with a marker; returns the new length (buf must hold len + 64). */
size_t cl_truncate(char *buf, size_t len);

/* ---- request ---- */
/* Build the complete JSON body into `out` (reset first): model, max_tokens, stream, thinking omitted (adaptive),
 * output_config.effort, system with cache_control, tools with eager_input_streaming, messages. */
void cl_build_request(struct cj_buf *out, const struct cl_cfg *cfg, const struct cl_hist *h);

#endif
