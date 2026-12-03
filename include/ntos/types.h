/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS shared base types. FROZEN interface: changes go through the coordinator. */
#ifndef NTOS_TYPES_H
#define NTOS_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef int64_t  ssize_t;
typedef uint64_t paddr_t;   /* physical address */
typedef uint64_t vaddr_t;   /* virtual address  */

#define NTOS_PACKED      __attribute__((packed))
#define NTOS_ALIGNED(n)  __attribute__((aligned(n)))
#define NTOS_NORETURN    __attribute__((noreturn))
#define NTOS_UNUSED      __attribute__((unused))
#define NTOS_SECTION(s)  __attribute__((section(s), used))

#define NTOS_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define NTOS_ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((uint64_t)(a) - 1))
#define NTOS_ALIGN_DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))

/* Error codes: syscalls and kernel APIs return -NTOS_Exxx on failure. */
enum {
    NTOS_OK        = 0,
    NTOS_EPERM     = 1,
    NTOS_ENOENT    = 2,
    NTOS_EIO       = 5,
    NTOS_EBADF     = 9,
    NTOS_EAGAIN    = 11,
    NTOS_ENOMEM    = 12,
    NTOS_EFAULT    = 14,
    NTOS_EBUSY     = 16,
    NTOS_EEXIST    = 17,
    NTOS_EXDEV     = 18,      /* rename across drives */
    NTOS_ENODEV    = 19,      /* no such device (e.g. no sound card) */
    NTOS_ENOTDIR   = 20,
    NTOS_EISDIR    = 21,
    NTOS_EINVAL    = 22,
    NTOS_EMFILE    = 24,
    NTOS_ENOSPC    = 28,
    NTOS_ENOSYS    = 38,
    NTOS_ENOTEMPTY = 39,
    NTOS_EPIPE     = 32,
    NTOS_EADDRINUSE = 98,
    NTOS_ECONNRESET = 104,
    NTOS_EISCONN   = 106,
    NTOS_ENOTCONN  = 107,
    NTOS_EINPROGRESS = 115,
    NTOS_ETIMEDOUT = 110,
    NTOS_ECONNREFUSED = 111,
    NTOS_EHOSTUNREACH = 113,
};

#endif
