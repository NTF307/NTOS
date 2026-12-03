/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"

/* ------------------------------------------------------------ surfaces */
int host_surface_alloc(struct ntos_surface *s, int w, int h)
{
    s->pixels = calloc((size_t)w * h, 4);
    s->width = w; s->height = h; s->stride = w; s->reserved = 0;
    return s->pixels ? 0 : -1;
}
void host_surface_free(struct ntos_surface *s) { free(s->pixels); s->pixels = NULL; }

/* ------------------------------------------------------------ screenshots */
static uint32_t crc_table[256];
static void crc_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = c & 1 ? 3988292384u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) crc = crc_table[(crc ^ p[i]) & 255] ^ (crc >> 8);
    return crc;
}
static void put32be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t b[4];
    put32be(b, len); fwrite(b, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (len) fwrite(data, 1, len, f);
    uint32_t c = crc_update(4294967295u, (const uint8_t *)type, 4);
    if (len) c = crc_update(c, data, len);
    put32be(b, ~c); fwrite(b, 1, 4, f);
}

static int save_png(const struct ntos_surface *s, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    crc_init();
    size_t rb = (size_t)s->width * 3 + 1, raw_len = rb * s->height;
    uint8_t *raw = malloc(raw_len);
    for (int y = 0; y < s->height; y++) {
        uint8_t *o = raw + y * rb;
        *o++ = 0;
        for (int x = 0; x < s->width; x++) {
            uint32_t p = s->pixels[(size_t)y * s->stride + x];
            *o++ = p >> 16; *o++ = p >> 8; *o++ = p;
        }
    }
    size_t nblk = (raw_len + 65534) / 65535;
    uint8_t *z = malloc(raw_len + nblk * 5 + 6);
    size_t zn = 0;
    z[zn++] = 0x78; z[zn++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw_len; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    for (size_t off = 0; off < raw_len; off += 65535) {
        size_t n = raw_len - off < 65535 ? raw_len - off : 65535;
        z[zn++] = off + n >= raw_len;
        z[zn++] = n; z[zn++] = n >> 8; z[zn++] = ~n; z[zn++] = ~n >> 8;
        memcpy(z + zn, raw + off, n); zn += n;
    }
    put32be(z + zn, b << 16 | a); zn += 4;
    uint8_t ihdr[13];
    put32be(ihdr, s->width); put32be(ihdr + 4, s->height);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, (uint32_t)zn);
    chunk(f, "IEND", NULL, 0);
    fclose(f); free(raw); free(z);
    return 0;
}

static int save_bmp(const struct ntos_surface *s, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t sz = 54 + s->width * s->height * 4;
    uint8_t h[54] = { 'B', 'M' };
    memcpy(h + 2, &sz, 4);
    uint32_t off = 54, hs = 40, pl = 1 | 32 << 16;
    int32_t w = s->width, hh = -s->height;
    memcpy(h + 10, &off, 4); memcpy(h + 14, &hs, 4); memcpy(h + 18, &w, 4);
    memcpy(h + 22, &hh, 4); memcpy(h + 26, &pl, 4);
    fwrite(h, 1, 54, f);
    for (int y = 0; y < s->height; y++) fwrite(s->pixels + (size_t)y * s->stride, 4, s->width, f);
    fclose(f);
    return 0;
}

int host_save_image(const struct ntos_surface *s, const char *path)
{
    size_t n = strlen(path);
    if (n > 4 && !_stricmp(path + n - 4, ".bmp")) return save_bmp(s, path);
    return save_png(s, path);
}

/* ------------------------------------------------------------ window */
static HWND g_hwnd;
static int g_w, g_h, g_quit;
static struct ntos_surface g_last;       /* pointer to last presented surface */
static struct ntos_event g_q[256];
static int g_qh, g_qt;
static int g_mx, g_my;

static void push(const struct ntos_event *e)
{
    int n = (g_qt + 1) & 255;
    if (n != g_qh) { g_q[g_qt] = *e; g_qt = n; }
}

static uint16_t mods_now(void)
{
    uint16_t m = 0;
    if (GetKeyState(VK_SHIFT) < 0) m |= NTOS_MOD_SHIFT;
    if (GetKeyState(VK_CONTROL) < 0) m |= NTOS_MOD_CTRL;
    if (GetKeyState(VK_MENU) < 0) m |= NTOS_MOD_ALT;
    if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) m |= NTOS_MOD_SUPER;
    return m;
}

static uint32_t vk_to_hid(WPARAM vk)
{
    if (vk >= 'A' && vk <= 'Z') return 0x04 + (uint32_t)(vk - 'A');
    if (vk >= '1' && vk <= '9') return 0x1E + (uint32_t)(vk - '1');
    if (vk == '0') return 0x27;
    if (vk >= VK_F1 && vk <= VK_F12) return 0x3A + (uint32_t)(vk - VK_F1);
    switch (vk) {
    case VK_RETURN: return 0x28; case VK_ESCAPE: return 0x29; case VK_BACK: return 0x2A;
    case VK_TAB: return 0x2B; case VK_SPACE: return 0x2C; case VK_DELETE: return 0x4C;
    case VK_HOME: return 0x4A; case VK_END: return 0x4D; case VK_PRIOR: return 0x4B; case VK_NEXT: return 0x4E;
    case VK_RIGHT: return 0x4F; case VK_LEFT: return 0x50; case VK_DOWN: return 0x51; case VK_UP: return 0x52;
    }
    return 0;
}

static void paint(HDC dc)
{
    if (!g_last.pixels) return;
    BITMAPINFO bi = { 0 };
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = g_last.stride;
    bi.bmiHeader.biHeight = -g_last.height;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    StretchDIBits(dc, 0, 0, g_w, g_h, 0, 0, g_last.width, g_last.height, g_last.pixels, &bi,
                  DIB_RGB_COLORS, SRCCOPY);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    struct ntos_event e = { 0 };
    e.window = 1;
    switch (m) {
    case WM_CLOSE: g_quit = 1; e.type = NTOS_EV_CLOSE; push(&e); return 0;
    case WM_DESTROY: g_quit = 1; return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEMOVE:
        g_mx = (short)LOWORD(lp); g_my = (short)HIWORD(lp);
        e.type = NTOS_EV_MOUSE_MOVE; e.x = g_mx; e.y = g_my; e.mods = mods_now(); push(&e);
        return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: {
        bool down = m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN;
        e.type = down ? NTOS_EV_MOUSE_DOWN : NTOS_EV_MOUSE_UP;
        e.button = (m == WM_LBUTTONDOWN || m == WM_LBUTTONUP) ? NTOS_BTN_LEFT :
                   (m == WM_RBUTTONDOWN || m == WM_RBUTTONUP) ? NTOS_BTN_RIGHT : NTOS_BTN_MIDDLE;
        e.x = (short)LOWORD(lp); e.y = (short)HIWORD(lp); e.mods = mods_now();
        if (down) SetCapture(h); else ReleaseCapture();
        push(&e);
        return 0;
    }
    case WM_MOUSEWHEEL:
        e.type = NTOS_EV_MOUSE_WHEEL; e.wheel = (GET_WHEEL_DELTA_WPARAM(wp) > 0) ? 1 : -1;
        e.x = g_mx; e.y = g_my; push(&e);
        return 0;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        e.type = (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) ? NTOS_EV_KEY_DOWN : NTOS_EV_KEY_UP;
        e.key = vk_to_hid(wp); e.mods = mods_now();
        if (e.key) push(&e);
        return m == WM_SYSKEYDOWN || m == WM_SYSKEYUP ? DefWindowProcA(h, m, wp, lp) : 0;
    case WM_CHAR:
        if (wp >= 32 && wp != 127) {
            e.type = NTOS_EV_KEY_DOWN; e.codepoint = (uint32_t)wp; e.mods = mods_now(); push(&e);
        }
        return 0;
    case WM_SETFOCUS: case WM_KILLFOCUS:
        e.type = NTOS_EV_FOCUS; e.button = m == WM_SETFOCUS; push(&e);
        return 0;
    }
    return DefWindowProcA(h, m, wp, lp);
}

int host_window_open(int w, int h, const char *title)
{
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "NtosHostWindow";
    RegisterClassA(&wc);
    RECT r = { 0, 0, w, h };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    g_hwnd = CreateWindowA(wc.lpszClassName, title, style, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd) return -1;
    g_w = w; g_h = h; g_quit = 0;
    ShowWindow(g_hwnd, SW_SHOW);
    return 0;
}

void host_window_close(void) { if (g_hwnd) DestroyWindow(g_hwnd); g_hwnd = NULL; }

int host_poll(struct ntos_event *ev)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    if (g_qh == g_qt) return 0;
    *ev = g_q[g_qh]; g_qh = (g_qh + 1) & 255;
    return 1;
}

void host_present(const struct ntos_surface *s)
{
    g_last = *s;
    if (!g_hwnd) return;
    HDC dc = GetDC(g_hwnd);
    paint(dc);
    ReleaseDC(g_hwnd, dc);
}

void host_sleep_ms(int ms) { Sleep((DWORD)ms); }
int host_quit_requested(void) { return g_quit; }

double host_time_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e6 / (double)f.QuadPart;
}
