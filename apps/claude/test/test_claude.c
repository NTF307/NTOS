/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted tests of the Claude client core: JSON, SSE-driven turn parsing against recorded streams, history
 * serialisation, tool validation, request building. Usage: claude_test <fixtures-dir> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/cl_api.h"
#include "http.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char *fixdir;

static char *slurp(const char *name, size_t *n)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", fixdir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)sz + 1);
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) exit(2);
    b[sz] = 0;
    fclose(f);
    *n = (size_t)sz;
    return b;
}

/* ---- collecting callbacks ---- */
struct sink { struct cj_buf text, think; char tools[8][32]; int ntools, notices; };
static void s_text(void *u, const char *s, size_t n) { cj_put(&((struct sink *)u)->text, s, n); }
static void s_think(void *u, const char *s, size_t n) { cj_put(&((struct sink *)u)->think, s, n); }
static void s_tool(void *u, const char *nm) { struct sink *k = u; if (k->ntools < 8) { strncpy(k->tools[k->ntools], nm, 31); k->ntools++; } }
static void s_note(void *u, const char *m) { (void)m; ((struct sink *)u)->notices++; }

struct feed { struct cl_turn *t; int parse_errors; };
static int on_event(void *u, const struct sse_event *e)
{
    struct feed *f = u;
    if (cl_turn_event(f->t, e->event, e->data, e->data_len) < 0) f->parse_errors++;
    return 0;
}

/* run a recorded stream through the SSE parser in pieces of `chunk` bytes (0 = random sizes) */
static void run_stream(const char *name, int chunk, struct cl_turn *t, struct feed *f)
{
    size_t n;
    char *data = slurp(name, &n);
    static char evbuf[1 << 16];
    struct sse_parser p;
    f->t = t; f->parse_errors = 0;
    sse_init(&p, evbuf, sizeof evbuf, on_event, f);
    unsigned seed = 12345;
    for (size_t off = 0; off < n;) {
        size_t c = chunk;
        if (!c) { seed = seed * 1103515245u + 12345u; c = 1 + (seed >> 16) % 40; }
        if (off + c > n) c = n - off;
        sse_feed(&p, data + off, c);
        off += c;
    }
    free(data);
}

static int valid_json(const char *s, size_t n)
{
    static struct cj_tok tk[8192];
    int r = cj_parse(s, n, tk, 8192);
    return r >= 1;
}

static void t_json(void)
{
    printf("json\n");
    struct cj_tok tk[64];
    const char *j = "{\"a\":1,\"b\":[true,null,\"x\\n\\u00e9\\ud83e\\udd8a\"],\"c\":{\"d\":\"e\"},\"n\":-12}";
    int n = cj_parse(j, strlen(j), tk, 64);
    CHECK(n > 0 && tk[0].type == CJ_OBJ && tk[0].size == 4);
    int b = cj_get(j, tk, 0, "b");
    CHECK(b > 0 && tk[b].type == CJ_ARR && tk[b].size == 3);
    char out[64];
    int s = cj_at(tk, b, 2);
    CHECK(s > 0 && cj_str(j, tk, s, out, sizeof out) == 8 && !strcmp(out, "x\n\xC3\xA9\xF0\x9F\xA6\x8A"));
    long long v = 0;
    CHECK(cj_int(j, tk, cj_get(j, tk, 0, "n"), &v) == 0 && v == -12);
    CHECK(cj_is(j, tk, cj_get(j, tk, cj_get(j, tk, 0, "c"), "d"), "e"));
    CHECK(cj_get(j, tk, 0, "zzz") == -1);
    /* truncation vs syntax errors */
    CHECK(cj_parse("{\"a\":[1,2", 9, tk, 64) == CJ_ERR_TRUNC);
    CHECK(cj_parse("{\"a\":\"abc", 9, tk, 64) == CJ_ERR_TRUNC);
    CHECK(cj_parse("{\"a\" 1}", 7, tk, 64) == CJ_ERR_SYNTAX);
    CHECK(cj_parse("{\"a\":1}x", 8, tk, 64) == CJ_ERR_SYNTAX);
    CHECK(cj_parse("{\"a\":tru}", 9, tk, 64) == CJ_ERR_SYNTAX);
    CHECK(cj_parse("{\"a\":\"\\q\"}", 10, tk, 64) == CJ_ERR_SYNTAX);
    CHECK(cj_parse("", 0, tk, 64) == CJ_ERR_TRUNC);
    CHECK(cj_parse("[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]", 83, tk, 64) < 0);   /* too deep */
    /* writer */
    struct cj_buf o = { 0 };
    cj_put_str(&o, "a\"b\\c\n\t\x01 \xC3\xA9 \xFF \xE2\x82", 16);
    CHECK(!strcmp(cj_cstr(&o), "\"a\\\"b\\\\c\\n\\t\\u0001 \xC3\xA9 \xEF\xBF\xBD \xEF\xBF\xBD\xEF\xBF\xBD\""));
    if (failures) { for (size_t k = 0; k < o.len; k++) printf("%02x ", (unsigned char)o.p[k]); printf("\n"); }
    CHECK(valid_json(o.p, o.len));
    cj_buf_free(&o);
}

static void t_plain(int chunk)
{
    struct sink k = { .ntools = 0 };
    struct cl_events ev = { &k, s_text, s_think, s_tool, s_note };
    struct cl_turn t;
    struct feed f;
    cl_turn_init(&t, &ev);
    run_stream("plain_text.sse", chunk, &t, &f);
    CHECK(t.done && !t.errored && f.parse_errors == 0);
    CHECK(!strcmp(t.stop_reason, "end_turn"));
    CHECK(!strcmp(cj_cstr(&k.text), "Hello, NTOS \xE2\x80\x94 caf\xC3\xA9 \xC3\xA9\xC3\xA8 \xF0\x9F\xA6\x8A!"));
    CHECK(t.in_tokens == 25 && t.out_tokens == 12 && t.cache_read == 1200);
    struct cl_hist h = { { 0 }, 0 };
    cl_hist_add_user_text(&h, "hi \"there\"");
    CHECK(cl_hist_add_assistant(&h, &t, 1) == 1);
    CHECK(h.n == 2 && valid_json(h.msgs.p, h.msgs.len) == 0);          /* comma separated objects: wrap to validate */
    struct cj_buf w = { 0 };
    cj_putc(&w, '['); cj_put(&w, h.msgs.p, h.msgs.len); cj_putc(&w, ']');
    CHECK(valid_json(w.p, w.len));
    CHECK(strstr(w.p, "\"role\":\"assistant\"") && strstr(w.p, "Hello, NTOS"));
    cj_buf_free(&w); cl_hist_free(&h); cj_buf_free(&k.text); cj_buf_free(&k.think);
    cl_turn_free(&t);
}

static void t_tool_use(int chunk)
{
    struct sink k = { .ntools = 0 };
    struct cl_events ev = { &k, s_text, s_think, s_tool, s_note };
    struct cl_turn t;
    struct feed f;
    cl_turn_init(&t, &ev);
    run_stream("tool_use.sse", chunk, &t, &f);
    CHECK(t.done && !t.errored && f.parse_errors == 0 && !strcmp(t.stop_reason, "tool_use"));
    CHECK(t.nblocks == 4 && t.blocks[0].type == CLB_THINKING && t.blocks[1].type == CLB_TEXT && t.blocks[2].type == CLB_TOOL_USE);
    CHECK(!strcmp(cj_cstr(&t.blocks[0].text), "The user wants the version file. I should read /sys/etc/version."));
    CHECK(!strncmp(cj_cstr(&t.blocks[0].sig), "EqQBCgIYAhIM", 12) && t.blocks[0].sig.len == 53 + 23);
    CHECK(!strcmp(cj_cstr(&k.think), cj_cstr(&t.blocks[0].text)));
    CHECK(k.ntools == 2 && !strcmp(k.tools[0], "read_file") && !strcmp(k.tools[1], "run_command"));
    CHECK(!strcmp(t.blocks[2].id, "toolu_01ABC") && !strcmp(cj_cstr(&t.blocks[2].text), "{\"path\": \"/sys/etc/version\"}"));
    CHECK(cl_block_input_complete(&t.blocks[2]) && cl_block_input_complete(&t.blocks[3]));
    struct cl_call c;
    char err[96];
    CHECK(cl_call_parse(t.blocks[2].name, cj_cstr(&t.blocks[2].text), t.blocks[2].text.len, &c, err, sizeof err) == 0);
    CHECK(c.tool == CL_T_READ_FILE && !strcmp(c.path, "/sys/etc/version"));
    cl_call_free(&c);
    CHECK(cl_call_parse(t.blocks[3].name, cj_cstr(&t.blocks[3].text), t.blocks[3].text.len, &c, err, sizeof err) == 0);
    CHECK(c.tool == CL_T_RUN_COMMAND && !strcmp(c.command, "echo \"hi there\" > /tmp/o.txt") && c.timeout_ms == 5000);
    cl_call_free(&c);

    /* the stored assistant turn keeps thinking + signature + tool_use blocks in order */
    struct cl_hist h = { { 0 }, 0 };
    cl_hist_add_user_text(&h, "version?");
    CHECK(cl_hist_add_assistant(&h, &t, 0) == 4);
    struct cl_result res[2] = { { "toolu_01ABC", "ntos 0.0.1\n", 11, 0 }, { "toolu_02DEF", "denied", 6, 1 } };
    cl_hist_add_tool_results(&h, res, 2);
    CHECK(h.n == 3);
    struct cj_buf w = { 0 };
    cj_putc(&w, '['); cj_put(&w, h.msgs.p, h.msgs.len); cj_putc(&w, ']');
    CHECK(valid_json(w.p, w.len));
    const char *th = strstr(w.p, "\"type\":\"thinking\""), *sig = strstr(w.p, "\"signature\":\"EqQBCgIYAhIM"), *tu = strstr(w.p, "\"type\":\"tool_use\"");
    CHECK(th && sig && tu && th < sig && sig < tu);
    CHECK(strstr(w.p, "\"input\":{\"path\": \"/sys/etc/version\"}"));
    CHECK(strstr(w.p, "\"tool_use_id\":\"toolu_01ABC\",\"content\":\"ntos 0.0.1\\n\""));
    CHECK(strstr(w.p, "\"tool_use_id\":\"toolu_02DEF\",\"content\":\"denied\",\"is_error\":true"));
    /* both results live in ONE user message */
    CHECK(strstr(w.p, "\"tool_use_id\":\"toolu_01ABC\"") < strstr(w.p, "\"tool_use_id\":\"toolu_02DEF\""));
    cj_buf_free(&w);

    /* the request body */
    struct cl_cfg cfg = { 0, "medium", 0, "You are Claude running on NTOS." };
    struct cj_buf rq = { 0 };
    cl_build_request(&rq, &cfg, &h);
    CHECK(valid_json(rq.p, rq.len));
    CHECK(strstr(rq.p, "\"model\":\"claude-opus-5-5\"") && strstr(rq.p, "\"max_tokens\":16000") && strstr(rq.p, "\"stream\":true"));
    CHECK(strstr(rq.p, "\"output_config\":{\"effort\":\"medium\"}"));
    CHECK(strstr(rq.p, "\"cache_control\":{\"type\":\"ephemeral\"}"));
    int eager = 0;
    for (const char *p = rq.p; (p = strstr(p, "\"eager_input_streaming\":true")); p++) eager++;
    CHECK(eager == 4);
    CHECK(!strstr(rq.p, "temperature") && !strstr(rq.p, "top_p") && !strstr(rq.p, "top_k") && !strstr(rq.p, "tool_choice") &&
          !strstr(rq.p, "\"thinking\":{") && !strstr(rq.p, "budget_tokens"));
    cj_buf_free(&rq);
    cl_hist_free(&h); cj_buf_free(&k.text); cj_buf_free(&k.think);
    cl_turn_free(&t);
}

static void t_max_tokens(void)
{
    struct sink k = { .ntools = 0 };
    struct cl_events ev = { &k, s_text, s_think, s_tool, s_note };
    struct cl_turn t;
    struct feed f;
    cl_turn_init(&t, &ev);
    run_stream("max_tokens.sse", 7, &t, &f);
    CHECK(t.done && !strcmp(t.stop_reason, "max_tokens") && t.nblocks == 2);
    struct cl_block *b = &t.blocks[1];
    CHECK(b->type == CLB_TOOL_USE && !b->closed && !cl_block_input_complete(b));
    struct cl_call c;
    char err[96];
    CHECK(cl_call_parse(b->name, cj_cstr(&b->text), b->text.len, &c, err, sizeof err) < 0 && strstr(err, "truncated"));
    CHECK(c.path == 0 && c.content == 0);
    struct cl_hist h = { { 0 }, 0 };
    CHECK(cl_hist_add_assistant(&h, &t, 1) == 1);                          /* only the text block survives */
    CHECK(!strstr(h.msgs.p, "tool_use") && strstr(h.msgs.p, "Writing the file now"));
    cl_hist_free(&h); cj_buf_free(&k.text); cj_buf_free(&k.think);
    cl_turn_free(&t);
}

static void t_refusal_error_redacted(void)
{
    struct sink k = { .ntools = 0 };
    struct cl_events ev = { &k, s_text, s_think, s_tool, s_note };
    struct cl_turn t;
    struct feed f;
    cl_turn_init(&t, &ev);
    run_stream("refusal.sse", 5, &t, &f);
    CHECK(t.done && !strcmp(t.stop_reason, "refusal") && t.nblocks == 0 && !t.errored);
    struct cl_hist h = { { 0 }, 0 };
    CHECK(cl_hist_add_assistant(&h, &t, 1) == 0 && h.n == 0);            /* nothing to store for an empty turn */
    cl_turn_free(&t);

    cl_turn_init(&t, &ev);
    run_stream("error.sse", 3, &t, &f);
    CHECK(t.errored && t.done && !strcmp(t.err_type, "overloaded_error") && !strcmp(t.err_msg, "Overloaded"));
    CHECK(!strcmp(cj_cstr(&k.text), "Partial"));
    cl_turn_free(&t);

    cj_buf_reset(&k.text);
    cl_turn_init(&t, &ev);
    run_stream("redacted_crlf.sse", 0, &t, &f);                          /* CRLF line ends + comment line */
    CHECK(t.done && !t.errored && t.nblocks == 2 && t.blocks[0].type == CLB_REDACTED && !strcmp(cj_cstr(&k.text), "Done."));
    CHECK(cl_hist_add_assistant(&h, &t, 0) == 2);
    CHECK(strstr(h.msgs.p, "\"type\":\"redacted_thinking\"") && strstr(h.msgs.p, "EmwKAhgBEgy3va3pzix/LafPsn4aDFIT2Xlxh0L5L8rLVyIwxtE3rAFBa8cr3qpP"));
    cl_turn_free(&t);
    cl_hist_free(&h); cj_buf_free(&k.text); cj_buf_free(&k.think);
}

static void t_validation(void)
{
    printf("tool validation\n");
    struct cl_call c;
    char err[96];
#define BAD(name, json, frag) do { const char *j_ = (json); \
        CHECK(cl_call_parse(name, j_, strlen(j_), &c, err, sizeof err) < 0 && strstr(err, frag)); } while (0)
    BAD("read_file", "{}", "missing required");
    BAD("read_file", "{\"path\":5}", "must be a string");
    BAD("read_file", "{\"path\":\"\"}", "must not be empty");
    BAD("read_file", "[1]", "JSON object");
    BAD("read_file", "{\"path\":\"/a\"", "truncated");
    BAD("read_file", "nope", "not valid JSON");
    BAD("write_file", "{\"path\":\"/a\"}", "content");
    BAD("run_command", "{\"command\":\"ls\",\"timeout_ms\":0}", "timeout_ms");
    BAD("run_command", "{\"command\":\"ls\",\"timeout_ms\":\"5\"}", "timeout_ms");
    BAD("run_command", "{\"command\":\"ls\",\"timeout_ms\":999999999}", "timeout_ms");
    BAD("rm_rf", "{}", "unknown tool");
    CHECK(cl_call_parse("list_dir", "{\"path\":\"/sys\",\"extra\":[1,2]}", 29, &c, err, sizeof err) == 0 && !strcmp(c.path, "/sys"));
    cl_call_free(&c);
    CHECK(cl_call_parse("run_command", "{\"command\":\"ls\"}", 16, &c, err, sizeof err) == 0 && c.timeout_ms == 30000);
    cl_call_free(&c);
    CHECK(cl_tool_needs_approval(CL_T_WRITE_FILE) && cl_tool_needs_approval(CL_T_RUN_COMMAND) &&
          !cl_tool_needs_approval(CL_T_READ_FILE) && !cl_tool_needs_approval(CL_T_LIST_DIR));
    char *big = malloc(CL_TOOL_OUT_MAX * 2);
    memset(big, 'x', CL_TOOL_OUT_MAX * 2);
    size_t n = cl_truncate(big, CL_TOOL_OUT_MAX * 2);
    CHECK(n > CL_TOOL_OUT_MAX && n < CL_TOOL_OUT_MAX + 40 && !memcmp(big + CL_TOOL_OUT_MAX, "\n[output truncated]", 19));
    free(big);
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: claude_test <fixtures-dir>\n"); return 2; }
    fixdir = argv[1];
    t_json();
    printf("streams\n");
    static const int chunks[] = { 1, 2, 3, 7, 64, 100000, 0 };
    for (unsigned i = 0; i < sizeof chunks / sizeof chunks[0]; i++) { t_plain(chunks[i]); t_tool_use(chunks[i]); }
    t_max_tokens();
    t_refusal_error_redacted();
    t_validation();
    printf("claude tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
