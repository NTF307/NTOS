/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* qjs: the script process of the browser's JavaScript add-on. It talks to the browser over its stdin and stdout (pipes, nothing
 * else is open) with the line protocol of docs/design/js-addon.md, runs the page's scripts in QuickJS and reports what they change.
 * The DOM and the timers are in dom.js (installed next to this program). A script that runs too long is interrupted here; the
 * browser also kills this process if it stops answering.
 * Built for NTOS (default) or, with -DJS_HOST, for the Windows host test (stdio, a virtual clock, timers drained at end of input). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "quickjs.h"

#ifdef JS_HOST
static uint64_t vclock;                                         /* host: virtual milliseconds, advanced by the timer loop */
static uint64_t now_ms(void) { return vclock; }
static void out_write(const char *s, size_t n) { fwrite(s, 1, n, stdout); fflush(stdout); }
static long in_read(char *buf, size_t n, int64_t wait_ms) { (void)wait_ms; return (long)fread(buf, 1, n, stdin); }
#else
#include <ntos.h>
static uint64_t now_ms(void) { return sys_time_ms(); }
static void out_write(const char *s, size_t n)
{
    while (n) { long k = sys_write(1, s, n); if (k <= 0) exit(2); s += k; n -= (size_t)k; }
}
static long in_read(char *buf, size_t n, int64_t wait_ms)       /* -1: nothing within wait_ms, 0: the browser closed the pipe */
{
    struct ntos_pollfd p = { 0, NTOS_POLLIN, 0 };
    int r = sys_poll(&p, 1, wait_ms);
    if (r < 0) return 0;
    if (r == 0) return -1;
    return sys_read(0, buf, n);
}
#endif

#define BUDGET_MS    1500                                       /* one script, handler or timer may run this long */
static int64_t budget_ms = BUDGET_MS;                           /* "--budget=N" (hidden, for the kill-path test) overrides it */
#define MAX_TIMEOUTS 3                                          /* after this many interrupted runs the process gives up */
#define MEM_LIMIT    (24u << 20)
#define STACK_LIMIT  (96u << 10)                                /* the main thread has 128 KiB */
#define LINE_MAX_LEN (1u << 20)

static JSContext *ctx;
static uint64_t run_start;
static int calls, timeouts;

static int interrupt(JSContext *c, void *op)
{
    (void)c; (void)op;
    if (++calls < 16) return 0;                                 /* look at the clock every ~16 callbacks (~160k bytecodes) */
    calls = 0;
    return (int64_t)(now_ms() - run_start) > budget_ms;
}

static void arm(void) { run_start = now_ms(); calls = 0; }

static void report(const char *what)                            /* the pending exception as an "E" line */
{
    JSValue ex = JS_GetException(ctx);
    const char *s = JS_ToCString(ctx, ex);
    char line[400];
    size_t k = (size_t)snprintf(line, sizeof line, "E %s", what);
    /* The message is script-controlled text (an Error message, the character a syntax error stops at): one token of the protocol, so a space
     * becomes '_' and a control byte, 0x7f and '%' are %xx escaped. Raw they could end the line and forge the lines after it (N, F, Z, ". 0"). */
    for (const char *p = s ? s : "?"; *p && k + 4 < sizeof line - 1; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == ' ') line[k++] = '_';
        else if (ch < 0x20 || ch == 0x7f || ch == '%') k += (size_t)snprintf(line + k, 4, "%%%02x", ch);
        else line[k++] = (char)ch;
    }
    line[k++] = '\n';
    out_write(line, k);
    if (s && strstr(s, "interrupted") && ++timeouts >= MAX_TIMEOUTS) { out_write(". 0\n", 4); exit(3); }
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, ex);
}

static JSValue js_send(JSContext *c, JSValueConst t, int argc, JSValueConst *argv)
{
    (void)t;
    size_t n;
    const char *s = argc ? JS_ToCStringLen(c, &n, argv[0]) : 0;
    if (s) { out_write(s, n); JS_FreeCString(c, s); }
    return JS_UNDEFINED;
}
static JSValue js_now(JSContext *c, JSValueConst t, int argc, JSValueConst *argv) { (void)t; (void)argc; (void)argv; return JS_NewFloat64(c, (double)now_ms()); }

static int call_global(const char *name, int argc, JSValue *argv)      /* returns what the function returned, as a boolean */
{
    JSValue g = JS_GetGlobalObject(ctx), f = JS_GetPropertyStr(ctx, g, name);
    arm();
    JSValue r = JS_Call(ctx, f, g, argc, argv);
    int ret = 0;
    if (JS_IsException(r)) report(""); else ret = JS_ToBool(ctx, r) > 0;
    JS_FreeValue(ctx, r); JS_FreeValue(ctx, f); JS_FreeValue(ctx, g);
    JSContext *c2;
    while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &c2) > 0) {}
    return ret;
}

static void unesc(char *s)                                       /* %XX -> byte, in place */
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && s[1] && s[2]) {
            int h = (s[1] <= '9' ? s[1] - '0' : (s[1] | 32) - 'a' + 10) * 16 + (s[2] <= '9' ? s[2] - '0' : (s[2] | 32) - 'a' + 10);
            *o++ = (char)h; s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static void handle_line(char *line)
{
    if (line[0] == 'x' && line[1] == ' ') {                     /* x <node id> <code>: run a script */
        char *code = strchr(line + 2, ' ');
        if (!code) return;
        *code++ = 0;
        unesc(code);
        arm();
        JSValue r = JS_Eval(ctx, code, strlen(code), "script", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) report("");
        JS_FreeValue(ctx, r);
        JSContext *c2;
        while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &c2) > 0) {}
        call_global("__done", 0, 0);
        return;
    }
    JSValue arr = JS_NewArray(ctx);
    uint32_t n = 0;
    for (char *p = line;; ) {                                   /* tokens split at single spaces, each percent-decoded */
        char *sp = strchr(p, ' ');
        if (sp) *sp = 0;
        unesc(p);
        JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, p));
        if (!sp) break;
        p = sp + 1;
    }
    int answer = call_global("__recv", 1, &arr);                /* a line that wants an answer (L, c, f) gets its "." after the promise jobs ran */
    JS_FreeValue(ctx, arr);
    if (answer) call_global("__done", 0, 0);
}

static char *slurp(const char *path, size_t *len)
{
#ifdef JS_HOST
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); return 0; }
    fclose(f);
#else
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) return 0;
    struct ntos_stat st;
    if (sys_stat(path, &st) < 0) { sys_close(fd); return 0; }
    long n = (long)st.size;
    char *b = malloc((size_t)n + 1);
    size_t got = 0;
    while (b && got < (size_t)n) { long k = sys_read(fd, b + got, (size_t)n - got); if (k <= 0) break; got += (size_t)k; }
    sys_close(fd);
    if (!b || got != (size_t)n) return 0;
#endif
    b[n] = 0; *len = (size_t)n;
    return b;
}

int main(int argc, char **argv)
{
    const char *domjs = argc > 1 ? argv[1] : "/addons/javascript/dom.js";
    for (int i = 2; i < argc; i++) if (!strncmp(argv[i], "--budget=", 9)) budget_ms = atol(argv[i] + 9);
    JSRuntime *rt = JS_NewRuntime();
    if (!rt) return 1;
    JS_SetMemoryLimit(rt, MEM_LIMIT);
    JS_SetMaxStackSize(rt, STACK_LIMIT);
    JS_SetInterruptHandler(rt, interrupt, 0);
    ctx = JS_NewContext(rt);
    if (!ctx) return 1;
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "__send", JS_NewCFunction(ctx, js_send, "__send", 1));
    JS_SetPropertyStr(ctx, g, "__now", JS_NewCFunction(ctx, js_now, "__now", 0));
    JS_FreeValue(ctx, g);
    size_t n;
    char *src = slurp(domjs, &n);
    if (!src) { out_write("E dom.js_missing\n", 17); return 1; }
    arm();
    JSValue r = JS_Eval(ctx, src, n, "dom.js", JS_EVAL_TYPE_GLOBAL);
    free(src);
    if (JS_IsException(r)) { report("dom.js:"); return 1; }
    JS_FreeValue(ctx, r);
    out_write("R\n", 2);                                         /* ready */

    char *buf = malloc(LINE_MAX_LEN + 1);
    size_t have = 0;
    if (!buf) return 1;
    for (;;) {
        JSValue gg = JS_GetGlobalObject(ctx), nf = JS_GetPropertyStr(ctx, gg, "__next");
        JSValue nv = JS_Call(ctx, nf, gg, 0, 0);
        double wait = -1;
        JS_ToFloat64(ctx, &wait, nv);
        JS_FreeValue(ctx, nv); JS_FreeValue(ctx, nf); JS_FreeValue(ctx, gg);
        int64_t w = wait < 0 ? 60000 : (int64_t)wait;
        long k = in_read(buf + have, LINE_MAX_LEN - have, w);
        if (k == 0) {
#ifdef JS_HOST
            if (wait >= 0 && vclock < 10000) { vclock += (uint64_t)wait; call_global("__run", 0, 0); continue; }   /* host: let the timers run to the end (or 10 virtual s: an interval that is never cleared) */
#endif
            return 0;
        }
        if (k > 0) {
            have += (size_t)k;
            size_t start = 0;
            for (size_t i = 0; i < have; i++) {
                if (buf[i] != '\n') continue;
                buf[i] = 0;
                if (i > start) handle_line(buf + start);
                start = i + 1;
            }
            memmove(buf, buf + start, have - start);
            have -= start;
            if (have >= LINE_MAX_LEN) have = 0;                  /* an over-long line is dropped */
        }
        call_global("__run", 0, 0);
    }
}
