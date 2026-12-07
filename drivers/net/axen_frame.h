/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Bulk framing of the ASIX AX88179 / AX88178A USB 3.0 gigabit Ethernet chips (kernel/usb/usb_axen.c). Pure C so the host tests can fuzz it.
 *
 * Receive: one bulk-in transfer is  [packet 0] .. [packet n-1] [header 0] .. [header n-1] [rx_hdr]  where rx_hdr (the last dword,
 * little endian) = (offset of header 0 in the transfer) << 16 | packet count. Each packet starts on an 8-byte boundary with the pseudo
 * header 0xee 0xee and ends (AX88179, not the A revision) with 4 bytes of padding; its header dword holds the length (bits 16..28,
 * pseudo header and padding included) and error flags (bit 31 drop, bit 29 CRC). A header with length 0 is a dummy (AX88179A).
 * Transmit: an 8-byte header (length, then 0), the frame, and, when that would end on a USB packet boundary, an 8-byte trailer
 * (0, 0x80008000) so that the transfer ends short. */
#ifndef NTOS_AXEN_FRAME_H
#define NTOS_AXEN_FRAME_H
#include <stdint.h>

#define AXEN_TXHDR_LEN   8u
#define AXEN_MAX_PACKETS 200u           /* more packets than this in one transfer is not a transfer this driver asked for */
#define AXEN_FRAME_MIN   14u
#define AXEN_FRAME_MAX   2048u

struct axen_rx {
    const uint8_t *buf;
    uint32_t total, hdr_off, count, idx, pos;
    uint32_t pad;                       /* pseudo header + trailing padding bytes inside each packet's length */
};

/* trailer4 = the chip pads each packet with 4 bytes (AX88179; the A revision does not). 0 = ok, -1 = the transfer is malformed
 * (too short, header table outside the buffer, too many packets). */
int axen_rx_begin(struct axen_rx *r, const uint8_t *buf, uint32_t total, int trailer4);

/* Next packet: 1 = a frame (*frame inside buf, *flen bytes), 0 = no more, -1 = malformed from here on (rest dropped). Packets with an error
 * flag, dummy headers and runt or oversize frames are skipped (errors and runts counted in *drops, may be NULL). Never reads outside
 * buf[0..total). */
int axen_rx_next(struct axen_rx *r, const uint8_t **frame, uint32_t *flen, uint32_t *drops);

/* Builds one transmit transfer (see above); maxpkt = the bulk-out endpoint's packet size (0 = unknown). Returns its length or 0 when
 * len is 0, over the 13-bit limit or does not fit cap. */
uint32_t axen_tx_build(uint8_t *buf, uint32_t cap, const void *frame, uint32_t len, uint32_t maxpkt);

#endif
