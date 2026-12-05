/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* demo_wm.exe [--theme light|dark] [--size WxH]            interactive: the real WM + shell in a Win32 window
 * demo_wm.exe --headless --theme light|dark --out file.png  screenshot of the desktop with About open
 * Keys in interactive mode: F5 toggles light/dark. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "wm_host.h"

static void scene(struct hostwm *h)
{
    hostwm_app(h, FA_PANEL, "Files", 70, 60, 520, 330, NTOS_WIN_DECORATED | NTOS_WIN_RESIZABLE);
    hostwm_app(h, FA_ANIM, "Image viewer", 380, 150, 420, 300, NTOS_WIN_DECORATED | NTOS_WIN_RESIZABLE);
    hostwm_app(h, FA_TEXT, "Notes", 140, 280, 480, 250, NTOS_WIN_DECORATED | NTOS_WIN_RESIZABLE);
    for (int i = 0; i < 3; i++) hostwm_step(h);
}

int main(int argc, char **argv)
{
    int dark = 0, w = 1024, hgt = 768, headless = 0;
    const char *out = NULL, *app = NULL, *data = "host/testdata";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--theme") && i + 1 < argc) dark = !strcmp(argv[++i], "dark");
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &w, &hgt);
        else if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--app") && i + 1 < argc) app = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
    }
    static struct hostwm h;
    if (hostwm_init(&h, w, hgt, dark ? &ntos_theme_dark : &ntos_theme_light, 1)) return 1;
    h.clock = (struct shell_time){ 9, 41, 1, 15, 5, 2026 };
    hostwm_populate(&h, data);
    if (!app) scene(&h);
    if (headless && app) {
        const char *arg = NULL;
        if (!strcmp(app, "editor")) arg = "/documents/notes.txt";
        else if (!strcmp(app, "imgview")) arg = "/pictures/photo.jpg";
        else if (!strcmp(app, "files")) arg = "/documents";
        struct app *a = hostwm_launch_app(&h, app, arg);
        if (!a) return 1;
        hostwm_settle(&h);
        if (!strcmp(app, "editor")) {
            hostwm_press(&h, 0x09, NTOS_MOD_CTRL);              /* Ctrl+F */
            hostwm_type(&h, "ntos");
            hostwm_settle(&h);
        } else if (!strcmp(app, "files")) {
            hostwm_app_click(&h, a, 120, 44 + 38 + 26 + 32 * 2 + 10, NTOS_BTN_LEFT);
        }
        hostwm_mouse(&h, w * 3 / 4, hgt - 120);
        hostwm_settle(&h);
        if (!out || host_save_image(&h.screen, out)) return 1;
        printf("wrote %s (%dx%d)\n", out, w, hgt);
        hostwm_shutdown(&h);
        return 0;
    }
    if (headless) {
        shell_show_about(&h.sh);
        for (int i = 0; i < 4; i++) { h.now_ms += 500; hostwm_step(&h); }
        hostwm_mouse(&h, w * 3 / 4, hgt / 3);
        for (int i = 0; i < 3; i++) hostwm_step(&h);
        if (!out || host_save_image(&h.screen, out)) return 1;
        printf("wrote %s (%dx%d)\n", out, w, hgt);
        hostwm_shutdown(&h);
        return 0;
    }
    if (host_window_open(w, hgt, "NTOS window manager demo")) return 1;
    h.real_time = 1;
    struct ntos_event e;
    long last_min = -1;
    while (!host_quit_requested()) {
        while (host_poll(&e)) {
            switch (e.type) {
            case NTOS_EV_MOUSE_MOVE: hostwm_mouse(&h, e.x, e.y); break;
            case NTOS_EV_MOUSE_DOWN: hostwm_button(&h, e.button, 1); break;
            case NTOS_EV_MOUSE_UP:   hostwm_button(&h, e.button, 0); break;
            case NTOS_EV_MOUSE_WHEEL: hostwm_wheel(&h, e.wheel); break;
            case NTOS_EV_KEY_DOWN:
                if (e.key == 0x3E) { dark = !dark; hostwm_set_theme(&h, dark ? &ntos_theme_dark : &ntos_theme_light); }
                else hostwm_key(&h, e.key, e.codepoint, e.mods, 1);
                break;
            case NTOS_EV_KEY_UP: hostwm_key(&h, e.key, 0, e.mods, 0); break;
            default: break;
            }
        }
        time_t t = time(NULL);
        struct tm *lt = localtime(&t);
        if (lt && lt->tm_min != last_min) {
            last_min = lt->tm_min;
            h.clock = (struct shell_time){ lt->tm_hour, lt->tm_min, lt->tm_wday, lt->tm_mday, lt->tm_mon, lt->tm_year + 1900 };
        }
        if (hostwm_step(&h) > 0) host_present(&h.screen);
        host_sleep_ms(8);
    }
    hostwm_shutdown(&h);
    host_window_close();
    return 0;
}
