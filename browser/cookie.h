/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Session cookie jar (RFC 6265, trimmed): kept in memory only and never persisted. Cookies are scoped by host (host-only or
 * Domain=) and path; Secure cookies travel over https only and cannot be set from http. Max-Age and Expires delete or expire
 * cookies. SameSite: unset means Lax; in a cross-site subresource context only SameSite=None cookies (which must be Secure) are
 * sent or accepted. "Site" is the host's last two labels (three for co.uk-style names), no public suffix list. Top-level
 * navigations are always treated as same-site (Strict cookies are therefore sent on them too). 64 cookies at most, oldest first. */
#ifndef BROWSER_COOKIE_H
#define BROWSER_COOKIE_H

#include <stddef.h>
#include <stdint.h>

#define B_JAR_MAX 64

struct b_cookie {
    char name[48], value[192], domain[96], path[96];
    uint8_t used, secure, hostonly, httponly;
    uint8_t samesite;                       /* 0 unset (= Lax), 1 Strict, 2 Lax, 3 None */
    uint64_t expires;                       /* unix seconds; 0 = until the session ends */
    uint32_t seq;                           /* creation order (older first) */
};

struct b_jar {
    struct b_cookie c[B_JAR_MAX];
    uint32_t seq;
};

void b_jar_init(struct b_jar *j);
void b_jar_clear(struct b_jar *j);
/* Store one Set-Cookie header value received for `url` at time now_s (unix seconds, 0 if unknown). Returns 1 if the jar
 * changed (stored, replaced or deleted), 0 if the cookie was ignored. top_url is the page the request was made for when it is a
 * subresource (NULL for the page itself and its redirects). */
int b_jar_set(struct b_jar *j, const char *url, const char *set_cookie, uint64_t now_s, const char *top_url);
/* document.cookie = "..." from a script on page `url` (a first-party context): like b_jar_set, but a cookie with the HttpOnly attribute is
 * refused and an HttpOnly cookie of the same name, domain and path can be neither replaced nor deleted. */
int b_jar_script_set(struct b_jar *j, const char *url, const char *set_cookie, uint64_t now_s);
/* document.cookie as read by a script on page `url`: the b_jar_header list without the HttpOnly cookies. */
size_t b_jar_script_header(struct b_jar *j, const char *url, uint64_t now_s, char *out, size_t cap);
/* "a=b; c=d" for a request to `url`, longest path first. Returns the length (0 = no cookies). */
size_t b_jar_header(struct b_jar *j, const char *url, uint64_t now_s, const char *top_url, char *out, size_t cap);
/* 1 if both URLs are on the same site (see above). */
int b_same_site(const char *url_a, const char *url_b);
/* Seconds since 1970 of an HTTP date ("Wed, 21 Oct 2026 07:28:00 GMT", "Wed, 21-Oct-26 07:28:00 GMT"), or 0 if unparsable. */
uint64_t b_http_date(const char *s);

#endif
