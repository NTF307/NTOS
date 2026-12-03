/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* claude: console chat client for the Claude Messages API (streaming, tools). The portable logic lives in
 * apps/claude/src (cl_api, cl_json); this file is the I/O glue: config, HTTP/SSE, console, tool execution.
 *
 *   claude [-p "prompt"] [--yes] [--base-url=URL] [--key=KEY] [--model=M] [--effort=E]
 * Config: /config/claude.conf with lines key=..., model=..., effort=low|medium|high, base_url=... (test override).
 * The key is read at runtime, kept on the RAM fs only, and never printed or logged. */
#include <ntos.h>
#include <ntos_net.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../claude/src/cl_api.h"

#define CONF_PATH "/config/claude.conf"

static struct http_client client;                 /* ~65 KB */
static char sse_buf[65536];
static char out_buf[CL_TOOL_OUT_MAX + 128];

static struct {
    char key[256], model[64], effort[16], base[200];
    int auto_approve, debug, yes_prompt_mode;
} S = { "", "", "medium", "https://api.anthropic.com", 0, 0, 0 };

static int ends_nl = 1;

/* ---- helpers ------------------------------------------------------------------------------------------------------ */
static void rstrip(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

static int read_line(const char *prompt, char *buf, size_t cap)
{
    printf("%s", prompt);
    for (;;) {
        if (fgets(buf, (int)cap, stdin)) { rstrip(buf); return 0; }
        sys_sleep_ms(50);
    }
}

static void set(char *dst, size_t cap, const char *v) { snprintf(dst, cap, "%s", v); }

static void conf_apply(const char *k, const char *v)
{
    if (!strcmp(k, "key")) set(S.key, sizeof S.key, v);
    else if (!strcmp(k, "model")) set(S.model, sizeof S.model, v);
    else if (!strcmp(k, "effort")) set(S.effort, sizeof S.effort, v);
    else if (!strcmp(k, "base_url")) set(S.base, sizeof S.base, v);
}

static void conf_load(void)
{
    int fd = sys_open(CONF_PATH, NTOS_O_READ);
    if (fd < 0) return;
    static char b[1024];
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    if (n <= 0) return;
    b[n] = 0;
    for (char *l = b; *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        rstrip(l);
        char *eq = strchr(l, '=');
        if (eq && l[0] != '#') { *eq = 0; conf_apply(l, eq + 1); }
        if (!e) break;
        l = e + 1;
    }
}

static void conf_save(void)
{
    sys_mkdir("/config");
    int fd = sys_open(CONF_PATH, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) { printf("claude: cannot save %s (%d); the key lasts for this session only\n", CONF_PATH, fd); return; }
    char b[700];
    int n = snprintf(b, sizeof b, "key=%s\nmodel=%s\neffort=%s\n", S.key, S.model, S.effort);
    if (S.base[0] && strcmp(S.base, "https://api.anthropic.com")) n += snprintf(b + n, sizeof b - (size_t)n, "base_url=%s\n", S.base);
    sys_write(fd, b, (size_t)n);
    sys_close(fd);
}

/* ---- streaming events -> console ---------------------------------------------------------------------------------- */
struct ui { int in_think; };

static void ev_text(void *u, const char *s, size_t n)
{
    (void)u;
    fwrite_fd:
    sys_write(1, s, n);
    if (n) ends_nl = s[n - 1] == '\n';
    if (0) goto fwrite_fd;
}
static void ev_think(void *u, const char *s, size_t n)
{
    struct ui *ui = u;
    (void)s; (void)n;
    if (!ui->in_think && S.debug) { printf("[thinking...]\n"); ui->in_think = 1; }
}
static void ev_tool(void *u, const char *name)
{
    (void)u;
    if (!ends_nl) { printf("\n"); ends_nl = 1; }
    printf("[tool: %s]\n", name);
}
static void ev_notice(void *u, const char *m) { (void)u; if (S.debug) printf("[notice: %s]\n", m); }

static const struct cl_events EV_TEMPLATE = { 0, ev_text, ev_think, ev_tool, ev_notice };

/* ---- one HTTP request --------------------------------------------------------------------------------------------- */
struct req_ctx {
    struct cl_turn *turn;
    struct sse_parser sse;
    int status;
    char errbody[1024]; size_t errlen;
};

static int on_sse(void *u, const struct sse_event *e)
{
    struct req_ctx *r = u;
    cl_turn_event(r->turn, e->event, e->data, e->data_len);
    return 0;
}
static int on_hdrs(void *u, const struct http_hdrs *h) { ((struct req_ctx *)u)->status = h->status; return 0; }
static int on_body(void *u, const void *d, size_t n)
{
    struct req_ctx *r = u;
    if (r->status == 200) return sse_feed(&r->sse, d, n);
    size_t room = sizeof r->errbody - 1 - r->errlen;
    if (n > room) n = room;
    memcpy(r->errbody + r->errlen, d, n);
    r->errlen += n;
    r->errbody[r->errlen] = 0;
    return 0;
}

/* Returns 0 if a response stream was received (turn filled), else -1 with a message printed. */
static int send_request(const struct cj_buf *body, struct cl_turn *turn)
{
    static char url[256];
    snprintf(url, sizeof url, "%s/v1/messages", S.base);
    struct http_header hdr[4] = {
        { "x-api-key", S.key }, { "anthropic-version", CL_API_VERSION },
        { "content-type", "application/json" }, { "accept", "text/event-stream" },
    };
    static struct req_ctx rc;
    memset(&rc, 0, sizeof rc);
    rc.turn = turn;
    sse_init(&rc.sse, sse_buf, sizeof sse_buf, on_sse, &rc);
    struct http_request rq = { "POST", url, hdr, 4, body->p, body->len, -1 };
    struct http_callbacks cb = { &rc, on_hdrs, on_body };
    http_init(&client, ntos_http_platform());
    int r = http_request(&client, &rq, &cb);
    http_close(&client);
    if (r != HTTP_OK && !(turn->done || turn->errored)) {
        printf("\nclaude: request failed (%d): %s\n", r, http_error(&client) ? http_error(&client) : "");
        return -1;
    }
    if (rc.status != 200) {
        printf("\nclaude: HTTP %d\n%s\n", rc.status, rc.errbody);
        if (rc.status == 401 || rc.status == 403) printf("claude: check your API key (delete %s to re-enter it)\n", CONF_PATH);
        return -1;
    }
    return 0;
}

/* ---- tools -------------------------------------------------------------------------------------------------------- */
static size_t tool_read_file(const char *path, int *err)
{
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) { *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "cannot open %s (error %d)", path, fd); }
    size_t n = 0;
    for (;;) {
        long k = sys_read(fd, out_buf + n, CL_TOOL_OUT_MAX + 1 - n);
        if (k <= 0) break;
        n += (size_t)k;
        if (n > CL_TOOL_OUT_MAX) break;
    }
    sys_close(fd);
    return n;
}

static size_t tool_write_file(const char *path, const char *data, int *err)
{
    int fd = sys_open(path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) { *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "cannot create %s (error %d)", path, fd); }
    size_t len = strlen(data), off = 0;
    while (off < len) {
        long k = sys_write(fd, data + off, len - off);
        if (k <= 0) { sys_close(fd); *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "write failed (error %ld)", k); }
        off += (size_t)k;
    }
    sys_close(fd);
    return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "wrote %zu bytes to %s", len, path);
}

static size_t tool_list_dir(const char *path, int *err)
{
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) { *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "cannot open %s (error %d)", path, fd); }
    size_t n = 0;
    struct ntos_dirent de[8];
    int k;
    while ((k = sys_readdir(fd, de, 8)) > 0 && n < CL_TOOL_OUT_MAX) {
        for (int i = 0; i < k && n < CL_TOOL_OUT_MAX; i++) {
            if (de[i].mode & NTOS_S_DIR) n += (size_t)snprintf(out_buf + n, CL_TOOL_OUT_MAX + 64 - n, "%s/\n", de[i].name);
            else n += (size_t)snprintf(out_buf + n, CL_TOOL_OUT_MAX + 64 - n, "%s  %llu\n", de[i].name, (unsigned long long)de[i].size);
        }
    }
    sys_close(fd);
    if (k < 0 && n == 0) { *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "%s is not a directory (error %d)", path, k); }
    if (n == 0) n = (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "(empty)");
    return n;
}

static size_t tool_run_command(const char *cmd, long long timeout_ms, int *err)
{
    int pf[2];
    if (sys_pipe(pf) < 0) { *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "cannot create a pipe"); }
    const char *argv[4] = { "/sys/bin/sh", "-c", cmd, 0 };
    int cfds[3] = { -1, pf[1], pf[1] };
    int pid = sys_spawn_ex("/sys/bin/sh", argv, cfds);
    sys_close(pf[1]);
    if (pid < 0) { sys_close(pf[0]); *err = 1; return (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "cannot start the shell (error %d)", pid); }
    uint64_t t0 = sys_time_ms();
    size_t n = 0;
    int timed_out = 0;
    for (;;) {
        long long left = timeout_ms - (long long)(sys_time_ms() - t0);
        if (left <= 0) { timed_out = 1; break; }
        struct ntos_pollfd pl = { pf[0], NTOS_POLLIN, 0 };
        int r = sys_poll(&pl, 1, left);
        if (r <= 0) continue;
        char tmp[512];
        long k = sys_read(pf[0], tmp, sizeof tmp);
        if (k <= 0) break;                                          /* EOF: every writer closed */
        if (n < CL_TOOL_OUT_MAX + 1) {
            size_t take = (size_t)k;
            if (take > CL_TOOL_OUT_MAX + 1 - n) take = CL_TOOL_OUT_MAX + 1 - n;
            memcpy(out_buf + n, tmp, take);
            n += take;
        }
    }
    sys_close(pf[0]);
    int st = 0;
    if (timed_out) {
        sys_kill(pid);
        sys_wait_ex(pid, &st, NTOS_TIMEOUT_INFINITE);
        *err = 1;
        if (n > CL_TOOL_OUT_MAX) n = CL_TOOL_OUT_MAX;
        n += (size_t)snprintf(out_buf + n, 128, "\n[command timed out after %lld ms and was killed]", timeout_ms);
        return n;
    }
    sys_wait_ex(pid, &st, NTOS_TIMEOUT_INFINITE);
    if (st != 0) {
        *err = 1;
        if (n > CL_TOOL_OUT_MAX) n = CL_TOOL_OUT_MAX;
        n += (size_t)snprintf(out_buf + n, 64, "\n[exit status %d]", st);
    }
    return n;
}

static int approve(const char *what, const char *detail)
{
    if (S.auto_approve) return 1;
    char a[16];
    printf("\nAllow %s: %.200s\n", what, detail);
    read_line("[y]es / [n]o / [a]lways this session > ", a, sizeof a);
    if (a[0] == 'a' || a[0] == 'A') { S.auto_approve = 1; return 1; }
    return a[0] == 'y' || a[0] == 'Y';
}

/* Run one validated tool_use block; returns a malloc'd result string. */
static char *run_tool(const struct cl_block *b, int *is_err, size_t *outlen)
{
    struct cl_call c;
    char msg[160];
    size_t n;
    *is_err = 0;
    if (cl_call_parse(b->name ? b->name : "", b->text.p ? b->text.p : "", b->text.len, &c, msg, sizeof msg) < 0) {
        *is_err = 1;
        n = (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "invalid tool call: %s", msg);
        printf("[%s: %s]\n", b->name ? b->name : "?", out_buf);
    } else {
        int ok = 1;
        if (c.tool == CL_T_WRITE_FILE) ok = approve("write_file", c.path);
        else if (c.tool == CL_T_RUN_COMMAND) ok = approve("run_command", c.command);
        if (!ok) {
            *is_err = 1;
            n = (size_t)snprintf(out_buf, CL_TOOL_OUT_MAX, "the user denied this action");
            printf("[denied]\n");
        } else {
            switch (c.tool) {
            case CL_T_READ_FILE: n = tool_read_file(c.path, is_err); break;
            case CL_T_WRITE_FILE: n = tool_write_file(c.path, c.content, is_err); break;
            case CL_T_LIST_DIR: n = tool_list_dir(c.path, is_err); break;
            default: n = tool_run_command(c.command, c.timeout_ms, is_err); break;
            }
            printf("[%s done%s, %zu bytes]\n", cl_tool_name(c.tool), *is_err ? " with an error" : "", n);
        }
        cl_call_free(&c);
    }
    n = cl_truncate(out_buf, n);
    char *r = malloc(n + 1);
    if (!r) { *outlen = 0; return 0; }
    memcpy(r, out_buf, n);
    r[n] = 0;
    *outlen = n;
    return r;
}

/* ---- conversation ------------------------------------------------------------------------------------------------- */
static struct cl_hist hist;

static void log_usage(const struct cl_turn *t)
{
    char m[160];
    snprintf(m, sizeof m, "NTOS: claude turn stop=%s in=%lu out=%lu cache_read=%lu cache_create=%lu", t->stop_reason[0] ? t->stop_reason : "-",
             t->in_tokens, t->out_tokens, t->cache_read, t->cache_create);
    sys_debug_log(m);
    if (S.debug) printf("\n[usage: in=%lu out=%lu cache_read=%lu cache_create=%lu stop=%s]\n", t->in_tokens, t->out_tokens, t->cache_read, t->cache_create, t->stop_reason);
}

/* Handle a user prompt: loop requests until the model stops asking for tools. Returns 0 on a normal end. */
static int converse(const char *prompt)
{
    size_t mark_len = hist.msgs.len;
    int mark_n = hist.n;
    cl_hist_add_user_text(&hist, prompt);
    static const char *system =
        "You are Claude, running as a console app inside NTOS, a tiny hobby operating system with a RAM file system. "
        "You can read_file, write_file, list_dir and run_command (a small shell: ls cat cp mv rm mkdir echo and the programs in /sys/bin). "
        "Keep answers short; the screen is small.";
    for (int round = 0; round < 25; round++) {
        struct cl_cfg cfg = { S.model, S.effort, CL_MAX_TOKENS, system };
        static struct cj_buf body;
        cl_build_request(&body, &cfg, &hist);
        struct ui ui = { 0 };
        struct cl_events ev = EV_TEMPLATE;
        ev.user = &ui;
        static struct cl_turn turn;
        cl_turn_init(&turn, &ev);
        int rc = send_request(&body, &turn);
        if (rc < 0) { cl_turn_free(&turn); hist.msgs.len = mark_len; hist.n = mark_n; return -1; }
        if (!ends_nl) { printf("\n"); ends_nl = 1; }
        log_usage(&turn);
        if (turn.errored) {
            printf("claude: API error (%s): %s\n", turn.err_type, turn.err_msg);
            cl_turn_free(&turn);
            hist.msgs.len = mark_len; hist.n = mark_n;
            return -1;
        }
        if (!turn.done) printf("claude: the stream ended early\n");
        int tool_use = !strcmp(turn.stop_reason, "tool_use");
        int truncated = !strcmp(turn.stop_reason, "max_tokens");
        if (!strcmp(turn.stop_reason, "refusal")) printf("[the model declined to answer (stop_reason refusal)]\n");
        if (truncated) printf("[reply truncated: max_tokens reached; no tool was run]\n");
        if (!turn.done && !tool_use) { cl_hist_add_assistant(&hist, &turn, 1); cl_turn_free(&turn); return -1; }
        cl_hist_add_assistant(&hist, &turn, truncated || !turn.done);
        if (!tool_use || !turn.done) { cl_turn_free(&turn); return 0; }

        struct cl_result res[CL_MAX_BLOCKS];
        char *own[CL_MAX_BLOCKS];
        int nres = 0;
        for (int i = 0; i < turn.nblocks && nres < CL_MAX_BLOCKS; i++) {
            const struct cl_block *b = &turn.blocks[i];
            if (b->type != CLB_TOOL_USE || !b->id) continue;
            int is_err;
            size_t n;
            char *s = run_tool(b, &is_err, &n);
            own[nres] = s;
            res[nres] = (struct cl_result){ b->id, s ? s : "", n, is_err };
            nres++;
        }
        if (nres == 0) { cl_turn_free(&turn); return 0; }
        cl_hist_add_tool_results(&hist, res, nres);
        for (int i = 0; i < nres; i++) free(own[i]);
        cl_turn_free(&turn);
    }
    printf("claude: stopped after 25 tool rounds\n");
    return -1;
}

/* ---- main --------------------------------------------------------------------------------------------------------- */
static void help(void)
{
    printf("/help  /clear  /effort low|medium|high  /model NAME  /auto  /debug  /quit\n");
}

static int slash(char *line)
{
    char *arg = strchr(line, ' ');
    if (arg) { *arg++ = 0; while (*arg == ' ') arg++; }
    if (!strcmp(line, "/quit") || !strcmp(line, "/exit")) return 1;
    if (!strcmp(line, "/help")) help();
    else if (!strcmp(line, "/clear")) { cl_hist_clear(&hist); printf("conversation cleared\n"); }
    else if (!strcmp(line, "/auto")) { S.auto_approve = !S.auto_approve; printf("auto-approve %s\n", S.auto_approve ? "ON" : "off"); }
    else if (!strcmp(line, "/debug")) { S.debug = !S.debug; printf("debug %s\n", S.debug ? "on" : "off"); }
    else if (!strcmp(line, "/effort")) {
        if (arg && (!strcmp(arg, "low") || !strcmp(arg, "medium") || !strcmp(arg, "high"))) { set(S.effort, sizeof S.effort, arg); conf_save(); }
        printf("effort: %s\n", S.effort);
    } else if (!strcmp(line, "/model")) {
        if (arg && *arg) { set(S.model, sizeof S.model, arg); conf_save(); }
        printf("model: %s\n", S.model);
    } else printf("unknown command (try /help)\n");
    return 0;
}

static int wait_for_network(void)
{
    for (int i = 0; i < 200; i++) {
        struct ntos_net_info ni;
        if (sys_net_info(&ni) == 0 && ni.configured) return 0;
        sys_sleep_ms(100);
    }
    return -1;
}

int claude_main(int argc, char **argv)
{
    const char *prompt = 0;
    set(S.model, sizeof S.model, CL_DEFAULT_MODEL);
    conf_load();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) prompt = argv[++i];
        else if (!strcmp(argv[i], "--yes")) S.auto_approve = 1;
        else if (!strcmp(argv[i], "--debug")) S.debug = 1;
        else if (!strncmp(argv[i], "--base-url=", 11)) set(S.base, sizeof S.base, argv[i] + 11);
        else if (!strncmp(argv[i], "--key=", 6)) set(S.key, sizeof S.key, argv[i] + 6);
        else if (!strncmp(argv[i], "--model=", 8)) set(S.model, sizeof S.model, argv[i] + 8);
        else if (!strncmp(argv[i], "--effort=", 9)) set(S.effort, sizeof S.effort, argv[i] + 9);
        else { printf("usage: claude [-p \"prompt\"] [--yes] [--debug] [--model=M] [--effort=low|medium|high]\n"); return 2; }
    }
    if (!S.key[0]) {
        printf("No API key found in %s.\n", CONF_PATH);
        sys_write(1, "\033[?8h", 5);                   /* tty: echo '*' instead of the typed characters until Enter */
        read_line("Paste your Anthropic API key (kept in RAM only): ", S.key, sizeof S.key);
        sys_write(1, "\033[?8l", 5);
        if (!S.key[0]) return 1;
        conf_save();
    }
    if (wait_for_network() < 0) { printf("claude: network is not configured\n"); sys_debug_log("NTOS: claude FAIL no network"); return 1; }
    if (prompt) {                                             /* one-shot (also used by the tests) */
        int rc = converse(prompt);
        sys_debug_log(rc == 0 ? "NTOS: claude ok" : "NTOS: claude FAIL");
        return rc == 0 ? 0 : 1;
    }
    printf("Claude on NTOS - model %s, effort %s. /help for commands.\n", S.model, S.effort);
    char line[1024];
    for (;;) {
        if (read_line("\nyou> ", line, sizeof line) < 0) continue;
        if (!line[0]) continue;
        if (line[0] == '/') { if (slash(line)) return 0; continue; }
        printf("claude> ");
        ends_nl = 0;
        converse(line);
    }
}
