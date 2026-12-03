/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Small JSON toolkit for the Claude client: a validating tokenizer (no allocation, caller-supplied token
 * array), string unescaping, and a growable output buffer with correct escaping. Portable: libc only. */
#ifndef CL_JSON_H
#define CL_JSON_H

#include <stddef.h>
#include <stdint.h>

enum { CJ_NONE = 0, CJ_OBJ, CJ_ARR, CJ_STR, CJ_PRIM };
enum { CJ_OK = 0, CJ_ERR_TRUNC = -1,       /* input ended inside a value: a cut-off stream, not necessarily bad JSON */
       CJ_ERR_SYNTAX = -2, CJ_ERR_NOMEM = -3 /* token array too small or nesting too deep */ };

struct cj_tok {
    uint8_t type;
    int start, end;      /* byte range in the source: strings exclude the quotes, containers include brackets */
    int size;            /* OBJ: number of members (key, value token pairs follow); ARR: number of elements */
};

/* Tokenise s[0..len). Returns the number of tokens (>= 1) or a negative CJ_ERR_*. Token 0 is the root. */
int cj_parse(const char *s, size_t len, struct cj_tok *toks, int max_toks);
/* Index of the token after the subtree rooted at i. */
int cj_skip(const struct cj_tok *toks, int i);
/* Member lookup: token index of the value for `key` in object token `obj`, or -1. */
int cj_get(const char *s, const struct cj_tok *toks, int obj, const char *key);
/* i-th element of an array token, or -1. */
int cj_at(const struct cj_tok *toks, int arr, int idx);
/* Compare a string/primitive token with a literal. */
int cj_is(const char *s, const struct cj_tok *toks, int i, const char *lit);
/* Unescape a string token (UTF-8 out, NUL terminated). Returns the length, or -1 if cap is too small. */
long cj_str(const char *s, const struct cj_tok *toks, int i, char *out, size_t cap);
/* malloc'd copy of a string token (NULL on failure); *len optional. */
char *cj_strdup(const char *s, const struct cj_tok *toks, int i, size_t *len);
/* Integer primitive: 0 and *out set on success. */
int cj_int(const char *s, const struct cj_tok *toks, int i, long long *out);

/* Growable output buffer. */
struct cj_buf { char *p; size_t len, cap; int oom; };
void cj_buf_free(struct cj_buf *b);
void cj_buf_reset(struct cj_buf *b);
void cj_put(struct cj_buf *b, const void *data, size_t n);
void cj_puts(struct cj_buf *b, const char *s);
void cj_putc(struct cj_buf *b, char c);
/* "..." with escaping; invalid UTF-8 bytes become U+FFFD so the API never sees malformed text. */
void cj_put_str(struct cj_buf *b, const char *s, size_t n);
void cj_put_int(struct cj_buf *b, long long v);
/* NUL-terminate without counting it (the buffer is always a valid C string once used). */
const char *cj_cstr(struct cj_buf *b);

#endif
