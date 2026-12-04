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
extern int bt_verbose;

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "-v")) { bt_verbose = 1; setvbuf(stdout, 0, _IONBF, 0); }
    test_html();
    test_css();
    test_layout();
    test_paint();
    printf("browser tests: %d checks, %d failures\n", bt_checks, bt_fails);
    return bt_fails ? 1 : 0;
}
