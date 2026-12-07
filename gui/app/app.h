/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * App framework for the built-in GUI apps, on top of the ntos_wm_client function table.
 *
 *   - one window per app instance, full-client repaint on demand (app_invalidate), present
 *   - event loop: app_run() blocks (userspace); app_pump() processes what is pending (hosted tests)
 *   - menu bar + popup/context menus with shortcuts, modal dialogs (message box, prompt, file
 *     open/save), Tab / Enter / Esc handling; dialogs and menus are drawn inside the app's window
 *   - services through struct app_env: file system, clipboard, memory, clock, launching other apps
 *
 * Portable and freestanding. No locking: an app instance is used from one thread only.
 */
#ifndef NTOS_GUI_APP_APP_H
#define NTOS_GUI_APP_APP_H

#include <ntos/netcfg.h>
#include <ntos/sysconf.h>
#include "../wm/wm_client.h"
#include "../widgets.h"
#include "fs.h"
#include "clip.h"
#include "audio.h"
#include "textedit.h"

struct ntos_fsck;

#define APP_MENUBAR_H 30
#define APP_MAX_OV    3
#define APP_RESULT_TEXT 256

/* USB HID usage ids used by the apps */
#define KEY_A 0x04
#define KEY_Z 0x1D
#define KEY_ENTER 0x28
#define KEY_ESC 0x29
#define KEY_BACKSPACE 0x2A
#define KEY_TAB 0x2B
#define KEY_SPACE 0x2C
#define KEY_EQUAL 0x2E
#define KEY_MINUS 0x2D
#define KEY_F2 0x3B
#define KEY_F3 0x3C
#define KEY_F5 0x3E
#define KEY_HOME 0x4A
#define KEY_PGUP 0x4B
#define KEY_DELETE 0x4C
#define KEY_END 0x4D
#define KEY_PGDN 0x4E
#define KEY_RIGHT 0x4F
#define KEY_LEFT 0x50
#define KEY_DOWN 0x51
#define KEY_UP 0x52
#define KEY_0 0x27
#define KEY_1 0x1E

struct app;

struct app_settings { int clock24; };
struct app_persist {
    int state, pending; uint64_t bytes_free; char dev[16];
    int home_state, home_files; uint64_t home_bytes, home_cap;   /* saving /home: NTOS_HOME_*, what is saved, the limit */
};

struct app_env {
    void *ctx;
    struct ntos_wm_client wm;
    const struct app_fs *fs;
    const struct app_clip *clip;
    struct app_settings *settings;
    void *(*realloc)(void *ctx, void *p, size_t n);           /* n == 0 frees; p == NULL allocates */
    uint64_t (*now_ms)(void *ctx);
    void (*sleep_ms)(void *ctx, int ms);                      /* optional, used by app_run */
    void (*launch)(void *ctx, const char *app_id, const char *arg);   /* start another app (arg: file path or NULL) */
    void (*settings_changed)(void *ctx);                      /* e.g. clock format: shell must redraw */
    const struct app_audio *audio;                            /* optional: NULL = no sound support */
    void (*log)(void *ctx, const char *line);                 /* optional: serial/debug log line (test markers) */
    /* optional: keyboard layout. set: a layout id ("de") or NULL; cur (>= 16 bytes) gets the active id or NULL. 0 or -errno.
     * Setting one switches it live and remembers it (/config/keyboard.conf). */
    int (*kbd_layout)(void *ctx, const char *set, char *cur, size_t n);
    /* optional: wired network. net_info: the live state (address, lease...), 0 or -errno.
     * net_config: get (if not NULL) receives the saved choice (DHCP when nothing is saved); set (if not NULL) is applied
     * at once and remembered (/config/network.conf). 0 or -errno. */
    int (*net_info)(void *ctx, struct ntos_net_info *ni);
    int (*net_config)(void *ctx, const struct ntos_net_config *set, struct ntos_net_config *get);
    /* optional: master volume. set 0..100 applies it and remembers it (/config/sound.conf); set < 0 only reads.
     * Returns the percent, or -errno (-NTOS_ENODEV: no sound device). */
    int (*master_volume)(void *ctx, int set);
    /* optional: live display modes. display_modes fills out (largest first) -> count, or -NTOS_ENODEV when the
     * resolution can only be chosen at boot. display_set switches now and remembers it (/config/display.conf). */
    int (*display_modes)(void *ctx, struct ntos_display_mode *out, int max);
    int (*display_set)(void *ctx, int w, int h);
    /* optional: key=value settings files /config/<file>.conf ("desktop", "time", "mouse"). pref_get: 0 = found.
     * pref_set writes the file at once (and so to the boot disk). */
    int (*pref_get)(void *ctx, const char *file, const char *key, char *out, size_t n);
    int (*pref_set)(void *ctx, const char *file, const char *key, const char *value);
    /* optional: n random bytes (the kernel's RDRAND/RDSEED pool), 0 or -errno */
    int (*random)(void *ctx, void *buf, size_t n);
    /* optional: time. utc_now: unix seconds, UTC. time_config: get and/or apply the zone and hardware clock mode (not
     * saved: use pref_set). time_set: sets the PC's hardware clock. time_sync: internet time (SNTP); corrects only
     * NTOS's clock, *delta = seconds it moved. All 0 or -errno. */
    uint64_t (*utc_now)(void *ctx);
    int (*time_config)(void *ctx, const struct ntos_time_config *set, struct ntos_time_config *get);
    int (*time_set)(void *ctx, uint64_t utc);
    int (*time_sync)(void *ctx, int64_t *delta);
    /* optional: mouse (applied now, not saved: use pref_set) */
    int (*input_config)(void *ctx, const struct ntos_input_config *set, struct ntos_input_config *get);
    /* optional: is /config saved to a disk (state: 0 RAM only, 1 saved, 2 read-only, 3 error), changes still queued,
     * the device name; sync writes everything out now */
    int (*persist_status)(void *ctx, struct app_persist *out);
    int (*sync)(void *ctx);
    /* optional: the hardware list (PCI devices with their drivers, disks) -> count, or -errno */
    int (*dev_list)(void *ctx, struct ntos_dev_info *out, int max);
    /* optional: processes (entry 0 = idle time, see SYS_PROC_LIST) -> count or -errno; end one (0 or -errno);
     * memory in bytes */
    int (*proc_list)(void *ctx, struct ntos_proc_info *out, int max);
    int (*proc_kill)(void *ctx, int pid);
    int (*mem_info)(void *ctx, uint64_t *total, uint64_t *free);
    /* optional: run a program with stdin/stdout/stderr on pipes (Terminal). io_start returns a handle >= 0 or -errno.
     * io_read never blocks: bytes read, 0 = nothing yet, -1 = the program has ended and all its output was read.
     * io_pid gives the program's pid (to find and stop what it runs); io_stop kills it and frees the handle. */
    int  (*io_start)(void *ctx, const char *path, const char *const *argv);
    long (*io_read)(void *ctx, int h, char *buf, size_t n);
    long (*io_write)(void *ctx, int h, const char *buf, size_t n);
    int  (*io_pid)(void *ctx, int h);
    void (*io_stop)(void *ctx, int h);
    /* optional: "safe to remove" for a USB stick mounted at mount ("/usb"): flush, unmount (SYS_MEDIA_EJECT). 0 or -NTOS_E* */
    int  (*media_eject)(void *ctx, const char *mount);
    /* optional: the NTOS_MEDIA_* flags of the medium mounted at mount (SYS_MEDIA_LIST), -NTOS_ENOENT if it is not listed.
     * The NTOS disk ("/disk") is listed (NTOS_MEDIA_BOOT) only on a floppy or USB stick; its eject is asynchronous (BUSY) */
    int  (*media_flags)(void *ctx, const char *mount);
    /* optional: cancel a running eject of the NTOS disk (SYS_MEDIA_EJECT with NTOS_MEDIA_EJECT_CANCEL). 0, -NTOS_ENOENT (none
     * running) or -NTOS_EBUSY (already unmounting: too late) */
    int  (*media_eject_cancel)(void *ctx, const char *mount);
    /* optional: NTOS started from a CD: make the stick at mount the place settings are saved (SYS_MEDIA_STORE; its entry has
     * NTOS_MEDIA_CAN_STORE). 0, -NTOS_ENOENT, -NTOS_EINVAL, -NTOS_EPERM (write protected) or -NTOS_EBUSY (a file on it is open) */
    int  (*media_store)(void *ctx, const char *mount);
    /* optional: the kernel log (SYS_KLOG_READ): len 0 = total bytes written since boot, else bytes copied from offset */
    long (*klog_read)(void *ctx, void *buf, size_t len, uint64_t offset);
    /* optional: read-only check of the FAT volume at mount (SYS_FSCK); 0 = checked (see out->problems), < 0 = -NTOS_E*. Blocks while it runs */
    int  (*fsck)(void *ctx, const char *mount, struct ntos_fsck *out);
    /* optional: count as user input now, so the screen does not lock while something is being watched (SYS_INPUT_IDLE) */
    void (*keep_awake)(void *ctx);
};

/* menu bar / popup menu items */
struct app_menu_item { const char *label; const char *shortcut; int cmd; uint16_t key, mods; };
#define APP_SEP { "-", 0, 0, 0, 0 }
struct app_menu { const char *title; const struct app_menu_item *items; int n; };
#define APP_CMD_DISABLED 1u
#define APP_CMD_CHECKED  2u

struct app_def {
    const char *id;                 /* "editor" */
    const char *name;               /* "Text Editor": window title / taskbar */
    int width, height;              /* initial client size */
    uint32_t win_flags;             /* extra NTOS_WIN_* (DECORATED | RESIZABLE are always set) */
    size_t state_size;
    const struct app_menu *menus; int nmenus;               /* nmenus == 0: no menu bar */
    int  (*init)(struct app *a, const char *arg);           /* < 0: fail, app is not created */
    void (*done)(struct app *a);
    void (*paint)(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);   /* a->content is the area to fill */
    int  (*event)(struct app *a, const struct ntos_event *e);   /* returns 1 if handled */
    void (*command)(struct app *a, int cmd);                /* menu items and shortcuts */
    unsigned (*cmd_state)(struct app *a, int cmd);          /* APP_CMD_* flags */
    int  (*close_request)(struct app *a);                   /* 1 = close now; 0 = keep (app asks, then app_quit) */
    void (*tick)(struct app *a, uint64_t now_ms);           /* every pump */
    void (*dialog_done)(struct app *a, int id, int result, const char *text);
    void (*resized)(struct app *a);
    /* optional: run without a window when argv[1] starts with "--" (e.g. settings --addons-boot); the exit code */
    int  (*headless)(const struct app_env *env, int argc, char **argv);
};

enum { OV_NONE, OV_MENU, OV_MSG, OV_PROMPT, OV_FILE };

struct fd_entry_list { struct fs_dirent *v; int n; };

struct app_ov {
    int kind, id;
    /* popup menu */
    const struct app_menu_item *items; int nitems, mx, my, hover, bar_menu;
    /* message box / prompt / file dialog */
    char title[64], text[APP_RESULT_TEXT], label[64];
    const char *btn[3]; int nbtn, sel, cancel_idx;
    struct textedit te;
    int te_live;
    /* file dialog */
    int save, focus_name, scroll, nsel;
    char dir[FS_PATH_MAX], filter[48];
    int all_files;                  /* "All files" ticked: the filter is ignored */
    struct fd_entry_list ents;
    uint64_t last_click_ms; int last_click_row;
};

struct app {
    const struct app_env *env;
    const struct app_def *def;
    void *state;
    int win;                        /* window id */
    int quit, dirty, focused;
    int hidden;                     /* the window is minimised or hidden (NTOS_EV_VISIBLE): skip animation ticks while set */
    int wants_fast;                 /* set by an app that animates: app_run wakes every ~8 ms instead of ~60 ms */
    int mx, my, mdown;              /* last pointer position (client coords) and left button state */
    struct ntos_rect content;       /* client area below the menu bar */
    int bar_hover;                  /* hovered menu bar title, -1 none */
    uint32_t theme_seen; int blink_on, wants_blink; uint64_t blink_phase;
    uint64_t now;
    int dbl_ms;                     /* double-click time (Settings > Mouse), read at start */
    struct app_ov ov[APP_MAX_OV]; int nov;
    char result_text[APP_RESULT_TEXT];
    char title_buf[64];
};

/* ---- lifecycle ---- */
struct app *app_create(const struct app_env *env, const struct app_def *def, const char *arg);
int  app_pump(struct app *a);               /* handle pending events, repaint if needed; 0 once the app wants to exit */
void app_destroy(struct app *a);
int  app_run(const struct app_env *env, const struct app_def *def, const char *arg);   /* blocking main loop */

/* ---- for apps ---- */
const struct ntos_theme *app_theme(const struct app *a);
int app_is_dark(const struct app *a);                 /* system theme (0 if the window client has no theme support) */
void app_set_dark(struct app *a, int dark);
uint32_t app_theme_code(const struct app *a);        /* NTOS_THEME_CODE: dark, accent, wallpaper */
void app_set_theme_code(struct app *a, uint32_t code);  /* global: every window redraws; Settings saves it */
/* Make the picture at path the desktop wallpaper (gui/app/wallpaper.h), remember it (desktop.conf picture=) and switch
 * the wallpaper style to NTOS_WALL_PICTURE. 0 or -NTOS_E* (then nothing changed). */
int  app_set_wallpaper(struct app *a, const char *path);
void app_invalidate(struct app *a);
void app_quit(struct app *a);
void app_set_title(struct app *a, const char *doc, int dirty);       /* "*doc - Name" or just "Name" */
void *app_alloc(struct app *a, size_t n);
void *app_realloc(struct app *a, void *p, size_t n);
void app_free(struct app *a, void *p);
uint64_t app_now(const struct app *a);
int  app_hot(const struct app *a, const struct ntos_rect *r);        /* pointer inside r and no dialog open */
void app_button(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                const char *label, uint32_t state);                  /* hover/pressed filled in from the pointer */
int  app_modal(const struct app *a);

/* tiny formatting helpers (no libc printf in the OS) */
size_t app_u64(char *out, uint64_t v);                                  /* decimal, returns length, NUL-terminated */
void   app_copy(char *dst, size_t cap, const char *s);                 /* bounded strcpy, always NUL-terminated */
const char *app_strchr(const char *s, int c);
void   app_cat(char *dst, size_t cap, const char *s);                  /* bounded strcat */
void   app_cat_u(char *dst, size_t cap, uint64_t v);
const char *app_err_text(int err);                                      /* human text for -NTOS_E* (sign ignored) */

/* ---- menus and dialogs ---- */
void app_popup_menu(struct app *a, int x, int y, const struct app_menu_item *items, int n);
/* result: button index, or -1 (Esc / closed). Up to 3 buttons; the first is the default. */
void app_msgbox(struct app *a, int id, const char *title, const char *text, const char *b0, const char *b1, const char *b2);
/* the open message box `id` (the top dialog): change its text, or close it as if button `result` was chosen */
void app_dialog_text(struct app *a, int id, const char *text);
void app_dialog_close(struct app *a, int id, int result);
/* result 1 + text, or 0 */
void app_prompt(struct app *a, int id, const char *title, const char *label, const char *initial);
/* result 1 + path in text, or 0. filter: "png,jpg" or "" for all files. */
void app_file_dialog(struct app *a, int id, int save, const char *title, const char *dir, const char *name, const char *filter);
/* tests: the top file dialog's "All files" box (a zero rect when the dialog has no filter) */
struct ntos_rect app_file_dialog_all_rect(struct app *a);

#endif
