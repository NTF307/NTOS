/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"

int bt_checks, bt_fails;

static void *m_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void m_free(void *c, void *p) { (void)c; free(p); }
const struct b_mem bt_mem = { 0, m_alloc, m_free };

void test_html(void);
void test_css(void);

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    test_html();
    test_css();
    printf("browser tests: %d checks, %d failures\n", bt_checks, bt_fails);
    return bt_fails ? 1 : 0;
}
