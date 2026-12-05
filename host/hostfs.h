/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted file-system backend for the apps: a sandbox directory (build/host/fsroot) on Windows.
 * "/" maps to the sandbox root; "/sys" is read-only (writes fail with -NTOS_EPERM). */
#ifndef NTOS_HOST_HOSTFS_H
#define NTOS_HOST_HOSTFS_H

#include "../gui/app/fs.h"

/* Wipes and recreates the sandbox at `root`, creates /sys with a couple of files. */
int  hostfs_reset(struct app_fs *fs, const char *root);
/* Copies every regular file of a host directory into the sandbox directory `dest` (e.g. "/pictures"). */
int  hostfs_import(struct app_fs *fs, const char *host_dir, const char *dest);
/* Absolute host path for a sandbox path (for debugging / tests). */
int  hostfs_hostpath(const struct app_fs *fs, const char *path, char *out, size_t cap);

/* Fake RAM size for the drive budget (default 256 MB total, 200 MB free). Call before hostfs_reset(). */
void hostfs_set_ram(uint64_t total, uint64_t free_ram);
/* Fake disk volumes (FS_DRV_DISK) in the drive list, e.g. a USB stick at /usb. Cleared by hostfs_reset(). */
int  hostfs_add_disk(const char *name, const char *path, uint64_t total);
int  hostfs_remove_disk(const char *path);

#endif
