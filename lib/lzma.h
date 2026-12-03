/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTLZ: the compressed-file wrapper for boot files (NTOS.SYS, RAMDISK.IMG),
 * and a small freestanding LZMA1 decoder for it. Written by tools/ntlz.py.
 *
 *   offset  size  field
 *        0     4  magic "NTLZ"
 *        4     1  LZMA properties byte: (pb * 5 + lp) * 9 + lc   (lc + lp <= 4)
 *        5     1  filter: 0 = none (others reserved)
 *        6     2  reserved, 0
 *        8     4  dictionary size (informational: the whole output is the window)
 *       12     4  packed size: bytes of raw LZMA1 stream following the header
 *       16     8  unpacked size
 *       24        raw LZMA1 stream (an end marker after the last byte is allowed)
 * All fields little-endian. Files without the magic are used as they are. */
#ifndef NTOS_LIB_LZMA_H
#define NTOS_LIB_LZMA_H

#include <ntos/types.h>

#define NTLZ_HEADER_SIZE 24

struct ntlz_header {
    uint8_t  magic[4];
    uint8_t  props, filter;
    uint16_t reserved;
    uint32_t dict_size, packed_size;
    uint64_t unpacked_size;
};

/* 1 if buf starts with a valid NTLZ header (fills *unpacked), else 0. */
int ntlz_probe(const void *buf, uint64_t size, uint64_t *unpacked);

/* Decodes an NTLZ file into out (out_size >= unpacked size). Uses `work`
 * (NTLZ_WORK_SIZE bytes, any alignment of 2) for the probability model.
 * Returns 0, or -1 on a corrupt/truncated stream or bad header. */
#define NTLZ_WORK_SIZE (2 * (1846 + (0x300 << 4)))
int ntlz_decode(const void *in, uint64_t in_size, void *out, uint64_t out_size, void *work);

#endif
