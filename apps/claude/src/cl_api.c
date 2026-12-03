/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdlib.h>
#include <string.h>
#include "cl_api.h"

/* ---- history ----------------------------------------------------------------------------------------------------- */
void cl_hist_free(struct cl_hist *h) { cj_buf_free(&h->msgs); h->n = 0; }
void cl_hist_clear(struct cl_hist *h) { cj_buf_reset(&h->msgs); h->n = 0; }

static void msg_begin(struct cl_hist *h, const char *role)
{
    if (h->n++) cj_putc(&h->msgs, ',');
    cj_puts(&h->msgs, "{\"role\":\"");
    cj_puts(&h->msgs, role);
    cj_puts(&h->msgs, "\",\"content\":");
}

void cl_hist_add_user_text(struct cl_hist *h, const char *text)
{
    msg_begin(h, "user");
    cj_puts(&h->msgs, "[{\"type\":\"text\",\"text\":");
    cj_put_str(&h->msgs, text, strlen(text));
    cj_puts(&h->msgs, "}]}");
}

/* ---- turn --------------------------------------------------------------------------------------------------------- */
void cl_turn_init(struct cl_turn *t, const struct cl_events *ev)
{
    memset(t, 0, sizeof *t);
    t->ev = ev;
}

void cl_turn_free(struct cl_turn *t)
{
    for (int i = 0; i < t->nblocks; i++) {
        free(t->blocks[i].id); free(t->blocks[i].name); free(t->blocks[i].raw);
        cj_buf_free(&t->blocks[i].text); cj_buf_free(&t->blocks[i].sig);
    }
    free(t->blocks);
    memset(t, 0, sizeof *t);
}

static void notice(struct cl_turn *t, const char *m) { if (t->ev && t->ev->notice) t->ev->notice(t->ev->user, m); }

static struct cl_block *block_at(struct cl_turn *t, long long idx, int create)
{
    if (idx < 0 || idx >= CL_MAX_BLOCKS) return 0;
    if (idx >= t->nblocks) {
        if (!create) return 0;
        struct cl_block *nb = realloc(t->blocks, (size_t)(idx + 1) * sizeof *nb);
        if (!nb) return 0;
        t->blocks = nb;
        memset(nb + t->nblocks, 0, (size_t)(idx + 1 - t->nblocks) * sizeof *nb);
        t->nblocks = (int)idx + 1;
    }
    return &t->blocks[idx];
}

static int get_str(const char *s, const struct cj_tok *tk, int obj, const char *key, char *out, size_t cap)
{
    int v = cj_get(s, tk, obj, key);
    if (v < 0 || tk[v].type != CJ_STR) return -1;
    return cj_str(s, tk, v, out, cap) < 0 ? -1 : 0;
}

#define MAXTOK 512

int cl_turn_event(struct cl_turn *t, const char *name, const char *data, size_t len)
{
    struct cj_tok tk[MAXTOK];
    int n = cj_parse(data, len, tk, MAXTOK);
    if (n < 1 || tk[0].type != CJ_OBJ) {
        if (name && !strcmp(name, "ping")) return 0;
        notice(t, "unparseable SSE event data");
        return -1;
    }
    char type[48];
    if (get_str(data, tk, 0, "type", type, sizeof type) < 0)
        type[0] = 0;
    if (!type[0] && name) { strncpy(type, name, sizeof type - 1); type[sizeof type - 1] = 0; }

    if (!strcmp(type, "ping")) return 0;
    if (!strcmp(type, "message_start")) {
        t->started = 1;
        int m = cj_get(data, tk, 0, "message"), u = cj_get(data, tk, m, "usage"), v;
        long long x;
        if ((v = cj_get(data, tk, u, "input_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->in_tokens = (unsigned long)x;
        if ((v = cj_get(data, tk, u, "output_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->out_tokens = (unsigned long)x;
        if ((v = cj_get(data, tk, u, "cache_read_input_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->cache_read = (unsigned long)x;
        if ((v = cj_get(data, tk, u, "cache_creation_input_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->cache_create = (unsigned long)x;
        return 0;
    }
    if (!strcmp(type, "content_block_start")) {
        long long idx = -1;
        cj_int(data, tk, cj_get(data, tk, 0, "index"), &idx);
        struct cl_block *b = block_at(t, idx, 1);
        int cb = cj_get(data, tk, 0, "content_block");
        if (!b || cb < 0 || tk[cb].type != CJ_OBJ) { notice(t, "bad content_block_start"); return -1; }
        char bt[40];
        if (get_str(data, tk, cb, "type", bt, sizeof bt) < 0) bt[0] = 0;
        if (!strcmp(bt, "text")) {
            b->type = CLB_TEXT;
            int v = cj_get(data, tk, cb, "text");
            if (v >= 0 && tk[v].type == CJ_STR) {
                size_t l = 0;
                char *s = cj_strdup(data, tk, v, &l);
                if (s && l) { cj_put(&b->text, s, l); if (t->ev && t->ev->text) t->ev->text(t->ev->user, s, l); }
                free(s);
            }
        } else if (!strcmp(bt, "thinking")) {
            b->type = CLB_THINKING;
        } else if (!strcmp(bt, "tool_use")) {
            b->type = CLB_TOOL_USE;
            b->id = cj_strdup(data, tk, cj_get(data, tk, cb, "id"), 0);
            b->name = cj_strdup(data, tk, cj_get(data, tk, cb, "name"), 0);
            if (t->ev && t->ev->tool_begin) t->ev->tool_begin(t->ev->user, b->name ? b->name : "?");
        } else {                                              /* redacted_thinking and anything unknown: keep verbatim */
            b->type = !strcmp(bt, "redacted_thinking") ? CLB_REDACTED : CLB_OTHER;
            b->raw = malloc((size_t)(tk[cb].end - tk[cb].start) + 1);
            if (b->raw) { memcpy(b->raw, data + tk[cb].start, (size_t)(tk[cb].end - tk[cb].start)); b->raw[tk[cb].end - tk[cb].start] = 0; }
        }
        return 0;
    }
    if (!strcmp(type, "content_block_delta")) {
        long long idx = -1;
        cj_int(data, tk, cj_get(data, tk, 0, "index"), &idx);
        struct cl_block *b = block_at(t, idx, 0);
        int d = cj_get(data, tk, 0, "delta");
        if (!b || d < 0 || tk[d].type != CJ_OBJ) { notice(t, "bad content_block_delta"); return -1; }
        char dt[40];
        if (get_str(data, tk, d, "type", dt, sizeof dt) < 0) dt[0] = 0;
        const char *key = !strcmp(dt, "text_delta") ? "text" : !strcmp(dt, "input_json_delta") ? "partial_json" :
                          !strcmp(dt, "thinking_delta") ? "thinking" : !strcmp(dt, "signature_delta") ? "signature" : 0;
        if (!key) return 0;                                   /* citations_delta etc.: not kept */
        size_t l = 0;
        char *s = cj_strdup(data, tk, cj_get(data, tk, d, key), &l);
        if (!s) return 0;
        if (!strcmp(key, "text") && b->type == CLB_TEXT) { cj_put(&b->text, s, l); if (t->ev && t->ev->text) t->ev->text(t->ev->user, s, l); }
        else if (!strcmp(key, "partial_json") && b->type == CLB_TOOL_USE) cj_put(&b->text, s, l);
        else if (!strcmp(key, "thinking") && b->type == CLB_THINKING) { cj_put(&b->text, s, l); if (t->ev && t->ev->thinking) t->ev->thinking(t->ev->user, s, l); }
        else if (!strcmp(key, "signature") && b->type == CLB_THINKING) cj_put(&b->sig, s, l);
        free(s);
        return 0;
    }
    if (!strcmp(type, "content_block_stop")) {
        long long idx = -1;
        cj_int(data, tk, cj_get(data, tk, 0, "index"), &idx);
        struct cl_block *b = block_at(t, idx, 0);
        if (b) b->closed = 1;
        return 0;
    }
    if (!strcmp(type, "message_delta")) {
        int d = cj_get(data, tk, 0, "delta");
        char sr[32];
        if (d >= 0 && get_str(data, tk, d, "stop_reason", sr, sizeof sr) == 0) strcpy(t->stop_reason, sr);
        int u = cj_get(data, tk, 0, "usage"), v;
        long long x;
        if ((v = cj_get(data, tk, u, "output_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->out_tokens = (unsigned long)x;
        if ((v = cj_get(data, tk, u, "input_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->in_tokens = (unsigned long)x;
        if ((v = cj_get(data, tk, u, "cache_read_input_tokens")) >= 0 && !cj_int(data, tk, v, &x)) t->cache_read = (unsigned long)x;
        return 0;
    }
    if (!strcmp(type, "message_stop")) { t->done = 1; return 0; }
    if (!strcmp(type, "error")) {
        int e = cj_get(data, tk, 0, "error");
        t->errored = 1;
        if (e < 0 || get_str(data, tk, e, "type", t->err_type, sizeof t->err_type) < 0) strcpy(t->err_type, "error");
        if (e < 0 || get_str(data, tk, e, "message", t->err_msg, sizeof t->err_msg) < 0) strcpy(t->err_msg, "(no message)");
        t->done = 1;
        return 0;
    }
    return 0;                                                 /* unknown event types are ignored (forward compatible) */
}

int cl_block_input_complete(const struct cl_block *b)
{
    if (b->type != CLB_TOOL_USE || !b->closed) return 0;
    const char *js = b->text.len ? cj_cstr((struct cj_buf *)&b->text) : "{}";
    size_t n = b->text.len ? b->text.len : 2;
    struct cj_tok tk[MAXTOK];
    int r = cj_parse(js, n, tk, MAXTOK);
    return r >= 1 && tk[0].type == CJ_OBJ;
}

int cl_hist_add_assistant(struct cl_hist *h, const struct cl_turn *t, int drop_incomplete)
{
    int keep = 0;
    for (int i = 0; i < t->nblocks; i++) {
        const struct cl_block *b = &t->blocks[i];
        if (!b->type) continue;
        if (drop_incomplete && (!b->closed || (b->type == CLB_TOOL_USE && !cl_block_input_complete(b)))) continue;
        if (b->type == CLB_TEXT && !b->text.len) continue;      /* the API rejects empty text blocks */
        keep++;
    }
    if (!keep) return 0;
    msg_begin(h, "assistant");
    cj_putc(&h->msgs, '[');
    int first = 1;
    for (int i = 0; i < t->nblocks; i++) {
        struct cl_block *b = (struct cl_block *)&t->blocks[i];
        if (!b->type) continue;
        if (drop_incomplete && (!b->closed || (b->type == CLB_TOOL_USE && !cl_block_input_complete(b)))) continue;
        if (b->type == CLB_TEXT && !b->text.len) continue;
        if (!first) cj_putc(&h->msgs, ',');
        first = 0;
        switch (b->type) {
        case CLB_TEXT:
            cj_puts(&h->msgs, "{\"type\":\"text\",\"text\":");
            cj_put_str(&h->msgs, cj_cstr(&b->text), b->text.len);
            cj_putc(&h->msgs, '}');
            break;
        case CLB_THINKING:
            cj_puts(&h->msgs, "{\"type\":\"thinking\",\"thinking\":");
            cj_put_str(&h->msgs, cj_cstr(&b->text), b->text.len);
            cj_puts(&h->msgs, ",\"signature\":");
            cj_put_str(&h->msgs, cj_cstr(&b->sig), b->sig.len);
            cj_putc(&h->msgs, '}');
            break;
        case CLB_TOOL_USE:
            cj_puts(&h->msgs, "{\"type\":\"tool_use\",\"id\":");
            cj_put_str(&h->msgs, b->id ? b->id : "", b->id ? strlen(b->id) : 0);
            cj_puts(&h->msgs, ",\"name\":");
            cj_put_str(&h->msgs, b->name ? b->name : "", b->name ? strlen(b->name) : 0);
            cj_puts(&h->msgs, ",\"input\":");
            if (b->text.len && cl_block_input_complete(b)) cj_put(&h->msgs, cj_cstr(&b->text), b->text.len);
            else cj_puts(&h->msgs, "{}");
            cj_putc(&h->msgs, '}');
            break;
        default:
            cj_puts(&h->msgs, b->raw ? b->raw : "{}");
        }
    }
    cj_puts(&h->msgs, "]}");
    return keep;
}

/* ---- tools -------------------------------------------------------------------------------------------------------- */
static const char *const tool_names[CL_T_COUNT] = { "read_file", "write_file", "list_dir", "run_command" };

const char *cl_tool_name(int t) { return t >= 0 && t < CL_T_COUNT ? tool_names[t] : "?"; }
int cl_tool_by_name(const char *n)
{
    for (int i = 0; i < CL_T_COUNT; i++) if (n && !strcmp(n, tool_names[i])) return i;
    return -1;
}
int cl_tool_needs_approval(int t) { return t == CL_T_WRITE_FILE || t == CL_T_RUN_COMMAND; }

static void seterr(char *err, size_t cap, const char *m) { if (cap) { strncpy(err, m, cap - 1); err[cap - 1] = 0; } }

int cl_call_parse(const char *name, const char *json, size_t len, struct cl_call *out, char *err, size_t errcap)
{
    memset(out, 0, sizeof *out);
    int tool = cl_tool_by_name(name);
    if (tool < 0) { seterr(err, errcap, "unknown tool"); return -1; }
    struct cj_tok tk[MAXTOK];
    int n = cj_parse(json, len, tk, MAXTOK);
    if (n == CJ_ERR_TRUNC) { seterr(err, errcap, "tool input JSON is incomplete (truncated)"); return -1; }
    if (n < 1) { seterr(err, errcap, "tool input is not valid JSON"); return -1; }
    if (tk[0].type != CJ_OBJ) { seterr(err, errcap, "tool input must be a JSON object"); return -1; }
    out->tool = tool;
    out->timeout_ms = 30000;
    struct { const char *key; char **dst; int required; } want[3] = { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } };
    switch (tool) {
    case CL_T_READ_FILE: case CL_T_LIST_DIR: want[0] = (__typeof__(want[0])){ "path", &out->path, 1 }; break;
    case CL_T_WRITE_FILE: want[0] = (__typeof__(want[0])){ "path", &out->path, 1 }; want[1] = (__typeof__(want[0])){ "content", &out->content, 1 }; break;
    case CL_T_RUN_COMMAND: want[0] = (__typeof__(want[0])){ "command", &out->command, 1 }; break;
    }
    for (int i = 0; i < 3; i++) {
        if (!want[i].key) continue;
        int v = cj_get(json, tk, 0, want[i].key);
        if (v < 0) { char m[80]; strcpy(m, "missing required string parameter '"); strncat(m, want[i].key, 30); strcat(m, "'"); seterr(err, errcap, m); cl_call_free(out); return -1; }
        if (tk[v].type != CJ_STR) { char m[80]; strcpy(m, "parameter '"); strncat(m, want[i].key, 30); strcat(m, "' must be a string"); seterr(err, errcap, m); cl_call_free(out); return -1; }
        *want[i].dst = cj_strdup(json, tk, v, 0);
        if (!*want[i].dst) { seterr(err, errcap, "out of memory"); cl_call_free(out); return -1; }
    }
    if ((tool == CL_T_READ_FILE || tool == CL_T_WRITE_FILE || tool == CL_T_LIST_DIR) && !out->path[0]) {
        seterr(err, errcap, "path must not be empty"); cl_call_free(out); return -1;
    }
    if (tool == CL_T_RUN_COMMAND) {
        int v = cj_get(json, tk, 0, "timeout_ms");
        if (v >= 0) {
            long long x;
            if (cj_int(json, tk, v, &x) < 0 || x < 1 || x > 600000) { seterr(err, errcap, "timeout_ms must be an integer 1..600000"); cl_call_free(out); return -1; }
            out->timeout_ms = x;
        }
        if (!out->command[0]) { seterr(err, errcap, "command must not be empty"); cl_call_free(out); return -1; }
    }
    return 0;
}

void cl_call_free(struct cl_call *c) { free(c->path); free(c->content); free(c->command); memset(c, 0, sizeof *c); }

void cl_hist_add_tool_results(struct cl_hist *h, const struct cl_result *r, int n)
{
    msg_begin(h, "user");
    cj_putc(&h->msgs, '[');
    for (int i = 0; i < n; i++) {
        if (i) cj_putc(&h->msgs, ',');
        cj_puts(&h->msgs, "{\"type\":\"tool_result\",\"tool_use_id\":");
        cj_put_str(&h->msgs, r[i].tool_use_id, strlen(r[i].tool_use_id));
        cj_puts(&h->msgs, ",\"content\":");
        cj_put_str(&h->msgs, r[i].content, r[i].content_len);
        if (r[i].is_error) cj_puts(&h->msgs, ",\"is_error\":true");
        cj_putc(&h->msgs, '}');
    }
    cj_puts(&h->msgs, "]}");
}

size_t cl_truncate(char *buf, size_t len)
{
    static const char marker[] = "\n[output truncated]";
    if (len <= CL_TOOL_OUT_MAX) return len;
    memcpy(buf + CL_TOOL_OUT_MAX, marker, sizeof marker - 1);
    return CL_TOOL_OUT_MAX + sizeof marker - 1;
}

/* ---- request ------------------------------------------------------------------------------------------------------ */
static void tool_def(struct cj_buf *o, const char *name, const char *desc, const char *props, const char *required)
{
    cj_puts(o, "{\"name\":\"");
    cj_puts(o, name);
    cj_puts(o, "\",\"description\":");
    cj_put_str(o, desc, strlen(desc));
    cj_puts(o, ",\"input_schema\":{\"type\":\"object\",\"properties\":{");
    cj_puts(o, props);
    cj_puts(o, "},\"required\":[");
    cj_puts(o, required);
    cj_puts(o, "]},\"eager_input_streaming\":true}");
}

void cl_build_request(struct cj_buf *o, const struct cl_cfg *cfg, const struct cl_hist *h)
{
    cj_buf_reset(o);
    cj_puts(o, "{\"model\":");
    const char *model = cfg->model && cfg->model[0] ? cfg->model : CL_DEFAULT_MODEL;
    cj_put_str(o, model, strlen(model));
    cj_puts(o, ",\"max_tokens\":");
    cj_put_int(o, cfg->max_tokens > 0 ? cfg->max_tokens : CL_MAX_TOKENS);
    cj_puts(o, ",\"stream\":true");
    if (cfg->effort && cfg->effort[0]) {
        cj_puts(o, ",\"output_config\":{\"effort\":");
        cj_put_str(o, cfg->effort, strlen(cfg->effort));
        cj_putc(o, '}');
    }
    if (cfg->system && cfg->system[0]) {
        cj_puts(o, ",\"system\":[{\"type\":\"text\",\"text\":");
        cj_put_str(o, cfg->system, strlen(cfg->system));
        cj_puts(o, ",\"cache_control\":{\"type\":\"ephemeral\"}}]");
    }
    cj_puts(o, ",\"tools\":[");
    tool_def(o, "read_file", "Read a file and return its contents (large files are truncated).",
             "\"path\":{\"type\":\"string\",\"description\":\"Absolute or relative path\"}", "\"path\"");
    cj_putc(o, ',');
    tool_def(o, "write_file", "Create or overwrite a file with the given content. The user is asked to approve first.",
             "\"path\":{\"type\":\"string\",\"description\":\"Path to write\"},\"content\":{\"type\":\"string\",\"description\":\"Full new file content\"}",
             "\"path\",\"content\"");
    cj_putc(o, ',');
    tool_def(o, "list_dir", "List the entries of a directory (directories end with '/').",
             "\"path\":{\"type\":\"string\",\"description\":\"Directory path\"}", "\"path\"");
    cj_putc(o, ',');
    tool_def(o, "run_command", "Run a command line with the NTOS shell (sh -c) and return its output and exit status. The user is asked to approve first.",
             "\"command\":{\"type\":\"string\",\"description\":\"Command line, e.g. ls /sys/bin\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Time limit in milliseconds (default 30000)\"}",
             "\"command\"");
    cj_puts(o, "],\"messages\":[");
    if (h->msgs.len) cj_put(o, h->msgs.p, h->msgs.len);
    cj_puts(o, "]}");
}
