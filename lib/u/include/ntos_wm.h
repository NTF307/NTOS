/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Window-manager client bound to the SYS_WIN_* system calls (for gui/wm/wm_client.h users). */
#ifndef NTOS_U_NTOS_WM_H
#define NTOS_U_NTOS_WM_H

#include "../../../gui/wm/wm_client.h"

/* Fills the table; the privileged entries only work for /sys/bin/desktop. */
void ntos_wm_client_sys(struct ntos_wm_client *c);
/* Blocks until some window of this process has an event or timeout_ms passed (NTOS_TIMEOUT_INFINITE = forever).
 * Returns 1 if an event is waiting for next_event(), 0 on timeout. */
int  ntos_wm_wait(uint64_t timeout_ms);

#endif
