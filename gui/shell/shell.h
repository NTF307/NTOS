/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * The desktop shell: wallpaper, taskbar (start button, one button per window, clock),
 * start menu and the "About NTOS" window. It is an ordinary window-manager client: it only
 * uses the struct ntos_wm_client calls (create / surface / present / events / set) plus the
 * few privileged ones (list, activate, minimize, work area). No allocation: the caller
 * provides the struct shell storage.
 */
#ifndef NTOS_GUI_SHELL_H
#define NTOS_GUI_SHELL_H

#include "../wm/wm_client.h"

#include "../about.h"       /* NTOS_VERSION, NTOS_COPYRIGHT, NTOS_URL */

#define SHELL_MAX_TASKS 16
#define SHELL_MAX_WINS  32

struct shell_time { int hour, min, wday /* 0 = Sunday */, mday, mon /* 0 = January */, year; };

#define SHELL_EXTRA_MAX 8
struct shell_extra_app { char name[32]; char id[112]; };

struct shell_env {
    void *ctx;
    void (*launch)(void *ctx, const char *app_id);          /* start-menu entry chosen */
    void (*get_time)(void *ctx, struct shell_time *t);       /* wall clock */
    uint64_t (*now_ms)(void *ctx);                           /* optional: monotonic clock for the shutdown timeout */
    int  (*power)(void *ctx, int action);                    /* NTOS_POWER_OFF / _RESTART after the apps were asked to close;
                                                                returns only if the machine did not go down (-errno) */
    /* optional: the NTOS_WALL_PICTURE pixels (w x h ARGB, rows packed) and a serial that changes with the picture;
     * NULL = no picture (the shell draws the gradient). Called on every poll while that style is on: keep it cheap. */
    const uint32_t *(*wall_image)(void *ctx, int *w, int *h, uint32_t *serial);
    /* optional: PrtSc was pressed (any app focused): area NULL = the whole screen; Alt+PrtSc: the focused window's
     * outer rectangle, already clipped to the screen */
    void (*screenshot)(void *ctx, const struct ntos_rect *area);
    /* optional lock screen (Win+L, Settings, at start): lock_has_password 1 if one is set (else Enter unlocks);
     * lock_check 1 if pw is right. Without them the lock screen still works, with no password. */
    int  (*lock_has_password)(void *ctx);
    int  (*lock_check)(void *ctx, const char *pw);
    /* optional: apps of installed add-ons, asked each time the start menu opens; they are listed above About.
     * The id is passed to launch as it is (the desktop makes it an /addons path). Count. */
    int  (*extra_apps)(void *ctx, struct shell_extra_app *out, int max);
    /* optional: NTOS_EV_MEDIA (a USB stick came or went): the toast's text, the folder a click opens ("" = none) and
     * an optional second line. 0 = show a toast. open_path: open that folder (in Files). */
    int  (*media_text)(void *ctx, uint32_t id, int event, char *text, size_t tn, char *path, size_t pn, char *sub, size_t sn);
    void (*open_path)(void *ctx, const char *path);
    /* optional: ms since the last key or mouse input anywhere (SYS_INPUT_IDLE); with shell_set_idle_lock the screen
     * locks after that long */
    uint64_t (*idle_ms)(void *ctx);
    /* optional: SHELL_SAVE_* bits: the last background save to the disk failed (SYS_PERSIST_STATUS save_failed); polled every
     * 2 s, a failure seen on two polls in a row (the kernel retries once) shows a toast, once until saves work again */
    int  (*save_failed)(void *ctx);
};
enum { SHELL_SAVE_CONFIG = 1, SHELL_SAVE_HOME = 2, SHELL_SAVE_FULL = 4 /* with HOME: the disk is full, not an I/O error */ };
#define SHELL_PW_MAX 63

struct shell_app { const char *name; const char *id; };

struct shell {
    struct ntos_wm_client wm;
    struct shell_env env;
    const struct ntos_theme *th;
    int wall_style;                        /* NTOS_WALL_* (from the system theme code) */
    uint32_t wall_serial;                  /* picture drawn (env.wall_image) */
    int w, h;                              /* screen size */
    int wall, bar, menu, about;            /* window ids (0 = none) */
    int hover;                             /* taskbar: 0 none, -1 start, k+1 task k */
    int menu_hover, menu_sel;
    int about_hover_close;
    int power_win, power_hover, power_sel;     /* "Shut down" sheet: window id, hovered / keyboard-selected button */
    int power_action;                          /* 0 none, 1 + NTOS_POWER_*: apps are being closed */
    int power_sent;                            /* env.power was called */
    int power_error;                           /* the power call came back with an error */
    uint64_t power_deadline; int power_polls;
    struct shell_time time, drawn_time;
    int clock24;                           /* 1 = 24-hour clock (default), 0 = 12-hour with AM/PM */
    int lock_win;                          /* the lock screen (0 = unlocked) */
    char lock_pw[SHELL_PW_MAX + 1]; int lock_len, lock_err, lock_haspw;
    int lock_idle_s;                       /* lock after this many seconds without input (0 = never) */
    int locked_idle;                       /* the last lock came from the idle timer */
    uint64_t save_poll_at; int save_bad, save_told;   /* the failed-save notice: next poll, polls in a row that failed, toast shown */
    int lock_pic;                          /* the lock screen shows the wallpaper picture (tests) */
    int cal_win, cal_year, cal_mon, cal_hover;       /* the calendar (click the clock): month shown */
    struct ntos_rect clock_r;                        /* the clock in the taskbar */
    int toast_win; uint64_t toast_until;             /* the media toast (bottom right, 6 s) */
    char toast_text[80], toast_path[24], toast_sub[64];
    struct shell_extra_app extra[SHELL_EXTRA_MAX];   /* add-on apps in the open start menu */
    int nextra;
    struct { int id; struct ntos_rect r; } task[SHELL_MAX_TASKS];
    int ntask;
    struct wm_win_info snap[SHELL_MAX_WINS];
    int nsnap;
};

/* 0 on success, negative errno on failure. Creates wallpaper + taskbar and sets the work area. */
int  shell_init(struct shell *s, const struct ntos_wm_client *wm, const struct shell_env *env,
                const struct ntos_theme *th);
/* Handle pending events and refresh the taskbar. Call regularly (every frame / every event). */
void shell_poll(struct shell *s);
void shell_set_theme(struct shell *s, const struct ntos_theme *th);   /* repaint everything */
void shell_show_about(struct shell *s);
void shell_show_power(struct shell *s);                       /* the Shut down / Restart / Cancel sheet */
void shell_power(struct shell *s, int action);                /* ask every app to close, then env.power (3 s at most) */
void shell_set_clock24(struct shell *s, int clock24);
void shell_toggle_menu(struct shell *s);
void shell_toggle_calendar(struct shell *s);
void shell_shutdown(struct shell *s);
void shell_lock(struct shell *s);                             /* show the lock screen (no-op if already locked) */
void shell_set_idle_lock(struct shell *s, int seconds);       /* lock after this long without input; 0 = never */
int  shell_locked(const struct shell *s);

extern const struct shell_app shell_apps[];
extern const int shell_app_count;

#endif
