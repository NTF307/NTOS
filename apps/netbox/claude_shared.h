/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* What claude.c (console client) shares with the GUI front end (claude_gui_os.c): the settings, the config file
 * and the tool executors. Tool output goes to claude_out_buf; each returns its length and sets *err on failure. */
#ifndef NTOS_CLAUDE_SHARED_H
#define NTOS_CLAUDE_SHARED_H

#include <stddef.h>
#include "../claude/src/cl_api.h"

struct claude_settings {
    char key[256], model[64], effort[16], base[200];
    int auto_approve, debug, yes_prompt_mode;
};
extern struct claude_settings S;
extern char claude_out_buf[CL_TOOL_OUT_MAX + 128];

void   conf_load(void);
void   conf_save(void);
size_t tool_read_file(const char *path, int *err);
size_t tool_write_file(const char *path, const char *data, int *err);
size_t tool_list_dir(const char *path, int *err);
size_t tool_run_command(const char *cmd, long long timeout_ms, int *err);
int    wait_for_network(void);

#endif
