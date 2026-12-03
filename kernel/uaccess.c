/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Access to user memory from the kernel. Every access is range-checked against
 * the user half and then performed by uaccess_copy() (entry.asm), whose single
 * `rep movsb` is recognised by the page-fault handler: a fault there resumes at
 * uaccess_fixup and the copy returns an error instead of taking the kernel down. */
#include "proc.h"

int copy_from_user(void *dst, const void *usrc, size_t n)
{
    if (!n) return 0;
    if (!USER_OK(usrc, n)) return -NTOS_EFAULT;
    return uaccess_copy(dst, usrc, n) ? -NTOS_EFAULT : 0;
}

int copy_to_user(void *udst, const void *src, size_t n)
{
    if (!n) return 0;
    if (!USER_OK(udst, n)) return -NTOS_EFAULT;
    return uaccess_copy(udst, src, n) ? -NTOS_EFAULT : 0;
}

/* copies a NUL-terminated string of at most max-1 characters; returns its length */
int strncpy_from_user(char *dst, const char *usrc, size_t max)
{
    size_t done = 0;
    while (done < max) {
        uint64_t a = (uint64_t)usrc + done;
        size_t chunk = PAGE_SIZE - (a & (PAGE_SIZE - 1));       /* never cross a page: the next one may be unmapped */
        if (chunk > max - done) chunk = max - done;
        if (copy_from_user(dst + done, (const void *)a, chunk)) return -NTOS_EFAULT;
        for (size_t i = 0; i < chunk; i++)
            if (!dst[done + i]) return (int)(done + i);
        done += chunk;
    }
    return -NTOS_EINVAL;                                          /* too long */
}
