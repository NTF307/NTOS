/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PS/2 (i8042) keyboard and mouse. The keyboard is switched to scan code set 2
 * with the controller's set-1 translation off, then decoded to USB HID usage
 * IDs. The mouse is an IntelliMouse (wheel) when the device accepts the
 * 200/100/80 sample-rate sequence, else a plain 3-byte mouse. */
#include "proc.h"
#include "input.h"
#include "keymap.h"

#define P_DATA 0x60
#define P_CMD  0x64

/* ---- event queue --------------------------------------------------------------------------------- */
#define QLEN 1024                                   /* typed paste from a hypervisor arrives in bursts */
static struct ntos_event queue[QLEN];
static uint32_t qhead, qtail;
static struct waitq qwait = WAITQ_INIT;

static void (*notify)(void);
static volatile uint64_t last_input;                /* time_ms() of the last posted event (SYS_INPUT_IDLE) */
void input_set_notify(void (*fn)(void)) { notify = fn; }

void input_post(const struct ntos_event *ev)
{
    last_input = time_ms();
    spin_lock(&qwait.lock);
    if (((qhead + 1) % QLEN) != qtail) {                  /* full: drop the newest */
        queue[qhead] = *ev;
        qhead = (qhead + 1) % QLEN;
    }
    waitq_wake_one(&qwait);
    spin_unlock(&qwait.lock);
    if (notify) notify();
}

void input_touch(void) { last_input = time_ms(); }
uint64_t input_idle_ms(void) { uint64_t now = time_ms(), l = last_input; return now > l ? now - l : 0; }

int input_get(struct ntos_event *ev, int wait)
{
    spin_lock(&qwait.lock);
    while (qhead == qtail) {
        if (!wait) { spin_unlock(&qwait.lock); return 0; }
        waitq_wait(&qwait);
    }
    *ev = queue[qtail];
    qtail = (qtail + 1) % QLEN;
    spin_unlock(&qwait.lock);
    return 1;
}

/* ---- layout ------------------------------------------------------------------------------------------------ */
static int cur_layout;                                /* index into kernel/keymap.c; 0 = us */
static int keylog;                                    /* keylog=1 on the command line: every typed character goes to the log (qemutest) */
static uint8_t dead_key;                              /* pending dead key (KM_DEAD_*) */
static ntos_spinlock src_lock = SPINLOCK_INIT;        /* PS/2 IRQ vs USB thread vs the layout syscall: mods/pointer/layout state */

const char *input_layout_name(void) { return keymap_name(cur_layout); }

int input_set_layout(const char *name)
{
    int i = keymap_find(name);
    if (i < 0) return -1;
    spin_lock(&src_lock);
    cur_layout = i;
    dead_key = 0;
    spin_unlock(&src_lock);
    return 0;
}

/* ---- scan code set 2 -> HID usage ---------------------------------------------------------------------- */
static const uint8_t set2[0x85] = {
    [0x01] = 0x42, [0x03] = 0x3E, [0x04] = 0x3C, [0x05] = 0x3A, [0x06] = 0x3B, [0x07] = 0x45, [0x09] = 0x43,
    [0x0A] = 0x41, [0x0B] = 0x3F, [0x0C] = 0x3D, [0x0D] = 0x2B, [0x0E] = 0x35, [0x11] = 0xE2, [0x12] = 0xE1,
    [0x14] = 0xE0, [0x15] = 0x14, [0x16] = 0x1E, [0x1A] = 0x1D, [0x1B] = 0x16, [0x1C] = 0x04, [0x1D] = 0x1A,
    [0x1E] = 0x1F, [0x21] = 0x06, [0x22] = 0x1B, [0x23] = 0x07, [0x24] = 0x08, [0x25] = 0x21, [0x26] = 0x20,
    [0x29] = 0x2C, [0x2A] = 0x19, [0x2B] = 0x09, [0x2C] = 0x17, [0x2D] = 0x15, [0x2E] = 0x22, [0x31] = 0x11,
    [0x32] = 0x05, [0x33] = 0x0B, [0x34] = 0x0A, [0x35] = 0x1C, [0x36] = 0x23, [0x3A] = 0x10, [0x3B] = 0x0D,
    [0x3C] = 0x18, [0x3D] = 0x24, [0x3E] = 0x25, [0x41] = 0x36, [0x42] = 0x0E, [0x43] = 0x0C, [0x44] = 0x12,
    [0x45] = 0x27, [0x46] = 0x26, [0x49] = 0x37, [0x4A] = 0x38, [0x4B] = 0x0F, [0x4C] = 0x33, [0x4D] = 0x13,
    [0x4E] = 0x2D, [0x52] = 0x34, [0x54] = 0x2F, [0x55] = 0x2E, [0x58] = 0x39, [0x59] = 0xE5, [0x5A] = 0x28,
    [0x5B] = 0x30, [0x5D] = 0x31, [0x61] = 0x64, [0x66] = 0x2A, [0x69] = 0x59, [0x6B] = 0x5C, [0x6C] = 0x5F, [0x70] = 0x62,
    [0x71] = 0x63, [0x72] = 0x5A, [0x73] = 0x5D, [0x74] = 0x5E, [0x75] = 0x60, [0x76] = 0x29, [0x77] = 0x53,
    [0x78] = 0x44, [0x79] = 0x57, [0x7A] = 0x5B, [0x7B] = 0x56, [0x7C] = 0x55, [0x7D] = 0x61, [0x7E] = 0x47,
    [0x83] = 0x40, [0x84] = 0x46,   /* 0x84: Alt+Print Screen (sent as SysRq while Alt is down) */
};
static const uint8_t set2_e0[0x80] = {
    [0x11] = 0xE6, [0x14] = 0xE4, [0x1F] = 0xE3, [0x27] = 0xE7, [0x4A] = 0x54, [0x5A] = 0x58, [0x69] = 0x4D,
    [0x6B] = 0x50, [0x6C] = 0x4A, [0x70] = 0x49, [0x71] = 0x4C, [0x72] = 0x51, [0x74] = 0x4F, [0x75] = 0x52,
    [0x7A] = 0x4E, [0x7D] = 0x4B, [0x7C] = 0x46,   /* 0x7C: Print Screen (its E0 12 fake shift is ignored) */
    /* multimedia keys (laptops, media keyboards): mute, volume, transport (NTOS_KEY_* in include/ntos/gfx.h) */
    [0x23] = 0x7F, [0x32] = 0x80, [0x21] = 0x81, [0x34] = 0xE8, [0x3B] = 0xE9, [0x15] = 0xEA, [0x4D] = 0xEB,
    [0x5E] = 0x66, [0x5F] = 0xEC,                 /* power and sleep (NTOS_KEY_POWER / NTOS_KEY_SLEEP) */
};

static uint16_t kmods;
static int caps;
static int sc_e0, sc_break, sc_skip;
static int scr_w = 1024, scr_h = 768;
static int mx, my;                                    /* pointer position (also used by the mouse code below) */

/* a live display mode change: the pointer range follows, and the pointer stays on screen */
void input_set_screen(int w, int h)
{
    spin_lock(&src_lock);
    scr_w = w; scr_h = h;
    if (mx >= w) mx = w - 1;
    if (my >= h) my = h - 1;
    spin_unlock(&src_lock);
}

static void key_event(uint8_t usage, int down)
{
    uint16_t bit = 0;
    if (down && usage >= 0x7F && usage <= 0x81) audio_media_key(usage);   /* volume keys: global, still passed on */
    switch (usage) {
    case 0xE0: case 0xE4: bit = NTOS_MOD_CTRL; break;
    case 0xE1: case 0xE5: bit = NTOS_MOD_SHIFT; break;
    case 0xE2: case 0xE6: bit = NTOS_MOD_ALT; break;
    case 0xE3: case 0xE7: bit = NTOS_MOD_SUPER; break;
    }
    static uint8_t mod_down[8];                       /* left+right of the same modifier */
    if (usage >= 0xE0 && usage <= 0xE7) {
        mod_down[usage - 0xE0] = (uint8_t)down;
        kmods &= (uint16_t)~bit;
        for (int i = 0; i < 8; i++) {
            uint16_t b = i % 4 == 0 ? NTOS_MOD_CTRL : i % 4 == 1 ? NTOS_MOD_SHIFT : i % 4 == 2 ? NTOS_MOD_ALT : NTOS_MOD_SUPER;
            if (mod_down[i] && b == bit) kmods |= bit;
        }
    }
    if (usage == 0x39 && down) caps = !caps;
    int altgr = mod_down[6] && keymap_has_altgr(cur_layout);       /* right Alt on a layout that has a third level */
    if (altgr && !mod_down[2]) kmods &= (uint16_t)~NTOS_MOD_ALT;   /* ... is not an Alt for shortcuts */
    struct ntos_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = down ? NTOS_EV_KEY_DOWN : NTOS_EV_KEY_UP;
    ev.key = usage;
    ev.mods = kmods;
    uint32_t cps[2] = { 0, 0 };
    int ncp = 1;
    if (down && usage < KBD_USAGES && !(kmods & (NTOS_MOD_ALT | NTOS_MOD_SUPER)))
    {
        uint8_t k = usage;
        ncp = keymap_translate(&dead_key, cur_layout, usage, (kmods & NTOS_MOD_SHIFT) != 0, (kmods & NTOS_MOD_CTRL) != 0, altgr, caps, &k, cps);
        ev.key = k;
    }
    if (ncp == 2) {                                       /* an accent that did not combine: it comes first, as its own event */
        struct ntos_event first = ev;
        first.key = 0; first.codepoint = cps[0];
        if (keylog) kprintf("NTOS: keylog U+%04X key=00\n", (unsigned)cps[0]);
        input_post(&first);
        cps[0] = cps[1];
    }
    ev.codepoint = ncp ? cps[0] : 0;                      /* a dead key is still a key event, without a character */
    if (keylog && ev.codepoint && down) kprintf("NTOS: keylog U+%04X key=%02X\n", (unsigned)ev.codepoint, ev.key);
    input_post(&ev);
}

static void kbd_byte(uint8_t b)
{
    if (sc_skip) { sc_skip--; return; }
    if (b == 0xE0) { sc_e0 = 1; return; }
    if (b == 0xE1) { sc_skip = 7; return; }              /* Pause: ignore the whole sequence */
    if (b == 0xF0) { sc_break = 1; return; }
    if (b == 0xFA || b == 0xAA || b == 0xFE || b == 0x00) { sc_e0 = sc_break = 0; return; }
    uint8_t usage = 0;
    if (sc_e0) { if (b < sizeof set2_e0) usage = set2_e0[b]; }
    else if (b < sizeof set2) usage = set2[b];
    int down = !sc_break;
    sc_e0 = sc_break = 0;
    if (usage) input_key(usage, down);
}

/* ---- mouse ------------------------------------------------------------------------------------------------ */
static int mouse_id, mouse_n, mouse_accel = 1;
static int m_speed = 5, m_left, m_natural, m_abs, rem_x, rem_y;   /* SYS_INPUT_CONFIG; m_abs: a position, not a motion */
static int m_dbl = NTOS_DBLCLICK_DEFAULT;

int input_config(const struct ntos_input_config *set, struct ntos_input_config *get)
{
    if (set && (set->speed < 1 || set->speed > 10)) return -NTOS_EINVAL;
    if (set && set->dblclick_ms && (set->dblclick_ms < NTOS_DBLCLICK_MIN || set->dblclick_ms > NTOS_DBLCLICK_MAX)) return -NTOS_EINVAL;
    spin_lock(&src_lock);
    if (set) {
        m_speed = set->speed; mouse_accel = set->accel ? 1 : 0; m_left = set->left_handed ? 1 : 0;
        m_natural = set->natural_scroll ? 1 : 0; rem_x = rem_y = 0;
        if (set->dblclick_ms) m_dbl = set->dblclick_ms;                       /* 0: older callers leave it alone */
    }
    if (get) {
        memset(get, 0, sizeof *get);
        get->speed = (uint8_t)m_speed; get->accel = (uint8_t)mouse_accel; get->left_handed = (uint8_t)m_left;
        get->natural_scroll = (uint8_t)m_natural;
        get->dblclick_ms = (uint16_t)m_dbl;
    }
    spin_unlock(&src_lock);
    if (set) kprintf("NTOS: input: mouse speed=%d accel=%d left-handed=%d natural-scroll=%d double-click=%dms\n", m_speed, mouse_accel, m_left, m_natural, m_dbl);
    return 0;
}

int input_dblclick_ms(void) { return m_dbl; }

/* speed 1..10 as a multiplier in eighths (5 = 1:1); the remainder carries over so slow moves are not lost */
static int scale(int d, int *rem)
{
    static const uint8_t mul[11] = { 8, 2, 3, 4, 6, 8, 10, 12, 15, 18, 22 };
    int v = d * mul[m_speed] + *rem;
    int o = v / 8;
    *rem = v - o * 8;
    return o;
}

/* Pointer acceleration: slow moves stay 1:1 (precision), fast flicks cover distance: d + d*d/16. */
static int accel(int d)
{
    int m = d < 0 ? -d : d;
    m += m * m / 16;
    return d < 0 ? -m : m;
}
static uint8_t mpkt[4], mbtn;

static void mouse_report(int dx, int dy, uint8_t now, uint8_t prev, int wheel);

static void mouse_byte(uint8_t b)
{
    if (mouse_n == 0 && !(b & 8)) return;                 /* out of sync */
    mpkt[mouse_n++] = b;
    if (mouse_n < (mouse_id >= 3 ? 4 : 3)) return;
    mouse_n = 0;
    int dx = mpkt[1], dy = mpkt[2], wheel = 0;
    if (mpkt[0] & 0x10) dx -= 256;
    if (mpkt[0] & 0x20) dy -= 256;
    if (mouse_id >= 3) { wheel = mpkt[3] & 15; if (wheel & 8) wheel -= 16; }
    uint8_t now = mpkt[0] & 7;
    if (mouse_id == 4) now |= (uint8_t)((mpkt[3] >> 1) & 0x18);          /* Explorer: buttons 4 (back), 5 (forward) */
    spin_lock(&src_lock);
    mouse_report(dx, dy, now, mbtn, wheel);
    spin_unlock(&src_lock);
    mbtn = now;
}

/* Exported for other input sources (USB HID). Same decoding as PS/2. */
void input_key(uint8_t usage, int down)
{
    spin_lock(&src_lock);
    key_event(usage, down);
    spin_unlock(&src_lock);
}

void input_mouse_rel(int dx, int dy, uint8_t buttons_now, uint8_t buttons_prev, int wheel)
{
    spin_lock(&src_lock);
    mouse_report(dx, -dy, buttons_now, buttons_prev, -wheel);   /* USB: +y is down, +wheel is up */
    spin_unlock(&src_lock);
}

/* Absolute pointer (USB tablet): x, y are 0..0xFFFF across the screen; buttons and wheel as for input_mouse_rel. */
void input_mouse_abs(int x16, int y16, uint8_t buttons_now, uint8_t buttons_prev, int wheel)
{
    spin_lock(&src_lock);
    int x = (int)((uint64_t)(unsigned)x16 * (uint64_t)scr_w / 0x10000u);
    int y = (int)((uint64_t)(unsigned)y16 * (uint64_t)scr_h / 0x10000u);
    m_abs = 1;                                                    /* a position is not a motion: no acceleration */
    mouse_report(x - mx, my - y, buttons_now, buttons_prev, -wheel);
    m_abs = 0;
    spin_unlock(&src_lock);
}

/* dy and wheel in PS/2 sense: +dy up, +wheel down. buttons: bit0 left, bit1 right, bit2 middle, bit3 back, bit4 forward. */
static void mouse_report(int dx, int dy, uint8_t now, uint8_t prev, int wheel)
{
    if (!m_abs) {
        if (mouse_accel) { dx = accel(dx); dy = accel(dy); }
        if (m_speed != 5) { dx = scale(dx, &rem_x); dy = scale(dy, &rem_y); }
    }
    if (m_left) {                                                 /* swap primary and secondary */
        now = (uint8_t)((now & ~3u) | ((now & 1) << 1) | ((now >> 1) & 1));
        prev = (uint8_t)((prev & ~3u) | ((prev & 1) << 1) | ((prev >> 1) & 1));
    }
    if (m_natural) wheel = -wheel;
    mx += dx; my -= dy;
    if (mx < 0) mx = 0;
    if (my < 0) my = 0;
    if (mx >= scr_w) mx = scr_w - 1;
    if (my >= scr_h) my = scr_h - 1;
    struct ntos_event ev;
    memset(&ev, 0, sizeof ev);
    ev.mods = kmods;
    ev.x = mx; ev.y = my;
    if (dx || dy) { ev.type = NTOS_EV_MOUSE_MOVE; input_post(&ev); }
    uint8_t diff = (uint8_t)((now ^ prev) & 0x1F);
    static const uint8_t btn_id[5] = { NTOS_BTN_LEFT, NTOS_BTN_RIGHT, NTOS_BTN_MIDDLE, NTOS_BTN_BACK, NTOS_BTN_FORWARD };
    for (int i = 0; i < 5; i++)
        if (diff & (1 << i)) {
            ev.type = (now & (1 << i)) ? NTOS_EV_MOUSE_DOWN : NTOS_EV_MOUSE_UP;
            ev.button = btn_id[i];
            input_post(&ev);
        }
    if (wheel) { ev.type = NTOS_EV_MOUSE_WHEEL; ev.button = 0; ev.wheel = (int8_t)-wheel; input_post(&ev); }
}

/* ---- VMware absolute pointer ("vmmouse", the VMware backdoor I/O port) ----------------------------------------
 * Under VMware (and QEMU's vmport) the PS/2 mouse can be switched to absolute mode: the host then puts pointer
 * packets in a queue read through the backdoor port, and the PS/2 aux byte only signals that the queue changed.
 * The pointer follows the host cursor without being captured. Protocol constants are the documented ones. */
#define VMB_MAGIC   0x564D5868u          /* "VMXh" */
#define VMB_PORT    0x5658
#define VMB_GETVERSION 10
#define VMM_DATA    39
#define VMM_STATUS  40
#define VMM_COMMAND 41
#define VMM_ENABLE        0x45414552u
#define VMM_DISABLE       0x000000F5u
#define VMM_REQ_ABSOLUTE  0x53424152u
#define VMM_VERSION_ID    0x3442554Au
#define VMM_ERROR         0xFFFF0000u
#define VMM_RELATIVE      0x00010000u
static int vmmouse;                       /* 1 = absolute packets come from the backdoor */

struct vmb { uint32_t a, b, c, d; };
static void vmb_call(uint32_t cmd, uint32_t arg, struct vmb *r)
{
    uint32_t a = VMB_MAGIC, b = arg, c = cmd, d = VMB_PORT;
    __asm__ volatile("inl %%dx, %%eax" : "+a"(a), "+b"(b), "+c"(c), "+d"(d) :: "memory");
    r->a = a; r->b = b; r->c = c; r->d = d;
}

static int vmmouse_enable(void)
{
    struct vmb r;
    vmb_call(VMB_GETVERSION, ~VMB_MAGIC, &r);
    if (r.b != VMB_MAGIC || r.a == 0xFFFFFFFFu) return 0;          /* no backdoor: not VMware/vmport */
    vmb_call(VMM_COMMAND, VMM_ENABLE, &r);
    vmb_call(VMM_STATUS, 0, &r);
    if ((r.a & VMM_ERROR) == VMM_ERROR || (r.a & 0xFFFF) == 0) return 0;
    vmb_call(VMM_DATA, 1, &r);
    if (r.a != VMM_VERSION_ID) { vmb_call(VMM_COMMAND, VMM_DISABLE, &r); return 0; }
    vmb_call(VMM_COMMAND, VMM_REQ_ABSOLUTE, &r);
    return 1;
}

static void vmmouse_poll(void)
{
    static int seen;
    for (int n = 0; n < 16; n++) {
        struct vmb r;
        vmb_call(VMM_STATUS, 0, &r);
        if ((r.a & VMM_ERROR) == VMM_ERROR) {                       /* host reset the device: re-arm */
            vmb_call(VMM_COMMAND, VMM_DISABLE, &r);
            vmmouse = vmmouse_enable();
            return;
        }
        if ((r.a & 0xFFFF) < 4) return;
        vmb_call(VMM_DATA, 4, &r);
        uint8_t now = (uint8_t)(((r.a & 0x20) ? 1 : 0) | ((r.a & 0x10) ? 2 : 0) | ((r.a & 0x08) ? 4 : 0));
        int wheel = (int8_t)(uint8_t)r.d;                             /* +: towards the user (PS/2 sense) */
        spin_lock(&src_lock);
        if (r.a & VMM_RELATIVE) {
            mouse_report((int32_t)r.b, -(int32_t)r.c, now, mbtn, wheel);
        } else {                                                      /* 0..0xFFFF across the screen */
            int x = (int)((uint64_t)(r.b & 0xFFFF) * (uint64_t)scr_w / 0x10000u);
            int y = (int)((uint64_t)(r.c & 0xFFFF) * (uint64_t)scr_h / 0x10000u);
            m_abs = 1;
            mouse_report(x - mx, my - y, now, mbtn, wheel);           /* PS/2 sense: +dy is up */
            m_abs = 0;
        }
        spin_unlock(&src_lock);
        mbtn = now;
        if (!seen) { seen = 1; kprintf("NTOS: input: vmmouse input seen\n"); }
    }
}

/* ---- controller ---------------------------------------------------------------------------------------------- */
static void irq_handler(void *ctx)
{
    (void)ctx;
    for (int n = 0; n < 32; n++) {
        uint8_t st = inb(P_CMD);
        if (!(st & 1)) break;
        uint8_t b = inb(P_DATA);
        random_add_entropy(((uint64_t)b << 8) | st);
        if (!(st & 0x20)) kbd_byte(b);
        else if (vmmouse) vmmouse_poll();             /* the aux byte is only a doorbell in absolute mode */
        else mouse_byte(b);
    }
}

static int wait_in(void)
{
    for (int i = 0; i < 100000; i++) { if (!(inb(P_CMD) & 2)) return 1; udelay(2); }
    return 0;
}
static int wait_out(void)
{
    for (int i = 0; i < 100000; i++) { if (inb(P_CMD) & 1) return 1; udelay(2); }
    return 0;
}
static int rd(void) { return wait_out() ? inb(P_DATA) : -1; }
static void wr_cmd(uint8_t c) { wait_in(); outb(P_CMD, c); }
static void wr_data(uint8_t d) { wait_in(); outb(P_DATA, d); }
static int dev_send(int mouse, uint8_t b)               /* returns the device's reply byte after an ACK */
{
    for (int tries = 0; tries < 3; tries++) {
        if (mouse) wr_cmd(0xD4);
        wr_data(b);
        int r = rd();
        if (r == 0xFA) return 0;
        if (r != 0xFE) return -1;
    }
    return -1;
}

int input_init(void)
{
    keylog = cmdline_get("keylog") != 0;
    {   const char *ln = cmdline_get("layout");            /* layout=de etc.; Settings changes it later */
        if (ln && input_set_layout(ln)) kprintf("NTOS: input: unknown layout '%.8s'\r\n", ln);
    }
    mx = scr_w / 2; my = scr_h / 2;
    {   const char *ma = cmdline_get("mouseaccel");
        if (ma && ma[0] == '0') mouse_accel = 0;
    }
    uint32_t w, h;
    if (fb_size(&w, &h)) { scr_w = (int)w; scr_h = (int)h; mx = scr_w / 2; my = scr_h / 2; }

    wr_cmd(0xAD); wr_cmd(0xA7);                           /* both ports off */
    for (int i = 0; i < 64 && (inb(P_CMD) & 1); i++) inb(P_DATA);
    wr_cmd(0x20);
    int cfg = rd();
    if (cfg < 0) { kprintf("NTOS: input: no PS/2 controller\n"); return -1; }
    cfg &= ~(1 | 2 | 0x40);                               /* no IRQs yet, no set-1 translation */
    wr_cmd(0x60); wr_data((uint8_t)cfg);
    wr_cmd(0xAA);
    int st = rd();
    if (st != 0x55) { kprintf("NTOS: input: controller self-test returned %x\n", st); return -1; }
    wr_cmd(0x60); wr_data((uint8_t)cfg);                  /* the self-test may reset the config byte */

    wr_cmd(0xAB);
    if (rd() != 0) { kprintf("NTOS: input: keyboard port test failed\n"); return -1; }
    wr_cmd(0xAE);
    int kbd = 0;
    if (dev_send(0, 0xFF) == 0) {                         /* reset: ACK, then self-test result 0xAA */
        int bat = rd();
        kbd = bat == 0xAA;
    }
    if (kbd && dev_send(0, 0xF0) == 0 && dev_send(0, 0x02) == 0) { /* select scan code set 2 */ }
    if (kbd && dev_send(0, 0xF4) != 0) kbd = 0;           /* enable scanning */

    int mouse = 0;
    wr_cmd(0xA8);
    wr_cmd(0x20);
    int c2 = rd();
    if (c2 >= 0 && !(c2 & 0x20)) {                        /* second port exists */
        if (dev_send(1, 0xFF) == 0) {
            rd(); rd();                                   /* 0xAA, device id 0 */
            static const uint8_t magic[] = { 200, 100, 80 };
            for (int i = 0; i < 3; i++) { dev_send(1, 0xF3); dev_send(1, magic[i]); }
            dev_send(1, 0xF2);
            int id = rd(), id2 = rd();
            (void)id2;
            mouse_id = id == 3 ? 3 : 0;
            if (id == 3) {                                /* IntelliMouse Explorer: 5 buttons (back, forward) */
                static const uint8_t magic5[] = { 200, 200, 80 };
                for (int i = 0; i < 3; i++) { dev_send(1, 0xF3); dev_send(1, magic5[i]); }
                dev_send(1, 0xF2);
                int e = rd(), e2 = rd();
                (void)e2;
                if (e == 4) mouse_id = 4;
            }
            if (id == 0 || id == 3 || mouse_id == 4) mouse = dev_send(1, 0xF4) == 0;
        }
    }
    cfg = (cfg & ~0x40) | 1 | (mouse ? 2 : 0);
    cfg &= ~((1 << 4) | (mouse ? (1 << 5) : 0));          /* keep both ports' clocks enabled */
    wr_cmd(0x60); wr_data((uint8_t)cfg);
    if (!mouse) wr_cmd(0xA7);

    if (mouse) {                                          /* VMware/vmport: absolute pointer, unless vmmouse=0 */
        const char *vm = cmdline_get("vmmouse");
        if (!(vm && vm[0] == '0')) vmmouse = vmmouse_enable();
    }
    if (kbd && irq_register_isa(1, irq_handler, 0)) kbd = 0;
    if (mouse && irq_register_isa(12, irq_handler, 0)) mouse = 0;
    for (int i = 0; i < 16 && (inb(P_CMD) & 1); i++) inb(P_DATA);
    if (!kbd) { kprintf("NTOS: input: no PS/2 keyboard\n"); return -1; }
    kprintf("NTOS: input: PS/2 keyboard (set 2, layout %s)%s\n", input_layout_name(),
            !mouse ? ", no mouse" : vmmouse ? (mouse_id == 4 ? ", VMware absolute mouse (vmmouse), 5-button" : ", VMware absolute mouse (vmmouse)") : mouse_id == 4 ? ", 5-button mouse with wheel" : mouse_id == 3 ? ", mouse with wheel" : ", mouse");
    return 0;
}
