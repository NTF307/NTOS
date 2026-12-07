/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* HTML forms: which controls belong to a form, the entry list a submission sends (HTML "constructing the entry list" in
 * trimmed form) and the request it becomes: GET with the query replaced, or POST as application/x-www-form-urlencoded or
 * multipart/form-data (text fields only; <input type=file> sends nothing). The live values (what the user typed, which box
 * is ticked) belong to the UI and come in through struct b_form_state; with a NULL provider the attributes decide. */
#ifndef BROWSER_FORM_H
#define BROWSER_FORM_H

#include "html.h"

#define B_FORM_BODY_MAX 16384
#define B_FORM_URL_MAX 1024

enum { B_CK_NONE = 0, B_CK_TEXT, B_CK_PASSWORD, B_CK_AREA, B_CK_CHECK, B_CK_RADIO, B_CK_SELECT, B_CK_SUBMIT, B_CK_RESET, B_CK_BUTTON, B_CK_HIDDEN, B_CK_OTHER, B_CK_SUMMARY, B_CK_FILE };

/* The kind of control an element is (B_CK_NONE for anything that is not a form control). Text kinds: text, search, email, url,
 * tel, number and anything unknown. */
int b_ctl_kind(const struct b_node *n);
/* The <form> a control belongs to (nearest ancestor), or NULL. */
const struct b_node *b_form_owner(const struct b_node *ctl);
/* 1 if the control (or an enclosing <fieldset>) has the disabled attribute. */
int b_ctl_disabled(const struct b_node *n);

struct b_form_state {
    void *user;
    /* current text of an input/textarea; return 0 to use the attribute/default */
    int (*text)(void *user, const struct b_node *n, const char **v, size_t *len);
    /* -1 = no opinion (use the attribute), else 0/1 */
    int (*checked)(void *user, const struct b_node *n);
    /* the option the user picked in a <select>, or NULL for the document's own choice */
    const struct b_node *(*option)(void *user, const struct b_node *select);
    /* the file the user picked in an <input type=file>: 1 with its name (a path is cut to the last component), contents and length; 0 = none picked */
    int (*file)(void *user, const struct b_node *n, const char **name, const uint8_t **data, size_t *len);
};

#define B_FORM_UPLOAD_MAX (16u << 20)           /* the most file data one submission carries */
#define B_FORM_FILE_EXTRA 1024                  /* per file input: its part headers and escaped name */
/* The bytes a body buffer needs on top of B_FORM_BODY_MAX for the files of `form`: their data plus B_FORM_FILE_EXTRA each; (size_t)-1 when the
 * file data adds up to more than B_FORM_UPLOAD_MAX. 0 when there is no file input or no provider. */
size_t b_form_upload_size(const struct b_node *form, const struct b_form_state *st);

/* The file dialog filter for an <input type=file accept="...">: the extensions (no dot, comma separated, lower case) that .ext, the image, audio and video wildcards and the
 * common MIME types stand for. Returns the length written, 0 when nothing is filtered (no accept, or something unknown: showing every file is the safe side). */
size_t b_accept_filter(const char *accept, char *out, size_t cap);

/* application/x-www-form-urlencoded escaping of n bytes: space -> '+', newlines -> %0D%0A, unreserved characters stay.
 * Returns the length written (NUL-terminated), or (size_t)-1 if it does not fit in cap. */
size_t b_urlencode(const char *s, size_t n, char *out, size_t cap);

/* The body for submitting `form` with `submitter` (a submit button / image, or NULL for Enter in a field). multipart = 0 gives
 * name=value&..., else a multipart/form-data body with the given boundary (ctype receives "multipart/form-data; boundary=...").
 * Returns 0, or -1 if the result does not fit in cap. */
int b_form_body(const struct b_node *form, const struct b_node *submitter, const struct b_form_state *st, int multipart,
                uint32_t seed, char *out, size_t cap, size_t *len, char *ctype, size_t ctype_cap);

struct b_formreq {
    char url[B_FORM_URL_MAX];               /* where to go; for GET the query already carries the form data */
    int post;
    char ctype[128];                        /* POST only */
    char body[B_FORM_BODY_MAX];
    const char *bodyp;                      /* the body: body[] or the buffer given to b_form_request_big */
    size_t len;
};

/* Resolves the action against base_url (the document or <base> URL), picks method and encoding (the submitter's formaction /
 * formmethod / formenctype win over the form's), and builds the request. Returns 0 or -1 (action unusable, too large). */
int b_form_request(const struct b_node *form, const struct b_node *submitter, const struct b_form_state *st, const char *base_url,
                   uint32_t seed, struct b_formreq *rq);

/* The same, building the body in buf (buf_cap bytes) so it can hold uploads; with a file input, multipart/form-data carries the contents (only the
 * file name, never a path) and urlencoded forms send the name alone. */
int b_form_request_big(const struct b_node *form, const struct b_node *submitter, const struct b_form_state *st, const char *base_url,
                       uint32_t seed, struct b_formreq *rq, char *buf, size_t buf_cap);

#endif
