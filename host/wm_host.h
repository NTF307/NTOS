/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted glue around the portable WM: memory backend with guard bands, fake client windows,
 * input helpers. Used by the interactive demo, the scripted tests and the benchmark. */
#ifndef NTOS_HOST_WM_HOST_H
#define NTOS_HOST_WM_HOST_H

#include "../gui/wm/wm_client.h"
#include "../gui/shell/shell.h"
#include "../gui/app/apps.h"
#include "hostfs.h"
#include "host.h"

#define HOSTWM_MAX_APPS 24
#define HOSTWM_MAX_REAL 16
#define HOSTWM_GUARD    4       /* rows / padding px of canary around every surface */

enum { FA_PANEL, FA_ANIM, FA_TEXT };

struct hostwm;
struct fakeapp {
    struct hostwm *h;
    int id, kind, focused, closed, ticks, w, ch;      /* ch = client height */
    int bx, by, vx, vy;                               /* animation state */
    char text[96]; int len;
    int ncloses, nkeys, nresizes, nfocus_ev, ndown, nmove, nleave;          /* for tests */
    uint32_t last_resize_w, last_resize_h;
    uint64_t draws;
};

/* fake mixer for the video player: consumes written frames in real time of the fake clock (h->now_ms) */
struct hostaudio {
    int no_device, open, opens, closes, ch, vol;
    uint32_t rate, cap;
    uint64_t played, written, last_ms;
    uint64_t total_bytes, over_room;                  /* over_room: bytes the app wrote beyond what fitted (would have blocked) */
    uint32_t crc;
    int16_t first[8];
    int stalled;                                      /* 1: the mixer stops consuming */
    /* fake microphone: a square-ish 440 Hz wave of mic_amp at 48 kHz, as fast as the fake clock runs */
    int no_mic, mic_open, mic_opens, mic_amp, mic_ch;
    uint64_t mic_last_ms, mic_pos, mic_read;
};

struct hostwm {
    struct ntos_surface screen;
    uint32_t *screen_mem; int screen_cap_w, screen_cap_h;   /* room for live mode changes (fake display driver) */
    struct wm *wm;
    struct ntos_wm_client cl;
    struct shell sh;
    uint64_t now_ms;                                  /* fake clock unless real_time */
    int real_time;
    int present_calls, present_rects;
    long long present_px;
    int guard_violations;
    int power_calls, last_power, power_result;        /* shell power hook: count, last action, what it returns */
    int launched;                                     /* count of shell launch() calls */
    char last_launch[112];
    char media_text[80], media_path[24], opened_path[64];    /* fake media toast text; the folder a toast click opened */
    uint32_t media_id;
    char ejected[24];                                 /* last media_eject mount */
    int eject_rc, boot_removable, boot_busy, eject_cancels;
    int fsck_rc, fsck_calls; uint32_t fsck_res[17];      /* fake SYS_FSCK: what env.fsck returns, and struct ntos_fsck as words (FSCK_* indexes in test_apps.c) */
    const char *klog;                                  /* fake kernel log for env.klog_read (NULL: no hook result) */
    int cd_boot, store_rc; char stored[24];           /* started from a CD: /usb* sticks can store settings; last media_store mount */          /* media_eject result to fake; /disk is a removable NTOS disk; its eject runs */
    struct ntos_rect shot_area;                       /* last screenshot: 0 x 0 = whole screen */
    struct fakeapp apps[HOSTWM_MAX_APPS];
    int napps;
    struct shell_time clock;
    /* real apps */
    struct app_env env;
    struct app_fs fs;
    struct app_clip clip;
    struct app_settings settings;
    struct app_audio audio;
    struct hostaudio au;
    char kbd[16]; int kbd_sets;                       /* fake keyboard layout: active id, number of successful sets */
    struct ntos_net_info net; struct ntos_net_config net_saved; int net_sets, net_fail;  /* fake NIC: live state, saved choice */
    int volume, vol_sets, no_sound;                   /* fake master volume (percent); no_sound: -ENODEV */
    int no_display_driver, disp_sets;                 /* fake display driver: modes 1920x1080..800x600; sets resize the screen */
    char prefs[4][2][512];                             /* fake /config/<file>.conf: [desktop,time,mouse,other][name,text] */
    uint64_t utc; int64_t sync_delta; int sync_fail, sync_calls, time_sets; uint64_t time_set_val;   /* fake clock */
    struct ntos_time_config tcfg; int tcfg_sets;
    struct ntos_input_config icfg; int icfg_sets;
    struct app_persist persist; int syncs, sync_rc;   /* sync_rc: what env.sync returns once (then 0) */
    struct ntos_dev_info devs[8]; int ndevs;
    char logs[8][160]; int nlog;                      /* lines apps sent to env.log */
    char *clip_buf; size_t clip_len;
    struct app *real[HOSTWM_MAX_REAL]; int nreal;
    size_t mem_live;                                  /* bytes allocated through the apps' allocator */
    int screenshots;                                  /* PrtSc reached the shell */
    uint64_t idle_ms;                                 /* fake SYS_INPUT_IDLE for the shell's idle lock */
    int save_failed;                                  /* fake SYS_PERSIST_STATUS save_failed for the shell's notice */
    int keep_awakes;                                  /* env.keep_awake calls (resets idle_ms) */
    char lock_pw[64]; int lock_checks;                /* fake lock.conf: the password ("" = none) */
    struct { char out[65536]; size_t n, rd; char in[512]; size_t inn; int started, ended, stops, lines; } io;   /* fake shell (Terminal) */
    struct ntos_proc_info procs[24]; int nprocs, proc_kills, proc_fail;   /* fake process table (entry 0 = idle) */
    uint64_t mem_total, mem_free;
    uint32_t *wall_px; int wall_w, wall_h; uint32_t wall_serial, wall_reads;   /* shell picture wallpaper (/etc/wallpaper.bin) */
};

/* w,h: screen size. th: initial theme. with_shell: create wallpaper + taskbar. */
int  hostwm_init(struct hostwm *h, int w, int h_, const struct ntos_theme *th, int with_shell);
void hostwm_shutdown(struct hostwm *h);
/* run shell + fake clients + compositor once; returns rects presented */
int  hostwm_step(struct hostwm *h);

/* input helpers (absolute mouse; button state is tracked) */
void hostwm_mouse(struct hostwm *h, int x, int y);
void hostwm_button(struct hostwm *h, int button, int down);     /* at the current position */
void hostwm_click(struct hostwm *h, int x, int y);
void hostwm_key(struct hostwm *h, uint32_t key, uint32_t codepoint, uint16_t mods, int down);
void hostwm_wheel(struct hostwm *h, int w);
void hostwm_set_theme(struct hostwm *h, const struct ntos_theme *th);

/* real apps (gui/app): launch by id ("editor", "imgview", "files", "settings"), arg = file/folder or NULL */
struct app *hostwm_launch_app(struct hostwm *h, const char *id, const char *arg);
struct app *hostwm_find_app(struct hostwm *h, const char *id);        /* newest live app with that id */
void hostwm_type(struct hostwm *h, const char *text);                 /* characters; '\n' = Enter, '\t' = Tab */
void hostwm_press(struct hostwm *h, uint32_t key, uint16_t mods);     /* key down + up */
/* pointer position given in the app's client coordinates */
void hostwm_app_pos(struct hostwm *h, struct app *a, int x, int y, int *sx, int *sy);
void hostwm_app_click(struct hostwm *h, struct app *a, int x, int y, int button);
void hostwm_app_move(struct hostwm *h, struct app *a, int x, int y);
void hostwm_settle(struct hostwm *h);                                 /* a few steps, advancing the fake clock */
const char *hostwm_fsroot(void);
/* sample files for demos and tests: /documents, /pictures (copied from testdata_dir), /music, /readme.txt */
void hostwm_populate(struct hostwm *h, const char *testdata_dir);                                      /* sandbox directory */

struct fakeapp *hostwm_app(struct hostwm *h, int kind, const char *title, int x, int y, int cw, int ch, uint32_t flags);
struct fakeapp *hostwm_app_by_id(struct hostwm *h, int id);
void fakeapp_draw(struct fakeapp *a);

/* compare the incrementally composed screen with a from-scratch recomposite; returns number of
 * differing pixels (0 = damage tracking is exact) */
long long hostwm_verify_full(struct hostwm *h);
int  hostwm_guards_ok(struct hostwm *h);

#endif
