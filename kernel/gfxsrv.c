/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Kernel side of the desktop: the boot splash, the window-manager backend and the
 * compositor thread, and the SYS_WIN_* / clipboard system calls.
 *
 * One mutex (wm_mx) protects the window manager (gui/wm has no locking of its own).
 * Window surfaces are runs of physical pages: the kernel reads them through the direct
 * map and the owning process gets them mapped RW at a user address. A resized window gets
 * a new surface; the old pages stay mapped (retired) until the client asks for the surface
 * again, so a client that is still drawing never faults. Pages are only freed after they
 * are unmapped from the owner. */
#include "proc.h"
#include "input.h"
#include "../gui/wm/wm.h"
#include "display.h"
#include "../gui/splash.h"

#define MAX_KWIN 128
#define RETIRED 4
#define CLIP_MAX 65536
#define FRAME_MS 16

struct kmap { paddr_t phys; size_t pages; uint64_t uva; };
struct kwin {
    int id;                                /* wm window id, 0 = free slot */
    struct proc *owner;
    struct kmap cur, ret[RETIRED];
};

static struct kwin kw[MAX_KWIN];
static struct mutex wm_mx = MUTEX_INIT;
static struct wm *wm;
static struct ntos_surface screen;
static int gfx_ok, splash_on, theme_id;
static int splash_permille;
static const char *splash_text = "Starting";
static struct waitq comp_wq = WAITQ_INIT;
static int comp_kicked;
static char *clip;
static size_t clip_len;
static struct mutex clip_mx = MUTEX_INIT;

_Static_assert(sizeof(struct ntos_win_info) == sizeof(struct wm_win_info), "ntos_win_info must match wm_win_info");
_Static_assert(__builtin_offsetof(struct ntos_win_info, title) == __builtin_offsetof(struct wm_win_info, title),
               "ntos_win_info layout");

int gfx_available(void) { return gfx_ok; }

/* ---- splash ---------------------------------------------------------------------------------------- */
static const char *stage_text(const char *s)
{
    static const struct { const char *k, *t; } map[] = {
        { "cpu", "Starting up" }, { "mem", "Memory ready" }, { "acpi", "Reading system tables" },
        { "time", "Starting timers" }, { "smp", "Starting processors" }, { "pci", "Finding devices" },
        { "sched", "Checking the kernel" }, { "done", "Starting NTOS" },
    };
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcmp(map[i].k, s)) return map[i].t;
    return s;
}

static void present_rect(const struct ntos_rect *r)
{
    fb_blit(screen.pixels + (size_t)r->y * screen.stride + r->x, (uint32_t)screen.stride, r->x, r->y, r->w, r->h);
}

void gfx_stage(const char *stage, unsigned permille)
{
    splash_permille = (int)permille;
    splash_text = stage_text(stage);
    if (!gfx_ok || !splash_on) return;
    struct ntos_gc gc;
    struct ntos_rect dirty;
    ntos_gc_init(&gc, &screen);
    ntos_splash_update_progress(&gc, theme_id, splash_permille, splash_text, &dirty);
    present_rect(&dirty);
}

void gfx_early_init(void)
{
    uint32_t w, h;
    if (!fb_size(&w, &h) || w < 320 || h < 240 || w > 4096 || h > 4096) return;
    size_t pages = ((size_t)w * h * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    paddr_t p = pmm_alloc_contig(pages, 1, 0);
    if (!p) return;
    memset(P2V(p), 0, pages * PAGE_SIZE);
    screen.pixels = P2V(p);
    screen.width = (int32_t)w; screen.height = (int32_t)h; screen.stride = (int32_t)w;
    const char *t = cmdline_get("theme");
    theme_id = (t && !strncmp(t, "dark", 4)) ? NTOS_SPLASH_DARK : NTOS_SPLASH_LIGHT;
    gfx_ok = 1;
    splash_on = 1;
    struct ntos_gc gc;
    ntos_gc_init(&gc, &screen);
    ntos_splash_draw(&gc, theme_id, splash_permille, splash_text);
    struct ntos_rect all = { 0, 0, (int32_t)w, (int32_t)h };
    present_rect(&all);
}

/* ---- kwin table ---------------------------------------------------------------------------------------- */
static struct kwin *kw_find(int id)
{
    for (int i = 0; i < MAX_KWIN; i++) if (kw[i].id == id) return &kw[i];
    return 0;
}

static void unmap_run(struct proc *p, const struct kmap *m, int shoot)
{
    if (!m->uva) return;
    for (size_t i = 0; i < m->pages; i++) vmm_unmap(p->as, m->uva + i * PAGE_SIZE);
    if (shoot) vmm_shootdown(p->as, m->uva, m->pages);
}

static void release_map(struct proc *p, struct kmap *m, int shoot)
{
    if (!m->phys) return;
    unmap_run(p, m, shoot);
    pmm_free(m->phys, m->pages);                       /* only after the owner can no longer reach it */
    memset(m, 0, sizeof *m);
}

static void release_retired(struct kwin *k, int shoot)
{
    for (int i = 0; i < RETIRED; i++) release_map(k->owner, &k->ret[i], shoot);
}

int gfx_range_shared(struct proc *p, uint64_t addr, size_t len)
{
    int hit = 0;
    mutex_lock(&wm_mx);
    for (int i = 0; i < MAX_KWIN && !hit; i++) {
        if (!kw[i].id || kw[i].owner != p) continue;
        struct kmap *ms[RETIRED + 1] = { &kw[i].cur, &kw[i].ret[0], &kw[i].ret[1], &kw[i].ret[2], &kw[i].ret[3] };
        for (int j = 0; j < RETIRED + 1; j++)
            if (ms[j]->phys && addr < ms[j]->uva + ms[j]->pages * PAGE_SIZE && addr + len > ms[j]->uva) hit = 1;
    }
    mutex_unlock(&wm_mx);
    return hit;
}

/* ---- wm backend ------------------------------------------------------------------------------------------ */
static int be_alloc_surface(void *ctx, int w, int h, struct ntos_surface *out)
{
    (void)ctx;
    if (w < 1 || h < 1 || w > 8192 || h > 8192) return -NTOS_EINVAL;
    size_t bytes = (size_t)w * h * 4, pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (bytes > 64 * MIB) return -NTOS_ENOMEM;
    paddr_t p = pmm_alloc_contig(pages, 1, 0);
    if (!p) return -NTOS_ENOMEM;
    memset(P2V(p), 0, pages * PAGE_SIZE);
    out->pixels = P2V(p);
    out->width = w; out->height = h; out->stride = w; out->reserved = 0;
    return 0;
}

static void be_free_surface(void *ctx, struct ntos_surface *s)
{
    (void)ctx;
    paddr_t p = V2P(s->pixels);
    size_t pages = ((size_t)s->stride * s->height * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    for (int i = 0; i < MAX_KWIN; i++) {
        struct kwin *k = &kw[i];
        if (!k->id || k->cur.phys != p) continue;
        if (!k->cur.uva) break;                        /* never mapped: free below */
        struct kmap *slot = 0;                         /* keep it mapped until the client re-queries */
        for (int j = 0; j < RETIRED && !slot; j++) if (!k->ret[j].phys) slot = &k->ret[j];
        if (!slot) { release_map(k->owner, &k->ret[0], 1); memmove(&k->ret[0], &k->ret[1], (RETIRED - 1) * sizeof k->ret[0]); slot = &k->ret[RETIRED - 1]; }
        *slot = k->cur;
        memset(&k->cur, 0, sizeof k->cur);
        s->pixels = 0;
        return;
    }
    pmm_free(p, pages);
    s->pixels = 0;
}

static void *be_alloc(void *ctx, size_t n) { (void)ctx; return kzalloc(n); }
static void be_free(void *ctx, void *p) { (void)ctx; kfree(p); }
static void be_present(void *ctx, const struct ntos_rect *r, int n)
{
    (void)ctx;
    for (int i = 0; i < n; i++) present_rect(&r[i]);
}
static uint64_t be_now(void *ctx) { (void)ctx; return time_ms(); }
static int be_dblclick(void *ctx) { (void)ctx; return input_dblclick_ms(); }

static void be_event(void *ctx, int id)
{
    (void)ctx;
    struct kwin *k = kw_find(id);
    if (!k || !k->owner) return;
    struct proc *p = k->owner;
    spin_lock(&p->win_wq.lock);
    p->win_seq++;
    waitq_wake_all(&p->win_wq);
    spin_unlock(&p->win_wq.lock);
}

static void comp_kick(void)
{
    spin_lock(&comp_wq.lock);
    comp_kicked = 1;
    waitq_wake_all(&comp_wq);
    spin_unlock(&comp_wq.lock);
}

/* ---- compositor thread --------------------------------------------------------------------------------------- */
static uint8_t mouse_buttons;

static void route(const struct ntos_event *ev)
{
    struct wm_raw r;
    memset(&r, 0, sizeof r);
    switch (ev->type) {
    case NTOS_EV_KEY_DOWN: case NTOS_EV_KEY_UP:
        r.kind = WM_RAW_KEY; r.down = ev->type == NTOS_EV_KEY_DOWN; r.key = ev->key; r.codepoint = ev->codepoint; r.mods = ev->mods;
        break;
    case NTOS_EV_MOUSE_MOVE: case NTOS_EV_MOUSE_DOWN: case NTOS_EV_MOUSE_UP: case NTOS_EV_MOUSE_WHEEL:
        if (ev->type == NTOS_EV_MOUSE_DOWN || ev->type == NTOS_EV_MOUSE_UP) {
            uint8_t bit = (uint8_t)(1u << (ev->button - 1));
            if (ev->button < 1 || ev->button > 5) return;                /* 4, 5: side buttons (back / forward) */
            if (ev->type == NTOS_EV_MOUSE_DOWN) mouse_buttons |= bit; else mouse_buttons &= (uint8_t)~bit;
        }
        r.kind = WM_RAW_MOUSE_ABS; r.x = ev->x; r.y = ev->y; r.buttons = mouse_buttons;
        if (ev->type == NTOS_EV_MOUSE_WHEEL) r.wheel = ev->wheel;
        break;
    default:
        return;
    }
    wm_input(wm, &r);
}

static void comp_thread(void *arg)
{
    (void)arg;
    uint64_t last = 0;
    for (;;) {
        struct ntos_event ev;
        mutex_lock(&wm_mx);
        while (input_get(&ev, 0)) route(&ev);
        uint64_t now = time_ms();
        if (wm_needs_tick(wm) && now - last >= FRAME_MS) {
            wm_tick(wm);
            last = time_ms();
        }
        int busy = wm_needs_tick(wm);
        mutex_unlock(&wm_mx);

        spin_lock(&comp_wq.lock);
        if (!comp_kicked) proc_wait_on(&comp_wq, busy ? FRAME_MS : 100);
        comp_kicked = 0;
        spin_unlock(&comp_wq.lock);
        now = time_ms();
        if (now - last < FRAME_MS && last) sleep_ms(FRAME_MS - (now - last));      /* at most one frame per ~16 ms */
    }
}

/* Queue an event for the desktop shell (media change); dropped when there is no shell yet (SYS_MEDIA_LIST still has the state).
 * Copies the event; any thread context. */
void gfxsrv_shell_event(const struct ntos_event *ev)
{
    struct ntos_event e = *ev;
    mutex_lock(&wm_mx);
    if (wm) wm_post_desktop(wm, &e);
    mutex_unlock(&wm_mx);
}

static void input_notify(void) { comp_kick(); }

static int ensure_wm(void)                              /* mutex held */
{
    if (wm) return 0;
    if (!gfx_ok) return -NTOS_ENOSYS;
    struct wm_backend be = { 0, be_alloc_surface, be_free_surface, be_alloc, be_free, be_present, be_now, be_event, be_dblclick };
    wm = wm_init(&be, &screen);
    if (!wm) return -NTOS_ENOMEM;
    wm_set_theme_code(wm, theme_id == NTOS_SPLASH_DARK ? 1u : 0u);
    splash_on = 0;                                      /* the desktop owns the screen from here on */
    input_set_notify(input_notify);
    thread_create("compositor", comp_thread, 0);
    return 0;
}

static int display_set(uint32_t w, uint32_t h);
static int64_t display_modes(uint64_t uout, int max);

/* ---- system calls ---------------------------------------------------------------------------------------------- */
static int owns(struct proc *p, int id, struct kwin **out)
{
    struct kwin *k = kw_find(id);
    if (!k) return -NTOS_ENOENT;
    if (k->owner != p && !p->shell) return -NTOS_EPERM;
    if (out) *out = k;
    return 0;
}

static int64_t win_create(struct proc *p, uint64_t udesc)
{
    struct ntos_win_desc d;
    char title[48];
    if (copy_from_user(&d, (const void *)udesc, sizeof d)) return -NTOS_EFAULT;
    title[0] = 0;
    if (d.title) {
        int n = strncpy_from_user(title, d.title, sizeof title);
        if (n == -NTOS_EINVAL) title[sizeof title - 1] = 0;           /* too long: the wm truncates anyway */
        else if (n < 0) return n;
    }
    d.title = title;
    if ((d.flags & (NTOS_WIN_DESKTOP | NTOS_WIN_LOCK)) && !p->shell) return -NTOS_EPERM;
    mutex_lock(&wm_mx);
    int r = ensure_wm();
    struct kwin *slot = 0;
    for (int i = 0; r == 0 && i < MAX_KWIN && !slot; i++) if (!kw[i].id) slot = &kw[i];
    if (r == 0 && !slot) r = -NTOS_EMFILE;
    if (r == 0) {
        r = wm_create(wm, &d);
        if (r > 0) {
            memset(slot, 0, sizeof *slot);
            slot->id = r;
            slot->owner = p;
            if (d.flags & NTOS_WIN_DECORATED) kprintf("NTOS: window created: id=%d title=\"%s\" pid=%d\n", r, title, p->pid);
        }
    }
    mutex_unlock(&wm_mx);
    if (r > 0) comp_kick();
    return r;
}

static void destroy_locked(struct kwin *k)
{
    struct proc *p = k->owner;
    int id = k->id;
    wm_destroy(wm, id);                                 /* frees the surface through be_free_surface (retires if mapped) */
    release_map(p, &k->cur, 1);
    release_retired(k, 1);
    memset(k, 0, sizeof *k);
}

static int64_t win_destroy(struct proc *p, int id)
{
    struct kwin *k;
    mutex_lock(&wm_mx);
    int r = wm ? owns(p, id, &k) : -NTOS_ENOENT;
    if (r == 0) destroy_locked(k);
    mutex_unlock(&wm_mx);
    if (r == 0) comp_kick();
    return r;
}

static int64_t win_surface(struct proc *p, int id, uint64_t uout)
{
    struct kwin *k;
    struct ntos_surface s, out;
    mutex_lock(&wm_mx);
    int r = wm ? owns(p, id, &k) : -NTOS_ENOENT;
    if (r == 0 && k->owner != p) r = -NTOS_EPERM;                 /* the shell may not map other processes' surfaces */
    if (r == 0) r = wm_surface(wm, id, &s);
    if (r == 0) {
        paddr_t phys = V2P(s.pixels);
        size_t pages = ((size_t)s.stride * s.height * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
        release_retired(k, 1);                                    /* the client moved on to the new surface */
        if (k->cur.phys != phys) {
            uint64_t va = proc_va_alloc(p, pages);
            if (!va) r = -NTOS_ENOMEM;
            for (size_t i = 0; r == 0 && i < pages; i++)
                if (vmm_map(p->as, va + i * PAGE_SIZE, phys + i * PAGE_SIZE, VM_USER | VM_W)) r = -NTOS_ENOMEM;
            if (r) {
                if (va) for (size_t i = 0; i < pages; i++) vmm_unmap(p->as, va + i * PAGE_SIZE);
            } else {
                k->cur.phys = phys; k->cur.pages = pages; k->cur.uva = va;
            }
        }
        if (r == 0) {
            out = s;
            out.pixels = (uint32_t *)k->cur.uva;
        }
    }
    mutex_unlock(&wm_mx);
    if (r) return r;
    return copy_to_user((void *)uout, &out, sizeof out);
}

static int64_t win_present(struct proc *p, int id, uint64_t urects, int n)
{
    struct ntos_rect rects[16];
    if (n < 0 || n > 16) return -NTOS_EINVAL;
    if (n && copy_from_user(rects, (const void *)urects, (size_t)n * sizeof rects[0])) return -NTOS_EFAULT;
    mutex_lock(&wm_mx);
    int r = wm ? owns(p, id, 0) : -NTOS_ENOENT;
    if (r == 0) r = wm_present(wm, id, n ? rects : 0, n);
    mutex_unlock(&wm_mx);
    if (r == 0) comp_kick();
    return r;
}

static int64_t win_event(struct proc *p, uint64_t uev, uint64_t timeout)
{
    uint64_t end = (timeout && timeout != NTOS_TIMEOUT_INFINITE) ? time_ms() + timeout : 0;
    for (;;) {
        spin_lock(&p->win_wq.lock);
        uint32_t seq = p->win_seq;
        spin_unlock(&p->win_wq.lock);
        struct ntos_event ev;
        int got = 0;
        mutex_lock(&wm_mx);
        for (int i = 0; wm && i < MAX_KWIN && !got; i++) {
            if (!kw[i].id || kw[i].owner != p) continue;
            if (wm_next_event(wm, kw[i].id, &ev) > 0) { ev.window = kw[i].id; got = 1; }
        }
        mutex_unlock(&wm_mx);
        if (got) return copy_to_user((void *)uev, &ev, sizeof ev) ? -NTOS_EFAULT : 1;
        if (!timeout || p->killed) return 0;
        uint64_t left = 0;
        if (end) {
            uint64_t now = time_ms();
            if (now >= end) return 0;
            left = end - now;
        }
        spin_lock(&p->win_wq.lock);
        if (p->win_seq == seq) proc_wait_on(&p->win_wq, left);       /* no event since we looked: sleep */
        spin_unlock(&p->win_wq.lock);
    }
}

static int64_t win_set(struct proc *p, int id, int prop, uint64_t value)
{
    char title[48];
    if (prop == NTOS_WINP_TITLE) {
        int n = strncpy_from_user(title, (const char *)value, sizeof title);
        if (n == -NTOS_EINVAL) title[sizeof title - 1] = 0;
        else if (n < 0) return n;
        value = (uint64_t)title;
    }
    if (prop == NTOS_WINP_FLAGS && (value & NTOS_WIN_DESKTOP) && !p->shell) return -NTOS_EPERM;
    if (prop == NTOS_WINP_THEME) {                        /* global: any process may switch the theme */
        mutex_lock(&wm_mx);
        if (wm) wm_set_theme_code(wm, (uint32_t)value);
        mutex_unlock(&wm_mx);
        comp_kick();
        return wm ? 0 : -NTOS_ENOENT;
    }
    mutex_lock(&wm_mx);
    int r = wm ? owns(p, id, 0) : -NTOS_ENOENT;
    if (r == 0) r = wm_set(wm, id, prop, value);
    mutex_unlock(&wm_mx);
    if (r == 0) comp_kick();
    return r;
}

static int64_t priv_calls(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1)
{
    if (!p->shell) return -NTOS_EPERM;
    int64_t r = 0;
    mutex_lock(&wm_mx);
    if (!wm) { mutex_unlock(&wm_mx); return -NTOS_ENOENT; }
    switch (nr) {
    case SYS_WIN_LIST: {
        struct wm_win_info list[WM_MAX_WINDOWS];
        int max = (int)a1 < WM_MAX_WINDOWS ? (int)a1 : WM_MAX_WINDOWS;
        if (max < 0) { r = -NTOS_EINVAL; break; }
        int n = wm_list(wm, list, max);
        mutex_unlock(&wm_mx);
        if (copy_to_user((void *)a0, list, (size_t)n * sizeof list[0])) return -NTOS_EFAULT;
        return n;
    }
    case SYS_WIN_ACTIVATE: wm_activate(wm, (int)a0); break;
    case SYS_WIN_MINIMIZE: wm_minimize(wm, (int)a0); break;
    case SYS_WIN_CLOSE_REQ: wm_request_close(wm, (int)a0); break;
    case SYS_SCREEN_GRAB: {                                    /* screenshots: the composed frame as it is now */
        int w = screen.width, h = screen.height;
        if (a1 < (uint64_t)w * (uint64_t)h) { r = -NTOS_ENOMEM; break; }
        for (int y = 0; y < h && !r; y++)
            if (copy_to_user((uint32_t *)a0 + (size_t)y * w, screen.pixels + (size_t)y * screen.stride, (size_t)w * 4)) r = -NTOS_EFAULT;
        if (!r) r = (int64_t)w << 16 | h;
        break;
    }
    case SYS_WIN_WORK_AREA: {
        struct ntos_rect rc;
        if (copy_from_user(&rc, (const void *)a0, sizeof rc)) r = -NTOS_EFAULT;
        else wm_set_work_area(wm, &rc);
        break;
    }
    }
    mutex_unlock(&wm_mx);
    comp_kick();
    return r;
}

static int64_t clipboard(uint64_t nr, uint64_t ubuf, size_t n)
{
    int64_t r;
    mutex_lock(&clip_mx);
    if (nr == SYS_CLIPBOARD_SET) {
        if (n > CLIP_MAX) r = -NTOS_EINVAL;
        else {
            char *nb = n ? kmalloc(n) : 0;
            if (n && !nb) r = -NTOS_ENOMEM;
            else if (n && copy_from_user(nb, (const void *)ubuf, n)) { kfree(nb); r = -NTOS_EFAULT; }
            else { kfree(clip); clip = nb; clip_len = n; r = 0; }
        }
    } else {                                              /* GET: full length returned, min(n, len) bytes copied */
        size_t c = n < clip_len ? n : clip_len;
        r = c && copy_to_user((void *)ubuf, clip, c) ? -NTOS_EFAULT : (int64_t)clip_len;
    }
    mutex_unlock(&clip_mx);
    return r;
}

int64_t gfx_syscall(struct proc *p, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    (void)a3;
    if (!gfx_ok && nr != SYS_CLIPBOARD_SET && nr != SYS_CLIPBOARD_GET) return -NTOS_ENOSYS;
    switch (nr) {
    case SYS_WIN_CREATE: return win_create(p, a0);
    case SYS_WIN_DESTROY: return win_destroy(p, (int)a0);
    case SYS_WIN_SURFACE: return win_surface(p, (int)a0, a1);
    case SYS_WIN_PRESENT: return win_present(p, (int)a0, a1, (int)a2);
    case SYS_WIN_EVENT: return win_event(p, a0, a1);
    case SYS_WIN_SET: return win_set(p, (int)a0, (int)a1, a2);
    case SYS_SCREEN_INFO: {
        struct ntos_screen_info si;
        mutex_lock(&wm_mx);
        if (wm) wm_screen_info(wm, &si);
        else { memset(&si, 0, sizeof si); si.width = screen.width; si.height = screen.height; si.work_w = screen.width; si.work_h = screen.height; }
        mutex_unlock(&wm_mx);
        return copy_to_user((void *)a0, &si, sizeof si) ? -NTOS_EFAULT : 0;
    }
    case SYS_CLIPBOARD_SET: case SYS_CLIPBOARD_GET: return clipboard(nr, a0, a1);
    case SYS_DISPLAY_MODES: return display_modes(a0, (int)a1);
    case SYS_DISPLAY_SET: return display_set((uint32_t)a0, (uint32_t)a1);
    case SYS_WIN_LIST: case SYS_WIN_ACTIVATE: case SYS_WIN_MINIMIZE: case SYS_WIN_CLOSE_REQ: case SYS_WIN_WORK_AREA:
    case SYS_SCREEN_GRAB:
        return priv_calls(p, nr, a0, a1);
    }
    return -NTOS_ENOSYS;
}

void gfx_proc_exit(struct proc *p)
{
    if (!wm) return;
    mutex_lock(&wm_mx);
    for (int i = 0; i < MAX_KWIN; i++)
        if (kw[i].id && kw[i].owner == p) destroy_locked(&kw[i]);
    mutex_unlock(&wm_mx);
    comp_kick();
}

/* ---- live display mode change (display.h drivers) ------------------------------------------------------------ */
static int display_set(uint32_t w, uint32_t h)
{
    const struct display_drv *d = display_get();
    if (!d) return -NTOS_ENODEV;
    struct ntos_display_mode m[NTOS_DISPLAY_MODES_MAX];
    int n = d->modes(m, NTOS_DISPLAY_MODES_MAX), ok = 0;
    for (int i = 0; i < n; i++) if (m[i].width == w && m[i].height == h) ok = 1;
    if (!ok) return -NTOS_EINVAL;
    mutex_lock(&wm_mx);
    if (w == (uint32_t)screen.width && h == (uint32_t)screen.height) { mutex_unlock(&wm_mx); return 0; }
    size_t pages = ((size_t)w * h * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    paddr_t p = pmm_alloc_contig(pages, 1, 0);                     /* the new back buffer first: no half switch */
    if (!p) { mutex_unlock(&wm_mx); return -NTOS_ENOMEM; }
    struct ntos_framebuffer nf;
    int r = d->set(w, h, &nf);
    if (r < 0) { pmm_free(p, pages); mutex_unlock(&wm_mx); return r; }
    fb_init(&nf);
    fb_set_update(d->update);
    size_t old_pages = ((size_t)screen.width * screen.height * 4 + PAGE_SIZE - 1) / PAGE_SIZE;
    paddr_t old = V2P(screen.pixels);
    memset(P2V(p), 0, pages * PAGE_SIZE);
    screen.pixels = P2V(p);
    screen.width = (int32_t)w; screen.height = (int32_t)h; screen.stride = (int32_t)w;
    pmm_free(old, old_pages);
    input_set_screen((int)w, (int)h);
    if (wm) wm_screen_changed(wm);
    else { struct ntos_rect all = { 0, 0, (int32_t)w, (int32_t)h }; present_rect(&all); }
    mutex_unlock(&wm_mx);
    kprintf("NTOS: display: %ux%u (%s)\n", w, h, d->name);
    comp_kick();
    return 0;
}

static int64_t display_modes(uint64_t uout, int max)
{
    const struct display_drv *d = display_get();
    if (!d) return -NTOS_ENODEV;
    struct ntos_display_mode m[NTOS_DISPLAY_MODES_MAX];
    if (max > NTOS_DISPLAY_MODES_MAX) max = NTOS_DISPLAY_MODES_MAX;
    if (max < 0) return -NTOS_EINVAL;
    int n = d->modes(m, max);
    if (n > 0 && copy_to_user((void *)uout, m, (size_t)n * sizeof m[0])) return -NTOS_EFAULT;
    return n;
}

/* the boot stages drive the splash progress bar (overrides the weak default in main.c) */
void kernel_stage_hook(const char *stage, unsigned permille) { gfx_stage(stage, permille); }
