/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Files: folder list with icons (name / size / date), navigate, open with the matching app,
 * new folder, rename, delete (confirmed), copy / paste, read-only indicator for /sys. */
#include <string.h>
#include "../../gui/app/apps.h"
#include "../../gui/icons.h"
#include "../../gui/app/zip.h"

enum { C_OPEN = 1, C_UP, C_NEWDIR, C_RENAME, C_DELETE, C_COPY, C_PASTE, C_REFRESH, C_CLOSE, C_PC, C_CUT, C_EXTRACT, C_COMPRESS, C_EJECT, C_EJECT_CANCEL };
enum { D_NEWDIR = 1, D_RENAME, D_DELETE, D_ERROR };

#define TOOL_H 44
#define PATH_H 38
#define HEAD_H 26
#define STATUS_H 26
#define ROW 32
#define CLIP_PREFIX "ntos-file:"
#define CUT_PREFIX  "ntos-move:"
#define PC_ROW 52

struct fl {
    char dir[FS_PATH_MAX], status[96], target[FS_NAME_MAX];
    struct fs_dirent *ents; int n, sel, scroll;
    int pc, ndrv; struct fs_drive drv[FS_DRIVES_MAX]; char dinfo[96];
    uint64_t last_click_ms; int last_click_row;
};

#define FL(a) ((struct fl *)(a)->state)

static const struct app_menu_item FILE_ITEMS[] = {
    { "Open", "Enter", C_OPEN, 0, 0 },
    { "New Folder", "Ctrl+Shift+N", C_NEWDIR, 0x11, NTOS_MOD_CTRL | NTOS_MOD_SHIFT },
    { "Rename", "F2", C_RENAME, KEY_F2, 0 },
    { "Delete", "Delete", C_DELETE, KEY_DELETE, 0 },
    APP_SEP,
    { "Close", "Ctrl+W", C_CLOSE, 0x1A, NTOS_MOD_CTRL },
};
static const struct app_menu_item EDIT_ITEMS[] = {
    { "Cut", "Ctrl+X", C_CUT, 0x1B, NTOS_MOD_CTRL }, { "Copy", "Ctrl+C", C_COPY, 0x06, NTOS_MOD_CTRL }, { "Paste", "Ctrl+V", C_PASTE, 0x19, NTOS_MOD_CTRL },
};
static const struct app_menu_item VIEW_ITEMS[] = {
    { "This PC", 0, C_PC, 0, 0 }, { "Up one folder", "Backspace", C_UP, KEY_BACKSPACE, 0 }, { "Refresh", "F5", C_REFRESH, KEY_F5, 0 },
};
static const struct app_menu MENUS[] = { { "File", FILE_ITEMS, 6 }, { "Edit", EDIT_ITEMS, 3 }, { "View", VIEW_ITEMS, 3 } };
static const struct app_menu_item CTX_ITEM[] = {
    { "Open", 0, C_OPEN, 0, 0 }, { "Rename", "F2", C_RENAME, 0, 0 }, { "Cut", "Ctrl+X", C_CUT, 0, 0 }, { "Copy", "Ctrl+C", C_COPY, 0, 0 },
    { "Delete", "Delete", C_DELETE, 0, 0 }, { "Compress to ZIP", 0, C_COMPRESS, 0, 0 },
};
static const struct app_menu_item CTX_DRIVE[] = { { "Open", "Enter", C_OPEN, 0, 0 }, { "Eject", 0, C_EJECT, 0, 0 } };
static const struct app_menu_item CTX_EJECTING[] = { { "Open", "Enter", C_OPEN, 0, 0 }, { "Cancel eject", 0, C_EJECT_CANCEL, 0, 0 } };
static const struct app_menu_item CTX_ZIP[] = {
    { "Extract here", "Enter", C_EXTRACT, 0, 0 }, { "Rename", "F2", C_RENAME, 0, 0 }, { "Cut", "Ctrl+X", C_CUT, 0, 0 },
    { "Copy", "Ctrl+C", C_COPY, 0, 0 }, { "Delete", "Delete", C_DELETE, 0, 0 },
};
static const struct app_menu_item CTX_BG[] = {
    { "New Folder", 0, C_NEWDIR, 0, 0 }, { "Paste", "Ctrl+V", C_PASTE, 0, 0 }, { "Refresh", "F5", C_REFRESH, 0, 0 },
};

static void say(struct fl *f, const char *s) { app_copy(f->status, sizeof f->status, s); f->status[sizeof f->status - 1] = 0; }

static void error_box(struct app *a, const char *what, int err)
{
    char msg[APP_RESULT_TEXT];
    app_copy(msg, sizeof msg, what);
    app_cat(msg, sizeof msg, "\n");
    app_cat(msg, sizeof msg, app_err_text(err));
    app_msgbox(a, D_ERROR, "Files", msg, "OK", 0, 0);
}

static int ro(const struct fl *f) { return f->pc || fs_path_readonly(f->dir); }
static int rowh(const struct fl *f) { return f->pc ? PC_ROW : ROW; }

static void free_ents(struct app *a) { struct fl *f = FL(a); if (f->ents) app_free(a, f->ents); f->ents = NULL; }

/* ejectable in This PC: a USB stick (a disk volume at /usb, /usb2, ...), and the NTOS disk (/disk) when it is on a floppy or
 * USB stick (the kernel lists it with NTOS_MEDIA_BOOT) and no eject of it is running */
static void load_pc(struct app *a);
static int ejectable(struct app *a, int i)
{
    struct fl *f = FL(a);
    if (!a->env->media_eject || !f->pc || i < 0 || i >= f->ndrv || !(f->drv[i].flags & FS_DRV_DISK)) return 0;
    if (!strncmp(f->drv[i].path, "/usb", 4) || !strncmp(f->drv[i].path, "/cdrom", 6)) return 1;   /* a CD: Eject opens the tray */
    if (strcmp(f->drv[i].path, "/disk") || !a->env->media_flags) return 0;
    int fl = a->env->media_flags(a->env->ctx, "/disk");
    return fl >= 0 && (fl & NTOS_MEDIA_BOOT) && !(fl & NTOS_MEDIA_BUSY);
}

static int ejecting(struct app *a, int i)             /* the NTOS disk, its eject still saving (cancellable) */
{
    struct fl *f = FL(a);
    if (!a->env->media_flags || !a->env->media_eject_cancel || !f->pc || i < 0 || i >= f->ndrv || strcmp(f->drv[i].path, "/disk")) return 0;
    int fl = a->env->media_flags(a->env->ctx, "/disk");
    return fl >= 0 && (fl & NTOS_MEDIA_BOOT) && (fl & NTOS_MEDIA_BUSY);
}

static void eject_cancel(struct app *a, int i)
{
    if (!ejecting(a, i)) return;
    int r = a->env->media_eject_cancel(a->env->ctx, "/disk");
    if (r == -NTOS_EBUSY) app_msgbox(a, 0, "Eject", "Too late to cancel: the NTOS disk is being closed. Wait for the message that it can be taken out.", "OK", 0, 0);
    else if (r < 0 && r != -NTOS_ENOENT) app_msgbox(a, 0, "Eject", "Could not cancel the eject.", "OK", 0, 0);
    load_pc(a);
}

static void eject(struct app *a, int i)
{
    struct fl *f = FL(a);
    if (!ejectable(a, i)) return;
    char name[16], msg[96];
    app_copy(name, sizeof name, f->drv[i].path);
    int boot = !strcmp(name, "/disk"), cd = !strncmp(name, "/cdrom", 6);
    int r = a->env->media_eject(a->env->ctx, name);
    if (r == -NTOS_EBUSY) {
        app_copy(msg, sizeof msg, boot ? "The NTOS disk is busy: close the files you opened on it, or wait for it to finish ejecting."
                                       : cd ? "A file on this disc is still open. Close it, then eject again."
                                            : "A file on this disk is still open. Close it, then eject again.");
        app_msgbox(a, 0, "Eject", msg, "OK", 0, 0);
    } else if (r < 0) {
        app_copy(msg, sizeof msg, "Could not eject ");
        app_cat(msg, sizeof msg, name);
        app_cat(msg, sizeof msg, ": ");
        app_cat(msg, sizeof msg, fs_error_text(r));
        app_msgbox(a, 0, "Eject", msg, "OK", 0, 0);
    } else if (boot) {
        app_msgbox(a, 0, "Eject", "Saving your changes to the NTOS disk first. A message will say when it can be taken out.", "OK", 0, 0);
    }
    load_pc(a);
}

static void load_pc(struct app *a)
{
    struct fl *f = FL(a);
    free_ents(a);
    f->pc = 1;
    f->ndrv = fs_drive_list(a->env->fs, f->drv, FS_DRIVES_MAX);
    f->n = f->ndrv; f->sel = -1; f->scroll = 0; f->dinfo[0] = 0;
    app_set_title(a, "This PC", 0);
}

static void drive_info(struct app *a)
{
    struct fl *f = FL(a);
    struct fs_drive d[FS_DRIVES_MAX];
    int n = fs_drive_list(a->env->fs, d, FS_DRIVES_MAX), i = fs_drive_of(d, n, f->dir);
    f->dinfo[0] = 0;
    if (i < 0) return;
    char b[24];
    app_copy(f->dinfo, sizeof f->dinfo, d[i].name);
    app_cat(f->dinfo, sizeof f->dinfo, ": ");
    fs_format_size(d[i].free, b, sizeof b);
    app_cat(f->dinfo, sizeof f->dinfo, b);
    app_cat(f->dinfo, sizeof f->dinfo, " free of ");
    fs_format_size(d[i].total, b, sizeof b);
    app_cat(f->dinfo, sizeof f->dinfo, b);
}

static int load_dir(struct app *a, const char *path, const char *select)
{
    struct fl *f = FL(a);
    struct fs_dirent *v; int n;
    int r = fs_list_dir(a->env->fs, a->env->realloc, a->env->ctx, path, &v, &n);
    if (r < 0) { error_box(a, "Cannot open that folder.", r); return r; }
    free_ents(a);
    f->pc = 0;
    f->ents = v; f->n = n; f->sel = -1; f->scroll = 0;
    app_copy(f->dir, sizeof f->dir, path);
    if (select)
        for (int i = 0; i < n; i++) if (!strcmp(v[i].name, select)) f->sel = i;
    app_set_title(a, f->dir, 0);
    drive_info(a);
    return 0;
}

static struct ntos_rect list_rect(struct app *a)
{
    struct ntos_rect c = a->content;
    int top = c.y + TOOL_H + PATH_H + (FL(a)->pc ? 0 : HEAD_H);
    return ntos_rect_make(c.x, top, c.w, c.y + c.h - STATUS_H - top);
}

static int rows_visible(struct app *a) { int r = list_rect(a).h / rowh(FL(a)); return r < 1 ? 1 : r; }

static void clamp_scroll(struct app *a)
{
    struct fl *f = FL(a);
    int mx = f->n - rows_visible(a);
    if (f->scroll > mx) f->scroll = mx;
    if (f->scroll < 0) f->scroll = 0;
}

static void select_row(struct app *a, int i)
{
    struct fl *f = FL(a);
    if (f->n == 0) { f->sel = -1; return; }
    if (i < 0) i = 0;
    if (i >= f->n) i = f->n - 1;
    f->sel = i;
    int rows = rows_visible(a);
    if (i < f->scroll) f->scroll = i;
    if (i >= f->scroll + rows) f->scroll = i - rows + 1;
    clamp_scroll(a);
}

static int full_path(struct fl *f, const char *name, char *out, size_t cap) { return fs_join(out, cap, f->dir, name); }

/* a .zip: its files go into a new folder next to it, named after it ("photos.zip" -> "photos", "photos 2", ...);
 * on any error the half-made folder is removed again */
static void extract_entry(struct app *a, int i)
{
    struct fl *f = FL(a);
    if (f->pc || i < 0 || i >= f->n || ro(f)) return;
    char src[FS_PATH_MAX], stem[FS_NAME_MAX], name[FS_NAME_MAX], dst[FS_PATH_MAX];
    if (full_path(f, f->ents[i].name, src, sizeof src)) return;
    app_copy(stem, sizeof stem, f->ents[i].name);
    stem[sizeof stem - 1] = 0;
    size_t sl = strlen(stem);
    if (sl > 4 && fs_ext_is(stem, "zip")) stem[sl - 4] = 0;
    for (char *p = stem; *p; p++) if (*p == '.') *p = '_';        /* fs_unique_name would split at a dot */
    int r = fs_unique_name(a->env->fs, f->dir, stem, "", name, sizeof name);
    if (r < 0 || fs_join(dst, sizeof dst, f->dir, name)) { error_box(a, "Could not extract.", r < 0 ? r : -NTOS_EINVAL); return; }
    if ((r = a->env->fs->mkdir(a->env->fs->ctx, dst)) < 0) { error_box(a, "Could not extract.", r); return; }
    say(f, "Extracting...");
    struct zip_result zr;
    r = zip_extract(a->env->fs, a->env->realloc, a->env->ctx, src, dst, &zr);
    if (r < 0) {
        fs_remove_tree(a->env->fs, a->env->realloc, a->env->ctx, dst);
        char msg[APP_RESULT_TEXT];
        app_copy(msg, sizeof msg, r == -NTOS_ENOSYS ? "This archive uses a feature NTOS cannot open (encryption, ZIP64 or another compression)."
                                  : r == -NTOS_EINVAL ? "The archive is damaged or contains an unsafe file name."
                                  : r == -NTOS_ENOSPC ? "The archive is too big to extract here." : "Could not extract the archive.");
        if (zr.bad[0] && (r == -NTOS_EINVAL || r == -NTOS_ENOSYS)) { app_cat(msg, sizeof msg, "\nAt: "); app_cat(msg, sizeof msg, zr.bad); }
        else if (r != -NTOS_ENOSYS && r != -NTOS_EINVAL && r != -NTOS_ENOSPC) { app_cat(msg, sizeof msg, "\n"); app_cat(msg, sizeof msg, app_err_text(r)); }
        app_msgbox(a, D_ERROR, "Extract", msg, "OK", 0, 0);
        char keep[FS_NAME_MAX];
        app_copy(keep, sizeof keep, f->ents[i].name);              /* load_dir frees the list */
        load_dir(a, f->dir, keep);
        say(f, "Nothing was extracted");
        return;
    }
    load_dir(a, f->dir, name);
    select_row(a, f->sel);
    char st[96];
    app_copy(st, sizeof st, "Extracted ");
    app_cat_u(st, sizeof st, (unsigned)zr.files);
    app_cat(st, sizeof st, zr.files == 1 ? " file into " : " files into ");
    app_cat(st, sizeof st, name);
    say(f, st);
    if (a->env->log) { char l[128]; app_copy(l, sizeof l, "NTOS: files: "); app_cat(l, sizeof l, st); a->env->log(a->env->ctx, l); }
}

/* a file or folder -> "name.zip" next to it ("name 2.zip" if that exists) */
static void compress_entry(struct app *a, int i)
{
    struct fl *f = FL(a);
    if (f->pc || i < 0 || i >= f->n || ro(f)) return;
    char src[FS_PATH_MAX], base[FS_NAME_MAX], name[FS_NAME_MAX], dst[FS_PATH_MAX];
    if (full_path(f, f->ents[i].name, src, sizeof src)) return;
    app_copy(base, sizeof base, f->ents[i].name);
    base[sizeof base - 6] = 0;
    if (!f->ents[i].st.is_dir) { char *dot = strrchr(base, '.'); if (dot && dot != base) *dot = 0; }
    for (char *p = base; *p; p++) if (*p == '.') *p = '_';
    app_cat(base, sizeof base, ".zip");
    int r = fs_unique_name(a->env->fs, f->dir, base, "", name, sizeof name);
    if (r < 0 || fs_join(dst, sizeof dst, f->dir, name)) { error_box(a, "Could not compress.", r < 0 ? r : -NTOS_EINVAL); return; }
    struct zip_result zr;
    r = zip_create(a->env->fs, a->env->realloc, a->env->ctx, src, dst, &zr);
    if (r < 0) {
        a->env->fs->unlink(a->env->fs->ctx, dst);
        error_box(a, r == -NTOS_ENOSPC ? "Too much to put in one ZIP archive." : "Could not compress.", r);
        return;
    }
    load_dir(a, f->dir, name);
    select_row(a, f->sel);
    char st[96];
    app_copy(st, sizeof st, "Compressed ");
    app_cat_u(st, sizeof st, (unsigned)zr.files);
    app_cat(st, sizeof st, zr.files == 1 ? " file into " : " files into ");
    app_cat(st, sizeof st, name);
    say(f, st);
    if (a->env->log) { char l[128]; app_copy(l, sizeof l, "NTOS: files: "); app_cat(l, sizeof l, st); a->env->log(a->env->ctx, l); }
}

static void open_entry(struct app *a, int i)
{
    struct fl *f = FL(a);
    if (i < 0 || i >= f->n) return;
    char path[FS_PATH_MAX];
    if (f->pc) { app_copy(path, sizeof path, f->drv[i].path); load_dir(a, path, NULL); return; }
    if (full_path(f, f->ents[i].name, path, sizeof path)) return;
    if (f->ents[i].st.is_dir) { load_dir(a, path, NULL); return; }
    if (fs_ext_is(f->ents[i].name, "zip")) { extract_entry(a, i); return; }
    const char *app = app_for_file(f->ents[i].name);
    if (!app) { app_msgbox(a, D_ERROR, "Files", "No application is available for this type of file.", "OK", 0, 0); return; }
    if (a->env->launch) a->env->launch(a->env->ctx, app, path);
}

static void do_paste(struct app *a)
{
    struct fl *f = FL(a);
    if (!a->env->clip) return;
    size_t n = a->env->clip->get(a->env->clip->ctx, NULL, 0);
    char src[FS_PATH_MAX + 16];
    if (n == 0 || n >= sizeof src) return;
    a->env->clip->get(a->env->clip->ctx, src, n);
    src[n] = 0;
    int move = !strncmp(src, CUT_PREFIX, sizeof CUT_PREFIX - 1);
    if (!move && strncmp(src, CLIP_PREFIX, sizeof CLIP_PREFIX - 1)) { say(f, "Nothing to paste"); return; }
    const char *from = src + (move ? sizeof CUT_PREFIX : sizeof CLIP_PREFIX) - 1;
    struct fs_stat st;
    if (a->env->fs->stat(a->env->fs->ctx, from, &st) < 0) { error_box(a, "The copied item no longer exists.", -NTOS_ENOENT); return; }
    char name[FS_NAME_MAX], to[FS_PATH_MAX];
    app_copy(name, sizeof name, fs_base(from)); name[sizeof name - 1] = 0;
    if (fs_join(to, sizeof to, f->dir, name)) return;
    if (!strcmp(from, to) && move) return;
    if (a->env->fs->stat(a->env->fs->ctx, to, &st) == 0) {
        int r = fs_unique_name(a->env->fs, f->dir, name, " (copy)", name, sizeof name);
        if (r < 0 || fs_join(to, sizeof to, f->dir, name)) { error_box(a, "Could not paste.", r < 0 ? r : -NTOS_EINVAL); return; }
    }
    int r;
    if (move) {
        r = a->env->fs->rename(a->env->fs->ctx, from, to);
        if (r == -NTOS_EXDEV) {                         /* another drive: copy, then delete the original */
            r = fs_copy_tree(a->env->fs, a->env->realloc, a->env->ctx, from, to);
            if (r < 0) fs_remove_tree(a->env->fs, a->env->realloc, a->env->ctx, to);   /* no half copies */
            else r = fs_remove_tree(a->env->fs, a->env->realloc, a->env->ctx, from);
        }
        if (r >= 0 && a->env->clip) a->env->clip->set(a->env->clip->ctx, "", 0);
    } else r = fs_copy_tree(a->env->fs, a->env->realloc, a->env->ctx, from, to);
    if (r < 0) { error_box(a, move ? "Could not move." : "Could not paste.", r); load_dir(a, f->dir, NULL); return; }
    char keep[FS_NAME_MAX];
    app_copy(keep, sizeof keep, name);
    load_dir(a, f->dir, keep);
    select_row(a, f->sel);
    say(f, move ? "Moved" : "Pasted");
}

static void command(struct app *a, int cmd)
{
    struct fl *f = FL(a);
    const struct fs_dirent *e = !f->pc && f->sel >= 0 && f->sel < f->n ? &f->ents[f->sel] : NULL;
    switch (cmd) {
    case C_OPEN: if (f->pc ? f->sel >= 0 : e != NULL) open_entry(a, f->sel); break;
    case C_PC: load_pc(a); break;
    case C_EXTRACT: if (e) extract_entry(a, f->sel); break;
    case C_EJECT: eject(a, f->sel); break;
    case C_EJECT_CANCEL: eject_cancel(a, f->sel); break;
    case C_COMPRESS: if (e) compress_entry(a, f->sel); break;
    case C_UP: {
        char up[FS_PATH_MAX];
        if (f->pc) break;
        if (!strcmp(f->dir, "/")) { load_pc(a); break; }
        char old[FS_NAME_MAX];
        app_copy(old, sizeof old, fs_base(f->dir)); old[sizeof old - 1] = 0;
        if (!fs_dirname(f->dir, up, sizeof up)) { load_dir(a, up, old); select_row(a, f->sel); }
        break;
    }
    case C_NEWDIR: {
        char name[FS_NAME_MAX];
        if (fs_unique_name(a->env->fs, f->dir, "New folder", "", name, sizeof name) == 0)
            app_prompt(a, D_NEWDIR, "New folder", "Folder name", name);
        break;
    }
    case C_RENAME: if (e) { app_copy(f->target, sizeof f->target, e->name); app_prompt(a, D_RENAME, "Rename", "New name", e->name); } break;
    case C_DELETE:
        if (e) {
            char msg[APP_RESULT_TEXT];
            app_copy(f->target, sizeof f->target, e->name);
            app_copy(msg, sizeof msg, "Delete \"");
            app_cat(msg, sizeof msg, e->name);
            app_cat(msg, sizeof msg, e->st.is_dir ? "\" and everything in it?\nThis cannot be undone." : "\"?\nThis cannot be undone.");
            app_msgbox(a, D_DELETE, "Delete", msg, "Delete", "Cancel", 0);
        }
        break;
    case C_CUT: case C_COPY:
        if (e && a->env->clip) {
            char tmp[FS_PATH_MAX + 16], path[FS_PATH_MAX];
            if (full_path(f, e->name, path, sizeof path)) break;
            app_copy(tmp, sizeof tmp, cmd == C_CUT ? CUT_PREFIX : CLIP_PREFIX);
            app_cat(tmp, sizeof tmp, path);
            a->env->clip->set(a->env->clip->ctx, tmp, strlen(tmp));
            say(f, cmd == C_CUT ? "Cut" : "Copied");
        }
        break;
    case C_PASTE: do_paste(a); break;
    case C_REFRESH: if (f->pc) { load_pc(a); break; }
        { char keep[FS_NAME_MAX]; keep[0] = 0; if (e) app_copy(keep, sizeof keep, e->name); load_dir(a, f->dir, keep[0] ? keep : NULL); break; }
    case C_CLOSE: app_quit(a); break;
    default: break;
    }
}

static unsigned cmd_state(struct app *a, int cmd)
{
    struct fl *f = FL(a);
    int has = f->sel >= 0 && f->sel < f->n;
    switch (cmd) {
    case C_OPEN: return has ? 0 : APP_CMD_DISABLED;
    case C_EXTRACT: return has && !ro(f) && fs_ext_is(f->ents[f->sel].name, "zip") ? 0 : APP_CMD_DISABLED;
    case C_COMPRESS: return has && !f->pc && !ro(f) ? 0 : APP_CMD_DISABLED;
    case C_COPY: return has && !f->pc ? 0 : APP_CMD_DISABLED;
    case C_CUT: case C_RENAME: case C_DELETE: return has && !ro(f) ? 0 : APP_CMD_DISABLED;
    case C_NEWDIR: return ro(f) ? APP_CMD_DISABLED : 0;
    case C_PASTE: {
        if (ro(f) || !a->env->clip) return APP_CMD_DISABLED;
        char t[16];
        size_t n = a->env->clip->get(a->env->clip->ctx, t, sizeof t);
        return n > sizeof CLIP_PREFIX - 1 && (!strncmp(t, CLIP_PREFIX, sizeof CLIP_PREFIX - 1) || !strncmp(t, CUT_PREFIX, sizeof CUT_PREFIX - 1)) ? 0 : APP_CMD_DISABLED;
    }
    case C_UP: return f->pc ? APP_CMD_DISABLED : 0;
    default: return 0;
    }
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    struct fl *f = FL(a);
    char path[FS_PATH_MAX], to[FS_PATH_MAX];
    if (id == D_NEWDIR && result == 1) {
        if (!text[0] || app_strchr(text, '/')) { error_box(a, "Could not create the folder.", -NTOS_EINVAL); return; }
        if (full_path(f, text, path, sizeof path)) return;
        int r = a->env->fs->mkdir(a->env->fs->ctx, path);
        if (r < 0) { error_box(a, "Could not create the folder.", r); return; }
        char keep[FS_NAME_MAX]; app_copy(keep, sizeof keep, text); keep[sizeof keep - 1] = 0;
        load_dir(a, f->dir, keep); select_row(a, f->sel);
    } else if (id == D_RENAME && result == 1) {
        if (!text[0] || app_strchr(text, '/')) { error_box(a, "Could not rename.", -NTOS_EINVAL); return; }
        if (!strcmp(text, f->target)) return;
        if (full_path(f, f->target, path, sizeof path) || full_path(f, text, to, sizeof to)) return;
        struct fs_stat st;
        if (a->env->fs->stat(a->env->fs->ctx, to, &st) == 0) { error_box(a, "Could not rename.", -NTOS_EEXIST); return; }
        int r = a->env->fs->rename(a->env->fs->ctx, path, to);
        if (r < 0) { error_box(a, "Could not rename.", r); return; }
        char keep[FS_NAME_MAX]; app_copy(keep, sizeof keep, text); keep[sizeof keep - 1] = 0;
        load_dir(a, f->dir, keep); select_row(a, f->sel);
    } else if (id == D_DELETE && result == 0) {
        if (full_path(f, f->target, path, sizeof path)) return;
        int r = fs_remove_tree(a->env->fs, a->env->realloc, a->env->ctx, path);
        if (r < 0) { error_box(a, "Could not delete.", r); load_dir(a, f->dir, NULL); return; }
        int keep = f->sel;
        load_dir(a, f->dir, NULL);
        select_row(a, keep);
        say(f, "Deleted");
    }
}

/* ---- drawing ---- */
static void paint_pc(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct fl *f = FL(a);
    const struct ntos_font *fn = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    struct ntos_rect c = a->content, lr = list_rect(a);
    struct ntos_rect old = ntos_gc_push_clip(gc, &lr);
    int rows = rows_visible(a);
    for (int r = 0; r <= rows && f->scroll + r < f->n; r++) {
        int i = f->scroll + r, y = lr.y + r * PC_ROW;
        const struct fs_drive *d = &f->drv[i];
        struct ntos_rect row = ntos_rect_make(lr.x + 6, y + 2, lr.w - 12 - NTOS_SCROLL_W, PC_ROW - 4);
        if (i == f->sel) ntos_round_rect(gc, &row, 6, th->accent_soft, 0);
        else if (app_hot(a, &row)) ntos_round_rect(gc, &row, 6, th->surface_alt, 0);
        ntos_icon_draw(gc, th, (d->flags & FS_DRV_RO) ? NTOS_ICON_LOCK : NTOS_ICON_FOLDER, c.x + 16, y + (PC_ROW - 24) / 2, 24);
        int tx = c.x + 56, bw = c.w >= 560 ? 200 : 120, bx = c.x + c.w - NTOS_SCROLL_W - 24 - bw;
        char t[96];
        app_copy(t, sizeof t, d->name);
        ntos_font_draw_ellipsis(gc, fn, tx, y + 6, t, -1, bx - tx - 12, th->text);
        app_copy(t, sizeof t, d->path);
        if (d->flags & FS_DRV_RO) app_cat(t, sizeof t, "  (read-only)");
        if (d->flags & FS_DRV_RESERVED) app_cat(t, sizeof t, "  (reserved)");
        ntos_font_draw_ellipsis(gc, cap, tx, y + 8 + ntos_font_height(fn), t, -1, bx - tx - 12, th->text_dim);
        struct ntos_rect br = ntos_rect_make(bx, y + 10, bw, 10);
        int pct = d->total ? (int)(d->used * 100 / d->total) : 0;
        ntos_ui_progress(gc, th, &br, pct, 100);
        char b1[24], b2[24];
        fs_format_size(d->free, b1, sizeof b1);
        fs_format_size(d->total, b2, sizeof b2);
        app_copy(t, sizeof t, b1);
        app_cat(t, sizeof t, " free of ");
        app_cat(t, sizeof t, b2);
        ntos_font_draw(gc, cap, bx, y + 10 + 10 + 6, t, -1, th->text_dim);
    }
    if (f->n == 0) ntos_font_draw(gc, fn, lr.x + 20, lr.y + 40, "No drives", -1, th->text_dim);
    ntos_gc_restore_clip(gc, old);
    struct ntos_rect st = ntos_rect_make(c.x, c.y + c.h - STATUS_H, c.w, STATUS_H);
    ntos_fill_rect(gc, &st, th->surface);
    ntos_hline(gc, st.x, st.y, st.w, th->border);
    char s[64];
    s[0] = 0;
    app_cat_u(s, sizeof s, (uint64_t)f->n);
    app_cat(s, sizeof s, f->n == 1 ? " drive" : " drives");
    ntos_font_draw(gc, cap, st.x + NTOS_SPACE_M, st.y + (st.h - ntos_font_height(cap)) / 2, s, -1, th->text_dim);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct fl *f = FL(a);
    const struct ntos_font *fn = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION), *bold = ntos_font_get(NTOS_FONT_TITLE);
    struct ntos_rect c = a->content;
    /* toolbar */
    struct ntos_rect tb = ntos_rect_make(c.x, c.y, c.w, TOOL_H);
    ntos_fill_rect(gc, &tb, th->surface);
    static const struct { const char *label; int w, cmd; } B[] = {
        { "Up", 48, C_UP }, { "This PC", 80, C_PC }, { "New folder", 96, C_NEWDIR }, { "Rename", 76, C_RENAME },
        { "Delete", 68, C_DELETE }, { "Cut", 52, C_CUT }, { "Copy", 60, C_COPY }, { "Paste", 64, C_PASTE } };
    int x = c.x + NTOS_SPACE_M;
    for (unsigned i = 0; i < sizeof B / sizeof B[0]; i++) {
        struct ntos_rect r = ntos_rect_make(x, c.y + 6, B[i].w, 32);
        app_button(a, gc, th, &r, B[i].label, (cmd_state(a, B[i].cmd) & APP_CMD_DISABLED) ? NTOS_UI_DISABLED : 0);
        x += B[i].w + (i == 1 || i == 4 ? NTOS_SPACE_L : NTOS_SPACE_S);
    }
    /* path bar */
    struct ntos_rect pb = ntos_rect_make(c.x, c.y + TOOL_H, c.w, PATH_H);
    ntos_fill_rect(gc, &pb, th->surface);
    ntos_hline(gc, pb.x, pb.y, pb.w, th->border);
    struct ntos_rect pr = ntos_rect_make(pb.x + NTOS_SPACE_M, pb.y + 5, pb.w - 2 * NTOS_SPACE_M, PATH_H - 10);
    ntos_round_rect(gc, &pr, NTOS_CTRL_RADIUS, th->bg, th->border);
    int tx = pr.x + 10, tw = pr.w - 20;
    if (!f->pc && ro(f)) {
        ntos_icon_draw(gc, th, NTOS_ICON_LOCK, pr.x + 8, pr.y + (pr.h - 16) / 2, 16);
        const char *t = "Read-only";
        int w = ntos_font_width(cap, t, -1);
        ntos_font_draw(gc, cap, pr.x + pr.w - 10 - w, pr.y + (pr.h - ntos_font_height(cap)) / 2, t, -1, th->link);
        tx = pr.x + 30; tw = pr.w - 30 - w - 24;
    }
    ntos_font_draw_ellipsis(gc, fn, tx, pr.y + (pr.h - ntos_font_height(fn)) / 2, f->pc ? "This PC" : f->dir, -1, tw, th->text);
    if (f->pc) { paint_pc(a, gc, th); return; }
    /* column header */
    int head_y = c.y + TOOL_H + PATH_H;
    struct ntos_rect hd = ntos_rect_make(c.x, head_y, c.w, HEAD_H);
    ntos_fill_rect(gc, &hd, th->surface_alt);
    int date_w = c.w >= 520 ? 150 : 0, size_w = 92;
    int sbw = NTOS_SCROLL_W + 8;
    int size_x = c.x + c.w - sbw - date_w - size_w, date_x = c.x + c.w - sbw - date_w;
    int hy = head_y + (HEAD_H - ntos_font_height(cap)) / 2;
    ntos_font_draw(gc, cap, c.x + 44, hy, "Name", -1, th->text_dim);
    ntos_font_draw(gc, cap, size_x + size_w - 12 - ntos_font_width(cap, "Size", -1), hy, "Size", -1, th->text_dim);
    if (date_w) ntos_font_draw(gc, cap, date_x + 8, hy, "Modified", -1, th->text_dim);
    /* rows */
    struct ntos_rect lr = list_rect(a);
    struct ntos_rect old = ntos_gc_push_clip(gc, &lr);
    int rows = rows_visible(a);
    for (int r = 0; r <= rows && f->scroll + r < f->n; r++) {
        int i = f->scroll + r, y = lr.y + r * ROW;
        const struct fs_dirent *e = &f->ents[i];
        struct ntos_rect row = ntos_rect_make(lr.x + 6, y + 1, lr.w - 12 - NTOS_SCROLL_W, ROW - 2);
        if (i == f->sel) ntos_round_rect(gc, &row, 6, th->accent_soft, 0);
        else if (app_hot(a, &row)) ntos_round_rect(gc, &row, 6, th->surface_alt, 0);
        ntos_icon_draw(gc, th, e->st.is_dir ? NTOS_ICON_FOLDER : ntos_icon_for_name(e->name), c.x + 14, y + 6, 20);
        ntos_font_draw_ellipsis(gc, fn, c.x + 44, y + (ROW - ntos_font_height(fn)) / 2, e->name, -1, size_x - c.x - 44 - 8, th->text);
        char buf[32];
        if (!e->st.is_dir) {
            fs_format_size(e->st.size, buf, sizeof buf);
            ntos_font_draw(gc, cap, size_x + size_w - 12 - ntos_font_width(cap, buf, -1), y + (ROW - ntos_font_height(cap)) / 2, buf, -1, th->text_dim);
        }
        if (date_w) {
            fs_format_time(e->st.mtime, buf, sizeof buf);
            ntos_font_draw(gc, cap, date_x + 8, y + (ROW - ntos_font_height(cap)) / 2, buf, -1, th->text_dim);
        }
    }
    if (f->n == 0) {
        const char *m = "This folder is empty";
        ntos_font_draw(gc, fn, lr.x + (lr.w - ntos_font_width(fn, m, -1)) / 2, lr.y + 40, m, -1, th->text_dim);
    }
    ntos_gc_restore_clip(gc, old);
    struct ntos_rect sb = ntos_rect_make(lr.x + lr.w - NTOS_SCROLL_W - 4, lr.y + 3, NTOS_SCROLL_W, lr.h - 6);
    ntos_ui_scrollbar(gc, th, &sb, f->scroll, rows < f->n ? rows : f->n, f->n);
    /* status bar */
    struct ntos_rect st = ntos_rect_make(c.x, c.y + c.h - STATUS_H, c.w, STATUS_H);
    ntos_fill_rect(gc, &st, th->surface);
    ntos_hline(gc, st.x, st.y, st.w, th->border);
    char s[128];
    s[0] = 0;
    app_cat_u(s, sizeof s, (uint64_t)f->n);
    app_cat(s, sizeof s, f->n == 1 ? " item" : " items");
    if (f->sel >= 0 && f->sel < f->n) { app_cat(s, sizeof s, "     "); app_cat(s, sizeof s, f->ents[f->sel].name); }
    ntos_font_draw(gc, cap, st.x + NTOS_SPACE_M, st.y + (st.h - ntos_font_height(cap)) / 2, s, -1, th->text_dim);
    if (!f->status[0] && f->dinfo[0]) {
        int w = ntos_font_width(cap, f->dinfo, -1);
        ntos_font_draw(gc, cap, st.x + st.w - NTOS_SPACE_M - w, st.y + (st.h - ntos_font_height(cap)) / 2, f->dinfo, -1, th->text_dim);
    }
    if (f->status[0]) {
        int w = ntos_font_width(cap, f->status, -1);
        ntos_font_draw(gc, cap, st.x + st.w - NTOS_SPACE_M - w, st.y + (st.h - ntos_font_height(cap)) / 2, f->status, -1, th->link);
    }
    (void)bold;
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct fl *f = FL(a);
    struct ntos_rect c = a->content, lr = list_rect(a);
    if (e->type == NTOS_EV_MOUSE_DOWN) {
        f->status[0] = 0;
        if (e->y >= c.y && e->y < c.y + TOOL_H && e->button == NTOS_BTN_LEFT) {
            static const struct { int w, cmd; } B[] = { { 48, C_UP }, { 80, C_PC }, { 96, C_NEWDIR }, { 76, C_RENAME }, { 68, C_DELETE }, { 52, C_CUT }, { 60, C_COPY }, { 64, C_PASTE } };
            int x = c.x + NTOS_SPACE_M;
            for (unsigned i = 0; i < sizeof B / sizeof B[0]; i++) {
                struct ntos_rect r = ntos_rect_make(x, c.y + 6, B[i].w, 32);
                if (ntos_rect_contains(&r, e->x, e->y)) { if (!(cmd_state(a, B[i].cmd) & APP_CMD_DISABLED)) command(a, B[i].cmd); return 1; }
                x += B[i].w + (i == 1 || i == 4 ? NTOS_SPACE_L : NTOS_SPACE_S);
            }
            return 1;
        }
        if (ntos_rect_contains(&lr, e->x, e->y)) {
            int i = f->scroll + (e->y - lr.y) / rowh(f);
            if (i >= f->n) i = -1;
            if (e->button == NTOS_BTN_LEFT) {
                f->sel = i;
                if (i >= 0) {
                    int dbl = i == f->last_click_row && a->now - f->last_click_ms <= (uint64_t)a->dbl_ms;
                    f->last_click_row = i; f->last_click_ms = a->now;
                    if (dbl) { open_entry(a, i); f->last_click_row = -1; }
                }
            } else if (e->button == NTOS_BTN_RIGHT) {
                f->sel = i;
                if (f->pc) { if (i >= 0 && ejectable(a, i)) app_popup_menu(a, e->x, e->y, CTX_DRIVE, 2); else if (i >= 0 && ejecting(a, i)) app_popup_menu(a, e->x, e->y, CTX_EJECTING, 2); } else if (i >= 0 && fs_ext_is(f->ents[i].name, "zip")) app_popup_menu(a, e->x, e->y, CTX_ZIP, 5);
                else if (i >= 0) app_popup_menu(a, e->x, e->y, CTX_ITEM, 6); else app_popup_menu(a, e->x, e->y, CTX_BG, 3);
            }
            return 1;
        }
    } else if (e->type == NTOS_EV_MOUSE_WHEEL && ntos_rect_contains(&lr, e->x, e->y)) {
        f->scroll -= e->wheel * 3;
        clamp_scroll(a);
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key) {
        int rows = rows_visible(a);
        switch (e->key) {
        case KEY_DOWN: select_row(a, f->sel < 0 ? 0 : f->sel + 1); return 1;
        case KEY_UP: select_row(a, f->sel < 0 ? 0 : f->sel - 1); return 1;
        case KEY_PGDN: select_row(a, f->sel + rows); return 1;
        case KEY_PGUP: select_row(a, f->sel - rows); return 1;
        case KEY_HOME: select_row(a, 0); return 1;
        case KEY_END: select_row(a, f->n - 1); return 1;
        case KEY_ENTER: case 0x58: if (f->sel >= 0) open_entry(a, f->sel); return 1;
        default: break;
        }
    }
    return 0;
}

static int init(struct app *a, const char *arg)
{
    struct fl *f = FL(a);
    f->sel = -1; f->last_click_row = -1;
    char dir[FS_PATH_MAX] = "/", sel[FS_NAME_MAX];
    sel[0] = 0;
    if (arg && arg[0]) {
        struct fs_stat st;
        if (a->env->fs->stat(a->env->fs->ctx, arg, &st) == 0) {
            if (st.is_dir) app_copy(dir, sizeof dir, arg);
            else { fs_dirname(arg, dir, sizeof dir); app_copy(sel, sizeof sel, fs_base(arg)); }
        }
    }
    if (load_dir(a, dir, sel[0] ? sel : NULL) < 0) { a->nov = 0; if (load_dir(a, "/", NULL) < 0) a->nov = 0; }
    select_row(a, f->sel);
    return 0;
}

static void done(struct app *a) { if (FL(a)->ents) app_free(a, FL(a)->ents); }

const struct app_def app_files = {
    .id = "files", .name = "Files", .width = 720, .height = 500,
    .state_size = sizeof(struct fl), .menus = MENUS, .nmenus = 3,
    .init = init, .done = done, .paint = paint, .event = event, .command = command, .cmd_state = cmd_state,
    .dialog_done = dialog_done,
};

void files_info(struct app *a, char *dir, size_t cap, int *nitems, int *sel, int *readonly)
{
    struct fl *f = FL(a);
    if (dir && cap) app_copy(dir, cap, f->dir);
    if (nitems) *nitems = f->n;
    if (sel) *sel = f->sel;
    if (readonly) *readonly = ro(f);
}
