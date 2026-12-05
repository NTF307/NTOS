/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Video Player: AVI with MJPEG video and PCM / IMA-ADPCM audio. The audio stream is the master clock
 * (SYS_AUDIO_STATUS: frames the mixer has played); video frames are shown when their time has come and
 * dropped when late. Without a sound card, or without an audio track, the system clock drives playback.
 * Play/pause, seek bar, volume, keyboard shortcuts, a "hide controls" mode that lets the picture fill the window. */
#include <string.h>
#include "../../gui/app/apps.h"
#include "../../gui/image/image.h"
#include "../../gui/video/avi.h"
#include "../../gui/icons.h"

enum { C_OPEN = 1, C_CLOSE, C_PLAY, C_RESTART, C_BACK, C_FWD, C_VUP, C_VDOWN, C_MUTE, C_HIDE };
enum { D_OPEN = 1 };

#define BAR_H 56
#define PCMCAP 16384                    /* frames: the largest ADPCM block (8 KB, mono) decodes to 16377 */
#define SEEK_STEP_MS 5000
#define FILTER "avi"

struct vp {
    char path[FS_PATH_MAX], name[FS_NAME_MAX], err[200];
    uint64_t awake_at;                      /* last env.keep_awake (the screen does not idle-lock during a video) */
    char *file; size_t flen;
    struct avi av;
    int loaded, failed;
    uint32_t *frame; void *jwork; size_t jwork_sz;
    int64_t shown;                      /* index of the frame on screen, -1 none */
    int playing, ended, logged, hide_ui, muted, vol;
    int ah, no_device;                  /* audio handle (-1 none); a track exists but nothing can play it */
    uint64_t base_ms, t0, pos_ms;       /* clock: media time at (re)start, system time at (re)start, frozen position */
    uint32_t a_chunk, a_off;            /* audio read cursor: chunk, then frames (PCM) or blocks (ADPCM) into it */
    int pcm_n, pcm_pos;
    uint32_t dropped, bad_frames;
    int drag;                           /* 1 seek bar, 2 volume */
    uint64_t last_sec;
    int16_t pcm[PCMCAP * 2];
};

#define V(a) ((struct vp *)(a)->state)

static const struct app_menu_item FILE_ITEMS[] = {
    { "Open...", "Ctrl+O", C_OPEN, 0x12, NTOS_MOD_CTRL }, APP_SEP, { "Close", "Ctrl+W", C_CLOSE, 0x1A, NTOS_MOD_CTRL },
};
static const struct app_menu_item PLAY_ITEMS[] = {
    { "Play / Pause", "Space", C_PLAY, KEY_SPACE, 0 },
    { "Restart", "Home", C_RESTART, KEY_HOME, 0 },
    { "Back 5 s", "Left", C_BACK, KEY_LEFT, 0 },
    { "Forward 5 s", "Right", C_FWD, KEY_RIGHT, 0 },
    APP_SEP,
    { "Volume up", "Up", C_VUP, KEY_UP, 0 },
    { "Volume down", "Down", C_VDOWN, KEY_DOWN, 0 },
    { "Mute", "M", C_MUTE, KEY_A + 12, 0 },
    { "Hide controls", "F", C_HIDE, KEY_A + 5, 0 },
};
static const struct app_menu MENUS[] = { { "File", FILE_ITEMS, 3 }, { "Playback", PLAY_ITEMS, 9 } };

/* ---- audio ---- */
static const struct app_audio *au(struct app *a) { return a->env->audio; }
static uint64_t now_of(struct app *a) { return a->env->now_ms(a->env->ctx); }

static void apply_volume(struct app *a)
{
    struct vp *v = V(a);
    if (v->ah >= 0 && au(a)) au(a)->volume(au(a)->ctx, v->ah, v->muted ? 0 : v->vol);
}

static void stop_audio(struct app *a)
{
    struct vp *v = V(a);
    if (v->ah >= 0 && au(a)) au(a)->close(au(a)->ctx, v->ah);
    v->ah = -1; v->pcm_n = v->pcm_pos = 0;
}

/* (Re)start the audio stream at media time ms; sets the clock base. */
static void start_audio(struct app *a, uint64_t ms)
{
    struct vp *v = V(a);
    struct avi *av = &v->av;
    stop_audio(a);
    v->base_ms = ms; v->t0 = now_of(a);
    v->no_device = 0;
    if (!av->has_audio) return;
    if (!au(a)) { v->no_device = 1; return; }
    int h = au(a)->open(au(a)->ctx, av->arate, (int)av->ach);
    if (h < 0) { v->no_device = 1; return; }
    v->ah = h;
    uint32_t c = avi_audio_chunk_at(av, ms * av->arate / 1000);
    uint64_t pos = ms * av->arate / 1000, skip = pos > av->acum[c] ? pos - av->acum[c] : 0;
    if (av->afmt == 0x11) skip = skip / av->aspb * av->aspb;        /* ADPCM starts on a block boundary */
    v->a_chunk = c; v->a_off = (uint32_t)(av->afmt == 0x11 ? skip / av->aspb : skip);
    v->base_ms = ((uint64_t)av->acum[c] + skip) * 1000 / av->arate;
    apply_volume(a);
}

/* next decoded frames of the audio track into v->pcm; 0 when the track is used up */
static int fill_pcm(struct vp *v)
{
    struct avi *av = &v->av;
    int ch = (int)av->ach;
    while (v->pcm_pos >= v->pcm_n) {
        if (v->a_chunk >= av->na) return 0;
        const uint8_t *d = av->d + av->a[v->a_chunk].off;
        uint32_t sz = av->a[v->a_chunk].size;
        if (av->afmt == 0x11) {
            uint32_t nb = sz / av->ablock;
            if (v->a_off >= nb) { v->a_chunk++; v->a_off = 0; continue; }
            int n = adpcm_ima_block(d + (size_t)v->a_off * av->ablock, av->ablock, ch, v->pcm, PCMCAP);
            v->a_off++;
            v->pcm_n = n; v->pcm_pos = 0;
        } else {
            uint32_t bps = (uint32_t)ch * av->abits / 8, total = sz / bps;
            if (v->a_off >= total) { v->a_chunk++; v->a_off = 0; continue; }
            uint32_t n = total - v->a_off;
            if (n > 2048) n = 2048;
            const uint8_t *s = d + (size_t)v->a_off * bps;
            for (uint32_t i = 0; i < n * (uint32_t)ch; i++)
                v->pcm[i] = av->abits == 16 ? (int16_t)(s[2 * i] | s[2 * i + 1] << 8) : (int16_t)(((int)s[i] - 128) << 8);
            v->a_off += n;
            v->pcm_n = (int)n; v->pcm_pos = 0;
        }
    }
    return 1;
}

static int audio_used_up(struct vp *v) { return v->a_chunk >= v->av.na && v->pcm_pos >= v->pcm_n; }

/* keep the mixer ring full without ever blocking */
static void audio_feed(struct app *a)
{
    struct vp *v = V(a);
    struct app_audio_status st;
    if (v->ah < 0) return;
    if (au(a)->status(au(a)->ctx, v->ah, &st) < 0) return;
    int ch = (int)v->av.ach;
    uint32_t room = st.room;
    while (room > 0 && fill_pcm(v)) {
        uint32_t k = (uint32_t)(v->pcm_n - v->pcm_pos);
        if (k > room) k = room;
        long r = au(a)->write(au(a)->ctx, v->ah, v->pcm + (size_t)v->pcm_pos * (size_t)ch, (size_t)k * (size_t)ch * 2);
        if (r <= 0) break;
        uint32_t f = (uint32_t)r / ((uint32_t)ch * 2);
        v->pcm_pos += (int)f;
        room -= f < room ? f : room;
    }
}

/* media time now */
static uint64_t clock_ms(struct app *a)
{
    struct vp *v = V(a);
    if (!v->playing) return v->pos_ms;
    if (v->ah >= 0) {
        struct app_audio_status st;
        if (au(a)->status(au(a)->ctx, v->ah, &st) == 0 && st.rate) return v->base_ms + st.played * 1000 / st.rate;
    }
    return v->base_ms + (now_of(a) - v->t0);
}

/* ---- video ---- */
static void decode_frame(struct app *a, uint32_t i)
{
    struct vp *v = V(a);
    size_t len;
    const uint8_t *d = avi_video(&v->av, i, &len);
    struct ntos_image_info info;
    if (!d || ntos_jpeg_info(d, len, &info) < 0 || info.width != v->av.w || info.height != v->av.h) { v->bad_frames++; return; }
    if (info.work_size > v->jwork_sz) {
        void *w = app_alloc(a, info.work_size);
        if (!w) { v->bad_frames++; return; }
        if (v->jwork) app_free(a, v->jwork);
        v->jwork = w; v->jwork_sz = info.work_size;
    }
    if (ntos_jpeg_decode(d, len, v->frame, v->av.w, v->jwork, v->jwork_sz) < 0) v->bad_frames++;
}

static void free_media(struct app *a)
{
    struct vp *v = V(a);
    stop_audio(a);
    avi_close(&v->av);
    if (v->file) app_free(a, v->file);
    if (v->frame) app_free(a, v->frame);
    if (v->jwork) app_free(a, v->jwork);
    v->file = 0; v->frame = 0; v->jwork = 0; v->jwork_sz = 0;
    v->loaded = 0; v->playing = 0; v->ended = 0; v->shown = -1;
}

static void set_err(struct vp *v, const char *s) { app_copy(v->err, sizeof v->err, s); v->err[sizeof v->err - 1] = 0; }

static void seek(struct app *a, uint64_t ms)
{
    struct vp *v = V(a);
    if (!v->loaded) return;
    if (ms >= v->av.duration_ms) ms = v->av.duration_ms ? v->av.duration_ms - 1 : 0;
    v->ended = 0;
    v->pos_ms = ms;
    uint32_t f = avi_frame_at(&v->av, ms);
    decode_frame(a, f);
    v->shown = f;
    if (v->playing) start_audio(a, ms);
    else { v->base_ms = ms; v->t0 = now_of(a); }
    a->dirty = 1;
}

static void play(struct app *a)
{
    struct vp *v = V(a);
    if (!v->loaded) return;
    if (v->ended || v->pos_ms >= v->av.duration_ms) { v->ended = 0; v->playing = 0; seek(a, 0); }
    v->playing = 1; v->logged = 0;
    start_audio(a, v->pos_ms);
    a->wants_fast = 1;
    a->dirty = 1;
}

static void pause_play(struct app *a)
{
    struct vp *v = V(a);
    if (!v->playing) return;
    v->pos_ms = clock_ms(a);
    if (v->pos_ms >= v->av.duration_ms) v->pos_ms = v->av.duration_ms ? v->av.duration_ms - 1 : 0;
    v->playing = 0;
    stop_audio(a);
    a->wants_fast = 0;
    a->dirty = 1;
}

static int load(struct app *a, const char *path)
{
    struct vp *v = V(a);
    free_media(a);
    app_copy(v->path, sizeof v->path, path);
    app_copy(v->name, sizeof v->name, fs_base(path));
    v->failed = 0; v->err[0] = 0;
    char *data; size_t len;
    int r = fs_read_file(a->env->fs, a->env->realloc, a->env->ctx, path, &data, &len);
    if (r < 0) { v->failed = 1; set_err(v, app_err_text(r)); app_set_title(a, v->name, 0); return r; }
    v->file = data; v->flen = len;
    r = avi_open(&v->av, data, len, a->env->realloc, a->env->ctx);
    if (r < 0) {
        v->failed = 1;
        if (r == -NTOS_ENOSYS) {
            char cc[5], m[160] = "This video uses the codec '";
            avi_fourcc_text(v->av.vfourcc, cc);
            app_cat(m, sizeof m, cc);
            app_cat(m, sizeof m, "'. NTOS plays AVI files with MJPEG video only.");
            set_err(v, m);
        } else if (r == -NTOS_ENOMEM) set_err(v, "There is not enough memory to open this video.");
        else set_err(v, "The file is damaged, truncated or is not an AVI video.");
        app_free(a, v->file); v->file = 0;
        app_set_title(a, v->name, 0);
        return r;
    }
    if ((uint64_t)v->av.w * (uint64_t)v->av.h > (16u << 20)) { avi_close(&v->av); v->failed = 1; set_err(v, "The picture is too large."); app_free(a, v->file); v->file = 0; return -NTOS_ENOMEM; }
    v->frame = app_alloc(a, (size_t)v->av.w * (size_t)v->av.h * 4);
    if (!v->frame) { avi_close(&v->av); app_free(a, v->file); v->file = 0; v->failed = 1; set_err(v, "There is not enough memory to open this video."); return -NTOS_ENOMEM; }
    memset(v->frame, 0, (size_t)v->av.w * (size_t)v->av.h * 4);
    v->loaded = 1; v->dropped = 0; v->bad_frames = 0; v->pos_ms = 0; v->shown = -1; v->no_device = 0;
    app_set_title(a, v->name, 0);
    seek(a, 0);
    play(a);
    return 0;
}

/* ---- layout ---- */
struct lay { struct ntos_rect video, bar, play, time, seek, vol, vicon, vslider; };

static void layout(struct app *a, struct lay *l)
{
    struct vp *v = V(a);
    struct ntos_rect c = a->content;
    int bh = v->hide_ui ? 0 : BAR_H;
    memset(l, 0, sizeof *l);
    l->video = ntos_rect_make(c.x, c.y, c.w, c.h - bh);
    if (!bh) return;
    l->bar = ntos_rect_make(c.x, c.y + c.h - bh, c.w, bh);
    l->play = ntos_rect_make(l->bar.x + NTOS_SPACE_M, l->bar.y + 12, 72, 32);
    l->time = ntos_rect_make(l->play.x + l->play.w + NTOS_SPACE_M, l->bar.y, 118, bh);
    l->vol = ntos_rect_make(l->bar.x + l->bar.w - NTOS_SPACE_M - 98, l->bar.y + 12, 98, 32);
    l->vicon = ntos_rect_make(l->vol.x, l->vol.y + 4, 24, 24);                         /* speaker: click = mute */
    l->vslider = ntos_rect_make(l->vol.x + 32, l->vol.y, 66, 32);
    int sx = l->time.x + l->time.w + NTOS_SPACE_S, ex = l->vol.x - NTOS_SPACE_M;
    l->seek = ntos_rect_make(sx, l->bar.y + 12, ex > sx ? ex - sx : 0, 32);
}

/* m:ss, or m:ss.t for clips under 10 s (a 4.5 s clip must not read 0:04); the total of longer clips rounds up */
static void fmt_time(char *s, size_t cap, uint64_t ms, int tenths, int round_up)
{
    uint64_t t = ms / 1000;
    if (round_up && !tenths && ms % 1000) t++;
    s[0] = 0;
    if (t >= 3600) { app_cat_u(s, cap, t / 3600); app_cat(s, cap, ":"); t %= 3600; if (t / 60 < 10) app_cat(s, cap, "0"); }
    app_cat_u(s, cap, t / 60);
    app_cat(s, cap, ":");
    if (t % 60 < 10) app_cat(s, cap, "0");
    app_cat_u(s, cap, t % 60);
    if (tenths) { app_cat(s, cap, "."); app_cat_u(s, cap, ms % 1000 / 100); }
}

/* a small speaker; waves when the sound is on, a cross when muted */
static void draw_speaker(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r, int muted, int level)
{
    int x = r->x, y = r->y + r->h / 2;
    struct ntos_rect body = ntos_rect_make(x + 1, y - 4, 5, 8);
    ntos_fill_rect(gc, &body, th->text);
    for (int i = 0; i < 7; i++) {
        struct ntos_rect c = ntos_rect_make(x + 6 + i, y - 4 - i, 1, 8 + 2 * i);
        ntos_fill_rect(gc, &c, th->text);
    }
    if (muted || level <= 0) {
        for (int i = 0; i < 9; i++) {
            struct ntos_rect d1 = ntos_rect_make(x + 15 + i, y - 4 + i, 2, 2), d2 = ntos_rect_make(x + 15 + i, y + 4 - i, 2, 2);
            ntos_fill_rect(gc, &d1, th->danger);
            ntos_fill_rect(gc, &d2, th->danger);
        }
        return;
    }
    struct ntos_rect w1 = ntos_rect_make(x + 16, y - 4, 2, 8), w2 = ntos_rect_make(x + 20, y - 7, 2, 14);
    ntos_fill_rect(gc, &w1, th->text_dim);
    if (level > 40) ntos_fill_rect(gc, &w2, th->text_dim);
}

static int slider_value(const struct ntos_rect *r, int x, int max)
{
    int rel = x - r->x;
    if (rel < 0) rel = 0;
    if (rel > r->w) rel = r->w;
    return r->w ? (int)((int64_t)rel * max / r->w) : 0;
}

/* ---- commands ---- */
static void command(struct app *a, int cmd)
{
    struct vp *v = V(a);
    switch (cmd) {
    case C_OPEN: {
        char dir[FS_PATH_MAX];
        if (v->path[0]) fs_dirname(v->path, dir, sizeof dir); else app_copy(dir, sizeof dir, "/");
        app_file_dialog(a, D_OPEN, 0, "Open video", dir, "", FILTER);
        break;
    }
    case C_CLOSE: app_quit(a); break;
    case C_PLAY: if (v->playing) pause_play(a); else play(a); break;
    case C_RESTART: seek(a, 0); break;
    case C_BACK: { uint64_t p = clock_ms(a); seek(a, p > SEEK_STEP_MS ? p - SEEK_STEP_MS : 0); break; }
    case C_FWD: { uint64_t p = clock_ms(a) + SEEK_STEP_MS; if (v->loaded && p >= v->av.duration_ms) p = v->av.duration_ms; seek(a, p); break; }
    case C_VUP: v->vol = v->vol > 90 ? 100 : v->vol + 10; v->muted = 0; apply_volume(a); break;
    case C_VDOWN: v->vol = v->vol < 10 ? 0 : v->vol - 10; apply_volume(a); break;
    case C_MUTE: v->muted = !v->muted; apply_volume(a); break;
    case C_HIDE: v->hide_ui = !v->hide_ui; break;
    default: break;
    }
    a->dirty = 1;
}

static unsigned cmd_state(struct app *a, int cmd)
{
    struct vp *v = V(a);
    switch (cmd) {
    case C_PLAY: case C_RESTART: case C_BACK: case C_FWD: return v->loaded ? 0 : APP_CMD_DISABLED;
    case C_MUTE: return v->muted ? APP_CMD_CHECKED : 0;
    case C_HIDE: return v->hide_ui ? APP_CMD_CHECKED : 0;
    default: return 0;
    }
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    if (id == D_OPEN && result == 1) load(a, text);
}

/* ---- clock tick ---- */
static void log_done(struct app *a)
{
    struct vp *v = V(a);
    if (v->logged || !a->env->log) return;
    v->logged = 1;
    char m[128] = "NTOS: video ok frames=";
    app_cat_u(m, sizeof m, v->av.nv);
    app_cat(m, sizeof m, " dropped="); app_cat_u(m, sizeof m, v->dropped);
    app_cat(m, sizeof m, " bad="); app_cat_u(m, sizeof m, v->bad_frames);
    app_cat(m, sizeof m, v->av.has_audio ? (v->no_device ? " audio=none" : " audio=yes") : " audio=track-less");
    a->env->log(a->env->ctx, m);
}

static void tick(struct app *a, uint64_t now)
{
    struct vp *v = V(a);
    (void)now;
    if (!v->loaded || !v->playing) { a->wants_fast = 0; return; }
    a->wants_fast = 1;
    if (a->env->keep_awake && (!v->awake_at || now - v->awake_at >= 10000)) { a->env->keep_awake(a->env->ctx); v->awake_at = now ? now : 1; }
    if (v->ah >= 0) {
        audio_feed(a);
        struct app_audio_status st;
        if (audio_used_up(v) && au(a)->status(au(a)->ctx, v->ah, &st) == 0 && st.queued <= 1) {
            uint64_t cur = v->base_ms + st.played * 1000 / (st.rate ? st.rate : 1);     /* the sound is over: finish by the system clock */
            stop_audio(a);
            v->base_ms = cur; v->t0 = now_of(a);
        }
    }
    uint64_t t = clock_ms(a);
    if (t >= v->av.duration_ms) {
        v->playing = 0; v->ended = 1; v->pos_ms = v->av.duration_ms;
        uint32_t last = v->av.nv - 1;
        if (v->shown != (int64_t)last) { decode_frame(a, last); v->shown = last; }
        stop_audio(a);
        a->wants_fast = 0; a->dirty = 1;
        log_done(a);
        return;
    }
    uint32_t want = avi_frame_at(&v->av, t);
    if ((int64_t)want > v->shown) {
        if (v->shown >= 0 && (int64_t)want > v->shown + 1) v->dropped += (uint32_t)((int64_t)want - v->shown - 1);
        decode_frame(a, want);
        v->shown = want;
        a->dirty = 1;
    }
    v->pos_ms = t;
    if (t / 1000 != v->last_sec) { v->last_sec = t / 1000; a->dirty = 1; }
}

/* ---- drawing ---- */
static void paint_msg(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *cv, struct vp *v)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *h1 = ntos_font_get(NTOS_FONT_HEADING);
    ntos_fill_rect(gc, cv, th->bg);
    if (v->failed) {
        int w = cv->w - 2 * NTOS_SPACE_L > 480 ? 480 : cv->w - 2 * NTOS_SPACE_L;
        int px = cv->x + (cv->w - w) / 2, py = cv->y + cv->h / 2 - 70;
        ntos_font_draw(gc, h1, px, py, "This video cannot be played", -1, th->text);
        ntos_font_draw(gc, f, px, py + 34, v->name, -1, th->text_dim);
        const char *p = v->err; int y = py + 62;
        while (*p) {
            int n = ntos_font_fit(f, p, -1, w);
            if (n < 1) n = 1;
            if (p[n]) { int k = n; while (k > 0 && p[k] != ' ') k--; if (k > 0) n = k; }
            ntos_font_draw(gc, f, px, y, p, n, th->text_dim);
            y += ntos_font_line(f); p += n; if (*p == ' ') p++;
        }
    } else {
        const char *m = "Open a video with File > Open (Ctrl+O)";
        ntos_font_draw(gc, f, cv->x + (cv->w - ntos_font_width(f, m, -1)) / 2, cv->y + cv->h / 2 - 8, m, -1, th->text_dim);
    }
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct vp *v = V(a);
    struct lay l;
    layout(a, &l);
    const struct ntos_font *c = ntos_font_get(NTOS_FONT_CAPTION);
    if (!v->loaded) { paint_msg(gc, th, &l.video, v); }
    else {
        ntos_fill_rect(gc, &l.video, th->brand_ink);
        int vw = l.video.w, vh = l.video.h, w = v->av.w, h = v->av.h;
        int dw, dh;
        if ((int64_t)vw * h <= (int64_t)vh * w) { dw = vw; dh = (int)((int64_t)h * vw / w); } else { dh = vh; dw = (int)((int64_t)w * vh / h); }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        struct ntos_rect dst = ntos_rect_make(l.video.x + (vw - dw) / 2, l.video.y + (vh - dh) / 2, dw, dh);
        struct ntos_surface src = { v->frame, w, h, w, 0 };
        struct ntos_rect old = ntos_gc_push_clip(gc, &l.video);
        ntos_blit_scaled(gc, &dst, &src, 0);
        ntos_gc_restore_clip(gc, old);
    }
    if (v->hide_ui) return;
    ntos_fill_rect(gc, &l.bar, th->surface);
    ntos_hline(gc, l.bar.x, l.bar.y, l.bar.w, th->border);
    app_button(a, gc, th, &l.play, v->playing ? "Pause" : (v->ended ? "Replay" : "Play"), v->loaded ? NTOS_UI_DEFAULT : NTOS_UI_DISABLED);
    char s[48], t1[24], t2[24];
    uint64_t cur = v->loaded ? (v->playing ? v->pos_ms : v->pos_ms) : 0;
    int tenths = v->loaded && v->av.duration_ms < 10000;
    fmt_time(t1, sizeof t1, cur, tenths, 0); fmt_time(t2, sizeof t2, v->loaded ? v->av.duration_ms : 0, tenths, 1);
    s[0] = 0; app_cat(s, sizeof s, t1); app_cat(s, sizeof s, " / "); app_cat(s, sizeof s, t2);
    ntos_font_draw(gc, c, l.time.x, l.time.y + (l.time.h - ntos_font_height(c)) / 2, s, -1, th->text_dim);
    if (l.seek.w > 8) {
        struct ntos_rect tr = ntos_rect_make(l.seek.x, l.seek.y + l.seek.h / 2 - 3, l.seek.w, 6);
        ntos_ui_progress(gc, th, &tr, v->loaded ? (int)(cur > v->av.duration_ms ? v->av.duration_ms : cur) : 0, v->loaded ? (int)v->av.duration_ms : 1);
    }
    draw_speaker(gc, th, &l.vicon, v->muted, v->vol);
    struct ntos_rect vr = ntos_rect_make(l.vslider.x, l.vslider.y + l.vslider.h / 2 - 3, l.vslider.w, 6);
    ntos_ui_progress(gc, th, &vr, v->muted ? 0 : v->vol, 100);
    const char *vl = v->no_device ? "no sound device" : (v->muted ? "muted" : 0);
    if (vl) ntos_font_draw(gc, c, l.vol.x + l.vol.w - ntos_font_width(c, vl, -1), l.bar.y + 1, vl, -1, th->text_dim);
}

/* ---- input ---- */
static int event(struct app *a, const struct ntos_event *e)
{
    struct vp *v = V(a);
    struct lay l;
    layout(a, &l);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (!v->hide_ui && ntos_rect_contains(&l.play, e->x, e->y)) { if (v->loaded) command(a, C_PLAY); return 1; }
        if (!v->hide_ui && v->loaded && l.seek.w > 8 && ntos_rect_contains(&l.seek, e->x, e->y)) {
            v->drag = 1;
            seek(a, (uint64_t)slider_value(&l.seek, e->x, (int)v->av.duration_ms));
            return 1;
        }
        if (!v->hide_ui && ntos_rect_contains(&l.vicon, e->x, e->y)) { command(a, C_MUTE); return 1; }
        if (!v->hide_ui && ntos_rect_contains(&l.vslider, e->x, e->y)) {
            v->drag = 2; v->muted = 0; v->vol = slider_value(&l.vslider, e->x, 100); apply_volume(a); a->dirty = 1;
            return 1;
        }
        if (ntos_rect_contains(&l.video, e->x, e->y) && v->loaded) { command(a, C_PLAY); return 1; }
    } else if (e->type == NTOS_EV_MOUSE_MOVE && v->drag) {
        if (v->drag == 1) seek(a, (uint64_t)slider_value(&l.seek, e->x, (int)v->av.duration_ms));
        else { v->vol = slider_value(&l.vslider, e->x, 100); apply_volume(a); a->dirty = 1; }
        return 1;
    } else if (e->type == NTOS_EV_MOUSE_UP) {
        v->drag = 0;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key == 0 && (e->codepoint == 'm' || e->codepoint == 'M')) {
        command(a, C_MUTE); return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key == 0 && (e->codepoint == 'f' || e->codepoint == 'F')) {
        command(a, C_HIDE); return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key == 0 && e->codepoint == ' ') {
        command(a, C_PLAY); return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key == KEY_ESC && v->hide_ui) {
        command(a, C_HIDE); return 1;
    }
    return 0;
}

static int close_request(struct app *a) { stop_audio(a); return 1; }

static int init(struct app *a, const char *arg)
{
    struct vp *v = V(a);
    v->vol = 80; v->ah = -1; v->shown = -1;
    app_set_title(a, 0, 0);
    if (arg && arg[0]) load(a, arg);
    return 0;
}

static void done(struct app *a)
{
    free_media(a);
}

const struct app_def app_video = {
    .id = "video", .name = "Video Player", .width = 640, .height = 440,
    .state_size = sizeof(struct vp), .menus = MENUS, .nmenus = 2,
    .init = init, .done = done, .paint = paint, .event = event, .command = command, .cmd_state = cmd_state,
    .dialog_done = dialog_done, .tick = tick, .close_request = close_request,
};

void video_info(struct app *a, struct video_info *vi)
{
    struct vp *v = V(a);
    memset(vi, 0, sizeof *vi);
    vi->loaded = v->loaded; vi->failed = v->failed; vi->playing = v->playing; vi->ended = v->ended;
    vi->w = v->loaded ? v->av.w : 0; vi->h = v->loaded ? v->av.h : 0;
    vi->has_audio = v->loaded && v->av.has_audio; vi->silent = v->no_device; vi->vol = v->muted ? 0 : v->vol;
    vi->ui_hidden = v->hide_ui; vi->bad_frames = (int)v->bad_frames;
    vi->nframes = v->loaded ? v->av.nv : 0; vi->shown = v->shown < 0 ? 0 : (uint32_t)v->shown; vi->dropped = v->dropped;
    vi->pos_ms = v->pos_ms; vi->dur_ms = v->loaded ? v->av.duration_ms : 0;
    app_copy(vi->err, sizeof vi->err, v->err);
}
