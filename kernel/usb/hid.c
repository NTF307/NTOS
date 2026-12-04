/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "hid.h"
#include <string.h>

#define PG_DESKTOP 0x01
#define PG_KEYBOARD 0x07
#define PG_BUTTON 0x09
#define PG_CONSUMER 0x0C

struct globals {
    uint32_t page;
    int32_t lmin, lmax;
    uint32_t size, count;
    int rid;                              /* -1 = none */
};

static int32_t item_value(const uint8_t *p, int sz, int is_signed)
{
    uint32_t v = 0;
    for (int i = 0; i < sz; i++) v |= (uint32_t)p[i] << (8 * i);
    if (is_signed && sz && sz < 4 && (v & (1u << (8 * sz - 1)))) v |= ~0u << (8 * sz);
    return (int32_t)v;
}

static int rid_slot(struct hid_desc *o, int id)
{
    if (id < 0) id = 0;
    for (int i = 0; i < o->nrid; i++) if (o->rid[i] == id) return i;
    if (o->nrid >= HID_MAX_RIDS) return -1;
    o->rid[o->nrid] = (uint8_t)id;
    return o->nrid++;
}

static struct hid_field *add(struct hid_desc *o, int slot, uint32_t bit, const struct globals *g, uint8_t kind, uint8_t count, uint16_t umin, int rel)
{
    if (o->nf >= HID_MAX_FIELDS || bit > 0xFFFF) return 0;
    struct hid_field *f = &o->f[o->nf++];
    f->bit = (uint16_t)bit; f->size = (uint8_t)g->size; f->count = count; f->rid = (uint8_t)slot;
    f->kind = kind; f->rel = (uint8_t)rel; f->umin = umin; f->lmin = g->lmin; f->lmax = g->lmax;
    return f;
}

int hid_parse(const uint8_t *d, size_t n, struct hid_desc *o)
{
    memset(o, 0, sizeof *o);
    struct globals g = { 0, 0, 0, 0, 0, -1 }, stack[4];
    int sp = 0;
    uint32_t bitpos[HID_MAX_RIDS] = { 0 };
    uint32_t usages[16], umin = 0, umax = 0;
    int nu = 0, have_range = 0;
    for (size_t i = 0; i < n; ) {
        uint8_t b = d[i];
        int sz, type, tag;
        if (b == 0xFE) { if (i + 2 > n) return -1; i += 3 + d[i + 1]; continue; }       /* long item: skip */
        sz = b & 3; if (sz == 3) sz = 4;
        type = (b >> 2) & 3; tag = b >> 4;
        if (i + 1 + (size_t)sz > n) return -1;
        const uint8_t *p = d + i + 1;
        i += 1 + (size_t)sz;
        if (type == 1) {                                              /* global */
            switch (tag) {
            case 0: g.page = (uint32_t)item_value(p, sz, 0); break;
            case 1: g.lmin = item_value(p, sz, 1); break;
            case 2: g.lmax = item_value(p, sz, g.lmin < 0); break;
            case 7: g.size = (uint32_t)item_value(p, sz, 0); break;
            case 8: g.rid = (int)item_value(p, sz, 0); o->has_ids = 1; break;
            case 9: g.count = (uint32_t)item_value(p, sz, 0); break;
            case 10: if (sp < 4) stack[sp++] = g; break;
            case 11: if (sp > 0) g = stack[--sp]; break;
            }
        } else if (type == 2) {                                       /* local */
            uint32_t v = (uint32_t)item_value(p, sz, 0);
            switch (tag) {
            case 0: if (nu < 16) usages[nu++] = v; break;
            case 1: umin = v; have_range = 1; break;
            case 2: umax = v; have_range = 1; break;
            }
        } else if (type == 0) {                                       /* main */
            if (tag == 8) {                                           /* Input */
                uint32_t flags = (uint32_t)item_value(p, sz, 0);
                int slot = rid_slot(o, g.rid);
                if (slot < 0) return -1;
                uint32_t total = g.size * g.count;
                if (g.size > 32 || total > 8 * 64) { bitpos[slot] += total; goto done; }
                if (!(flags & 1) && g.size && g.count) {              /* not constant */
                    uint32_t base = bitpos[slot];
                    uint32_t pg = g.page;
                    int var = (flags & 2) != 0, rel = (flags & 4) != 0;
                    uint32_t first = have_range ? umin : (nu ? usages[0] : 0);
                    if (have_range && umax < umin) have_range = 0;
                    if (!var) {                                       /* array: values are usage numbers */
                        if (pg == PG_KEYBOARD) add(o, slot, base, &g, HF_KEYARR, (uint8_t)(g.count > 255 ? 255 : g.count), (uint16_t)(have_range ? umin : 0), 0), o->keys = 1;
                        else if (pg == PG_CONSUMER) add(o, slot, base, &g, HF_CONARR, (uint8_t)(g.count > 255 ? 255 : g.count), (uint16_t)(have_range ? umin : 0), 0), o->keys = 1;
                    } else if (have_range && (pg == PG_KEYBOARD || pg == PG_BUTTON || pg == PG_CONSUMER) && g.size == 1) {
                        uint8_t kind = pg == PG_KEYBOARD ? HF_KEYBITS : pg == PG_BUTTON ? HF_BTN : HF_CONBITS;
                        if (add(o, slot, base, &g, kind, (uint8_t)(g.count > 255 ? 255 : g.count), (uint16_t)first, 0)) {
                            if (kind == HF_BTN) o->pointer = 1; else o->keys = 1;
                        }
                    } else {
                        for (uint32_t k = 0; k < g.count; k++) {
                            uint32_t u = nu ? usages[k < (uint32_t)nu ? k : (uint32_t)nu - 1] : (have_range ? umin + k : 0);
                            uint8_t kind = 0;
                            if (pg == PG_DESKTOP) kind = u == 0x30 ? HF_X : u == 0x31 ? HF_Y : u == 0x38 ? HF_WHEEL : 0;
                            else if (pg == PG_BUTTON) kind = HF_BTN;
                            else if (pg == PG_KEYBOARD && g.size == 1) kind = HF_KEYBITS;
                            else if (pg == PG_CONSUMER && g.size == 1) kind = HF_CONBITS;
                            if (!kind) continue;
                            struct hid_field *f = add(o, slot, base + k * g.size, &g, kind, 1, (uint16_t)u, rel);
                            if (!f) continue;
                            if (kind == HF_X || kind == HF_Y) { o->pointer = 1; if (!rel) o->abs = 1; }
                            else if (kind == HF_BTN) o->pointer = 1;
                            else if (kind != HF_WHEEL) o->keys = 1;
                        }
                    }
                }
                bitpos[slot] += total;
            }
done:
            nu = 0; have_range = 0; umin = umax = 0;                  /* locals are cleared after every main item */
        }
    }
    return o->nf && (o->keys || o->pointer) ? 0 : -1;
}

/* ---- reports ------------------------------------------------------------------------------------------------------- */
static int32_t extract(const uint8_t *r, size_t n, uint32_t bit, uint32_t size, int is_signed, int *ok)
{
    if (bit + size > n * 8) { *ok = 0; return 0; }
    uint64_t v = 0;
    for (uint32_t i = 0; i < size; i++) v |= (uint64_t)((r[(bit + i) >> 3] >> ((bit + i) & 7)) & 1) << i;
    if (is_signed && size < 32 && (v & (1ull << (size - 1)))) v |= ~0ull << size;
    return (int32_t)v;
}

static uint8_t consumer_key(uint32_t u)
{
    switch (u) {
    case 0xE2: return HID_KEY_MUTE;
    case 0xE9: return HID_KEY_VOLUP;
    case 0xEA: return HID_KEY_VOLDOWN;
    case 0xCD: return HID_KEY_PLAYPAUSE;
    case 0xB7: case 0xB8: return HID_KEY_STOP;
    case 0xB6: return HID_KEY_PREV;
    case 0xB5: return HID_KEY_NEXT;
    }
    return 0;
}

static void setkey(uint8_t *map, uint32_t code) { if (code > 0 && code < 256) map[code >> 3] |= (uint8_t)(1u << (code & 7)); }
static int getkey(const uint8_t *map, uint32_t code) { return (map[code >> 3] >> (code & 7)) & 1; }

int hid_report(const struct hid_desc *d, struct hid_state *st, const uint8_t *r, size_t n, const struct hid_sink *sink)
{
    int slot = 0;
    if (d->has_ids) {
        if (n < 1) return -1;
        slot = -1;
        for (int i = 0; i < d->nrid; i++) if (d->rid[i] == r[0]) slot = i;
        if (slot < 0) return -1;
        r++; n--;
    }
    uint8_t cur[32];
    memset(cur, 0, sizeof cur);
    int has_keys = 0, has_ptr = 0, phantom = 0;
    int dx = 0, dy = 0, wheel = 0, ax = 0, ay = 0, have_abs_x = 0, have_abs_y = 0;
    uint8_t btn = 0;
    for (int fi = 0; fi < d->nf; fi++) {
        const struct hid_field *f = &d->f[fi];
        if (f->rid != slot) continue;
        int sgn = f->lmin < 0;
        switch (f->kind) {
        case HF_KEYBITS: case HF_CONBITS:
            has_keys = 1;
            for (uint32_t k = 0; k < f->count; k++) {
                int e = 1;
                if (extract(r, n, f->bit + k * f->size, 1, 0, &e) && e) {
                    uint32_t u = (uint32_t)f->umin + k;
                    setkey(cur, f->kind == HF_KEYBITS ? u : consumer_key(u));
                }
            }
            break;
        case HF_KEYARR: case HF_CONARR:
            has_keys = 1;
            for (uint32_t k = 0; k < f->count; k++) {
                int e = 1;
                int32_t v = extract(r, n, f->bit + k * f->size, f->size, sgn, &e);
                if (!e || v < f->lmin || v > f->lmax) continue;
                uint32_t u = (uint32_t)(v - f->lmin) + f->umin;
                if (f->kind == HF_KEYARR) {
                    if (u == 0) continue;
                    if (u == 1) { phantom = 1; continue; }            /* ErrorRollOver: ignore the whole report */
                    if (u < 4) continue;
                    setkey(cur, u);
                } else setkey(cur, consumer_key(v == 0 ? 0 : u));
            }
            break;
        case HF_BTN:
            has_ptr = 1;
            for (uint32_t k = 0; k < f->count; k++) {
                int e = 1, v = extract(r, n, f->bit + k * f->size, 1, 0, &e);
                uint32_t num = (uint32_t)f->umin + k;
                if (e && v && num >= 1 && num <= 8) btn |= (uint8_t)(1u << (num - 1));
            }
            break;
        case HF_X: case HF_Y: case HF_WHEEL: {
            has_ptr = 1;
            int e = 1;
            int32_t v = extract(r, n, f->bit, f->size, sgn, &e);
            if (!e) break;
            if (f->kind == HF_WHEEL) wheel += v;
            else if (f->rel) { if (f->kind == HF_X) dx += v; else dy += v; }
            else {
                int64_t span = (int64_t)f->lmax - f->lmin;
                int sc = span > 0 ? (int)(((int64_t)v - f->lmin) * 0xFFFF / span) : 0;
                sc = sc < 0 ? 0 : sc > 0xFFFF ? 0xFFFF : sc;
                if (f->kind == HF_X) { ax = sc; have_abs_x = 1; } else { ay = sc; have_abs_y = 1; }
            }
            break;
        }
        }
    }
    if (phantom) return 0;
    if (has_keys && sink->key) {
        uint8_t *prev = st->keys[slot];
        for (int u = 1; u < 256; u++) if (getkey(prev, (uint32_t)u) && !getkey(cur, (uint32_t)u)) sink->key(sink->ctx, (uint8_t)u, 0);
        for (int u = 0xE0; u < 0xE8; u++) if (!getkey(prev, (uint32_t)u) && getkey(cur, (uint32_t)u)) sink->key(sink->ctx, (uint8_t)u, 1);
        for (int u = 1; u < 256; u++) if (!(u >= 0xE0 && u < 0xE8) && !getkey(prev, (uint32_t)u) && getkey(cur, (uint32_t)u)) sink->key(sink->ctx, (uint8_t)u, 1);
        memcpy(prev, cur, sizeof cur);
    }
    if (has_ptr) {
        uint8_t prevb = st->buttons;
        if ((have_abs_x || have_abs_y) && sink->abs) {
            sink->abs(sink->ctx, ax, ay, btn, prevb, wheel);
        } else if (sink->rel) sink->rel(sink->ctx, dx, dy, btn, prevb, wheel);
        st->buttons = btn;
    }
    return 0;
}
