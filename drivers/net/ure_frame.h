/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Bulk framing of the Realtek RTL8152/RTL8153 USB Ethernet chips (kernel/usb/usb_ure.c). Pure C so the host tests can fuzz it.
 *
 * Receive: one bulk-in transfer holds several packets, each a 24-byte header (little-endian dword 0: bits 0..14 = length
 * including the 4-byte FCS, the rest checksum flags and reserved words) followed by the packet, and the next header starts at the
 * next 8-byte boundary. Transmit: an 8-byte header (dword 0: length | first segment (bit 31) | last segment (bit 30), dword 1:
 * checksum/VLAN flags, left 0) followed by the frame. */
#ifndef NTOS_URE_FRAME_H
#define NTOS_URE_FRAME_H
#include <stdint.h>

#define URE_RXHDR_LEN   24u
#define URE_TXHDR_LEN   8u
#define URE_RX_ALIGN    8u
#define URE_FRAME_MIN   14u          /* an Ethernet header: shorter packets are dropped */
#define URE_FRAME_MAX   2048u        /* a larger packet is not one this driver can have asked for (MTU 1500 + VLAN): dropped */

/* Next packet of one received transfer. *pos starts at 0 and is advanced by the function.
 * Returns 1 = a packet (*frame points into buf, *flen bytes, FCS removed), 0 = no more packets, -1 = the transfer is malformed
 * from here on (length past the buffer, zero length, truncated header): the rest is dropped. Runt and oversize packets that are
 * consistent with the buffer are skipped and counted in *drops (may be NULL). Never reads outside buf[0..total). */
int ure_rx_next(const uint8_t *buf, uint32_t total, uint32_t *pos, const uint8_t **frame, uint32_t *flen, uint32_t *drops);

/* Builds one transmit transfer in buf (cap bytes): header, frame, zero padding to a 4-byte boundary, and 4 more zero bytes when the
 * transfer would end exactly on a USB packet boundary (maxpkt, 0 = unknown) so that it ends short. Returns the transfer length,
 * or 0 when len is 0 or does not fit. */
uint32_t ure_tx_build(uint8_t *buf, uint32_t cap, const void *frame, uint32_t len, uint32_t maxpkt);

#endif
