/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"

int bt_checks, bt_fails;

static void *m_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void m_free(void *c, void *p) { (void)c; free(p); }
const struct b_mem bt_mem = { 0, m_alloc, m_free };

void test_html(void);
void test_css(void);
void test_layout(void);
void test_paint(void);
void test_encoding(void);
void test_url(void);
void test_page(void);
void test_cookie(void);
void test_form(void);
void test_gif(void);
void test_js(void);
void test_bmfile(void);
void test_histfile(void);
void test_srcset(void);
void test_webp(void);
void test_gif_anim(void);
void test_pdf(void);
void test_pdf_store(void);
void test_fuzz(void);
int bt_fuzz_run(unsigned long per_target, const char *only, unsigned long from, int one_t, unsigned long long one_seed, unsigned long one_i);
int bt_fuzz_target(const char *name);
const char *bt_fixdir, *bt_testdir;
extern int bt_verbose;

int main(int argc, char **argv)
{
    if (argc > 2 && strcmp(argv[2], "-v")) bt_fixdir = argv[2];
    if (argc > 1) bt_testdir = argv[1];
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "-v")) { bt_verbose = 1; setvbuf(stdout, 0, _IONBF, 0); }
    test_html();
    test_css();
    test_layout();
    test_paint();
    test_encoding();
    test_url();
    test_page();
    test_cookie();
    test_form();
    test_gif();
    test_js();
    test_bmfile();
    test_histfile();
    test_srcset();
    test_webp();
    test_gif_anim();
    test_pdf();
    test_pdf_store();
    {
        unsigned long n = 0, from = 0, one_i = 0;
        unsigned long long one_seed = 0;
        const char *only = 0;
        int one_t = -1, mode = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--fuzz")) { mode = 1; n = i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9' ? strtoul(argv[++i], 0, 10) : 20000; if (i + 1 < argc && argv[i + 1][0] != '-') only = argv[++i]; }
            else if (!strcmp(argv[i], "--fuzz-from") && i + 1 < argc) from = strtoul(argv[++i], 0, 10);
            else if (!strcmp(argv[i], "--fuzz-one") && i + 3 < argc) { mode = 2; one_t = bt_fuzz_target(argv[i + 1]); one_seed = strtoull(argv[i + 2], 0, 0); one_i = strtoul(argv[i + 3], 0, 10); i += 3; }
        }
        if (mode == 2) return bt_fuzz_run(0, 0, 0, one_t, one_seed, one_i);
        if (mode == 1) { int rc = bt_fuzz_run(n, only, from, -1, 0, 0); printf("browser tests: %d checks, %d failures\n", bt_checks, bt_fails); return rc || bt_fails; }
        test_fuzz();
    }
    printf("browser tests: %d checks, %d failures\n", bt_checks, bt_fails);
    return bt_fails ? 1 : 0;
}
