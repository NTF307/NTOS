/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Brand colours used by the kernel's own screens (panic, placeholder splash).
 * One place on purpose: these move to gui/theme.h when the GUI owns the screen. */
#ifndef NTOS_KERNEL_BRAND_H
#define NTOS_KERNEL_BRAND_H

#define BRAND_INK_R   0x0B
#define BRAND_INK_G   0x0B
#define BRAND_INK_B   0x0C
#define BRAND_CREAM_R 0xF2
#define BRAND_CREAM_G 0xEF
#define BRAND_CREAM_B 0xEA
#define BRAND_RED_R   0xB0
#define BRAND_RED_G   0x22
#define BRAND_RED_B   0x28

/* placeholder boot splash: vertical gradient top -> bottom, and the wordmark ink */
#define SPLASH_TOP_R 8
#define SPLASH_TOP_G 10
#define SPLASH_TOP_B 22
#define SPLASH_BOT_R 26
#define SPLASH_BOT_G 34
#define SPLASH_BOT_B 66
#define SPLASH_INK_R 0xE8
#define SPLASH_INK_G 0xEC
#define SPLASH_INK_B 0xF6

#endif
