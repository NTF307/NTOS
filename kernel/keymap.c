/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "keymap.h"

#define EURO 0x90                                          /* stored as one byte, returned as U+20AC */
#define DG KM_DEAD_GRAVE
#define DA KM_DEAD_ACUTE
#define DC KM_DEAD_CIRC
#define DD KM_DEAD_DIAER
#define DT KM_DEAD_TILDE

/* One key: usage and the four columns: plain, shift, AltGr, shift+AltGr (0 = no character). */
struct kme { uint8_t u, c[4]; };
struct kml {
    const char *name;
    const struct kme *e; uint8_t n;
    int8_t parent;                                         /* layout searched after this one's own keys, -1 = US only */
};

/* ---- US (the base for everything) -------------------------------------------------------------------- */
static uint32_t us_char(uint8_t u, int shift)
{
    static const struct { uint8_t u, n, s; } sym[] = {
        { 0x28, '\n', '\n' }, { 0x29, 27, 27 }, { 0x2A, 8, 8 }, { 0x2B, '\t', '\t' }, { 0x2C, ' ', ' ' },
        { 0x2D, '-', '_' }, { 0x2E, '=', '+' }, { 0x2F, '[', '{' }, { 0x30, ']', '}' }, { 0x31, '\\', '|' },
        { 0x33, ';', ':' }, { 0x34, '\'', '"' }, { 0x35, '`', '~' }, { 0x36, ',', '<' }, { 0x37, '.', '>' },
        { 0x38, '/', '?' }, { 0x4C, 0x7F, 0x7F }, { 0x54, '/', '/' }, { 0x55, '*', '*' }, { 0x56, '-', '-' },
        { 0x57, '+', '+' }, { 0x58, '\n', '\n' }, { 0x63, '.', '.' }, { 0x64, '\\', '|' },
    };
    if (u >= 0x04 && u <= 0x1D) return (uint32_t)((shift ? 'A' : 'a') + (u - 4));
    if (u >= 0x1E && u <= 0x27) return shift ? (uint32_t)"!@#$%^&*()"[u - 0x1E] : (u == 0x27 ? '0' : (uint32_t)('1' + (u - 0x1E)));
    if (u >= 0x59 && u <= 0x62) return u == 0x62 ? '0' : (uint32_t)('1' + (u - 0x59));
    for (unsigned i = 0; i < sizeof sym / sizeof sym[0]; i++)
        if (sym[i].u == u) return shift ? sym[i].s : sym[i].n;
    return 0;
}

/* ---- layouts: only the keys that differ ----------------------------------------------------------------- */
static const struct kme uk[] = {
    { 0x1F, { '2', '"' } }, { 0x20, { '3', 0xA3 } }, { 0x21, { '4', '$', EURO } },
    { 0x34, { '\'', '@' } }, { 0x35, { '`', 0xAC, 0xA6 } }, { 0x31, { '#', '~' } }, { 0x64, { '\\', '|' } },
    { 0x04, { 'a', 'A', 0xE1, 0xC1 } }, { 0x08, { 'e', 'E', 0xE9, 0xC9 } }, { 0x0C, { 'i', 'I', 0xED, 0xCD } },
    { 0x12, { 'o', 'O', 0xF3, 0xD3 } }, { 0x18, { 'u', 'U', 0xFA, 0xDA } },
};
static const struct kme de[] = {
    { 0x08, { 'e', 'E', EURO } }, { 0x10, { 'm', 'M', 0xB5 } }, { 0x14, { 'q', 'Q', '@' } },
    { 0x1C, { 'z', 'Z' } }, { 0x1D, { 'y', 'Y' } },
    { 0x1F, { '2', '"', 0xB2 } }, { 0x20, { '3', 0xA7, 0xB3 } }, { 0x23, { '6', '&' } }, { 0x24, { '7', '/', '{' } },
    { 0x25, { '8', '(', '[' } }, { 0x26, { '9', ')', ']' } }, { 0x27, { '0', '=', '}' } },
    { 0x2D, { 0xDF, '?', '\\' } }, { 0x2E, { DA, DG } }, { 0x2F, { 0xFC, 0xDC } }, { 0x30, { '+', '*', '~' } },
    { 0x31, { '#', '\'' } }, { 0x33, { 0xF6, 0xD6 } }, { 0x34, { 0xE4, 0xC4 } }, { 0x35, { DC, 0xB0 } },
    { 0x36, { ',', ';' } }, { 0x37, { '.', ':' } }, { 0x38, { '-', '_' } }, { 0x64, { '<', '>', '|' } },
};
static const struct kme fr[] = {
    { 0x04, { 'q', 'Q' } }, { 0x08, { 'e', 'E', EURO } }, { 0x10, { ',', '?' } }, { 0x14, { 'a', 'A' } },
    { 0x1A, { 'z', 'Z' } }, { 0x1D, { 'w', 'W' } },
    { 0x1E, { '&', '1' } }, { 0x1F, { 0xE9, '2', '~' } }, { 0x20, { '"', '3', '#' } }, { 0x21, { '\'', '4', '{' } },
    { 0x22, { '(', '5', '[' } }, { 0x23, { '-', '6', '|' } }, { 0x24, { 0xE8, '7', '`' } }, { 0x25, { '_', '8', '\\' } },
    { 0x26, { 0xE7, '9', '^' } }, { 0x27, { 0xE0, '0', '@' } },
    { 0x2D, { ')', 0xB0, ']' } }, { 0x2E, { '=', '+', '}' } }, { 0x2F, { DC, DD } }, { 0x30, { '$', 0xA3, 0xA4 } },
    { 0x31, { '*', 0xB5 } }, { 0x33, { 'm', 'M' } }, { 0x34, { 0xF9, '%' } }, { 0x35, { 0xB2 } },
    { 0x36, { ';', '.' } }, { 0x37, { ':', '/' } }, { 0x38, { '!', 0xA7 } }, { 0x64, { '<', '>' } },
};
static const struct kme es[] = {
    { 0x08, { 'e', 'E', EURO } },
    { 0x1E, { '1', '!', '|' } }, { 0x1F, { '2', '"', '@' } }, { 0x20, { '3', 0xB7, '#' } }, { 0x21, { '4', '$', '~' } },
    { 0x22, { '5', '%', EURO } }, { 0x23, { '6', '&', 0xAC } }, { 0x24, { '7', '/' } }, { 0x25, { '8', '(' } },
    { 0x26, { '9', ')' } }, { 0x27, { '0', '=' } },
    { 0x2D, { '\'', '?' } }, { 0x2E, { 0xA1, 0xBF } }, { 0x2F, { DG, DC, '[' } }, { 0x30, { '+', '*', ']' } },
    { 0x31, { 0xE7, 0xC7, '}' } }, { 0x33, { 0xF1, 0xD1 } }, { 0x34, { DA, DD, '{' } }, { 0x35, { 0xBA, 0xAA, '\\' } },
    { 0x36, { ',', ';' } }, { 0x37, { '.', ':' } }, { 0x38, { '-', '_' } }, { 0x64, { '<', '>' } },
};
static const struct kme it[] = {
    { 0x08, { 'e', 'E', EURO } },
    { 0x1F, { '2', '"' } }, { 0x20, { '3', 0xA3 } }, { 0x23, { '6', '&' } }, { 0x24, { '7', '/' } },
    { 0x25, { '8', '(' } }, { 0x26, { '9', ')' } }, { 0x27, { '0', '=' } },
    { 0x2D, { '\'', '?', '`' } }, { 0x2E, { 0xEC, '^', '~' } }, { 0x2F, { 0xE8, 0xE9, '[', '{' } }, { 0x30, { '+', '*', ']', '}' } },
    { 0x31, { 0xF9, 0xA7 } }, { 0x33, { 0xF2, 0xE7, '@' } }, { 0x34, { 0xE0, 0xB0, '#' } }, { 0x35, { '\\', '|' } },
    { 0x36, { ',', ';' } }, { 0x37, { '.', ':' } }, { 0x38, { '-', '_' } }, { 0x64, { '<', '>' } },
};
static const struct kme se[] = {
    { 0x08, { 'e', 'E', EURO } }, { 0x10, { 'm', 'M', 0xB5 } },
    { 0x1F, { '2', '"', '@' } }, { 0x20, { '3', '#', 0xA3 } }, { 0x21, { '4', 0xA4, '$' } }, { 0x22, { '5', '%', EURO } },
    { 0x23, { '6', '&' } }, { 0x24, { '7', '/', '{' } }, { 0x25, { '8', '(', '[' } }, { 0x26, { '9', ')', ']' } },
    { 0x27, { '0', '=', '}' } },
    { 0x2D, { '+', '?', '\\' } }, { 0x2E, { DA, DG } }, { 0x2F, { 0xE5, 0xC5 } }, { 0x30, { DD, DC, DT } },
    { 0x31, { '\'', '*' } }, { 0x33, { 0xF6, 0xD6 } }, { 0x34, { 0xE4, 0xC4 } }, { 0x35, { 0xA7, 0xBD } },
    { 0x36, { ',', ';' } }, { 0x37, { '.', ':' } }, { 0x38, { '-', '_' } }, { 0x64, { '<', '>', '|' } },
};
static const struct kme no[] = {                           /* Norwegian: Swedish with its own letters and a few symbols */
    { 0x2D, { '+', '?' } }, { 0x2E, { '\\', DG, DA } }, { 0x33, { 0xF8, 0xD8 } }, { 0x34, { 0xE6, 0xC6 } }, { 0x35, { '|', 0xA7 } },
};
static const struct kme dk[] = {                           /* Danish */
    { 0x2D, { '+', '?' } }, { 0x2E, { DA, DG, '|' } }, { 0x64, { '<', '>', '\\' } }, { 0x33, { 0xE6, 0xC6 } }, { 0x34, { 0xF8, 0xD8 } }, { 0x35, { 0xBD, 0xA7 } },
};

#define L(nm, arr, par) { nm, arr, (uint8_t)(sizeof arr / sizeof arr[0]), par }
static const struct kml layouts[] = {
    { "us", 0, 0, -1 },
    L("uk", uk, -1), L("de", de, -1), L("fr", fr, -1), L("es", es, -1), L("it", it, -1),
    L("se", se, -1), L("no", no, 6), L("dk", dk, 6),
};
#define NLAYOUTS ((int)(sizeof layouts / sizeof layouts[0]))

int keymap_count(void) { return NLAYOUTS; }
const char *keymap_name(int i) { return i >= 0 && i < NLAYOUTS ? layouts[i].name : 0; }
int keymap_has_altgr(int i) { return i > 0 && i < NLAYOUTS; }

int keymap_find(const char *name)
{
    if (!name) return -1;
    for (int i = 0; i < NLAYOUTS; i++) {
        const char *a = layouts[i].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && (*b == 0 || *b == ' ')) return i;
    }
    return -1;
}

uint32_t keymap_char(int idx, uint8_t u, int shift, int altgr)
{
    if (u >= KBD_USAGES) return 0;
    if (u == 0x32) u = 0x31;                               /* the ISO "#" key sits where ANSI has backslash */
    shift = shift != 0; altgr = altgr != 0;
    for (int l = idx; l > 0 && l < NLAYOUTS; l = layouts[l].parent)
        for (int i = 0; i < layouts[l].n; i++)
            if (layouts[l].e[i].u == u) {
                uint32_t c = layouts[l].e[i].c[shift | altgr << 1];
                return c == EURO ? 0x20AC : c;
            }
    uint32_t c = us_char(u, shift);
    if (altgr && idx > 0 && c > 0x20 && u < 0x54) return 0;  /* AltGr only changes printable keys; Enter, Space, the keypad stay */
    return c;
}

/* ---- dead keys ------------------------------------------------------------------------------------------------ */
static const uint8_t cg[] = { 'a', 0xE0, 'e', 0xE8, 'i', 0xEC, 'o', 0xF2, 'u', 0xF9, 'A', 0xC0, 'E', 0xC8, 'I', 0xCC, 'O', 0xD2, 'U', 0xD9 };
static const uint8_t ca[] = { 'a', 0xE1, 'e', 0xE9, 'i', 0xED, 'o', 0xF3, 'u', 0xFA, 'y', 0xFD, 'A', 0xC1, 'E', 0xC9, 'I', 0xCD, 'O', 0xD3, 'U', 0xDA, 'Y', 0xDD };
static const uint8_t cc[] = { 'a', 0xE2, 'e', 0xEA, 'i', 0xEE, 'o', 0xF4, 'u', 0xFB, 'A', 0xC2, 'E', 0xCA, 'I', 0xCE, 'O', 0xD4, 'U', 0xDB };
static const uint8_t cd[] = { 'a', 0xE4, 'e', 0xEB, 'i', 0xEF, 'o', 0xF6, 'u', 0xFC, 'y', 0xFF, 'A', 0xC4, 'E', 0xCB, 'I', 0xCF, 'O', 0xD6, 'U', 0xDC };
static const uint8_t ct[] = { 'a', 0xE3, 'n', 0xF1, 'o', 0xF5, 'A', 0xC3, 'N', 0xD1, 'O', 0xD5 };

int keymap_feed(uint8_t *dead, uint32_t cp, uint32_t out[2])
{
    static const struct { const uint8_t *t; uint8_t n, accent; } dk_[5] = {
        { cg, sizeof cg, 0x60 }, { ca, sizeof ca, 0xB4 }, { cc, sizeof cc, 0x5E }, { cd, sizeof cd, 0xA8 }, { ct, sizeof ct, 0x7E },
    };
    uint8_t pend = *dead;
    if (KM_IS_DEAD(cp)) {
        *dead = (uint8_t)cp;
        if (!pend) return 0;
        out[0] = dk_[pend - 0x80].accent;
        if (pend == cp) { *dead = 0; return 1; }           /* the same dead key twice: the accent itself */
        return 1;                                          /* a different one: the first accent now, the second stays pending */
    }
    if (!pend) { out[0] = cp; return 1; }
    *dead = 0;
    if (cp == ' ') { out[0] = dk_[pend - 0x80].accent; return 1; }
    for (unsigned i = 0; i < dk_[pend - 0x80].n; i += 2)
        if (dk_[pend - 0x80].t[i] == cp) { out[0] = dk_[pend - 0x80].t[i + 1]; return 1; }
    out[0] = dk_[pend - 0x80].accent; out[1] = cp;         /* no such letter: accent, then the key */
    return 2;
}

int keymap_translate(uint8_t *dead, int layout, uint8_t usage, int shift, int ctrl, int altgr, int caps, uint8_t *key, uint32_t cps[2])
{
    uint32_t plain = keymap_char(layout, usage, 0, altgr), up = keymap_char(layout, usage, 1, altgr);
    int letter = (plain >= 'a' && plain <= 'z') || (plain >= 0xE0 && plain <= 0xFE && plain != 0xF7);
    if (letter && caps && up == plain - 0x20) shift = !shift;           /* Caps Lock only on keys that make a capital letter */
    uint32_t cp = shift ? up : plain;
    cps[0] = cps[1] = 0;
    if (ctrl && cp) {
        uint32_t l = cp | 0x20;
        int az = l >= 'a' && l <= 'z';
        if (az && !altgr) *key = (uint8_t)(0x04 + (l - 'a'));
        cp = (az || cp == '[' || cp == ']' || cp == '\\') ? (cp & 0x1F) : 0;
        *dead = 0;
    }
    if (cp >= 0x20 || KM_IS_DEAD(cp)) return keymap_feed(dead, cp, cps);
    cps[0] = cp;                                                        /* Enter, Backspace, arrows...: cancel a pending accent */
    if (usage != 0x39) *dead = 0;
    return 1;
}
