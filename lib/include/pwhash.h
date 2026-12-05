/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* SHA-256 and the lock-screen password hash (lib/pwhash.c). Portable, host-tested.
 * /config/lock.conf keeps salt= (32 hex digits) and hash= (64 hex digits), never the password. */
#ifndef NTOS_PWHASH_H
#define NTOS_PWHASH_H
#include <stddef.h>
#include <stdint.h>

#define NTOS_PW_ROUNDS 20000                /* iterations: slows guessing from a copied lock.conf */
#define NTOS_PW_MAX    63                   /* longest password the lock screen takes */

void ntos_sha256(const void *data, size_t n, uint8_t out[32]);
/* hash = SHA-256 iterated NTOS_PW_ROUNDS times over (previous, salt, password); out is 64 hex digits + NUL */
void ntos_pw_hash(const char *salt_hex, const char *pw, char out[65]);
/* 1 if pw hashes to hash_hex (compared without an early exit), else 0 */
int ntos_pw_check(const char *salt_hex, const char *hash_hex, const char *pw);
#endif
