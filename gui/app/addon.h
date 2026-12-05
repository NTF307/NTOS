/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Add-on packages (gui/app/addon.c): software that does not fit the boot floppy ships on add-on disks as
 * ADDONS/<NAME>.NPK files, written by tools/mkaddon.py. NTOS runs from RAM, so the boot floppy can be swapped
 * for an add-on disk after boot. Installing unpacks a package into /addons/<name>/ (RAM); its apps then show
 * in the start menu. Portable: host-tested.
 *
 * .NPK file (all fields little-endian):
 *   offset size
 *        0    4  magic "NPK1"
 *        4    4  manifest length m (1..ADDON_MANIFEST_MAX)
 *        8    4  payload size, unpacked
 *       12    4  CRC-32 of the unpacked payload
 *       16    m  manifest: key=value lines (lib/prefs.h), stored as ADDON.INF when installed:
 *                  name=games            folder under /addons: a-z 0-9 '-', 1..23 characters (required)
 *                  title=Games           shown in Settings and the start menu (required)
 *                  version=1.0  desc=... size=... (size: optional, informational)
 *                  app1=Snake|snake      start-menu entry: label|file in the package (app1..app8)
 *     16+m       payload as one NTLZ stream (lib/lzma.h), unpacked:
 *                  u32 file count, then per file: u16 name length, u16 flags (0), u32 size, name, data
 *                  names are relative ("bin/snake", "fonts/x.fnt"): no "..", no leading '/', [A-Za-z0-9._-/] only
 * Packages are untrusted until installed: every size is checked, the CRC must match, names are refused unless
 * safe, and limits cap files, sizes and the RAM used. */
#ifndef NTOS_GUI_ADDON_H
#define NTOS_GUI_ADDON_H
#include <stddef.h>
#include <stdint.h>
#include "fs.h"

#define ADDON_ROOT          "/addons"
#define ADDON_DIR           "ADDONS"            /* on a disk: <mount>/ADDONS/<NAME>.NPK */
#define ADDON_MANIFEST_MAX  4096
#define ADDON_MAX_FILES     1024
#define ADDON_MAX_PAYLOAD   (32u << 20)         /* unpacked */
#define ADDON_MAX_PACKED    (24u << 20)
#define ADDON_APPS_MAX      8

struct addon_app { char label[32]; char file[48]; };
struct addon_info {
    char name[24], title[48], version[16], desc[160];
    uint32_t payload, packed;                   /* bytes unpacked / bytes of the .NPK file */
    int napps;
    struct addon_app apps[ADDON_APPS_MAX];
};

/* Parse a manifest. 0, or -NTOS_EINVAL (missing or bad name/title, a bad app line). */
int addon_parse_manifest(const char *text, size_t n, struct addon_info *info);
/* Read only the header + manifest of a .NPK file (cheap: no unpacking). */
int addon_read_info(const struct app_fs *fs, const char *path, struct addon_info *info);
/* Unpack and install a package into root/<name> (replacing an older copy only after the new one is complete).
 * bad (optional) gets the file that failed. 0 or -NTOS_E*: -NTOS_EINVAL corrupt or unsafe package, -NTOS_ENOSPC
 * over the limits or the drive is full, -NTOS_ENOMEM. */
int addon_install(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *pkg, const char *root,
                  struct addon_info *info, char *bad, size_t badcap);
int addon_remove(const struct app_fs *fs, fs_realloc_fn ra, void *rctx, const char *root, const char *name);
/* Installed add-ons (root/<name>/ADDON.INF), sorted by name. Count. */
int addon_list_installed(const struct app_fs *fs, const char *root, struct addon_info *out, int max);
/* Packages on a disk: <mount>/ADDONS/NAME.NPK files. paths (optional) gets each file's path. Count. */
int addon_list_disk(const struct app_fs *fs, const char *mount, struct addon_info *out, char (*paths)[FS_PATH_MAX], int max);
/* "/addons/<name>/<file>" for app i (0 or -NTOS_EINVAL). */
int addon_app_path(const char *root, const struct addon_info *info, int i, char *out, size_t cap);
/* 1 if a start-menu id is a path inside root that addon_app_path could have made (no "..", no odd characters). */
int addon_path_ok(const char *root, const char *path);
#endif
