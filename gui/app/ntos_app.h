/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Glue between the portable app framework and the NTOS user runtime (lib/u). OS apps only. */
#ifndef NTOS_GUI_APP_NTOS_APP_H
#define NTOS_GUI_APP_NTOS_APP_H

#include "app.h"

/* Builds the app_env from the system calls and runs the app until its window closes.
 * argv[1], if present, is the file or folder to open. Returns the process exit code. */
int ntos_app_main(const struct app_def *def, int argc, char **argv);

#endif
